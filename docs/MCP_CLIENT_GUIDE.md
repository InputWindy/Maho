# Maho MCP 使用与游戏开发指南（面向独立 AI Agent）

> **给正在使用本指南的 AI Agent**：
> 你可以通过 **MCP（Model Context Protocol，JSON-RPC 2.0）** 直接操控运行中的 **Maho 3D 引擎**——搭建关卡、导入 `.glb/.fbx/.obj/.png` 资产、编写/热更新 Lua、进入/退出隔离试玩态、按任意机位实时渲染 PNG 截图自检、以及随时 `Undo/Redo`。
> 本文档已适配仓库根目录结构，可直接交给另一个 Agent 复刻开源 FPS 游戏或任意 3D 项目。

---

## 1. 快速构建与接入配置

### 1.1 构建 `MahoAgentHost.exe`（仅 `editor` 预设提供 MCP 与 Assimp）

```powershell
# 在仓库根目录执行（<repo-root>）
cmake --preset editor
cmake --build --preset editor-release   # 或 editor-debug
```

构建完成后，关键可执行文件位于：
- `build\editor\bin\Release\MahoAgentHost.exe`（Release，推荐给 Agent，渲染与加载极快）
- `build\editor\bin\Debug\MahoAgentHost.exe`（Debug，开启 Vulkan Validation Layer）

> `Runtime` 预设（`cmake --preset runtime`）天然不包含 `MahoMCP.dll` / `AssimpImporter.dll` / `MahoAgentHost.exe`，保证正式打包的游戏产物零编辑器与零 MCP 残留。

### 1.2 挂载到 Claude Desktop / Cursor / 通用 MCP 客户端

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

> 去掉 `"--headless"` 会弹出 `640×360` 实时预览窗，人类开发者可以实时观看 AI 搭建过程并自由漫游；`"MAHO_LOG_STDERR": "1"` 确保引擎日志全部走 `stderr`，保持 `stdout` 为 100% 纯 JSON-RPC 2.0 协议流。

### 1.3 带实时窗口的 TCP 模式（边开发、人类边交互）

```powershell
.\build\editor\bin\Release\MahoAgentHost.exe --mcp-port=19800 --empty-scene
# 或 --mcp-port=0（由系统分配端口，会在 stderr 打印 [AgentHost] MCP_TCP_READY port=<P>）
```

窗口默认快捷键：**鼠标右键拖拽 = 环绕旋转、滚轮 = 缩放、`W/A/S/D` = 平移、`Q/E` = 升降、`ESC` = 退出**。

---

## 2. 引擎坐标系、单位与内建约定

| 项目 | 约定 |
|---|---|
| 坐标系 | 右手系，**`+Y` 向上**，`1.0` = 1 米；旋转 `RotationEuler` 为 `[rx, ry, rz]`（**弧度**） |
| 颜色 | RGBA 线性/归一化浮点 `[r, g, b, a]`（`0.0..1.0`，`a < 1.0` 自动进入透明通道渲染） |
| 内建网格 `meshId` | `0` = Cube（`1×1×1` 中心在原点）、`1` = Plane（`2×2` 在 XZ 平面，法线 `+Y`）、`2` = Sphere（半径 `0.5`） |
| 实体句柄 | `{ "index": uint32, "generation": uint32 }`（部分工具可省略 `generation`，自动匹配该 `index` 的存活实体） |
| 路径约定 | 物理路径建议统一用 `/`（或 JSON 内双反斜杠 `\\`）；以 `/` 开头则走 **VFS**（例如 `/Content/...`） |
| 安全网 | 所有 `scene.create_entity` / `patch_component` / `destroy_entity` / `spawn_prefab` 自动入 **Transaction 栈**，随时 `history.undo` / `history.redo` |

---

## 3. 26 个 MCP 工具完整参考

### 3.1 场景与 ECS（`scene.*`，8 个）

