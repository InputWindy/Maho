# ME-02　模拟运行与计量指南

同一个 `MahoGamePlayer` 可按固定步执行原生包或默认的 48 方块。用 `--simulate` 启动纯 CPU 程序，用 `--headless` 执行带渲染的离屏对照。两参数互斥。两者都需要有限步数。安装和打包引擎时仍按仓库的完整构建预设生成产物。

播放器通过 [FSceneStep3d](ME04_SCENE_STEP.md) 驱动脚本、世界系统与 ECS 发布。已有场景按原输入运行。项目需要将三维流送单元变成实体并统一管理代理时，可在首步前[显式启用动态场景](ME04_DYNAMIC_SCENE.md)。

## 独立运行

在 Release 二进制目录执行。输出写在内容目录外，选择新的文件名。示例使用内置场景，换成原生包时将 `--demo` 替换为 `--content-dir=<包目录>`。

```powershell
.\MahoGamePlayer.exe --simulate --demo --frames=300 --runtime-report=cpu.json
```

- 无脚本的 CPU 分发目录只需要播放器、MahoCore、MahoRuntime 以及下面 13 个插件 DLL。路径由可执行文件所在目录解析。进入脚本模式另带 Script、LuaScript 和 ScriptBindings。保留项目包中必需的引用文件。
- 基础和资源插件为 Paths、Name、Config、Log、VFS、Reflect、Archive、Asset、StandardAssets。世界插件为 ECS、WorldPartition、GameWorld、ProjectImporter。
- 用报告核对 `simulationOnly`、`installedModules`、`simulationSteps`、`pendingSimulationSteps` 和纯模拟的 `modulesAfterShutdown`。Windows 还可核对 `vulkanLoadedAtFinalization`。纯模拟的 GPU 计数不能用作显卡校验通过的证据。看逻辑对象时请区分按材质分出的 ECS 部件和逻辑实例。
- `--fixed-dt` 单位为秒。输入回放以 1 为起始步，同一步事件保持文件顺序。例如 `--input-events=2:D:down,7:D:up`。长输入用 `--input-script=<文件>`。指定回放后隔离设备输入。在窗口中实时操作时，显示回调可能推进零步或多步，待处理的完整步会保留。

## 只用 CPU 回归角色、控制和镜头

把下面的脚本保存为 `play.lua`。单位为米、秒和弧度，世界向上为 +Y。用默认场景中的一个逻辑对象表示角色。测试的地面、墙和触发区均由项目显式声明，与显示网格独立。

```lua
function OnStart()
    local player = assert(World.FindEntityByName("Cube_0"))
    assert(World.SetPosition(player, 0, 0.75, 0))
    assert(Simulation.Box("floor", -25,-1,-25, 25,0,25))
    assert(Simulation.Box("stop", 2,0,-1, 2.1,4,1, 1))
    assert(Simulation.Box("back", -3,0,2, 3,4,2.1, 2))
    assert(Simulation.Trigger("zone", 0.5,0,-1, 0.6,1.5,1))
    assert(Simulation.Character("Cube_0", 0.25,0.5,6,5,9.81,0.3,0.78))
    assert(Simulation.Follow("Camera", 4,0.2,0,0.2,0.002,2))
end

function OnTick(dt)
    if Time.GetFrame() == 20 then
        local player = assert(World.FindEntityByName("Cube_0"))
        assert(math.abs(World.GetPosition(player, 0) - 1.75) < 0.001)
        assert(Simulation.Grounded())
    end
end
```

在 Release 二进制目录执行两次。第一次写出第 0 步和之后 90 个已提交状态，第二次用同一输入检查首次分歧。两次都可以在没有图形插件的目录中运行。

```powershell
$run = @('--simulate', '--demo', '--frames=90', '--width=640', '--height=360', '--fixed-dt=0.016666666666666666', '--script=play.lua', '--save-file=play.mscene', '--input-events=1:D:down,20:D:up,21:Space:down,22:Space:up')
.\MahoGamePlayer.exe @run --world-record=play.world --runtime-report=first.json
.\MahoGamePlayer.exe @run --world-compare=play.world --runtime-report=second.json
```

