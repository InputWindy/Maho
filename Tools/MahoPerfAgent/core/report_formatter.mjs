/// @file
/// @brief Renders one analysis twice: a compact Agent JSON and a human Markdown report.
///
/// WHY TWO ARTEFACTS
///   An LLM Agent pays per token, so `buildAgentJson` keeps the invariants (bottleneck, the numbers a
///   decision needs, the Top-K names) and drops the bulk (every span, every frame, every evidence bag).
///   A human wants the opposite: a Markdown report with tables, the critical-path chain and the source
///   file each hotspot lives in. Both are rendered from the SAME analysis object, so they can never
///   disagree.
///
/// ZERO DEPENDENCIES.

import { preferredFiles } from './source_mapper.mjs';
import { round } from './trace_analyzer.mjs';

/// @brief Trims a value to `limit` characters (a name in a table never needs 200 chars).
function clip(value, limit = 120) {
  const text = String(value ?? '');
  return text.length <= limit ? text : `${text.slice(0, limit - 1)}…`;
}

/// @brief `1.23` / `0` formatting for a Markdown table cell.
function num(value, digits = 2) {
  const number = Number(value);
  return Number.isFinite(number) ? number.toFixed(digits) : '—';
}

/// @brief `12.3 MiB` out of bytes.
function mib(bytes) {
  return `${num(Number(bytes ?? 0) / (1024 * 1024), 1)} MiB`;
}

/// @brief A `+12.3%` / `-4.5%` cell (`n/a` when the baseline was zero).
function pctCell(value) {
  if (value === null || value === undefined) {
    return 'n/a';
  }
  const number = Number(value);
  if (!Number.isFinite(number)) {
    return 'n/a';
  }
  return `${number > 0 ? '+' : ''}${number.toFixed(2)}%`;
}

/**
 * @brief Builds the low-token Agent JSON of one analysis.
 *
 * @param {object} analysis The `maho.perf_report` object of `trace_analyzer.analyze`.
 * @param {object} [options]
 * @param {number} [options.topK=5] Rows kept per table.
 * @param {boolean} [options.includeFindings=true]
 * @returns {object} A JSON-serialisable, deliberately compact document.
 */