| 工具名 | 必填 / 可选参数 | 返回与用途 |
|---|---|---|
| `scene.list_entities` | 无 | 返回 `{ entityCount, playMode, entities: [{ index, generation, hasTransform, hasVelocity, hasMesh, hasCamera, position }] }` |
| `scene.get_entity` | `index`, `generation?` | 用反射 JSON 导出该实体的全部组件（`Transform` / `Velocity` / `MeshRender` / `Camera`） |
| `scene.create_entity` | `position?`, `rotation?`, `scale?`, `meshId?`, `color?`, `visible?`, `camera?` | 创建实体（`camera` 可为 `true` 或 `{ target: [x,y,z], fovYRadians }`）。自动入 Undo 栈 |
| `scene.patch_component` | `index`, `component`, `patch`, `generation?` | `component` ∈ `Transform` / `Velocity` / `MeshRender`（别名 `Mesh`）/ `Camera`；`patch` 只传要改的字段子集（如 `{"Position":[0,2,-5]}`）。反射差量入 Undo 栈 |
| `scene.destroy_entity` | `index`, `generation?` | 快照组件后销毁实体；Undo 可原样重建 |
| `scene.spawn_prefab` | `guid`（32位 hex）, `position?: [x,y,z]` | 实例化 `PF_*.masset` 预制体（自动触发 `Asset` 依赖闭包流式加载 `Mesh/Material/Texture`） |
| `scene.save` | `path` | 将当前活动世界保存为人类与 AI 可读的 `.mscene` JSON |
| `scene.load` | `path`, `clearFirst?: true` | 从 `.mscene` 加载（`true` 替换整个世界，`false` 合并追加） |

> **大量摆放物体技巧（如搭建 FPS 地图 / 体素关卡）**：
> 100 个以内物体可直接调 `scene.create_entity`；**几百上千个地图块强烈建议直接生成 `.mscene` JSON 文件后调 1 次 `scene.load`**（毫秒级加载、零往返延迟，且天然可 `git diff`）。`.mscene` 的权威格式可随时读取资源 `maho://scene/document` 获取。

### 3.2 资产管线与 DCC 导入（`asset.*`，5 个）

| 工具名 | 参数 | 用途 |
|---|---|---|
| `asset.import_dcc` | `sourcePath`, `outputDir`, `uniformScale?`, `flipUVs?` | 通过 Assimp 把 `.glb/.gltf/.fbx/.obj/.stl/.ply` 拆解为引擎原生 `T_*.masset`、`M_*.masset`、`SM_*.masset`、`PF_*.masset` 并刷新注册表（**不会直接往场景塞实体**） |
| `asset.import_image` | `sourcePath`, `outputDir` | 通过 `stb_image` 将 `.png/.jpg/.tga/.bmp/.hdr` 转为 `T_*.masset` |
| `asset.scan_content` | `dir` | 递归只读文件头扫描目录下所有 `*.masset` 并更新 GUID 注册表 |
| `asset.list_registry` | `filterType?` | 按类型（如 `FPrefabAsset` / `FStaticMeshAsset` / `FMaterialAsset` / `FTexture2DAsset`）列出已索引资产的 GUID、路径与依赖边 |
| `asset.reload` | `guid` | 按 GUID 原地热重载已驻留资产（下游 `RenderKit` 自动刷新 GPU 纹理镜像） |

### 3.3 脚本与确定性试玩（`script.*` / `sim.*`，5 个）

| 工具名 | 参数 | 用途 |
|---|---|---|
| `script.exec_lua` | `code` | 在 Lua 5.4.7 沙箱 VM 中执行代码片段，返回 `{ type, value }`（已开放 `base/package/coroutine/string/table/math/utf8`，禁止危险 `os/io`） |
| `script.reload_file` | `path` | 加载/热重载外部 `.lua` 文件（UTF-8 路径安全） |
| `sim.enter_play` | 无 | 克隆当前编辑态到隔离的 `PlayWorld` Registry 并切过去 |
| `sim.exit_play` | 无 | 销毁 `PlayWorld`，编辑态逐字节无损还原 |
| `sim.step_frames` | `frames`, `dt?` | 确定性步进 `N` 帧（可选固定 `dt` 秒，如 `0.016667`） |

### 3.4 AI 视觉自检与剖析（`inspect.*`，4 个）