角色中心到墙的距离应等于胶囊半径 0.25 米。脚本在第 20 步读取上一步的结果，断言横坐标为 1.75，随后按空格跳跃。检查 `play.world` 中的 `entered`、`exited`、`grounded`、`probeHit` 和 `inView`。未提供脚本时，播放器仍能加载世界和运行时钟，无法据此判断角色是否能通行。

- **配置时机。** 脚本加载或 `OnStart` 期间声明几何、一个角色和一个主镜头。声明会在首步前封闭。原生包使用清单中的实例 ID 绑定玩家，镜头名为 `Camera`。多个材质部件共享逻辑变换。角色和相机必须为不同的根对象。角色或相机消失会导致明确失败。旧场景存档不含完整逻辑身份，`World.LoadState` 会使旧绑定失效。
- **几何用途。** `Box` 接受名称和最小、最大坐标，`Triangle` 接受名称和三个顶点，末尾可选通道掩码。角色、镜头、视线、触发位分别为 1、2、4、8。用独立的 `Trigger` 声明非阻挡盒。名称必须唯一。Lua 配置描述静态世界空间几何，物体的显示变换不会带动这些形状。
- **角色与镜头。** `Character` 的数值依次为半径、中心线半长、移速、起跳速度、重力大小、台阶高度和最大坡角。`Follow` 依次为期望距离、探头半径、偏航、俯仰、鼠标灵敏度和恢复速度。WASD 或方向键控制移动。探头命中会缩臂，`nearIntrusion` 单独报告近裁剪面是否穿入障碍。投影范围是角色包围盒的裁剪结果，`s0` 至 `s2` 记录三个采样点的几何视线，不能代表每个像素的可见性。
- **输入。** 追加 `30:mouse:12:-3,31:focus:lost,32:focus:gained` 可模拟转动和焦点变化。回放在同一步按出现顺序处理，失焦清除按键和累计位移。真实设备每次轮询只给出一份鼠标总量，发生失焦的那次轮询会丢弃位移。时钟的暂停和单步是 C++ 接口。
- **逐步比较。** `--world-record` 与 `--world-compare` 互斥，需要有限的固定步数。记录包含运行描述、按身份排序的字段、事件和分步摘要。浮点误差上限为 `1e-5 + 1e-6 × max(|a|, |b|)`，离散字段精确比较。遇到缺失或重复状态、截断文件、额外数据或字段差异时退出失败。原生包和脚本仍需随输入保留，记录本身不能恢复运行环境。
- **成本归属。** 报告的 `worldTrace.work` 汇总访问对象数、扫掠、迭代、候选、精确检测和视线工作量。它们不参与语义比较。`peakRetainedVectorBytes` 只统计保留向量容量。记录和比较会增加计时区间内的工作。做常规耗时基线时关闭两项世界记录参数，另开一轮排查差异。


## 先做轻量统计，再抓取详细窗口

