# Maho — AI-Native MCP 路线 M3 收官执行文档（双模 `MahoAgentHost.exe` + 零 `stdout` 污染 `--mcp-stdio` + 自由漫游实时预览窗 + 外部真进程 MCP 实战验收）

> **目标**：把 `MahoAgentHost.exe` 打造成可直接挂载到任何真实 MCP 客户端（Claude Desktop / Cursor / Windsurf / 自定义 Python/PowerShell Agent）的**工业级双模 AI 引擎宿主**，并用独立外部进程通过真实 `stdio` 管道和真实 `TCP` Socket 完成从零搭建 3D 场景、写并执行 Lua、截真图验证像素、Undo/Redo 回滚、保存重载 `.mscene` 并优雅关停的全流程实战验收！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异）；
2. **只配置与构建 `build/runtime` 和 `build/editor` 预设**（严禁在 `build` 根目录跑 `cmake ..`）；
3. **`--mcp-stdio` 铁律 — 绝对 0 字节非 JSON-RPC 杂音进入 `stdout`！**
   - 任何 MCP 客户端在 `stdio` 模式下按行解析子进程的 `stdout`，只要有一行 `[INFO ] ...` 或 `[AgentHost] ...` 混入 `stdout`，协议就会立刻断开；
   - 因此必须在 `Plugins/Common/Log/` 增加极简可配置的 `SetConsoleStream(ELogConsoleStreamType::Stdout | Stderr | None)`（默认 `Stdout` 保持 100% 向后兼容；在 `--mcp-stdio` 模式下，宿主第一时间把日志流切到 `Stderr`，且自身所有诊断摘要全部打到 `stderr`！）；
   - 同时核查 `Log.dll` 在 `InstallBatch` 期间打的初始化日志：为了连最早期初始化日志也不污染 `stdout`，可在 `LogModule.cpp` 支持检测环境变量 `MAHO_LOG_STDERR=1` 或由宿主在调用 `Runtime.Initialize` **之前**设置 `MAHO_LOG_STDERR=1`（或启动参数 `--mcp-stdio` 触发 `_putenv_s("MAHO_LOG_STDERR", "1")`），让 `Log.dll` 从第一条日志起就 100% 写往 `stderr`！
4. **`build/runtime/bin` 依然 0 个 `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*` 文件**；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Scripts/McpClientSmokeTest.ps1`（独立的外部进程真 MCP 客户端测试脚本：同时覆盖 **Mode A `--mcp-stdio --headless` 子进程管道实战** 和 **Mode B `--mcp-port=0` / `--mcp-port=19842` 外部 TCP 实时预览窗实战**！）
2. `docs/MCP_CLIENT_GUIDE.md`（给人类和 AI Agent 的极简接入指南：给出直接可贴进 Claude / Cursor MCP 配置的 JSON 片段 + 全部 26 个工具速查表 + 6 个资源 URI 说明）

### 修改文件
1. `Plugins/Common/Log/Public/Log/ILog.h` & `Private/LogModule.cpp`：
   - 新增 `enum class ELogConsoleStreamType : std::uint8_t { Stdout = 0, Stderr = 1, None = 2 };`；
   - `ILog` 新增 `virtual void SetConsoleStream(ELogConsoleStreamType StreamType) noexcept = 0;` 与 `[[nodiscard]] virtual ELogConsoleStreamType GetConsoleStream() const noexcept = 0;`；
   - `LogModule.cpp` 启动时检查环境变量 `MAHO_LOG_STDERR`（非空且不为 `"0"` 时默认落 `Stderr`），彻底保证 `--mcp-stdio` 启动第一毫秒起 **`stdout` 0 字节日志污染**！
2. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Private/McpTools.h` & `MahoMCPModule.cpp`：
   - 新增工具 **`engine.shutdown`**（第 26 个工具）：设置 `Control.bExitRequested = true`，返回 `{ "shuttingDown": true }`，让远程 MCP 客户端（无论是 `stdio` 还是 `TCP`）可以一条指令优雅关闭引擎并正常退出 `exit 0`！
   - 确保 `inspect.capture_frame` 在 `cameraPosition` / `cameraTarget` 传入时能立即渲染一帧新视角或安全生效（如果在 `PumpRequests` 时主相机被临时移动，则记住原始位置、标定下一帧渲染后再截图，或说明并在同帧内重拍 —— **最佳简单可靠方案**：若未传 `cameraPosition`/`cameraTarget` 则直接捕获 `LastRenderedSlot`；若传入了临时机位，先应用机位、在 `FMCPFrameControl` 里支持一次异步或由 `MahoAgentHost` 在 `PumpRequests` 中若 `bNeedsRenderBeforeCapture` 立即跑一帧渲染再回包，或给 `FMCPFrameControl` 传入一个 `RenderOneFrameFn` 回调，让 `inspect.capture_frame(cameraPosition, cameraTarget)` **当场同步切换相机 → 渲染 1 帧 → `CaptureFrameToPng` → 还原原相机位置 → 当场返回新视角真 PNG！** 这个体验太惊艳了！）；
   - 确保 `stdio` 传输层在管道遇到 `EOF`（父进程关闭 stdin）时也自动设置 `Control.bExitRequested = true` 让无头进程干净退出不孤儿驻留！