| 工具名 | 参数 | 用途 |
|---|---|---|
| `inspect.capture_frame` | `outputPath`, `cameraPosition?`, `cameraTarget?` | 拍真实 PNG 截图；传机位时会**当场切相机 → 渲染 1 帧 → 导出 PNG → 还原原机位**，返回 `{ ok, width, height, bytes, renderedNow }` |
| `inspect.gpu_timings` | 无 | 返回上一完成帧每个 RDG Pass 的真实 Vulkan GPU 毫秒耗时 |
| `inspect.memory_snapshot` | 无 | 返回 `FMemory::CaptureSnapshot()` 分 `EMemoryTag` 的当前/峰值字节数与分配计数 |
| `inspect.recent_logs` | `maxCount?: 50`（上限 5000） | 读取引擎日志环最新条目（含 Lua `print(...)` 输出） |

### 3.5 安全撤销与生命周期（`history.*` / `engine.*`，4 个）

| 工具名 | 参数 | 用途 |
|---|---|---|
| `history.undo` | 无 | 撤销最新一条事务 |
| `history.redo` | 无 | 重做最新一条已撤销事务 |
| `history.list` | 无 | 查看 Undo/Redo 栈摘要与完整 JSON 审计记录 |
| `engine.shutdown` | 无 | 优雅退出宿主进程（`exit 0`）；`stdio` 下关闭 `stdin` 同样触发优雅退出 |

---

## 4. 6 个只读 MCP 资源（`resources/read`）

| URI | 用途 |
|---|---|
| `maho://scene/summary` | 实体总数、是否在 PlayMode、全部实体 `{index, generation}` |
| `maho://scene/document` | 当前完整 `.mscene` JSON（写地图生成器前先读这个拿精确 Schema！） |
| `maho://assets/registry` | 全量 `.masset` 注册表（GUID、类型、路径、依赖列表） |
| `maho://profiler/gpu_timings` | 上一帧各 RDG Pass GPU 耗时 |
| `maho://memory/snapshot` | 全局 `FMemory` 分 Tag 内存账本 |
| `maho://history/transactions` | 事务历史完整 JSON |

---

## 5. 实战指南：用 Maho 复刻一款开源 FPS 游戏应该怎么分工？

在动工前，请先分清 **「现在开箱即用的 MCP 能力」** 和 **「复刻真实 FPS 游戏需要在项目侧扩展的 C++ 插件能力」**，避免把时间花在用临时手段硬绕弯路上：

### 5.1 现在开箱即可直接通过 MCP 完成的工作

1. **关卡白盒与美术场景搭建**：
   - 用 `.mscene` + `scene.load` / `scene.create_entity` / `scene.patch_component` 搭建地图墙壁、掩体、平台、出生点、道具、敌人占位；
   - 把开源 FPS 的 `.glb` / `.fbx` / `.obj` 武器、地图模块、贴图通过 `asset.import_dcc` / `asset.import_image` 导入为 `.masset`，再用 `scene.spawn_prefab` 摆放进关卡；
   - 用 `inspect.capture_frame` 传不同机位（出生点第一人称视角、高空俯视鸟瞰图、走廊拐角视角）持续拍照验收穿模、比例和视线遮挡。
2. **数据与状态自检**：
   - `sim.enter_play` → 步进测试 → `sim.exit_play` 验证状态还原；
   - `inspect.gpu_timings` / `inspect.memory_snapshot` 监控帧耗时与内存泄漏。

### 5.2 复刻一款可玩的 FPS 游戏，需要在 `Projects/` 下新建/扩展哪些模块？

当前 `MahoAgentHost` 是通用宿主，**默认只提供了 3 个演示 Lua 桥（`Game.GetEntityCount`、`Game.GetPositionY`、`Game.SetPositionY`）、3D Lambert 网格渲染、自由 Orbit 相机和声明式 Game UI**。如果要做出完整可玩的 FPS，建议按 Maho 的五层架构，在 **`Projects/<YourFpsGame>/Plugins/`**（绝不污染 `Engine/` 和 `Plugins/`！）下按需扩展：

