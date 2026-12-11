# MahoPerfAgent — 零依赖确定性性能热点分析器

`Tools/MahoPerfAgent` 是 Maho 引擎级 Agent 自动性能热点分析管线（方案 B）的**外置分析层**：它把引擎导出的
`perf_bundle.json`（或任意 Chrome Trace JSON）变成一份**可直接喂给 LLM Agent 的紧凑 JSON** 和一份**人类可读的
Markdown 诊断报告**，并提供基线回归门禁与源码热点归因。

- **零三方依赖**：只用 `node:*` 内置模块。`package.json` 的 `dependencies` 为空，不存在 `node_modules`。
- **确定性**：同一份输入永远产出同一份报告（Kahn 拓扑序在 ready 集合上按 `(ts, id)` 排序，DP 的 argmax 取最小 id）。
- **不修改引擎**：只读 JSON，不链接任何 `.lib`，不 require 任何 C++ 产物。

```
Tools/MahoPerfAgent/
├── package.json                  # name: maho-perf-agent, type: module, dependencies: {}
├── cli.mjs                       # analyze / capture / diff 三个子命令
├── core/
│   ├── trace_analyzer.mjs        # 输入归一化 + DAG 关键路径 + 统计 + 瓶颈归因 + findings
│   ├── baseline_diff.mjs         # 基线对比 + 回归门禁（P95 / avg / GPU / 新 Diag 异常）
│   ├── source_mapper.mjs         # 热点名 -> 仓库内真实源码文件与符号线索
│   ├── report_formatter.mjs      # buildAgentJson（低 token）+ formatMarkdownReport
│   └── live_collector.mjs        # --bus-port（MASP/1）与 --mcp-port（NDJSON JSON-RPC 2.0）
├── test/perf_analyzer.test.mjs   # 23 个用例：DAG/气泡/4 类瓶颈/毛刺/离线 trace/源码/门禁/CLI
└── README.md
```

## 1. 快速开始

```powershell
# 分析一份已经存在的 perf_bundle.json / Chrome Trace
node Tools/MahoPerfAgent/cli.mjs analyze --input=build/perf_e2e_verify/perf_bundle.json `
    --out-json=build/perf_e2e_verify/perf_report.json `
    --out-md=build/perf_e2e_verify/perf_report.md `
    --repo-root=. --top-k=10 --json

# 对一台正在跑的 MahoAgentHost 真机抓取（原生 MASP/1 总线）
node Tools/MahoPerfAgent/cli.mjs capture --bus-port=19988 --frames=20 --warmup=3 `
    --out-dir=build/perf_e2e_verify --repo-root=.

# 对同一台主机的 MCP(NDJSON) 端口抓取
node Tools/MahoPerfAgent/cli.mjs capture --mcp-port=19800 --frames=30 --out-dir=build/perf_mcp

# 基线回归门禁（退出码 1 = 未通过）
node Tools/MahoPerfAgent/cli.mjs diff --baseline=build/base/perf_report.json `
    --current=build/perf_e2e_verify/perf_report.json `
    --max-p95-regression-pct=10 --max-avg-regression-pct=10 --max-gpu-regression-ms=1.0 `
    --max-diag-new-anomalies=0 --json
