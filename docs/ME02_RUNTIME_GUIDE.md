# ME-02　模拟运行与计量指南

同一个 `MahoGamePlayer` 可按固定步执行原生包或默认的 48 方块。用 `--simulate` 启动纯 CPU 程序，用 `--headless` 执行带渲染的离屏对照。两参数互斥。两者都需要有限步数。安装和打包引擎时仍按仓库的完整构建预设生成产物。

## 独立运行

在 Release 二进制目录执行。输出写在内容目录外，选择新的文件名。示例使用内置场景，换成原生包时将 `--demo` 替换为 `--content-dir=<包目录>`。

```powershell
.\MahoGamePlayer.exe --simulate --demo --frames=300 --runtime-report=cpu.json
.\MahoGamePlayer.exe --headless --demo --frames=300 --width=640 --height=360 --runtime-report=display.json
```

- 无脚本的 CPU 分发目录只需要播放器、MahoCore、MahoRuntime 以及下面 13 个插件 DLL。路径由可执行文件所在目录解析。进入脚本模式另带 Script、LuaScript 和 ScriptBindings。保留项目包中必需的引用文件。
- 基础和资源插件为 Paths、Name、Config、Log、VFS、Reflect、Archive、Asset、StandardAssets。世界插件为 ECS、WorldPartition、GameWorld、ProjectImporter。
- 用报告核对 `simulationOnly`、`installedModules`、`simulationSteps`、`pendingSimulationSteps` 和纯模拟的 `modulesAfterShutdown`。Windows 还可核对 `vulkanLoadedAtFinalization`。纯模拟的 GPU 计数不能用作显卡校验通过的证据。看逻辑对象时请区分按材质分出的 ECS 部件和逻辑实例。
- `--fixed-dt` 单位为秒。输入回放以 1 为起始步，同一步事件保持文件顺序。例如 `--input-events=2:D:down,7:D:up`。长输入用 `--input-script=<文件>`。指定回放后隔离设备输入。在窗口中实时操作时，显示回调可能推进零步或多步，待处理的完整步会保留。

## 先做轻量统计，再抓取详细窗口

```powershell
.\MahoGamePlayer.exe --simulate --demo --frames=36000 --perf-mode=steps --perf-warmup=1000 --perf-steps=35000 --perf-report=steps.json
.\MahoGamePlayer.exe --headless --demo --frames=36 --width=640 --height=360 --perf-mode=trace --perf-warmup=2 --perf-steps=30 --perf-report=trace.json
```

只在 Debug 和 Release 采集。窗口实时输入和多步显示回调无法一一对应，性能采集请使用固定回放、纯模拟或离屏模式。比较两次执行要保持内容、脚本、输入、视口、构建和步长相同。上面两个命令演示不同用途，不能直接相除计算加速比。

| 数据 | 如何读 |
|---|---|
| `complete` 与 `metrics.sampleCount` | 先核对退出码和窗口长度。未完成、截断、失败运行均不可充当完整样本。 |
| `metrics.samples` 与 `summary` | 输入、脚本与世界推进至同步点的墙钟耗时。按有效样本计算最近秩分位数。吞吐量只针对被计时区间，不包含整个进程启动、所有渲染和报告序列化。短于时钟分辨率的样本可能显示零。 |
| `metrics.memory` | 进程内通过 FMemory 记录的请求字节和计数，包括观测者自身。峰值跨进程内整个生命周期。次数为相邻采样差分，不具备任务归属。标签计数分项原子读取。系统工作集、C 堆和显存另计。 |
| `trace.topTasks` | 由任务跨度聚合。任务执行区间可能相互重叠，也可能被抢占。等待线程可协助执行任务。不要把各行时间相加当作单步时长。 |
| `trace.pathStatus` | 根据任务依赖及执行区间计算加权最长链。预热边界存在外部前驱时仅报告 `withinWindowPathUs`。只有同步调用、没有调度节点时会出现 `empty`，仍可在 `raw` 中查看命名区间。 |
| `gpu.passes` | 由图形服务延迟读回，按提交时的原始帧号计。采集区间后可多运行几帧以覆盖尾部。没有硬件时间戳时不能推断耗时为零。 |

详细窗口受 Core 的 8,192 个帧边界及跨度、节点、边数量限制。长轨迹先用 `steps`，再选择较小窗口复现异常步。详细模式会增加记录、锁、内存和排序成本。测试两种模式的扰动时应交错多轮，确认状态一致，并另记进程总耗时。

设计依据见[协作约定](ME02_WORLD_SIMULATION.md)、[工单](ME02_WORK_ORDERS.md)和[性能调研](ME02_PRACTICES.md)。
