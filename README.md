# Maho Engine

**Maho** 是一款面向 AI 开发工作流设计的现代化 **C++20 / Vulkan 开源 3D 游戏引擎**。

它吸取传统商业引擎的架构教训，摒弃重型单块继承树、外部代码生成工具（UHT）与臃肿的桌面 GUI 编辑器，采用**严格五层单向物理隔离 + 运行时匿名插件（DLL）+ 数据驱动自动多线程 + 内置标准 MCP（Model Context Protocol）控制面**，让人类开发者与 AI Agent 能在同一套轻量、确定性、可回滚的工程底座上协作构建游戏。

---

## 核心特性

- **AI-Native 原生控制面（内置标准 MCP 服务端）**
  - 零第三方库实现标准 JSON-RPC 2.0 MCP 服务端（支持 `stdio` 子进程挂载与 `127.0.0.1` TCP 实时预览窗双模运行），暴露 **26 个工具 + 6 个只读资源**；
  - 支持多模态视觉闭环：Agent 可按任意机位即时重绘并导出真实 PNG 截图自检；所有场景写操作自动纳入事务栈支持多步 `Undo/Redo`；
  - 彻底移除重型桌面编辑器 GUI，保留轻量的 3D 实时漫游视口与游戏内声明式 UI；MCP 与 DCC 导入器仅存在于 `Editor` 预设，`Runtime/Shipping` 发包产物零残留。
- **零宏自动多线程调度（Data-Driven Task Graph）**
  - 核心仅一个扁平 `FTaskSystem` + `FMemoryAccessLedger`：任务只需在签名中声明 `TRead<T>` / `TWrite<T>`，引擎自动推导读写冲突、区间重叠与跨帧 `K`-buffering 依赖，无需手写锁或依赖图宏。
- **真正的运行时匿名插件（Zero Cross-Plugin Linking）**
  - 所有引擎能力与游戏模块均为独立动态库（DLL），模块间**仅通过纯头文件 `*.Interfaces` 通信**，PE 导入表零跨插件 `.lib` 静态链接；支持依赖拓扑批量装载与 Shadow-Copy 运行期热重载。
- **现代分级 Vulkan RHI & 扁平 RDG**
  - 单一二进制同时支持 **Vulkan 1.3（Desktop：Dynamic Rendering + Sync2）** 与 **Vulkan 1.1（Mobile：RenderPass Cache + Legacy Barrier）**，全套 Graphics + Compute / SSBO / StorageImage + GPU Timestamp 剖析 + 离屏纹理回读；
  - 纯机制扁平 Render Graph + 具名持久 RT 注册表 + 多流顶点工厂（`IVertexFactory`）+ 可释放多流几何池。
- **现代工业级通用底座（全部纯机制、零业务假设）**
  - **多实例 DOTS 风格 ECS**：Archetype + 16 KB 64B 对齐 SoA Chunk、`EntityQuery`、每线程 `EntityCommandBuffer`，支持同进程隔离并存编辑态与 PlayMode 试玩态；
  - **Hub-and-Spoke 中央资源管理器**：纯 CPU 异步 IO、统一 `.masset` 容器 + 128-bit `FAssetGuid`、环路安全依赖闭包流式加载、引用计数自动卸载、热重载与多消费者游标事件环；
  - **全套基础设施**：`VFS`（`Physical` / `Memory` / `.mpak` 防篡改打包挂载）、零 UHT 轻量 `Reflect` + 双后端版本化 `Archive`（Compact Binary + RFC-8259 JSON）、全进程统一接管 `operator new` 的 `FMemory` + `FFrameArena` + `FPoolAllocator`、`Transaction` 撤销栈、`FileWatch` 目录热监听、`Script` + `Lua 5.4` 沙箱后端。

---

## 五层单向架构

仓库严格按配置与编译顺序单向分层，任何反向 `#include` 都会在编译期直接拦截：

```text
Engine/Core ──► Engine/Runtime ──► Plugins/ (纯引擎机制) ──► Projects/DefaultGame/ (具体项目) ──► Samples/ (宿主)
```

