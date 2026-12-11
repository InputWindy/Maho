# Maho Engine

**Maho Engine** 是一款 **AI-Native** 的现代 **C++20 / Vulkan** 开源 3D 游戏引擎。

它的设计目标不是复刻重型商业引擎的编辑器外壳，而是让**人类开发者与 AI Agent 在同一套轻量、确定性、可回滚的工程底座上协作**：内置标准 MCP 控制面、零宏自动并行任务图、运行时匿名插件、分级 Vulkan RHI 与扁平 Render Graph，以及 DOTS 风格 ECS 与中心化资产流式加载。

```text
Maho Engine  =  严格五层单向架构 + 运行时匿名插件（DLL）
              +  数据驱动任务调度 + 内置标准 MCP 控制面
              +  Vulkan 1.3（Desktop）/ 1.1（Mobile）双档 RHI
```

> **资产管线边界**：生产级资产管线位于**独立仓库 `MahoStudio`**（DCC 算子管线）。**Maho Engine 是 `MahoStudio` 的一个运行时后端**——引擎只消费 `MahoStudio` 产出的原生场景包，自身不承担 DCC 建模、算子编排与资产生产流程。

---

## 五层单向架构

仓库严格按配置与编译顺序单向分层，任何反向 `#include` 都会在编译期直接拦截：

```text
Engine/Core ──► Engine/Runtime ──► Plugins/ ──► Projects/DefaultGame/ ──► Samples/
```

| 层级 | 目录 | 职责与边界 |
|---|---|---|
| **1. 核心底座** | `Engine/Core/` | `MahoCore.dll`：任务调度图、内存管理（`FMemory` / `FrameArena` / `PoolAllocator`）、匿名模块加载器与服务定位器。**零第三方依赖、零业务概念。** |
| **2. 运行壳** | `Engine/Runtime/` | `MahoRuntime.dll`：命令行解析、帧时钟、每帧自动归零的 `FrameArena` 与纯帧循环。**仅依赖 `MahoCore`**，不含窗口、日志或配置概念。 |
| **3. 纯机制插件** | `Plugins/` | 零业务假设的可复用引擎插件：`Common/{Paths,Name,Config,Log,VFS,Reflect,Archive,Transaction,FileWatch}`、`Platform`、`Math`、`ECS`、`Asset`、`RHI`、`Render`、`ShaderProgram`、`Material`、`UI`、`Script`、`LuaScript` 等。 |
| **4. 项目应用层** | `Projects/DefaultGame/Plugins/` | 与引擎物理隔离的项目模块：标准资产、组件、`GameWorld`（场景 / PlayMode / Prefab）、场景镜像、渲染套件、网格与 UI 特性，以及仅在 `editor` 预设计入的资产导入与 MCP 模块。 |
| **5. 宿主可执行文件** | `Samples/` | `MahoSandbox`（无窗口底座单测）、窗口 / RHI / 3D 演示程序，以及 AI-Native MCP 宿主 `MahoAgentHost`（仅 `editor` 预设）。 |

---

## 构建预设（5 个合法构建单元）

构建矩阵由 `CMakePresets.json` 管理：`TargetType (runtime | editor)` × `Config (Debug | Release | Shipping)`，其中 `Shipping × Editor` 组合非法，因此恰好 **5 个构建预设**：

| 构建预设 | 诊断 / 日志 / Validation | Editor / 资产导入 / MCP 产物 | 适用场景 |
|---|---|---|---|
| `runtime-debug` | 全开 | 无 | 引擎与游戏核心调试 |
| `runtime-release` | 保留日志与检查 + 全优化 | 无 | QA 测试与性能分析 |
| `runtime-shipping` | 全部编译剔除 | 无 | 最终玩家发布包 |
| `editor-debug` | 全开 | 包含 | Agent / MCP / 资产导入开发调试 |
| `editor-release` | 保留日志与检查 + 全优化 | 包含 | 日常 AI Agent 挂载与场景制作（推荐） |

```powershell
cmake --preset runtime
cmake --build --preset runtime-debug
.\build\runtime\bin\Debug\MahoSandbox.exe

cmake --preset editor
cmake --build --preset editor-release
.\build\editor\bin\Release\MahoAgentHost.exe --mcp-stdio --headless --empty-scene
```

环境要求：CMake 3.25+、C++20 编译器（Windows 推荐 Visual Studio 2022；Linux / macOS 支持 GCC 12+ / Clang 16+ + Ninja）、Vulkan SDK 1.3+（含 `shaderc`）。

---

## 引擎侧工具

`Tools/` 下是与运行时通过 CLI 或 MCP 通信、**不进入引擎插件依赖链**的三个引擎侧工具：

| 工具 | 形态 | 职责 |
|---|---|---|
| **`MahoShaderCook`** | 原生 C++ 可执行文件 | 离线 Shader 与材质 Cook：把本构建的声明式 Shader 目录（可附带项目的材质资产）烘焙成 Shader 库与材质记录，供已发布进程直接读取。零 GPU 依赖，同一输入在任意机器产出相同字节，是可复现构建与 CI 的一环。 |
| **`MahoMcpGateway`** | 零依赖 Node.js 网关（附 Python 标准库 SDK） | 标准 MCP 生态（JSON-RPC 2.0 over `stdio` / HTTP）与引擎原生 Agent 总线之间的桥：一个会话对应一条总线通道，全复用、无阻塞上传与回读。 |
| **`MahoPerfAgent`** | 零依赖 Node.js 分析器 | 性能热点分析：把引擎导出的性能采样包或任意 Chrome Trace JSON，转换成低 token 的 Agent 可消费 JSON 与人类可读诊断报告，并提供基线与回归门禁。 |

---

## 验证与文档

- **回归靶场**：默认 48-cube 场景 + `MahoSandbox` 单元测试（0 failures）；资产侧素材统一来自独立仓库 `MahoStudio` 的 DCC 算子管线产出的原生场景包。
- **入口契约**：[`AGENTS.md`](AGENTS.md) —— 任何 Agent 进入仓库的第一份必读。
- **编码红线**：[`docs/MAHO_ENGINEERING_RED_LINES.md`](docs/MAHO_ENGINEERING_RED_LINES.md) —— R0 固化原则与 R1–R22 全部硬红线。
- **渲染契约**：[`docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md`](docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md) —— 渲染基础 F3–F7 统一契约。
- **Shader 单一事实源**：[`docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md`](docs/MAHO_SHADER_PARAMETER_SINGLE_SOURCE.md) ｜ 源码分离方案：[`docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md`](docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md)
- **MCP 接入指南**：[`docs/MCP_CLIENT_GUIDE.md`](docs/MCP_CLIENT_GUIDE.md) —— 客户端配置、工具与资源速查。
- **工业方案蒸馏**：[`docs/ue_distill/`](docs/ue_distill/) —— 成熟工业实现的源码级蒸馏档案，设计前必读。

---

## License

本项目采用 [MIT License](LICENSE) 开源。
