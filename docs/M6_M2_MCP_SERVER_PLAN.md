# Maho — AI-Native MCP 路线 M2 执行文档（内置标准 MCP 服务端插件 `MahoMCP.dll`, `TYPE Editor`）

> **目标**：零三方依赖地实现符合 **Model Context Protocol（MCP，JSON-RPC 2.0）** 规范的引擎内置服务端插件 **`Projects/DefaultGame/Plugins/Editor/MahoMCP/`（`MahoMCP.dll`，`TYPE Editor`）**，支持 **3 种传输形态（`stdio` 换行 JSON-RPC、`localhost TCP` 换行 JSON-RPC、`ProcessJsonRpc` 同进程直调）**，后台传输线程收包入队、主循环帧安全点 `PumpRequests()` 执行（彻底零并发竞争！），全面暴露 **5 组 AI 工具（20+ 个原子工具）与 6 个 MCP 只读资源**，并把所有场景修改自动纳入 `Transaction` 事务栈以支持 AI 安全回滚。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异）；
2. **只配置与构建 `build/runtime` 和 `build/editor` 预设**（严禁在 `build` 根目录跑 `cmake ..`）；
3. **`TYPE Editor` 严格隔离**：`build/runtime/bin` 下绝对不得存在 `MahoMCP.dll`、`*Assimp*` 或 `*AgentHost*`；
4. **零三方库、零跨插件 `.lib` 导入**：
   - `Public/MahoMCP/IMCP.h` 仅包含 `<Core/Module/ServiceRegistry.h>` + 标准库头（**绝对零 `<Windows.h>`、零 `<winsock2.h>`、零 `Delegate`、零 `Kind`**）；
   - `Private/` 自研轻量 JSON DOM（支持全部 RFC-8259 类型解析与序列化，零 `nlohmann/json`），Win32 TCP 仅私有链接 OS 库 `ws2_32`；
   - `dumpbin /DEPENDENTS MahoMCP.dll` 仅含 `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`（零跨插件 `.lib`、零外部三方 DLL）；
