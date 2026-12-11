#!/usr/bin/env node
/// @file
/// @brief `maho-perf-agent` command line: analyse a capture, capture from a live host, gate a diff.
///
/// USAGE
///   node Tools/MahoPerfAgent/cli.mjs analyze --input=<bundle.json|trace.json> [--out-json=...] [--out-md=...]
///   node Tools/MahoPerfAgent/cli.mjs capture (--bus-port=<P> | --mcp-port=<P>) [--frames=30] [--out-dir=...]
///   node Tools/MahoPerfAgent/cli.mjs diff --baseline=<a.json> --current=<b.json> [--max-p95-regression-pct=10]
///
/// EXIT CODES (a CI script depends on them)
///   0  success / the diff gate passed
///   1  runtime failure (unreadable input, engine unreachable, the diff gate FAILED)
///   2  invalid arguments (unknown flag, missing value, out-of-range number)
///
/// ZERO DEPENDENCIES.

import fs from 'node:fs';
import path from 'node:path';
import process from 'node:process';
import { fileURLToPath } from 'node:url';

import { analyzeFile, REPORT_TYPE } from './core/trace_analyzer.mjs';
import { diffReports, DEFAULT_GATES } from './core/baseline_diff.mjs';
import { buildAgentJson, formatMarkdownReport, formatSummaryLine } from './core/report_formatter.mjs';
import { runCapture, DEFAULT_FRAMES, DEFAULT_WARMUP, DEFAULT_TOP_K } from './core/live_collector.mjs';

/// @brief Printed by `--help` and after an argument error.
const USAGE = `maho-perf-agent - deterministic Maho performance-hotspot analyser (zero dependencies)

Usage:
  node Tools/MahoPerfAgent/cli.mjs <command> [options]

Commands:
  analyze   Analyse one capture or trace and print / write the report
      --input=<file>        A perf_bundle.json, a perf report, or a Chrome Trace JSON
      --out-json=<file>     Write the full report JSON here
      --out-md=<file>       Write the Markdown report here
      --repo-root=<dir>     Map hotspot names onto real source files under <dir>
      --top-k=<n>           Rows per Top-K table                            (default ${DEFAULT_TOP_K}, max 50)
      --critical-path=p95   Target the P95 frame instead of the slowest one
      --frame-gap-us=<n>    Idle-gap threshold of a trace without args.frame
      --json                Print the compact Agent JSON instead of the summary line

  capture   Capture a window from a running MahoAgentHost.exe and persist the report
      --bus-port=<P>        Native MASP/1 trunk (MahoAgentHost.exe --bus-port=<P>)
      --mcp-port=<P>        NDJSON MCP surface (MahoAgentHost.exe --mcp-port=<P>)
      --host=<H>            Host of the chosen transport                    (default 127.0.0.1)
      --frames=<n>          Frames to capture                               (default ${DEFAULT_FRAMES}, max 240)
      --warmup=<n>          Warmup frames before the window opens           (default ${DEFAULT_WARMUP}, max 60)
      --top-k=<n>           Rows per Top-K table                            (default ${DEFAULT_TOP_K})
      --out-dir=<dir>       Where perf_bundle.json / perf_report.json / .md land
      --repo-root=<dir>     Map hotspot names onto real source files
      --timeout-ms=<n>      How long the window may take
      --json                Print the compact Agent JSON

  diff      Compare a baseline with a current report and apply the regression gate
      --baseline=<file>     The reference report / bundle
      --current=<file>      The report / bundle under test
      --max-p95-regression-pct=<n>   Frame P95 growth budget            (default ${DEFAULT_GATES.maxP95RegressionPct})
      --max-avg-regression-pct=<n>   Frame average growth budget        (default ${DEFAULT_GATES.maxAvgRegressionPct})
      --max-gpu-regression-ms=<n>    GPU total average growth budget    (default ${DEFAULT_GATES.maxGpuRegressionMs})
      --max-diag-new-anomalies=<n>   New IDiag anomalies allowed        (default ${DEFAULT_GATES.maxDiagNewAnomalies})
      --task-threshold-pct=<n>       Per-task noise floor               (default 5)
      --out-md=<file>       Write the Markdown comparison here
      --json                Print the diff JSON
      Exit code 1 means the gate FAILED.

Global:
  --help, -h   Print this help
`;

/// @brief A CLI usage / argument error (exit code 2).
class UsageError extends Error {
  constructor(message) {
    super(message);
    this.name = 'UsageError';
    this.exitCode = 2;
  }
}