3. `Samples/AgentHost/Private/Main.cpp`：
   - 完整实现双模命令行入口：
     - **`--mcp-stdio`**：在 `Runtime.Initialize` 前设置 `MAHO_LOG_STDERR=1`，初始化后调 `Log->SetConsoleStream(ELogConsoleStreamType::Stderr)` 与 `MCP->StartStdio()`；**禁止向 `stdout` 打印任何一行诊断文本（摘要改打 `stderr`）**；
     - **`--mcp-port=<N>`**：调用 `MCP->StartTcp(N)` 启动本地 TCP MCP 监听（支持 `--mcp-port=0` 自动分配端口并在 `stderr` 打印 `[AgentHost] MCP_TCP_READY port=<BoundPort>` 供外部脚本秒级握手！）；
     - **`--empty-scene`**：跳过内置 48 物体演示场景，只创建 1 个默认主相机 + 1 块地面（或空世界），专为 AI 从零搭场景服务；
   - **轻量实时预览窗交互（非 `--headless` 时）**：
     - 保留干净的 3D 实时预览窗口 + 紧凑 Game UI HUD（显示 FPS + 当前实体数 + MCP 连接模式/已处理请求数）；
     - 补齐轻量的 **右键拖拽旋转 Orbit 相机 + 滚轮缩放 + WASD 平移 + `ESC` 退出**（纯消费 `Platform->ReadInputFrames`，零重型 ImGui 编辑器面板，不和 Game UI 抢输入），人类导演可以随时转视角审视 AI 搭好的场景！
   - 绑定 `FrameControl.RenderOneFrameFn` 给 `MahoMCP`，使 `inspect.capture_frame` 传入任意 `cameraPosition` + `cameraTarget` 时**当场重绘该机位并截出精准视角 PNG**！
   - 响应 `FrameControl.bExitRequested`（来自 `engine.shutdown` 或 `stdio` EOF）优雅退出；响应 `FrameControl.PendingStepFrames` 与 `FixedStepDt`！
4. `docs/M6_MCP_HANDOFF.md` & `README.md`：追加 M3 完整交付报告并更新顶层 README 为 AI-Native MCP 引擎完整指南。

---

## 2. 验收清单（全部本机实测）

1. **外部真实进程实战验收 1 — `--mcp-stdio --headless --empty-scene`（通过 `Scripts/McpClientSmokeTest.ps1`）**：
   - 以独立子进程启动 `MahoAgentHost.exe --mcp-stdio --headless --empty-scene`；
   - 外部脚本往子进程 `stdin` 逐行发送标准 MCP JSON-RPC 2.0 请求，并逐行读取 `stdout`：
     - **硬断言：`stdout` 每一行都是 100% 合法 JSON-RPC 2.0 响应，0 行日志杂音！**
     - 完整演练 AI 搭场景闭环：`initialize` → `tools/list`（26 工具）→ `scene.create_entity` 搭地面 + 3 个不同颜色/坐标的 3D 物体 → `scene.patch_component` 调位置 → `history.undo` & `history.redo` → `script.exec_lua` 写逻辑 → **`inspect.capture_frame` 传两个不同机位（正面视角 + 俯视视角）分别截出 2 张真 PNG，断言两张 PNG 均合法、非全黑、且像素哈希不同（证明任意机位即时重拍真实生效！）** → `scene.save` 存 `.mscene` → `engine.shutdown` 优雅退出 `exit 0`！
2. **外部真实进程实战验收 2 — `--mcp-port=0` 实时预览窗（通过 `Scripts/McpClientSmokeTest.ps1`）**：
   - 启动带真实 Win32 预览窗口的 `MahoAgentHost.exe --mcp-port=0 --empty-scene`；
   - 解析 `stderr` 中的 `MCP_TCP_READY port=<P>` → 外部 TCP 客户端连上 `127.0.0.1:<P>` → 跑通 `initialize` + `scene.create_entity` + `inspect.capture_frame` + `inspect.gpu_timings` + `inspect.memory_snapshot` + `engine.shutdown` → 窗口优雅退出 `exit 0`！
3. **全 5 构建矩阵**（只用 `cmake --preset runtime` / `editor` 与 `build/{runtime,editor}`）：**0 Error / 0 Warning**；
4. **全量真机回归**：`MahoAgentHost`（Desktop & Mobile & Release & Headless 全开关）、`MahoSandbox`（×5）、`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`（Desktop/Mobile）、`MahoWindowDemo` 全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
5. **红线与 PE 审计**：`Engine/Core` + `Engine/Runtime` 45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异；`build/runtime/bin` 0 个 `*MCP*`/`*Editor*`/`*Assimp*`/`*AgentHost*`；PE 导入表清白；清理临时测试 PNG/日志。