5. **防卡死/防挂起纪律**：
   - `stdio` 与 `TCP` 传输线程在 `StopServer()` / `Shutdown()` 时必须立即关闭监听 socket / 标记退出并**在 < 100 ms 内干净回收线程**，绝不阻塞退出！
   - 任何阻塞 `std::cin` / `ReadFile` 读 stdin 的线程在 `StopServer()` 时可用 Win32 `CancelSynchronousIo` 或 `WaitForSingleObject` / 管道 EOF 优雅退出（测试进程关管道 EOF 时自动退出）；
   - `stdio` 模式下，日志输出必须严防污染 `stdout`（`MahoMCP` 写 JSON-RPC 响应到 `stdout` 并 `fflush`，建议给 `Log` 增加可选静默或由宿主在 `--mcp-stdio` 时把日志重定向到 `stderr`——本步 M2 在 `MahoMCP` 中确保仅 JSON-RPC 帧写 `stdout`，且 `IMCPService::StartTcp(Port)` 与 `ProcessJsonRpc(RequestJson)` 均不碰 `stdout`！）。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Projects/DefaultGame/Plugins/Editor/MahoMCP/CMakeLists.txt`（`maho_add_plugin(NAME MahoMCP TYPE Editor ...)`，Win32 私有链接 `ws2_32`）
2. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Public/MahoMCP/IMCP.h`
3. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Private/MiniJson.h`（轻量 RFC-8259 JSON DOM：`FJsonValue` Null/Bool/Int64/Double/String/Array/Object + 严格解析与转义序列化）
4. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Private/McpTransport.h`（`stdio` 换行 JSON-RPC 与 `127.0.0.1` Winsock2 TCP 服务端，支持 `Port == 0` 自动分配空闲端口供自动化测试！）
5. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Private/McpTools.h`（5 组 MCP 工具与 6 个 MCP 资源的全部执行逻辑）
6. `Projects/DefaultGame/Plugins/Editor/MahoMCP/Private/MahoMCPModule.cpp`（线程安全请求队列 + 帧安全点 `PumpRequests()` + JSON-RPC 2.0 协议分发）

### 修改文件
1. `Projects/DefaultGame/Plugins/Editor/CMakeLists.txt`：追加 `add_subdirectory(MahoMCP)`
2. `Samples/AgentHost/CMakeLists.txt` & `Private/Main.cpp`：
   - 接入 `MahoMCP`（`add_dependencies` + `MahoMCP.Interfaces` + `StartupModules` 加入 `"MahoMCP"`，同时加入 `"Transaction"`、`"FileWatch"` 以使全部 5 组 MCP 工具 100% 就绪！）；
   - 在 `--test-mcp`（以及默认全开关验收）中：
     - 验证标准 MCP 握手 `initialize` → `notifications/initialized` → `tools/list` → `resources/list`；
     - 通过**真实本地 TCP Socket（`StartTcp(0)` 自动端口 + 独立客户端线程发换行 JSON-RPC 2.0 请求！）** 端到端实测全部 5 组工具 + 6 个资源（创建实体、反射字段级 `scene.patch_component`、自动 `history.undo` / `history.redo`、`scene.save` / `scene.load`、`asset.import_dcc` + `scene.spawn_prefab`、`script.exec_lua`、`sim.enter_play` / `sim.exit_play`、`inspect.capture_frame` 截真 PNG、`inspect.gpu_timings`、`inspect.memory_snapshot`、`inspect.recent_logs`）！
3. `docs/M6_MCP_HANDOFF.md` & `README.md`：追加 M2 完整 MCP 工具协议参考表与验收实测数据。

---

## 2. 精确接口与 MCP 协议规范

### 2.1 `Public/MahoMCP/IMCP.h`

```cpp
enum class EMCPTransportType : std::uint8_t
{
	None  = 0,
	Stdio = 1,
	Tcp   = 2,
};

struct FMCPFrameControl
{
	std::uint32_t PendingStepFrames = 0;    ///< `sim.step_frames` 请求步进的帧数
	double        FixedStepDt       = 0.0;  ///< >0 时覆盖本帧 dt
	bool          bExitRequested    = false;///< `engine.shutdown` 请求退出
	std::size_t   LastRenderedSlot  = 0;    ///< 宿主每帧更新，供 `inspect.capture_frame` 读回当前帧！
};

class IMCPService
{
public:
	virtual ~IMCPService() = default;

	/// @brief 启动 stdio 换行 JSON-RPC 2.0 监听线程（供 Claude / Cursor 直接子进程挂载）。
	virtual bool StartStdio() = 0;

	/// @brief 启动本地回环 (127.0.0.1) TCP JSON-RPC 2.0 服务端；Port == 0 自动分配可用端口。
	virtual bool StartTcp(std::uint16_t Port = 19800) = 0;

	/// @brief 立即停止所有活跃传输线程并取消挂起请求（幂等，< 100ms 返回）。
	virtual void StopServer() = 0;

	[[nodiscard]] virtual bool              IsRunning() const noexcept = 0;
	[[nodiscard]] virtual EMCPTransportType GetTransportType() const noexcept = 0;
	[[nodiscard]] virtual std::uint16_t     GetBoundTcpPort() const noexcept = 0;

	/// @brief 在主循环帧安全点（FTaskSystem::Wait 之后）排干并执行传输线程投递的所有 MCP 请求。
	/// @return 本帧处理的请求条数。
	virtual std::size_t PumpRequests(FMCPFrameControl& InOutFrameControl) = 0;

	/// @brief 同进程同步处理一条 JSON-RPC 2.0 请求（供自动化单测或嵌入式调用；零 socket 开销）。
	///        若输入是 notification（无 id），返回空字符串。
	[[nodiscard]] virtual std::string ProcessJsonRpc(std::string_view RequestJson,
		FMCPFrameControl& InOutFrameControl) = 0;