| 层级 | 目录 | 职责与边界 |
|---|---|---|
| **1. 核心底座** | `Engine/Core/` | `MahoCore.dll`：任务调度图、内存管理（`FMemory` / `FrameArena` / `PoolAllocator`）、匿名模块加载器与服务定位器。**绝对零第三方依赖、零业务概念。** |
| **2. 运行壳** | `Engine/Runtime/` | `MahoRuntime.dll`：命令行解析、帧时钟、每帧自动归零的 `FrameArena` 与纯帧循环。**仅依赖 `MahoCore`**，不含窗口、日志或配置概念。 |
| **3. 纯机制插件** | `Plugins/` | 零业务假设的可复用引擎插件：`Common/{Paths,Name,Config,Log,VFS,Reflect,Archive,Transaction,FileWatch}`、`Platform`、`Math`、`ECS`、`Asset`、`RHI`、`Render`、`UI`、`Script`、`LuaScript`。 |
| **4. 项目应用层** | `Projects/DefaultGame/Plugins/` | 与引擎物理隔离的具体项目模块：`StandardAssets`（`stb_image`/OBJ）、`Components`、`GameWorld`（`.mscene` / PlayMode / Prefab）、`SceneMirror`、`RenderKit`（2-RT / 顶点工厂 / PNG 截屏）、`MeshFeature`、`UIFeature`（单上下文 Game UI），以及仅 `Editor` 预设构建的 `Editor/{AssimpImporter, MahoMCP}`。 |
| **5. 宿主可执行文件** | `Samples/` | `MahoSandbox`（无窗口底座单测）、`MahoWindowDemo`、`MahoRHIDemo`、`MahoScene3DDemo`（纯 Runtime 3D 样例）、`MahoAgentHost`（AI-Native MCP 宿主，仅 `Editor` 预设）。 |

---

## 快速开始

### 环境要求

- **CMake 3.25+**
- **C++20 编译器**：Windows 推荐 Visual Studio 2022（MSVC 14.40+）；Linux / macOS 支持 GCC 12+ / Clang 16+ + Ninja
- **Vulkan SDK 1.3+**（含 `shaderc`）

### 1. 构建并运行 Runtime 示例

```powershell
# 配置与构建 Runtime 预设（包含全部纯引擎插件与游戏样例，零 Editor/MCP/Assimp 产物）
cmake --preset runtime
cmake --build --preset runtime-debug

# 运行核心底座与高并发自动化测试
.\build\runtime\bin\Debug\MahoSandbox.exe

# 运行 3D 游戏全链路示例（ECS + 异步资产 + 声明式 Game UI + 热插拔）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe
```

### 2. 构建并启动 AI Agent 宿主（`MahoAgentHost.exe`）

```powershell
# 配置与构建 Editor 预设（额外编译 AssimpImporter.dll、MahoMCP.dll 与 MahoAgentHost.exe）
cmake --preset editor
cmake --build --preset editor-release

# 方式 A：带实时 3D 预览窗 + 本地 TCP MCP 服务（边看画面、边由 AI 或脚本操控）
.\build\editor\bin\Release\MahoAgentHost.exe --mcp-port=19800 --empty-scene

# 方式 B：纯无头 stdio MCP 模式（供 Claude Desktop / Cursor 等客户端直接挂载）
.\build\editor\bin\Release\MahoAgentHost.exe --mcp-stdio --headless --empty-scene
```

**实时预览窗操作**：按住**鼠标右键拖拽**旋转视角、**滚轮**缩放、**`W/A/S/D`** 平移、**`Q/E`** 升降、**`ESC`** 退出。

---

## 接入 AI Agent（MCP 工作流）

将以下配置加入任意支持标准 `stdio` MCP 的客户端（如 Claude Desktop、Cursor 等）：

```json
{
  "mcpServers": {
    "maho_v2": {
      "command": "C:\\path\\to\\Maho\\build\\editor\\bin\\Release\\MahoAgentHost.exe",
      "args": ["--mcp-stdio", "--headless", "--empty-scene"],
      "cwd": "C:\\path\\to\\Maho",
      "env": { "MAHO_LOG_STDERR": "1" }
    }
  }
}
```