/// @brief Parses `--key=value` / `--key value` / `--flag` arguments.
export function parseArguments(argv) {
  const options = { _: [] };
  const booleanFlags = new Set(['--json', '--help', '-h']);
  for (let index = 0; index < argv.length; index += 1) {
    const argument = argv[index];
    if (!argument.startsWith('-')) {
      options._.push(argument);
      continue;
    }
    if (booleanFlags.has(argument)) {
      options[argument === '-h' ? '--help' : argument] = true;
      continue;
    }
    const equals = argument.indexOf('=');
    const key = equals < 0 ? argument : argument.slice(0, equals);
    let value = equals < 0 ? null : argument.slice(equals + 1);
    if (value === null) {
      value = argv[index + 1];
      index += 1;
    }
    if (value === undefined || value === null || value.startsWith('--')) {
      throw new UsageError(`option '${key}' needs a value`);
    }
    options[key] = value;
  }
  return options;
}

/// @brief Reads one integer option, with the documented range enforced.
function integerOption(options, key, fallback, { min = -Infinity, max = Infinity } = {}) {
  if (options[key] === undefined) {
    return fallback;
  }
  const value = Number(options[key]);
  if (!Number.isInteger(value) || value < min || value > max) {
    throw new UsageError(`option '${key}' must be an integer in [${min}, ${max}] (got ${options[key]})`);
  }
  return value;
}

/// @brief Reads one finite number option.
function numberOption(options, key, fallback, { min = -Infinity, max = Infinity } = {}) {
  if (options[key] === undefined) {
    return fallback;
  }
  const value = Number(options[key]);
  if (!Number.isFinite(value) || value < min || value > max) {
    throw new UsageError(`option '${key}' must be a number in [${min}, ${max}] (got ${options[key]})`);
  }
  return value;
}

/// @brief Reads the mandatory value of one option.
function requiredOption(options, key, what) {
  const value = options[key];
  if (typeof value !== 'string' || value.length === 0) {
    throw new UsageError(`${what}: '${key}' is required`);
  }
  return value;
}

/// @brief Writes a file, creating its directory (an unwritable path is exit code 1, not 2).
function writeFile(target, text) {
  const absolute = path.resolve(target);
  fs.mkdirSync(path.dirname(absolute), { recursive: true });
  fs.writeFileSync(absolute, text, 'utf8');
  return absolute;
}

/**
 * @brief `analyze` subcommand.
 * @param {object} options
 * @returns {number} The exit code.
 */
export function runAnalyze(options) {
  const input = requiredOption(options, '--input', 'analyze');
  const topK = integerOption(options, '--top-k', DEFAULT_TOP_K, { min: 1, max: 50 });
  const report = analyzeFile(input, {
    topK,
    repoRoot: options['--repo-root'] ?? null,
    criticalPathFrame: options['--critical-path'] === 'p95' ? 'p95' : 'slowest',
    frameGapUs: integerOption(options, '--frame-gap-us', undefined, { min: 1, max: 10_000_000 }),
  });

  if (typeof options['--out-json'] === 'string') {
    writeFile(options['--out-json'], `${JSON.stringify(report, null, 2)}\n`);
  }
  if (typeof options['--out-md'] === 'string') {
    writeFile(options['--out-md'], formatMarkdownReport(report, null, { topK }));
  }
  if (options['--json'] === true) {
    process.stdout.write(`${JSON.stringify(buildAgentJson(report), null, 2)}\n`);
  } else {
    process.stdout.write(`${formatSummaryLine(report)}\n`);
    process.stdout.write(`reportType=${REPORT_TYPE} frames=${report.frames.count} `
      + `input=${report.source.inputType} frameSource=${report.source.frameSource}\n`);
  }
  return 0;
}

/**
 * @brief `capture` subcommand.
 * @param {object} options
 * @returns {Promise<number>} The exit code.
 */
export async function runCaptureCommand(options) {
  const busPort = integerOption(options, '--bus-port', undefined, { min: 1, max: 65535 });
  const mcpPort = integerOption(options, '--mcp-port', undefined, { min: 1, max: 65535 });
  if (busPort === undefined && mcpPort === undefined) {
    throw new UsageError("capture needs '--bus-port=<P>' or '--mcp-port=<P>'");
  }
  if (busPort !== undefined && mcpPort !== undefined) {
    throw new UsageError("capture takes exactly ONE of '--bus-port' / '--mcp-port'");
  }
  const frames = integerOption(options, '--frames', DEFAULT_FRAMES, { min: 1, max: 240 });
  const warmup = integerOption(options, '--warmup', DEFAULT_WARMUP, { min: 0, max: 60 });
  const topK = integerOption(options, '--top-k', DEFAULT_TOP_K, { min: 1, max: 50 });
  const outDir = typeof options['--out-dir'] === 'string' ? options['--out-dir'] : path.join('build', 'perf_capture');
  const result = await runCapture({
    transport: busPort !== undefined ? 'bus' : 'mcp',
    host: typeof options['--host'] === 'string' ? options['--host'] : '127.0.0.1',
    port: busPort ?? mcpPort,
    frames,
    warmup,
    topK,
    outDir,
    repoRoot: options['--repo-root'] ?? null,
    timeoutMs: numberOption(options, '--timeout-ms', undefined, { min: 1000, max: 600000 }),
  });

  if (options['--json'] === true) {
    process.stdout.write(`${JSON.stringify(result.agentJson, null, 2)}\n`);
  } else {
    process.stdout.write(`${formatSummaryLine(result.analysis)}\n`);
    process.stdout.write(`transport=${result.transport} bundleWritten=${result.bundleWritten} `
      + `bundle=${result.files.bundle}\n`);
    for (const note of result.notes) {
      process.stdout.write(`note: ${note}\n`);
    }
  }
  return 0;
}