export function buildAgentJson(analysis, options = {}) {
  const topK = Number.isInteger(Number(options.topK)) ? Number(options.topK) : 5;
  const includeFindings = options.includeFindings !== false;
  const report = analysis ?? {};

  const agent = {
    v: 1,
    type: 'maho.perf_agent',
    at: report.generatedAt ?? null,
    src: {
      kind: report.source?.inputType ?? 'unknown',
      frame: report.source?.frameSource ?? 'unknown',
      edges: report.source?.edgeSource ?? 'unknown',
      frames: report.source?.capture?.capturedFrames ?? report.frames?.count ?? 0,
      degraded: report.degraded === true,
    },
    frames: {
      n: report.frames?.count ?? 0,
      avg: report.frames?.avgMs ?? 0,
      p50: report.frames?.p50Ms ?? 0,
      p95: report.frames?.p95Ms ?? 0,
      p99: report.frames?.p99Ms ?? 0,
      max: report.frames?.maxMs ?? 0,
      spikes: report.frames?.spikeFrameCount ?? 0,
      spikeMs: report.frames?.spikeThresholdMs ?? 0,
      spikeFrames: (report.frames?.spikeFrames ?? []).slice(0, 6).map((entry) => entry.frame),
    },
    bottleneck: {
      type: report.bottleneck?.type ?? 'unknown',
      conf: report.bottleneck?.confidence ?? 0,
      why: (report.bottleneck?.reasons ?? []).slice(0, 3),
    },
    cpu: (report.cpu?.top ?? []).slice(0, topK).map((row) => ({
      n: row.name,
      c: row.category,
      ms: row.totalMs,
      share: row.sharePct,
    })),
    gpu: {
      ok: report.gpu?.available === true,
      avgMs: report.gpu?.avgTotalMs ?? 0,
      top: (report.gpu?.top ?? []).slice(0, topK).map((row) => ({
        n: row.name,
        ms: row.totalMs,
        share: row.sharePct,
      })),
    },
    crit: {
      frame: report.criticalPath?.frame ?? 0,
      ms: report.criticalPath?.totalMs ?? 0,
      wallMs: report.criticalPath?.wallMs ?? 0,
      share: report.criticalPath?.sharePct ?? 0,
      gapUs: report.criticalPath?.waitGapUs ?? 0,
      gapAt: report.criticalPath?.maxGapNode ?? null,
      chain: (report.criticalPath?.nodes ?? []).map((node) => node.name),
    },
    parallel: {
      concurrency: report.parallelism?.avgConcurrency ?? 0,
      waitPct: report.parallelism?.waitSharePct ?? 0,
      rhiPct: report.parallelism?.rhiSyncSharePct ?? 0,
      tasks: report.parallelism?.taskSpanCount ?? 0,
    },
    diag: {
      anomalies: (report.diag?.anomalies ?? []).map((entry) => `${entry.counter}=${entry.total}`),
      uploadedBytes: report.diag?.uploadedBytes ?? 0,
      glitchFrames: (report.diag?.glitchFrames ?? []).slice(0, 6).map((entry) => entry.frame),
    },
    driven: {
      ok: report.gpuDriven?.available === true,
      instances: report.gpuDriven?.avgInstances ?? 0,
      visible: report.gpuDriven?.avgVisible ?? 0,
      cull: report.gpuDriven?.avgCullRatio ?? 0,
      draws: report.gpuDriven?.avgDrawCalls ?? 0,
      uploaded: report.gpuDriven?.totalUploadedBytes ?? 0,
    },
    memory: {
      ok: report.memory?.available === true,
      delta: report.memory?.deltaBytes ?? 0,
      peak: report.memory?.peakBytes ?? 0,
      growing: (report.memory?.topGrowingTags ?? []).slice(0, 4).map((entry) => entry.tag),
    },
    sources: (report.sourceMap ?? []).slice(0, topK).map((mapping) => ({
      n: mapping.target,
      sys: mapping.system,
      files: preferredFiles(mapping, 2),
    })),
  };

  if (includeFindings) {
    agent.findings = (report.findings ?? []).map((finding) => ({
      sev: finding.severity,
      cat: finding.category,
      t: clip(finding.title, 140),
      sys: (finding.suspectedSystems ?? []).slice(0, 3),
    }));
  }
  if (Array.isArray(report.source?.notes) && report.source.notes.length > 0) {
    agent.notes = report.source.notes.slice(0, 4).map((note) => clip(note, 160));
  }
  return agent;
}

/// @brief One Markdown table row.
function row(cells) {
  return `| ${cells.join(' | ')} |`;
}

/**
 * @brief Builds the human Markdown report.
 *
 * @param {object} analysis The `maho.perf_report` object.
 * @param {object|null} [diffResult] An optional `diffReports` result to append as a comparison table.
 * @param {object} [options]
 * @param {number} [options.topK=10]
 * @returns {string} Markdown, ASCII only except for the em-dash used by the engine's own docs.
 */