	[[nodiscard]] virtual std::uint64_t GetProcessedRequestCount() const noexcept = 0;
};

[[nodiscard]] inline IMCPService* GetMCPService() noexcept
{
	return GetService<IMCPService>();
}
```

### 2.2 标准 MCP 协议方法（JSON-RPC 2.0）
- `initialize` → 返回 `protocolVersion: "2024-11-05"`、`capabilities: { tools: {}, resources: {} }`、`serverInfo: { name: "Maho-MCP", version: "1.0.0" }`
- `notifications/initialized` → notification（无 id，不回包）
- `ping` → `{}`
- `tools/list` → 返回所有已注册工具的 `{ name, description, inputSchema }`（完整 JSON Schema！）
- `tools/call` → 接收 `{ name, arguments }`，执行后返回标准 MCP 结构 `{ content: [{ type: "text", text: "<JSON payload>" }], isError: false|true }`
- `resources/list` & `resources/read` → 提供 6 个只读资源 URI：
  1. `maho://scene/summary`（实体数、PlayMode 状态、实体 ID 列表）
  2. `maho://scene/document`（当前整张 `.mscene` JSON）
  3. `maho://assets/registry`（全部已索引 `.masset` GUID/TypeName/路径/依赖表）
  4. `maho://profiler/gpu_timings`（上一帧各 RDG Pass GPU 毫秒耗时）
  5. `maho://memory/snapshot`（`FMemory::CaptureSnapshot()` 分 Tag 当前/峰值字节数）
  6. `maho://history/transactions`（`Transaction->ExportHistoryJson()`）

### 2.3 5 组核心 MCP 工具（全部在帧安全点执行！）

1. **场景与 ECS（`scene.*` — 所有写操作自动包裹 `Transaction`！）**
   - `scene.list_entities`：列出所有存活实体 `{ index, generation, hasTransform, hasVelocity, hasMesh, hasCamera, position }`
   - `scene.get_entity`：`{ index, generation }` → 用 `Archive::SerializeJson` 导出该实体全部组件 JSON
   - `scene.create_entity`：`{ position?, rotation?, scale?, meshId?, color?, visible?, camera? }` → 创建实体并登记 `Transaction`（Undo 销毁它，Redo 恢复它）
   - `scene.patch_component`：`{ index, generation, component: "Transform"|"Velocity"|"MeshRender"|"Camera", patch: { ...JSON字段子集... } }` → 用 `Transaction::CaptureReflectedBefore` + `Archive::DeserializeJson` 局部覆盖指定字段 + `RecordReflectedChange`（**100% 反射驱动 + 自动支持 Undo/Redo！**）
   - `scene.destroy_entity`：`{ index, generation }` → 先快照记录所有组件到 `Transaction`，再销毁实体（Undo 可还原！）
   - `scene.spawn_prefab`：`{ guid, position?: [x,y,z] }` → 若未驻留自动 `Asset->RequestLoadAsync({guid}) + WaitForAll()`，再 `GameWorld->SpawnPrefabByGuid` 并返回生成的实体数组（包裹 `Transaction`！）
   - `scene.save`：`{ path }` → `GameWorld->SaveSceneFile(path)`
   - `scene.load`：`{ path, clearFirst?: true }` → `GameWorld->LoadSceneFile(path, clearFirst)`
2. **资产与导入（`asset.*`）**
   - `asset.import_dcc`：`{ sourcePath, outputDir, uniformScale?, flipUVs? }` → `AssimpImporter->ImportModelToContent`
   - `asset.import_image`：`{ sourcePath, outputDir }` → `AssimpImporter->ImportImageToContent`
   - `asset.scan_content`：`{ dir }` → `Asset->ScanContentRoot(dir)`
   - `asset.list_registry`：`{ filterType? }` → 列出注册表条目
   - `asset.reload`：`{ guid }` → 对已驻留的 GUID 资产调用 `Asset->ReloadAssetAsync`