> 去掉 `"--headless"` 即可同时打开实时 3D 预览窗口，直观观察 AI 的每一次场景编辑。

接入后，AI Agent 可直接调用 **6 组共 26 个工具**与 **6 个只读资源**：

- **`scene.*`**：枚举/查询实体、创建/销毁实体、基于反射的字段级 `patch_component`、实例化 Prefab、读写人类可读 `.mscene` JSON 场景
- **`asset.*`**：经 Assimp 将 `.glb/.gltf/.fbx/.obj/.stl/.ply` 拆解为引擎原生 `.masset`、经 `stb_image` 导入 `.png/.jpg/.tga/.bmp/.hdr`、扫描注册表与原地热重载
- **`script.*` & `sim.*`**：执行与热重载 Lua 5.4 脚本、进入/退出隔离 `PlayWorld` 试玩态、固定 `dt` 确定性步进帧
- **`inspect.*`**：任意机位即时重绘并导出 PNG 截图、读取每 Pass 真实 GPU 毫秒耗时、分 Tag 内存快照与最近日志
- **`history.*` & `engine.*`**：多步 `Undo/Redo`、事务审计历史与优雅关闭

完整工具清单、资源 URI、FPS/3D 项目扩展建议与 Prompt 模板请参阅 **[docs/MCP_CLIENT_GUIDE.md](docs/MCP_CLIENT_GUIDE.md)**。

---

## 开发者核心用法速览

### 1. 自动并行任务调度（零锁、零依赖宏）

```cpp
// 只需在函数签名中声明读写访问，FTaskSystem 自动根据地址区间推导 DAG 并行调度
void IntegratePhysics(Maho::TWrite<FPhysicsState> Physics, Maho::TRead<FInputState> Input)
{
    Physics->Velocity += Input->MoveDir * 9.8f;
}

void BuildRenderSnapshot(Maho::TRead<FPhysicsState> Physics, Maho::TWrite<FRenderSnapshot> Snapshot)
{
    Snapshot->Position = Physics->Position;
}

// 注册顺序无关，引擎自动确保 BuildRenderSnapshot 排在 IntegratePhysics 之后
Tasks.AddTask("Physics", &IntegratePhysics, PhysState, InputState);
Tasks.AddTask("Snapshot", &BuildRenderSnapshot, PhysState, RenderSnap);
```

### 2. 开发一个匿名插件 DLL

在插件的 `CMakeLists.txt` 中只需声明一条 `maho_add_plugin`（自动生成 API 宏、纯头文件 `*.Interfaces` 目标并接入全进程统一内存分配）：

```cmake
maho_add_plugin(
    NAME           MyGameplay
    TYPE           Runtime          # 设为 Editor 则自动从 Runtime/Shipping 构建中剔除
    HEADERS        Public/MyGameplay/IMyGameplay.h
    SOURCES        Private/MyGameplayModule.cpp
    INTERFACE_DEPS ECS.Interfaces Math
    PRIVATE_DEPS   Log.Interfaces
)
```

实现文件导出唯一模块入口并注册匿名服务（消费方仅 `#include <MyGameplay/IMyGameplay.h>`，零 `.lib` 链接）：

```cpp
class FMyGameplayModule final : public Maho::IModule, public Maho::IMyGameplayService
{
public:
    bool Startup(Maho::FModuleContext& Ctx) override  { return Ctx.Services.Register<IMyGameplayService>(this); }
    void Shutdown(Maho::FModuleContext& Ctx) override { Ctx.Services.Unregister<IMyGameplayService>(this); }
};

static constexpr const char* KDeps[] = { "ECS", "Log", nullptr };
MAHO_IMPLEMENT_MODULE(FMyGameplayModule, "MyGameplay", KDeps)
```

### 3. 泛型资产流式加载 + 反射序列化