export function formatMarkdownReport(analysis, diffResult = null, options = {}) {
  const topK = Number.isInteger(Number(options.topK)) ? Number(options.topK) : 10;
  const report = analysis ?? {};
  const lines = [];

  // A diff-only report (`analysis === null`) is what `diff --out-md=` writes: nothing but the gate.
  if (analysis === null || analysis === undefined) {
    const header = ['# Maho performance baseline diff', ''];
    return `${[...header, ...renderDiffSection(diffResult)].join('\n').trimEnd()}\n`;
  }

  lines.push('# Maho performance hotspot report');
  lines.push('');
  lines.push(`- generated: ${report.generatedAt ?? '—'}`);
  lines.push(`- input: \`${report.source?.input ?? '—'}\` (${report.source?.inputType ?? 'unknown'})`);
  lines.push(`- capture: status \`${report.source?.status ?? '—'}\`, `
    + `${report.source?.capture?.capturedFrames ?? report.frames?.count ?? 0} frame(s) of `
    + `${report.source?.capture?.targetFrames ?? '—'} requested, warmup `
    + `${report.source?.capture?.warmupFrames ?? '—'}`
    + `${report.source?.capture?.truncated ? ', **TRUNCATED**' : ''}`);
  lines.push(`- frames: source \`${report.source?.frameSource ?? '—'}\`, edges \`${report.source?.edgeSource ?? '—'}\``);
  if (report.degraded) {
    lines.push('- **degraded**: the input carried no CPU trace, so the critical path / per-task table come from the engine summary');
  }
  lines.push('');

  // ── verdict ─────────────────────────────────────────────────────────────────────────────────
  const verdict = String(report.bottleneck?.type ?? 'unknown').toUpperCase().replace('_', '-');
  lines.push(`## Verdict: \`${verdict}\` (confidence ${num(report.bottleneck?.confidence ?? 0, 2)})`);
  lines.push('');
  for (const reason of report.bottleneck?.reasons ?? []) {
    lines.push(`- ${reason}`);
  }
  lines.push('');

  // ── metrics ─────────────────────────────────────────────────────────────────────────────────
  lines.push('## Key metrics');
  lines.push('');
  lines.push(row(['metric', 'value']));
  lines.push(row(['---', '---']));
  lines.push(row(['frames', String(report.frames?.count ?? 0)]));
  lines.push(row(['frame avg / p50 / p95 / p99 / max', `${num(report.frames?.avgMs)} / ${num(report.frames?.p50Ms)} / `
    + `${num(report.frames?.p95Ms)} / ${num(report.frames?.p99Ms)} / ${num(report.frames?.maxMs)} ms`]));
  lines.push(row(['spike threshold', `${num(report.frames?.spikeThresholdMs)} ms`]));
  lines.push(row(['spike frames', `${report.frames?.spikeFrameCount ?? 0}`]));
  lines.push(row(['CPU task / frame', `${num(report.metrics?.cpuTaskPerFrameMs)} ms`]));
  lines.push(row(['GPU total / frame', report.gpu?.available
    ? `${num(report.metrics?.gpuPerFrameMs)} ms (${report.gpu?.frameCount ?? 0} profiled frame(s))`
    : 'not available']));
  lines.push(row(['sync (wait + rhi_sync) / frame', `${num(report.metrics?.syncPerFrameMs)} ms`]));
  lines.push(row(['avg concurrency', `${num(report.parallelism?.avgConcurrency)}x`]));
  lines.push(row(['wait / rhi_sync share', `${num(report.parallelism?.waitSharePct, 1)}% / ${num(report.parallelism?.rhiSyncSharePct, 1)}%`]));
  lines.push(row(['uploaded / frame', `${num((report.metrics?.uploadPerFrameBytes ?? 0) / 1024, 1)} KiB`]));
  lines.push('');

  // ── CPU Top-K ───────────────────────────────────────────────────────────────────────────────
  lines.push(`## CPU Top-${topK} (by total time)`);
  lines.push('');
  if ((report.cpu?.top ?? []).length === 0) {
    lines.push('_no CPU spans were captured_');
  } else {
    lines.push(row(['#', 'task', 'cat', 'count', 'total ms', 'avg ms', 'p95 ms', 'max ms', 'share']));
    lines.push(row(['---', '---', '---', '---:', '---:', '---:', '---:', '---:', '---:']));
    (report.cpu.top ?? []).slice(0, topK).forEach((entry, index) => {
      lines.push(row([
        String(index + 1), `\`${clip(entry.name, 56)}\``, entry.category, String(entry.count),
        num(entry.totalMs), num(entry.avgMs), num(entry.p95Ms), num(entry.maxMs), `${num(entry.sharePct, 1)}%`,
      ]));
    });
  }
  lines.push('');

  // ── GPU Top-K ───────────────────────────────────────────────────────────────────────────────
  lines.push(`## GPU Top-${topK} (RDG passes, hardware timestamps)`);
  lines.push('');
  if (!report.gpu?.available) {
    lines.push('_no GPU timings were published (no timestamp-query support, or a CPU-only host)_');
  } else {
    lines.push(row(['#', 'pass', 'count', 'total ms', 'avg ms', 'p95 ms', 'max ms', 'share']));
    lines.push(row(['---', '---', '---:', '---:', '---:', '---:', '---:', '---:']));
    (report.gpu.top ?? []).slice(0, topK).forEach((entry, index) => {
      lines.push(row([
        String(index + 1), `\`${clip(entry.name, 56)}\``, String(entry.count),
        num(entry.totalMs), num(entry.avgMs), num(entry.p95Ms), num(entry.maxMs), `${num(entry.sharePct, 1)}%`,
      ]));
    });
  }
  lines.push('');

  // ── critical path ───────────────────────────────────────────────────────────────────────────
  lines.push('## Critical path (slowest frame)');
  lines.push('');
  const path = report.criticalPath ?? {};
  if ((path.nodeCount ?? 0) === 0) {
    lines.push('_no critical path: the window carries no trace_');
  } else {
    lines.push(`Frame **${path.frame}** (${num(path.frameMs)} ms): ${path.nodeCount} node(s), `
      + `${num(path.totalMs)} ms of work over ${num(path.wallMs)} ms of wall time `
      + `(${num(path.sharePct, 1)}% of the frame), largest scheduling bubble `
      + `**${num((path.waitGapUs ?? 0) / 1000)} ms**`
      + `${path.maxGapNode ? ` at \`${path.maxGapNode}\`` : ''}.`);
    lines.push('');
    lines.push('```');
    (path.nodes ?? []).forEach((node, index) => {
      const arrow = index === 0 ? '  ' : '->';
      lines.push(`${arrow} ${node.name.padEnd(46)} ${num(node.durationMs).padStart(7)} ms`
        + `  bubble ${String(node.dispatchDelayUs ?? 0).padStart(6)} us`);
    });
    lines.push('```');
  }
  lines.push('');

  // ── spikes ─────────────────────────────────────────────────────────────────────────────────
  lines.push('## Spike frames');
  lines.push('');
  if ((report.frames?.spikeFrames ?? []).length === 0) {
    lines.push(`_no frame exceeded ${num(report.frames?.spikeThresholdMs)} ms_`);
  } else {
    lines.push(row(['frame', 'ms', 'x p50']));
    lines.push(row(['---:', '---:', '---:']));
    for (const entry of report.frames.spikeFrames.slice(0, 20)) {
      lines.push(row([String(entry.frame), num(entry.durationMs), `${num(entry.ratioToP50)}x`]));
    }
  }
  lines.push('');

  // ── IDiag ──────────────────────────────────────────────────────────────────────────────────
  lines.push('## IDiag counters');
  lines.push('');
  if (!report.diag?.available) {
    lines.push('_IDiag is not available in this process (Diag.dll not loaded)_');
  } else {
    lines.push(row(['counter', 'window total']));
    lines.push(row(['---', '---:']));
    for (const [counter, value] of Object.entries(report.diag.totals ?? {})) {
      lines.push(row([counter, String(value)]));
    }
    if ((report.diag.anomalies ?? []).length > 0) {
      lines.push('');
      lines.push(`**Anomalies:** ${report.diag.anomalies.map((entry) => `\`${entry.counter}\`=${entry.total}`).join(', ')}`);
      if ((report.diag.glitchFrames ?? []).length > 0) {
        lines.push('');
        lines.push(row(['glitch frame', 'reasons']));
        lines.push(row(['---:', '---']));
        for (const entry of report.diag.glitchFrames.slice(0, 10)) {
          lines.push(row([String(entry.frame), entry.reasons.join(', ')]));
        }
      }
    }
  }
  lines.push('');

  // ── GPU-Driven + memory ────────────────────────────────────────────────────────────────────
  lines.push('## GPU-Driven & memory');
  lines.push('');
  lines.push(row(['metric', 'value']));
  lines.push(row(['---', '---']));
  if (report.gpuDriven?.available) {
    lines.push(row(['avg / peak instances', `${report.gpuDriven.avgInstances} / ${report.gpuDriven.peakInstances}`]));
    lines.push(row(['avg visible', String(report.gpuDriven.avgVisible)]));
    lines.push(row(['avg cull ratio', `${num((report.gpuDriven.avgCullRatio ?? 0) * 100, 1)}%`]));
    lines.push(row(['avg draw calls', String(report.gpuDriven.avgDrawCalls)]));
    lines.push(row(['uploaded bytes (window)', mib(report.gpuDriven.totalUploadedBytes)]));
  } else {
    lines.push(row(['GPU-Driven', 'not available']));
  }
  if (report.memory?.available) {
    lines.push(row(['memory delta', `${mib(report.memory.deltaBytes)} (${mib(report.memory.startBytes)} -> ${mib(report.memory.endBytes)})`]));
    lines.push(row(['memory peak', mib(report.memory.peakBytes)]));
    if ((report.memory.topGrowingTags ?? []).length > 0) {
      lines.push(row(['top growing tags', report.memory.topGrowingTags.map((entry) => `${entry.tag} +${mib(entry.deltaBytes)}`).join(', ')]));
    }
  } else {
    lines.push(row(['FMemory', 'not available']));
  }
  lines.push('');

  // ── findings ───────────────────────────────────────────────────────────────────────────────
  lines.push('## Findings');
  lines.push('');
  if ((report.findings ?? []).length === 0) {
    lines.push('_nothing to report_');
  } else {
    for (const finding of report.findings) {
      lines.push(`### [${String(finding.severity).toUpperCase()}] ${finding.title}`);
      lines.push('');
      lines.push(`- category: \`${finding.category}\``);
      if ((finding.suspectedSystems ?? []).length > 0) {
        lines.push(`- suspected: ${finding.suspectedSystems.map((system) => `\`${system}\``).join(', ')}`);
      }
      lines.push(`- evidence: \`${clip(JSON.stringify(finding.evidence), 400)}\``);
      for (const action of finding.recommendedActions ?? []) {
        lines.push(`- action: ${action}`);
      }
      lines.push('');
    }
  }

  // ── source map ─────────────────────────────────────────────────────────────────────────────
  lines.push('## Candidate source locations');
  lines.push('');
  if ((report.sourceMap ?? []).length === 0) {
    lines.push('_no source mapping was requested (`--repo-root` was not given)_');
  } else {
    lines.push(row(['hotspot', 'system', 'files', 'symbols']));
    lines.push(row(['---', '---', '---', '---']));
    for (const mapping of report.sourceMap) {
      const files = preferredFiles(mapping, 2).map((file) => `\`${file}\``).join('<br>') || '—';
      lines.push(row([
        `\`${clip(mapping.target, 40)}\``,
        clip(mapping.system, 30),
        files,
        clip((mapping.symbols ?? []).slice(0, 3).join(', '), 70),
      ]));
    }
  }
  lines.push('');

  // ── optional diff ──────────────────────────────────────────────────────────────────────────
  if (diffResult !== null && diffResult !== undefined) {
    lines.push(...renderDiffSection(diffResult));
  }

  // ── notes ──────────────────────────────────────────────────────────────────────────────────
  if ((report.source?.notes ?? []).length > 0) {
    lines.push('## Notes');
    lines.push('');
    for (const note of report.source.notes) {
      lines.push(`- ${note}`);
    }
    lines.push('');
  }

  return `${lines.join('\n').trimEnd()}\n`;
}