3. **脚本与模拟（`script.*` / `sim.*`）**
   - `script.exec_lua`：`{ code }` → `Script->ExecuteString(code)`，返回结果类型/值/报错
   - `script.reload_file`：`{ path }` → `Script->ExecuteFile(path)`
   - `sim.enter_play`：调用 `GameWorld->EnterPlayMode()`
   - `sim.exit_play`：调用 `GameWorld->ExitPlayMode()`
   - `sim.step_frames`：`{ frames, dt? }` → 设置 `FrameControl.PendingStepFrames` 与 `FixedStepDt`
4. **视觉与剖析（`inspect.*`）**
   - `inspect.capture_frame`：`{ outputPath, cameraPosition?, cameraTarget? }` → 可选临时移动主相机拍任意视角（或拍当前视角），调 `RenderKit->CaptureFrameToPng(FrameControl.LastRenderedSlot, outputPath)`，返回 `{ path, width, height, bytes }`！
   - `inspect.gpu_timings`：返回 `Render->GetLastFrameGpuTimings`
   - `inspect.memory_snapshot`：返回 `FMemory::CaptureSnapshot()`
   - `inspect.recent_logs`：`{ maxCount?: 50 }` → 从 `ILog::CopyRecentEntries` 返回最近日志
5. **安全回滚（`history.*`）**
   - `history.undo`：`Transaction->Undo()`
   - `history.redo`：`Transaction->Redo()`
   - `history.list`：返回 Undo/Redo 栈摘要与 `ExportHistoryJson()`

---

## 3. 验收清单（全部本机实测）

1. **全 5 构建矩阵**（只用 `cmake --preset runtime` / `editor` 与 `build/{runtime,editor}`）：
   - `runtime` Debug/Release/Shipping：**0 Error / 0 Warning**，且 **`build/runtime/bin` 下 0 个 `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*` 文件**；
   - `editor` Debug/Release：**0 Error / 0 Warning**，生成 `MahoMCP.dll`；
2. **`MahoAgentHost.exe --test-mcp` 真机端到端 TCP + 同进程验收（Desktop 1.3 & Mobile 1.1 & Release & Headless 全过！）**：
   - 验证 `initialize`、`tools/list`（>= 22 工具）、`resources/list`（6 资源）、`resources/read`（6 资源全部返回合法 JSON）；
   - 通过 **真实 `127.0.0.1` TCP Socket 客户端线程**连续发 JSON-RPC 2.0 请求：
     1. `scene.create_entity` → 实体数 +1；
     2. `scene.patch_component` 改 `Transform.Position` → `scene.get_entity` 确认坐标精确变更；
     3. `history.undo` → 坐标精准恢复；`history.redo` → 坐标精准重做；
     4. `script.exec_lua` 算术 & 调宿主注册函数返回精确值；
     5. `sim.enter_play` → 改实体 → `sim.exit_play` 编辑态丝毫无损；
     6. `scene.save` → `scene.load` 完整往返；
     7. `inspect.capture_frame` 写出真 PNG 且解回验证非全黑；
     8. `inspect.gpu_timings` / `inspect.memory_snapshot` / `inspect.recent_logs` 全部返回合法数据；
     9. 错误工具名 / 非法 JSON / 缺参返回标准 JSON-RPC `-32601/-32602/-32700` 错误码绝不崩溃；
   - `StopServer()` 瞬时退出（< 100ms），0 Validation Error / 0 Validation Warning / 0 Failures！
3. **PE 导入表与红线核查**：
   - `dumpbin /DEPENDENTS MahoMCP.dll` 仅 `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`；
   - `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异；
4. **既有回归全部 PASS**：`MahoSandbox`（×5）、`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`（Desktop/Mobile）、`MahoWindowDemo`；
5. 更新 `docs/M6_MCP_HANDOFF.md`（追加 M2 交付报告与完整工具清单）与 `README.md`，清理临时日志/PNG。
