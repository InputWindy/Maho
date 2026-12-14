# Maho Engine 接手指南 · 2026-12-14

**第一项交付是两条运行链的实测对照表。** 先证明现有播放器能接替哪些验收任务，再决定旧工具的退役范围。当前仅完成架构审计，以下 E0–E5 是建议执行顺序，尚未实施。不要一上来删除 AgentHost 或更改验收标准。

## E0　找到正确基线

- 在独立仓库 **MahoEngine2** 工作。先读 [AGENTS.md](../AGENTS.md) 和 [工程红线](MAHO_ENGINEERING_RED_LINES.md)。旧 Maho 目录另有历史。禁止在 Studio 的 engine 子模块内开发。保留 Engine/Core 与 Engine/Runtime 底座，机制放插件，项目特例放 Projects。
- Studio 3.0 锁定的 gitlink 与审计时原主工区 HEAD 都是 `05ed711`。这个主工区已有未提交的解耦、旧测试清理和文档等改动。不要清理、还原或将它们整体带进新分支。发布前已核对远端 master 为 `4743f94`，包含 CTest 与更多变动。本文基于该提交单独交付，接手时重新核实远端。主工区本地详审见 `Saved/Reviews/RUNTIME_SCOPE_20261214.md`，未随 Git 分发。本文可单独使用。
- 先记录以下输出，核对远端、分支及现有集成工区。确认当前开发基线后再从核实的 master 提交为每个并行任务建独立本地分支和 Git worktree。基于旧提交的工区请保留本文供参考。每个任务单独编译验收，主 Agent 独立复核和集成，按授权及 git-commit-sanitized 流程提交，验证后再推 master。不要顺手发布 release 或移动 Studio 指针。

```powershell
git status --short --branch
git worktree list
git rev-parse HEAD origin/master
git log --oneline --left-right HEAD...origin/master
git show origin/master:AGENTS.md
```

## 目标及已核实边界

Maho 接收已编译内容、初始状态与输入，推进世界，输出画面、状态和诊断。长期职责只有美术资产演绎与游戏逻辑演绎。游戏独立运行，Studio 可选择它作为一个后端。创作、多人修改、审批和资产生产归 Studio 与制作工具。运行中的开门、脚本生成实体、动画、流送、存档仍需要世界变化。

本轮在主工区用 VS 2022 配置并生成了三组 CMake 目标图。runtime 有 61 个 Runtime 类目标、2 个 Compiler、0 个 Editor。editor 增加 3 个 Editor 插件，另有宿主。runtime 加 `-DMAHO_BUILD_COMPILER=OFF` 后保留播放器，Compiler 变为 0。**未做新编译、包加载或 GPU 实测。** 目标数量不能推导装载模块、分发包大小或帧率。换基线须重新测量。

## 建议工单与退出条件

### E1　先迁移观测与验收

1. 从 [AgentHost](../Samples/AgentHost/Private/Main.cpp)、[协议](../Plugins/Editor/MahoAgentBus/Public/MahoAgentBus/MaspProtocol.h)、[性能采集](../Tools/MahoPerfAgent/core/live_collector.mjs) 反查真实调用者，含脚本、持续集成与文档。主工区的宿主启动要求 Bus 与 MCP，两者为 Editor 插件，默认游戏播放器已有独立路径。删除 Bus 不等于游戏加速。
2. 对照 [MahoGamePlayer](../Projects/DefaultGame/App/MahoGamePlayer/Private/Main.cpp) 现有挂包、Lua、逐帧执行与截图能力。在相同输入下记录包摘要、相机、时间步、帧号、运行状态、画面、退出码及性能数据。逐项给出消费者、原命令、候选入口、差异、证据和阻塞原因。优先验证默认 48 方块场景及有明确来源的 Studio 原生包。缺包要报缺口，不能使用演示场景代替。
3. 只迁移确有消费者的输入、步进、多视角截图、状态与遥测。保留离线分析。现有默认验收依赖 AgentHost，必须先取得等价证据并按仓库要求审定替换入口。回归未迁完前保留旧路径。无需复制整套编辑总线。

### E2　让播放器如实报告运行结果

检查播放器导入失败后的旧格式恢复、默认演示和相机处理。显式指定损坏包、缺资源、缺必要模块时，返回可定位的错误，禁止自动用另一内容生成验收帧。合法空世界、可选择的演示、诊断相机与项目相机分别记录。正常包需证明实际加载的是请求修订，Lua 可接收输入、推进、产生实体并回读状态。此项可以与 E1 的调查并行。

### E3　剥离进入运行时的制作职责

- 审查 [IGameWorld](../Plugins/World/GameWorld/Public/GameWorld/IGameWorld.h) 的 EnterPlayMode、ExitPlayMode、IsInPlayMode 和 [Lua 绑定](../Plugins/Scripting/ScriptBindings/Private/ScriptBindingsModule.cpp) 的场景写回。分开处理游戏载入、存档和源场景编辑。先列旧脚本消费者和迁移办法，虚接口有 ABI 风险，需要同步迁移与重编。
- 审查 [世界分区](../Plugins/World/WorldPartition/Private/WorldPartitionModule.cpp) 内的空间编辑租约。另在 `4743f94` 发现 GetEntityEditRevision、CommitEntityEditRevision 与身份登记共处。拆出创作期锁和提交检查，保留 GUID、运行句柄代际、分区流送和导入映射。回归多部件身份、卸载重载、存档往返、旧脚本和越权写回。

### E4　按需装配运行包

播放器启动表在审计版本显式列出 34 个模块。先检查项目需要、真实依赖和脚本绑定，再分别验证静态展示与 Lua 游戏的最小组合。物理、AI、UI、技能等随需求启用。水体、植被和雾效按演绎需求判断，不能按项目历史一刀切。

Shipping 有预编译模式，默认构建图仍牵引 ShaderProgramCompiler 与 MaterialCompiler。用独立构建目录试验现有关闭编译器的选项。分开核对构建图、分发文件与进程加载列表。实测离线编译包可运行、缺预编译着色器明确失败后再决定发布预设。

### E5　退役旧编辑链，独立验收

E1 的调用者与验收已迁移、E3 兼容性已确认后，才评估移除 AgentHost、MahoAgentBus、MCP 场景编辑和网关。逐项检查剩余引用、安装规则及工具。每批独立可回退。对比同机同内容的启动、内存、帧时间和包体，未测指标标为未测。

## 开发基线的验收清单

以 `4743f94` 所见规则为参考，先核对接手版本。五套真实编译要求 MSVC /W4 零错误零警告。逐条检查退出码，CTest 零失败零跳过，空集失败。保留默认场景、Studio 原生包、Vulkan 校验与资源释放证据。旧主工区的 MahoSandbox 说明不能代替新基线的 CTest。

```powershell
cmake --preset runtime
cmake --preset editor
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping
cmake --build --preset editor-debug
cmake --build --preset editor-release
ctest --preset runtime-release --output-on-failure --no-tests=error
ctest --preset editor-release --output-on-failure --no-tests=error
```

现行默认场景从对应二进制目录执行 `MahoAgentHost.exe --headless --width=640 --height=360 --frames=30`。与 Studio 负责人约定一份经批准的原生包、相机、时间点、预期对象与允许差异，回传加载日志、状态和真实帧供 C21 对照。没有现场编译器、Studio、DCC、MCP 或 Bus 时，最终游戏仍须独立运行。发现缺失机制写工单并挂起相关项，禁止为单个视角、历史关卡或测试补特例。