```

退出码：`0` 成功 / 门禁通过，`1` 运行期失败（不可读输入、引擎连不上、**门禁未通过**），`2` 参数非法。

## 2. 两种输入，一套模型

### A. `perf_bundle.json`（引擎导出，唯一携带 DAG 的形态）

```jsonc
{
  "schemaVersion": 1,
  "bundleType": "maho.perf_bundle",
  "status": "completed",
  "capture": { "targetFrames": 20, "warmupFrames": 3, "capturedFrames": 20, "truncated": false },
  "frames": [{ "frame": 41, "startUs": 0, "endUs": 16600, "durationUs": 16600 }],
  "nodes":  [{ "id": 12, "frame": 41, "name": "Motion.Integrate" }],
  "edges":  [{ "from": 12, "to": 13 }],
  "spans":  [{ "id": 12, "frame": 41, "name": "Motion.Integrate", "cat": "task", "tid": 3, "ts": 120, "dur": 900 }],
  "gpuFrames": [{ "frame": 41, "gpuFrame": 41, "passes": [{ "name": "Render.SceneClearPass", "durationMs": 1.5 }], "totalMs": 8.2 }],
  "diagDeltas": [{ "frame": 41, "counters": { "UploadedBytes": 4096, "Overflow": 0, "...": 0 } }],
  "gpuDriven": [{ "frame": 41, "instances": 9000, "visible": 4000, "scattered": 9000, "drawCalls": 12, "uploadedBytes": 8192 }],
  "memory": [{ "frame": 41, "currentBytes": 1048576, "peakBytes": 2097152, "allocCount": 900, "tags": [{ "tag": "Render", "currentBytes": 800000 }] }],
  "analysis": { /* 引擎自己算的 summary，被原样保留在报告的 engineSummary 里 */ }
}
```

* `spans[].cat` 为 `task | wait | rhi_sync | frame | gpu`（对应 `ETraceSpanCategoryType`）。
* `spans[].id` 为 0 的是 `RecordScope` 采样点（不是 DAG 节点），分析器会给它一个负键以免与真实 id 冲突。
* `spans[].ts / dur` 单位是**微秒**。

### B. Chrome Trace JSON（`{"traceEvents":[...]}`）

兼容 `build/runtime/bin/Release/Saved/scene3d_trace.json` 这类离线产物：

* 每个 `ph:"X"` 事件变成一条 span（`ts/dur` 微秒，`cat` 缺省为 `task`）；
* 帧号优先取 `args.frame`（引擎自己写的）；**没有** `args.frame` 时按时间空隙自动分帧
  （阈值 = `clamp(p95(gaps) × 2, 1000us, 50000us)`，可用 `--frame-gap-us=<n>` 覆盖）；
* Chrome Trace 不编码依赖边，因此 DAG 退化为"同线程按时间顺序串成链"，
  报告的 `source.edgeSource` 会明确写成 `synthesized_thread_order`，`source.frameSource` 会写成 `gap`，
  并在 `source.notes` 里写清楚"逐帧数字是近似值"。**报告不会假装它是精确的。**

### C. `perf.get_report` 文档（降级模式）

若输入是引擎的 `perf.get_report`（只有 `summary` + 逐帧采样、没有 trace），分析器仍会输出报告，但
`degraded: true`，关键路径与 Top-K 取自引擎自己的 `summary`，并在 `source.notes` 里说明原因。

## 3. 算法

### 3.1 确定性 DAG 关键路径

对目标帧（默认**最慢帧**，`--critical-path=p95` 切换到 P95 帧）：

1. 取该帧所有 `id > 0` 的 span 建立节点集，取两端都在该帧的 `edges` 建立边集；
2. **Kahn 拓扑排序**：入度为 0 的 ready 集合按 `(ts, id)` 升序消费，保证任意次运行结果一致；
3. **最长路 DP**：`cost[n] = dur(n) + max(cost[pred])`，同时记录 argmax 前驱；
4. 回溯得到关键路径链，输出 `totalMs`（链上时长累加）、`wallMs`（首尾墙钟跨度）、`sharePct`（占帧比）；
5. 对链上每个节点计算**调度等待气泡**：

   ```
   dispatchDelayUs = max(0, span.ts - maxPredEndUs)     // maxPredEndUs = 所有前驱 end 的最大值
   ```

   报告给出链上最大气泡 `waitGapUs` 与它出现的节点 `maxGapNode`。

> 数学自检（`test/perf_analyzer.test.mjs` 第 1 个用例）：`A(0..1000) -> B(1000..3000) -> D(4500..5500)`，
> `A -> C(5000..5500)`。DP 得到链 `A,B,D`，`totalMs=4`、`wallMs=5.5`、`sharePct=55%`、
> 气泡 `1500us`（D 在 3000us 就该跑，4500us 才跑）。第二个用例把 DP 结果与"暴力枚举所有路径"比对。

### 3.2 统计

| 指标 | 定义 |
| --- | --- |
| `frames.count/avgMs/p50Ms/p95Ms/p99Ms/maxMs` | 逐帧墙钟时长（`frames[].durationUs`）|
| `spikeThresholdMs` | `max(16.67, p50 × 1.5)`，与 `AgentPerfCollector.h` 的 `KSpikeFloorMs` 一致 |
| `spikeFrames` | 超过阈值的帧（`frame / durationMs / ratioToP50`）|
| CPU Top-K | 按 `(name, category)` 聚合 `count/totalMs/avgMs/p50Ms/p95Ms/maxMs/sharePct` |
| GPU Top-K | 按 RDG Pass 名聚合（硬件时间戳，来自 `gpuFrames`）|
| `avgConcurrency` | `sum(task span dur) / sum(frame wall)`，有效并行度 |
| `waitSharePct` / `rhiSyncSharePct` / `frameScopePct` | 对应分类时长 / 帧墙钟 |
| `diag` | 窗口内 10 项计数器总和 + **异常毛刺帧**（任一错误计数器非零，或 `UploadedBytes > 8 MiB` 且 > 2×P95）|
| `gpuDriven` | `avgInstances / avgVisible / avgCullRatio / avgDrawCalls / totalUploadedBytes / peakInstances` |
| `memory` | `startBytes / endBytes / deltaBytes / peakBytes / topGrowingTags` |

### 3.3 瓶颈自动归因

规则顺序与引擎内的采集器**完全一致**（这样 CLI 与 `perf.get_report` 不会互相矛盾）：

1. `sync_stall`：`wait + rhi_sync > 30% 帧时长` 且大于 GPU 总量；
2. `gpu_bound`：GPU 总量 > `1.2 × CPU task` 且 > `35% 帧时长`；
3. `upload_churn`：`UploadedBytes/frame > 8 MiB`，或 `Overflow / LostPages / EvictedPages` 任一非零；
4. `cpu_bound`：CPU task > sync 且 > GPU；
5. `balanced`：都不占优。

`confidence`（0..1）= 冠军与亚军的相对优势（`margin`）+ 证据完整度惩罚（无 GPU 时间戳、帧数 < 5、
帧是 gap/摘要推断）。`reasons` 是量化后的中文/英文证据串，`findings` 是结构化结论：

```jsonc
{
  "severity": "critical|warn|info",
  "category": "frame-time|bottleneck|dispatch-bubble|critical-path|parallelism|diag-counter|memory|gpu-driven",
  "title": "…",
  "evidence": { "…": "…" },
  "suspectedSystems": ["TaskGraph.Wait", "RHI.WaitInFlightFence"],
  "recommendedActions": ["…"]
}
```

## 4. 报告形态

### 4.1 `buildAgentJson(analysis)` —— 给 LLM 的低 token JSON

```jsonc
{
  "v": 1, "type": "maho.perf_agent",
  "src":   { "kind": "perf_bundle", "frame": "trace", "edges": "trace", "frames": 20, "degraded": false },
  "frames":{ "n": 20, "avg": 7.1, "p50": 6.9, "p95": 9.8, "p99": 10.4, "max": 10.6, "spikes": 0, "spikeMs": 16.67 },
  "bottleneck": { "type": "cpu_bound", "conf": 0.72, "why": ["CPU task work 4.5 ms/frame dominates GPU 2.1 ms …"] },
  "cpu":   [{ "n": "Motion.Integrate", "c": "task", "ms": 12.4, "share": 42.1 }],
  "gpu":   { "ok": true, "avgMs": 8.2, "top": [{ "n": "Render.SceneClearPass", "ms": 30, "share": 55 }] },
  "crit":  { "frame": 57, "ms": 6.2, "wallMs": 7.0, "share": 66.0, "gapUs": 180, "chain": ["Runtime.OnFrame", "Motion.Integrate"] },
  "parallel": { "concurrency": 1.9, "waitPct": 4.2, "rhiPct": 1.1, "tasks": 260 },
  "diag":  { "anomalies": ["Overflow=2"], "uploadedBytes": 12288, "glitchFrames": [43] },
  "driven":{ "ok": true, "instances": 900, "cull": 0.55 },
  "memory":{ "ok": true, "delta": 1048576, "growing": ["Render"] },
  "sources": [{ "n": "Motion.Integrate", "sys": "ECS motion integration", "files": ["Samples/AgentHost/Private/Main.cpp"] }],
  "findings": [{ "sev": "warn", "cat": "bottleneck", "t": "CPU-bound: …", "sys": ["Motion.Integrate"] }]
}
```

### 4.2 `formatMarkdownReport(analysis, diffResult?)`

章节：Verdict / Key metrics / CPU Top-K / GPU Top-K / Critical path（ASCII 链路图 + 每节点气泡）/
Spike frames / IDiag counters（异常高亮）/ GPU-Driven & memory / Findings / Candidate source locations /
（可选）Baseline comparison + CPU/GPU 逐项 delta 表。

## 5. 实时采集

### 5.1 `--bus-port`（原生 MASP/1，推荐）

1. `MaspSession.connect()` + `HelloRequest` 握手（复用 `Tools/MahoMcpGateway/masp_client.mjs`）；
2. 发一条 `PerfCaptureWindowReq (0x0066)`，payload 为
   `{"frames":20,"warmupFrames":3,"topK":10,"includeRawTrace":true,"outputPath":"build/perf_e2e_verify/perf_bundle.json"}`；
3. 引擎在**帧安全点**每帧采样一次，采满后**一次性异步**回包（不阻塞帧循环）；
4. 读取引擎顺手落盘的 `perf_bundle.json`（唯一携带 CPU trace + DAG 的文档），本地再跑一遍分析。

> `outputPath` 优先写成**相对仓库根**的路径（纯 ASCII），避免任何代码页问题；引擎自己会
> `create_directories`。若引擎没能写盘，采集会自动降级为"从 `perf.get_report` 的逐帧采样重建 bundle"
> 并在 `perf_report.md` 的 Notes 里写明。

### 5.2 `--mcp-port`（NDJSON JSON-RPC 2.0）

`initialize` → `tools/call perf.capture_window`（带 `outputPath`）→ 轮询
`tools/call perf.get_report {includeFrames:true}` 直到 `status === "completed"`（或超时）→ 同样读取 bundle。

## 6. 基线 Diff 与门禁

`diffReports(baseline, current, gates)` 接受三种文档（本工具报告 / 引擎 `analysis` summary /
`perf.get_report`），输出：

- `frames.avg / p50 / p95 / max` 的 `deltaMs` 与 `deltaPct`（基线为 0 时 `deltaPct = null`，表格显示 `n/a`）；
- `gpu.avg / p95`；
- `cpuDeltas` / `gpuDeltas`：按任务名 / Pass 名逐项，`status ∈ regressed | improved | added | removed | unchanged`；
- `regressions` / `improvements` / `passed`。

| 门禁 | 默认 | 含义 |
| --- | --- | --- |
| `--max-p95-regression-pct` | 10 | 帧 P95 允许的最大涨幅 |
| `--max-avg-regression-pct` | 10 | 帧均值允许的最大涨幅 |
| `--max-gpu-regression-ms` | 1.0 | GPU 总均值允许的最大涨幅（毫秒）|
| `--max-diag-new-anomalies` | 0 | 允许从 0 变非零的 IDiag 计数器个数 |
| `--task-threshold-pct` | 5 | 逐项表格的噪声地板 |

## 7. 源码热点归因

`core/source_mapper.mjs` 内置一张**已核对过真实路径**的映射表，覆盖：
`Motion.*`、`SceneMirror.*`、`RenderKit.*`、`Render.*`、`RHI.*`、`GPUDriven.*`、`UIFeature.*`、
`TaskGraph.Wait`、`TaskSystem.AdvanceWait`、`Runtime.OnFrame`、`PostProcess/PostFX`、`Terrain`、
`Foliage`、`Water`、`VolumetricCloud`、`VirtualShadowMap/VSM`、`SurfaceCache`、`VoxelSDF`、`Diag`。

- 给出 `--repo-root=<dir>` 时，每个候选文件都会**在磁盘上核实**（`exists`），并在文件前 512 KiB 内查找
  符号（`symbolFound` / `symbolsMatched`）；
- 表里没有的热点名不会瞎猜：会退化成对 `Engine/ Plugins/ Projects/ Samples/` 的**有界文件名扫描**
  （最多 20000 个文件、命中 5 个即止），结果放在 `scanned` 里。

## 8. 测试

```powershell
node --test "Tools/MahoPerfAgent/test/*.test.mjs"
```

23 个用例覆盖：关键路径 DP 与气泡数学（含暴力枚举交叉验证）、四类瓶颈、毛刺帧定位、Diag 毛刺帧、
离线 `scene3d_trace.json` 解析、`args.frame` 优先于 gap 推断、源码表命中与磁盘核实、
基线门禁 pass/fail（P95 / avg / GPU / 新 Diag 异常）、Agent JSON 体积约束、Markdown 全章节、
CLI `analyze` / `diff` / `capture` 参数校验与退出码。

> 临时产物一律写在 `build/perf_agent_test-*`（工作区内）并在用例结束时删除。

## 9. 真机闭环验证（Batch 2 验收脚本）

```powershell
# 1) 后台起真机（180 帧后自行退出）
Start-Process -FilePath build\editor_batch1\bin\Release\MahoAgentHost.exe `
    -ArgumentList '--headless','--bus-port=19988','--frames=180' -WorkingDirectory . -PassThru

# 2) 抓 20 帧窗口（warmup 3）
node Tools/MahoPerfAgent/cli.mjs capture --bus-port=19988 --frames=20 --warmup=3 `
    --out-dir=build/perf_e2e_verify --repo-root=. --json

# 3) 自检：同一份报告做 baseline / current，门禁必须通过（退出码 0）
node Tools/MahoPerfAgent/cli.mjs diff --baseline=build/perf_e2e_verify/perf_report.json `
    --current=build/perf_e2e_verify/perf_report.json --json

# 4) 离线兼容：直接分析旧的 scene3d_trace.json
node Tools/MahoPerfAgent/cli.mjs analyze --input=build/runtime/bin/Release/Saved/scene3d_trace.json --json
```

产物：`build/perf_e2e_verify/perf_bundle.json`（引擎写的完整包）、`perf_report.json`（本工具报告）、
`perf_report.md`（人读报告）。