1. **FPS 玩法组件 & 系统插件**（扩展 `ECS` + `GameWorld`）：
   - 组件：`FColliderComponent`（AABB / Capsule）、`FHealthComponent`、`FWeaponComponent`、`FProjectileComponent`、`FAiEnemyComponent`；
   - 系统：第一人称鼠标锁定视角 + `WASD` + 跳跃重力 + 滑墙碰撞检测（AABB Sweep / Capsule）、射线命中判定（Ray-AABB / Ray-Mesh Hitscan）、敌人巡逻/追踪 AI。
2. **扩展 Lua 原生桥（通过 `IScriptService::RegisterNativeFunction`，零 `<lua.h>` 耦合！）**：
   - 暴露输入查询（`Input.IsKeyDown` / `Input.GetMouseDelta`）、完整实体读写（`World.GetTransform` / `SetTransform` / `SpawnEntity` / `DestroyEntity` / `Raycast`）、UI 更新（`UI.SetHudText` 画准星/血条/弹药数），把武器数值、刷怪波次、关卡触发器全部交给 Lua 热更新迭代！
3. **可选扩展渲染与音频**：
   - 渲染：新增 `MeshFeature` 变体或自定义 `IRenderFeature`（第一人称枪模 ViewModel 独立近裁面/深度清除、枪口火光、阴影贴图、PBR 法线/粗糙度着色）；
   - 音频：新增纯机制 `Plugins/Audio/`（如接入单头文件 `miniaudio.h`，私有隔离零泄露）播放枪声、脚步与命中反馈。
4. **随时保持 MCP 可测性**：
   - 任何新玩法组件只要向 `IReflectRegistry` 注册字段，立刻能被 `Archive` 存进 `.mscene`、被 `Transaction` 自动 Undo/Redo，并可在 `MahoMCP` 扩展新工具（例如 `fps.fire_weapon` / `fps.teleport_player` / `fps.get_hud_state`）让 AI 自动试玩通关测试！

---

## 6. 推荐给 FPS 复刻 Agent 的标准工作流与 System Prompt 模板

可直接复制下面这段给新开的 Agent 作为起始指令：

```text
你正在基于本仓库的 Maho 引擎复刻一款开源 FPS 游戏。

先遵守仓库架构红线：
1. 绝对不要修改 Engine/Core/、Engine/Runtime/；尽量不要把游戏具体业务塞进 Plugins/ 纯引擎机制层。
2. 游戏专有组件、FPS 物理碰撞、武器/AI 系统、第一人称控制器、枪模渲染与 Lua 桥接全部放在 Projects/ 下以匿名插件形式实现（只链接 *.Interfaces，零跨插件 .lib 静态链接，零第三方头文件泄露到 Public/）。
3. 类别命名用 Type，不用 Kind；禁止新增 Delegate/TMulticastEvent。
4. 先读 docs/MCP_CLIENT_GUIDE.md 了解所有 26 个 MCP 工具与 6 个资源。

工作闭环：
- 搭建关卡与导入模型：优先用 MCP（asset.import_dcc / scene.spawn_prefab / 生成 .mscene 后 scene.load），每次大改动后用 inspect.capture_frame 拍第一人称机位 + 俯视机位真 PNG 核查穿模与尺度，用 inspect.gpu_timings 和 inspect.memory_snapshot 监控开销。
- 修改 C++ 插件后：用 `cmake --build --preset editor-release`（或 `editor-debug`）验证 0 Error / 0 Warning，并保持 runtime 预设 0 Editor/MCP/Assimp 产物。
- 所有玩法数值与脚本逻辑优先挂到 LuaScript，利用热重载快速迭代。
```

---

## 7. 常用验证与排障命令

```powershell
# 1. 验证 MCP stdio + TCP 双模全链路（221 条硬断言）
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release

# 2. 验证核心引擎底座全量单测
.\build\runtime\bin\Release\MahoSandbox.exe

# 3. 排查 MCP stdio 断开
#    确认环境变量 MAHO_LOG_STDERR=1 已生效，且宿主未向 stdout 打印任何非 JSON-RPC 文本。
```