```powershell
.\MahoGamePlayer.exe --simulate --demo --frames=36000 --perf-mode=steps --perf-warmup=1000 --perf-steps=35000 --perf-report=steps.json
.\MahoGamePlayer.exe --simulate --demo --frames=36 --width=640 --height=360 --perf-mode=trace --perf-warmup=2 --perf-steps=30 --perf-report=trace.json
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

## 模拟回归入口和成本

每个独立工作树都能从仓库根目录运行同一份 CPU 回归。首次配置或变更构建配置后执行第一行，代码改动后执行后两行。

```powershell
cmake --preset runtime
cmake --build --preset runtime-release
ctest --preset simulation-release
```

[simulation-release](../CMakePresets.json) 继承 Release 的失败输出与空选择报错，选择 `Simulation.*`、`World.*`、`Script.*` 及 `Importer.SimulationOnly`。新增模拟测试请在 [Tests](../Tests/CMakeLists.txt) 注册，并用 `ctest --preset simulation-release -N` 核对用例确实入选。已有自定义构建目录可给 CTest 追加 `--test-dir <构建目录>`。

[无人送料工位](AUTOMATION_LINE.md)将事件条件、属性、动画轨道、运动学目标、传感器和刚体写回接入同一个固定步。可用 `ctest --preset simulation-release -R '^World\.AutomationLine$' -V --no-tests=error` 单独验收。用例用原生 C++ 装配，不需要玩家、角色或摄像机。物理模块的首轮构建见 [SDK 归档与缓存设置](PHYSICS_SDK_BUILD.md)。

[世界模拟反馈闭环](WORLD_SIMULATION_LOOP.md)给出每步输入、状态、逐笔结果和再输入的验收轨迹。单独排查反馈可用 `ctest --preset runtime-release -R '^World\.FeedbackStep$' -V`。`Simulation.Player` 单独复制播放器及依赖，检查 Lua 驱动的角色、相机、失焦和回放差异，不需要着色器库。完整仓库测试中仍有独立的显示验收用例。

| 路径 | 时间 | 空间 |
|---|---|---|
| T 步消费 E 条已排序输入 | O(T + E)，乱序时先做一次稳定排序 | O(E)，逐步复用事件缓冲区 |
| N 个几何代理 | 中位划分 BVH 平均构建 O(N log N)，同一键更新 O(log N)。查询按实际访问节点与候选计，退化到 O(N)。全部命中另加 K 个结果的 O(K log K) 排序 | 常驻 O(N)，单个命中的遍历无需堆分配，全部命中输出 O(K) |
| 每步 F 个观测字段 | 采集后排序 O(F log F)，生成事件与序列化还要遍历字段及实际输出字节 | 播放器保留两个版本，另有构造中的快照。文件按步增长，比较按行读取 |

### 小场景计量记录

2026-12-14，Windows x64，Ryzen 9 9900X，MSVC Release，24 个工作线程，固定 60 Hz，640×360 逻辑视口。使用上面的 48 方块和 4 个显式几何代理，保留 `OnStart`，把 `OnTick` 改为空函数以去除脚本断言。第 1 步开始每 12 步交换 A 和 D，先释放旧键，再按新键。36,000 步中预热 1,000 步，计量后 35,000 步，关闭世界记录和详细 Trace。以下命令生成同一轨迹并保存一份原始测量。

```powershell
1..3000 | ForEach-Object {
    $step = $_ * 12 - 11
    $keys = if ($_ % 2) { 'A','D' } else { 'D','A' }
    "$($step):$($keys[0]):up,$($step):$($keys[1]):down"
} | Set-Content -Encoding ascii motion.txt
.\MahoGamePlayer.exe --simulate --demo --script=play.lua --input-script=motion.txt --frames=36000 --perf-warmup=1000 --perf-steps=35000 --perf-mode=steps --perf-report=motion.json --save-file=motion.mscene
```

三次独立进程的计时区间总和分别为 55.88、54.80、55.01 毫秒。各轮单步 p50 均为 1.6 微秒，p99 为 1.7、1.7、2.2 微秒。三轮存档摘要相同。计量区间的 FMemory 分配与释放次数均为 0，进程内该计数器记录的峰值为 2,136,604 至 2,136,676 字节。结果仅用于复现此轨迹，不含进程启动、Lua 私有堆、逐步观测或大世界流送，未设置性能通过阈值。

单独的 90 步回归中，在跳跃后追加第 30 步转动、第 31 步失焦并移动鼠标、第 32 步恢复焦点并反向转动。默认场景和一个七部件原生实例都只触发一次进入和一次退出，均有 61 步离地。故意改写参考记录第 30 步的 `yaw`，比较器在该步退出并报告相机身份、预期值和实测值。该实验验证已声明的静态环境与一名角色，不覆盖整个开放世界，也没有测试真实窗口操作。

设计依据见[协作约定](ME02_WORLD_SIMULATION.md)、[工单](ME02_WORK_ORDERS.md)和[性能调研](ME02_PRACTICES.md)。