/// @brief Renders the `diffReports` result as Markdown lines (shared by the full and diff-only report).
export function renderDiffSection(diffResult) {
  if (diffResult === null || diffResult === undefined) {
    return [];
  }
  const lines = [];
  lines.push(`## Baseline comparison: ${diffResult.passed ? '**PASSED**' : '**FAILED**'}`);
  lines.push('');
  lines.push(row(['metric', 'baseline', 'current', 'delta', 'delta %']));
  lines.push(row(['---', '---:', '---:', '---:', '---:']));
  for (const [name, key] of [['frame avg', 'avg'], ['frame p50', 'p50'], ['frame p95', 'p95'], ['frame max', 'max']]) {
    const entry = diffResult.frames?.[key] ?? {};
    lines.push(row([
      name, `${num(entry.baselineMs)} ms`, `${num(entry.currentMs)} ms`,
      `${num(entry.deltaMs)} ms`, pctCell(entry.deltaPct),
    ]));
  }
  for (const [name, key] of [['gpu avg', 'avg'], ['gpu p95', 'p95']]) {
    const entry = diffResult.gpu?.[key] ?? {};
    lines.push(row([
      name, `${num(entry.baselineMs)} ms`, `${num(entry.currentMs)} ms`,
      `${num(entry.deltaMs)} ms`, pctCell(entry.deltaPct),
    ]));
  }
  lines.push('');
  lines.push(`Gates: P95 \u2264 +${diffResult.gates?.maxP95RegressionPct}%, `
    + `avg \u2264 +${diffResult.gates?.maxAvgRegressionPct}%, `
    + `GPU \u2264 +${diffResult.gates?.maxGpuRegressionMs} ms, `
    + `new IDiag anomalies \u2264 ${diffResult.gates?.maxDiagNewAnomalies}.`);
  if ((diffResult.regressions ?? []).length > 0) {
    lines.push('');
    for (const regression of diffResult.regressions) {
      lines.push(`- **FAIL** \`${regression.gate}\`: ${regression.message}`);
    }
  }
  if ((diffResult.improvements ?? []).length > 0) {
    lines.push('');
    for (const improvement of diffResult.improvements) {
      lines.push(`- **IMPROVED** \`${improvement.gate}\`: ${improvement.message}`);
    }
  }
  if ((diffResult.cpuDeltas ?? []).length > 0) {
    lines.push('');
    lines.push('### CPU task deltas (top movers)');
    lines.push('');
    lines.push(row(['task', 'cat', 'baseline ms', 'current ms', 'delta ms', 'delta %', 'status']));
    lines.push(row(['---', '---', '---:', '---:', '---:', '---:', '---']));
    for (const entry of diffResult.cpuDeltas.slice(0, 12)) {
      lines.push(row([
        `\`${clip(entry.name, 46)}\``, entry.category ?? 'task', num(entry.baselineMs), num(entry.currentMs),
        num(entry.deltaMs), pctCell(entry.deltaPct), entry.status,
      ]));
    }
  }
  if ((diffResult.gpuDeltas ?? []).length > 0) {
    lines.push('');
    lines.push('### GPU pass deltas (top movers)');
    lines.push('');
    lines.push(row(['pass', 'baseline ms', 'current ms', 'delta ms', 'delta %', 'status']));
    lines.push(row(['---', '---:', '---:', '---:', '---:', '---']));
    for (const entry of diffResult.gpuDeltas.slice(0, 12)) {
      lines.push(row([
        `\`${clip(entry.name, 46)}\``, num(entry.baselineMs), num(entry.currentMs),
        num(entry.deltaMs), pctCell(entry.deltaPct), entry.status,
      ]));
    }
  }
  if ((diffResult.diag?.newAnomalies ?? []).length > 0) {
    lines.push('');
    lines.push(`New IDiag anomalies: ${diffResult.diag.newAnomalies.map((entry) => `\`${entry.counter}\`=${entry.current}`).join(', ')}`);
  }
  lines.push('');
  return lines;
}

/// @brief Deterministic one-line summary (what a terminal prints after `capture`).
export function formatSummaryLine(analysis) {
  const report = analysis ?? {};
  return `bottleneck=${report.bottleneck?.type ?? 'unknown'} `
    + `(conf ${round(report.bottleneck?.confidence ?? 0, 2)}), `
    + `frames=${report.frames?.count ?? 0} avg=${num(report.frames?.avgMs)}ms `
    + `p95=${num(report.frames?.p95Ms)}ms max=${num(report.frames?.maxMs)}ms, `
    + `cpuTop=${report.cpu?.top?.[0]?.name ?? '—'}, `
    + `gpuTop=${report.gpu?.top?.[0]?.name ?? '—'}`;
}

export default { buildAgentJson, formatMarkdownReport, renderDiffSection, formatSummaryLine };