/**
 * @brief `diff` subcommand (exit code 1 when the gate fails).
 * @param {object} options
 * @returns {number} The exit code.
 */
export function runDiffCommand(options) {
  const baselinePath = requiredOption(options, '--baseline', 'diff');
  const currentPath = requiredOption(options, '--current', 'diff');
  const baselineDocument = JSON.parse(fs.readFileSync(path.resolve(baselinePath), 'utf8'));
  const currentDocument = JSON.parse(fs.readFileSync(path.resolve(currentPath), 'utf8'));
  const result = diffReports(baselineDocument, currentDocument, {
    baselineLabel: path.basename(baselinePath),
    currentLabel: path.basename(currentPath),
    maxP95RegressionPct: numberOption(options, '--max-p95-regression-pct', DEFAULT_GATES.maxP95RegressionPct),
    maxAvgRegressionPct: numberOption(options, '--max-avg-regression-pct', DEFAULT_GATES.maxAvgRegressionPct),
    maxGpuRegressionMs: numberOption(options, '--max-gpu-regression-ms', DEFAULT_GATES.maxGpuRegressionMs),
    maxDiagNewAnomalies: numberOption(options, '--max-diag-new-anomalies', DEFAULT_GATES.maxDiagNewAnomalies),
    taskChangeThresholdPct: numberOption(options, '--task-threshold-pct', 5, { min: 0 }),
  });

  if (typeof options['--out-md'] === 'string') {
    writeFile(options['--out-md'], formatMarkdownReport(null, result));
  }
  if (options['--json'] === true) {
    process.stdout.write(`${JSON.stringify(result, null, 2)}\n`);
  } else {
    process.stdout.write(`passed=${result.passed} `
      + `p95 ${result.frames.p95.baselineMs} -> ${result.frames.p95.currentMs} ms `
      + `(${result.frames.p95.deltaPct === null ? 'n/a' : `${result.frames.p95.deltaPct}%`}), `
      + `avg ${result.frames.avg.baselineMs} -> ${result.frames.avg.currentMs} ms, `
      + `gpuAvg ${result.gpu.avg.baselineMs} -> ${result.gpu.avg.currentMs} ms\n`);
    for (const regression of result.regressions) {
      process.stdout.write(`FAIL ${regression.gate}: ${regression.message}\n`);
    }
  }
  return result.passed ? 0 : 1;
}

/// @brief The entry point: dispatch one command, map errors onto the documented exit codes.
export async function main(argv) {
  let options;
  try {
    options = parseArguments(argv);
  } catch (error) {
    process.stderr.write(`${error.message}\n\n${USAGE}`);
    return 2;
  }
  if (options['--help'] === true) {
    process.stdout.write(USAGE);
    return 0;
  }
  const command = options._[0];
  if (command === undefined) {
    process.stderr.write(`no command given\n\n${USAGE}`);
    return 2;
  }
  try {
    switch (command) {
      case 'analyze':
        return runAnalyze(options);
      case 'capture':
        return await runCaptureCommand(options);
      case 'diff':
        return runDiffCommand(options);
      default:
        throw new UsageError(`unknown command '${command}' (try --help)`);
    }
  } catch (error) {
    if (error instanceof UsageError) {
      process.stderr.write(`${error.message}\n\n${USAGE}`);
      return 2;
    }
    if (error?.code === 'ENOENT') {
      process.stderr.write(`file not found: ${error.path ?? error.message}\n`);
      return 1;
    }
    process.stderr.write(`${error?.message ?? error}\n`);
    return 1;
  }
}

// Only run when executed directly, so the test suite can import the helpers without side effects.
const invokedDirectly = process.argv[1] !== undefined
  && path.resolve(process.argv[1]) === fileURLToPath(import.meta.url);

if (invokedDirectly) {
  main(process.argv.slice(2))
    .then((code) => {
      process.exitCode = code;
    })
    .catch((error) => {
      process.stderr.write(`fatal: ${error?.stack ?? error}\n`);
      process.exitCode = 1;
    });
}

export default { main, parseArguments, runAnalyze, runCaptureCommand, runDiffCommand };