```cpp
// ① 业务插件向中央资产 Hub 注册类型编解码器，并通过 Fluent Builder 注册反射字段
Asset->RegisterAssetType<FMyAsset>();
Maho::TReflectTypeBuilder<FTransformComponent>("FTransformComponent", 1)
    .FieldVec3("Position", &FTransformComponent::Position)
    .FieldVec3("RotationEuler", &FTransformComponent::RotationEuler)
    .FieldVec3("Scale", &FTransformComponent::Scale)
    .Register(*Reflect);

// ② 单次按 GUID 请求自动递归拉起整棵依赖闭包（环路安全），释放包后自动按引用计数卸载
auto Req = Asset->RequestLoadAsync(PrefabGuid);
Asset->WaitForAll();
World->SpawnPrefabByGuid(PrefabGuid, { 0.0f, 0.0f, 0.0f });
Asset->ReleaseLoadRequest(Req); // 引用归零时下游 RenderKit 自动回收显存镜像
```

---

## 构建矩阵与工程约束

引擎通过 `CMakePresets.json` 严格管理 `TargetType (Runtime | Editor)` × `Config (Debug | Release | Shipping)` **5 个合法构建单元**（禁止 `Shipping × Editor` 组合）：

| 构建预设 / 配置 | 诊断、日志与 Validation | Editor / Assimp / MCP 产物 | 适用场景 |
|---|---|---|---|
| `runtime-debug` | 全开 | 无 | 引擎与游戏核心调试 |
| `runtime-release` | 保留日志/检查 + 全优化 | 无 | QA 测试与性能分析 |
| `runtime-shipping` | 全部编译剔除 | 无 | 最终玩家发布包 |
| `editor-debug` | 全开 | 包含 | Agent / MCP / 资产导入开发调试 |
| `editor-release` | 保留日志/检查 + 全优化 | 包含 | 日常 AI Agent 挂载与场景制作（推荐） |

### 扩展开发需遵守的边界约定

1. **绝不把业务概念或第三方库引入 `Engine/Core/` 与 `Engine/Runtime/`**；第三方源码统一隔离在各自插件的 `Private/` 内。
2. **禁止跨插件直接链接 `.lib`**：跨模块仅依赖纯头文件 `*.Interfaces` 目标，通过 `Maho::GetService<T>()` 运行期查找。
3. **新建可执行文件必须调用 `maho_attach_global_new(<exe>)`**：确保全进程所有自研 DLL 与 EXE 共享同一套 `MahoCore::FMemory` 堆，杜绝 Windows 跨 DLL 堆错配。
4. **命名约定**：表达分类/类型语义一律使用 `Type`，不使用 `Kind`；跨模块通知优先使用 `TEventChannel` / 多消费者游标队列，避免同步多播回调。

---

## 自动化验证脚本

```powershell
# 外部真进程 MCP 客户端端到端测试（覆盖 stdio 管道与 TCP 实时窗口双模式）
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release

# 全量回归矩阵
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\RunRegressionMatrix.ps1 -Config Release -EditorConfig Release
```

---

## 文档导航

- **[MCP 使用与游戏开发指南（面向独立 AI Agent）](docs/MCP_CLIENT_GUIDE.md)** — 客户端接入配置、26 工具 / 6 资源速查与游戏扩展实战指引
- [AI-Native MCP 架构交付文档](docs/M6_MCP_HANDOFF.md) — 轻量 Game UI、离屏 PNG 回读、`.mscene` & PlayMode、`MahoMCP` 与 `MahoAgentHost`
- [引擎通用底座交付文档](docs/M5_FOUNDATION_HANDOFF.md) — `VFS/.mpak`、`Reflect + Archive`、`FMemory/FrameArena/Pool`、RHI Compute & GPU Timestamp、`Transaction + FileWatch`
- [架构纯化与资源/脚本/ECS 文档](docs/M4_HANDOFF.md) — `AssimpImporter` + `.masset`、多流 `IVertexFactory`、`LuaScript`、纯机制拆分与 Hub-Spoke 资产管理
- [早期里程碑归档](docs/M3_HANDOFF.md) | [RHI / RDG 基线归档](docs/M2_HANDOFF.md)

---

## License

本项目采用 [MIT License](LICENSE) 开源。
