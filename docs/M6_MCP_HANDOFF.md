# M6 — AI-Native MCP 路线：M1 / M2 / M3 交付总账

> **范围**：M6 的 **M1**（砍重型 ImGui 编辑器壳 + 瘦身 Game UI + `ReadbackTexture` 截图 + `.mscene` 场景序列化 + PlayMode）
> / **M2**（内置标准 MCP 服务端 `MahoMCP.dll`：25 工具 / 6 资源 / 3 传输 / 帧安全点 / 自动 Transaction）
> / **M3**（双模 `MahoAgentHost.exe`：`--mcp-stdio` 零 `stdout` 污染 + `--mcp-port=N` 实时预览窗 + `--empty-scene`
> + 自由漫游相机；`engine.shutdown` 使工具数到 26；`inspect.capture_frame` 任意机位**当场重绘一帧**；
> `stdio` EOF 自动退出；外部真进程 MCP 客户端实战验收脚本 `Scripts/McpClientSmokeTest.ps1`）。
> **执行文档**：[M6_M1_LEAN_CAPTURE_SCENE_PLAN.md](M6_M1_LEAN_CAPTURE_SCENE_PLAN.md)、
> [M6_M2_MCP_SERVER_PLAN.md](M6_M2_MCP_SERVER_PLAN.md)、[M6_M3_AGENT_HOST_PLAN.md](M6_M3_AGENT_HOST_PLAN.md)。
> **结论**：全 5 矩阵 **0 Error / 0 Warning**；全部可执行文件 **0 Failures / 0 Validation Error / 0 Validation Warning**；
> `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 与基线 **0 差异**；`build/runtime/bin` **0 个**
> `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*`；PE 导入表**无跨插件 `.lib` 导入**；
> `Scripts/McpClientSmokeTest.ps1` 在 **Debug 与 Release** 两档、**stdio 管道与 TCP 窗口**两条链路上全绿。
>
> 结构：**§1–§8 = M1**，**§9 = M2**，**§10 = M3**（本页末），**§11 = M1–M3 收官总览与路线终态**。

---

## 1. 一句话总结这一阶段做了什么

Maho 从此**没有重型编辑器壳**了：`EditorCore` / `EditorViewport` / `EditorInspector` / `EditorConsole` /
`EditorPlugins` 五个面板插件与 `Samples/EditorApp` 被物理删除，`UIFeature` 瘦成**单上下文 Game UI 渲染器**，
`RenderKit` 瘦成 **2-RT 管线**；同时补上了「Agent 能自己看见画面、能存盘、能试玩」这三件前置能力：

| 能力 | 对外契约 | 落点 |
|---|---|---|
| **AI 的眼睛** | `IRHI::ReadbackTexture` → `RenderKit::CaptureFrameToRgba8` / `CaptureFrameToPng` | `Plugins/RHI`、`Projects/DefaultGame/Plugins/RenderKit` |
| **场景是文件** | `IGameWorld::SaveSceneToString/LoadSceneFromString/SaveSceneFile/LoadSceneFile` | `Projects/DefaultGame/Plugins/GameWorld` + `Reflect`/`Archive` |
| **试玩不留痕** | `IGameWorld::EnterPlayMode/ExitPlayMode/IsInPlayMode` | 同上（多 `IECSRegistry`） |
| **轻量宿主** | `Samples/AgentHost` → `MahoAgentHost.exe`（仅 editor 预设） | `Samples/AgentHost` |

---

## 2. 删除与瘦身

### 2.1 物理删除（`Test-Path == False`）

```
Projects/DefaultGame/Plugins/Editor/EditorCore
Projects/DefaultGame/Plugins/Editor/EditorViewport
Projects/DefaultGame/Plugins/Editor/EditorInspector
Projects/DefaultGame/Plugins/Editor/EditorConsole
Projects/DefaultGame/Plugins/Editor/EditorPlugins
Samples/EditorApp
```

`Projects/DefaultGame/Plugins/Editor/` 现在只剩 `AssimpImporter/` + `CMakeLists.txt`（M2 将在该文件里追加 `MahoMCP`）。
根 `CMakeLists.txt` 的 `add_subdirectory(Samples/EditorApp)` 已改为 `add_subdirectory(Samples/AgentHost)`。
`Scripts/DragResizeStress.ps1` 默认目标改为 `build\editor\bin\Debug\MahoAgentHost.exe`，
`Scripts/RunRegressionMatrix.ps1` 的 6 条 editor 行改为 `MahoAgentHost.exe` + M1 的开关组合。

### 2.2 `Plugins/UI/Public/UI/IUI.h`（562 → ~430 行）

**删掉的重型编辑器专用类型 / 接口**

| 删除项 | 原因 |
|---|---|
| `EUIDockZoneType`、`FUIViewDesc::{DockZone,bNoMove,bNoCollapse,bLockDocked}` | 没有 DockSpace 了 |
| `EUIInputOwnerType`、`FUIForwardedGameInput` | 没有第二个 ImGuiContext，无需转发视口局部输入 |
| `KUIMainMenuViewId`、`EUIEventType::MenuAction` | 没有 MainMenuBar |
| `IUIFeatureService::{SetDockspaceEnabled,IsDockspaceEnabled,SetMainMenuItems,SetEditorHostEnabled,IsEditorHostEnabled,GetInputOwner,ForwardGameInputFromEditor,SetViewportScreenRect,GetViewportScreenRect}` | 全部属于编辑器壳 |

**保留的干净契约**：`FUINode` / `FUIBuilder`（全部 16 种声明式控件）/ `FUIViewDesc` / `FUIViewSnapshot` /
`FUIEvent`（含 `ViewportResized` 的 `Width/Height/PosX/PosY/bHovered`）/ `EUIOwnership` /
`EUIWidgetType` / `EUIThemeType` / `IUIService` / `IUIFeatureService`（只剩 `SetRenderScope`/`GetRenderScope`/
`SetTheme`/`GetTheme`/`WantCaptureMouse`/`WantCaptureKeyboard`）。

### 2.3 `UIFeature`（2203 → ~1100 行，单上下文）

- **一个** `ImGuiContext`（`GameContext`），Docking 永远关闭（`IO.ConfigFlags &= ~ImGuiConfigFlags_DockingEnable`）；
- 删掉 `EditorContext` / `BuildEditorDockSpace` / `BuildMainMenuBar` / `ApplyForwardedInput` /
  `EditorInputCursor` / `FUIStreamEditor` / 视口矩形发布 / `ImGuiWindowClass` 锁定；
- 保留：完整 Game UI 翻译（16 种控件 + `InputText` 编辑缓冲 + `ViewportResized` 事件回传）、
  主题（`EUIThemeType`，在 `NewFrame` 之前应用到唯一上下文）、`##SceneBackground` 全屏 3D 采样底、
  `FUIRenderer` 的纯 `IRHI` 回放；
- `FUIRenderer` 从「每 slot × 2 stream」简化为「每 slot × 1 buffer 对」；
- 渲染路径：`UIFeature.DrawUI`（读 `Scene3DColor` → 写 `GameCompositeColor`）→ `RDG.SetPresentSource(GameComposite)`。

### 2.4 `RenderKit`（1103 → ~1050 行，2-RT）

- 三个 RT：`Scene3DColor` / `Scene3DDepth` / `GameCompositeColor`（删掉 `EditorCanvasColor`）；
- 删掉 `SetViewportRenderMode` / `IsViewportRenderMode` / `GetViewportExtent` / `GetViewportColorTexture` /
  `GetEditorCanvasTexture` / `GetCanvasColorTargetName` 与 `Render.ViewportClearPass` 分支；
- 新增 `CaptureFrameToRgba8` / `CaptureFrameToPng`（见 §3）。

---

## 3. AI 的眼睛：`ReadbackTexture` + `CaptureFrameToPng`

### 3.1 `IRHI::ReadbackTexture`（Desktop 1.3 + Mobile 1.1，0 Validation）

```cpp
virtual bool ReadbackTexture(FRHITextureHandle Texture,
                             std::uint32_t& OutWidth, std::uint32_t& OutHeight,
                             std::vector<std::byte>& OutRgba8,
                             ERHITextureState CurrentState = ERHITextureState::TransferSrc) = 0;
```

实现要点（`FVulkanResourceManager::ReadbackTexture`，在 RHI 专属线程 `Server.Invoke` 上同步执行）：

1. 校验句柄 / 非空尺寸 / 格式（只接受 4 字节颜色格式）/ **usage 必须含 `TransferSrc`**；
2. `Context->WaitDeviceIdle()` —— 调用方可能持有刚提交、尚未等待的帧；
3. 建 `GpuToCpu` staging buffer（`Width*Height*4`，`VK_BUFFER_USAGE_TRANSFER_DST_BIT`，persistent map）；
4. 一次性命令缓冲：`CurrentState -> TransferSrc`（**已在该布局时跳过**，避免非法重复转换）→
   `vkCmdCopyImageToBuffer`（整张 mip 0，tightly packed）→ `TransferSrc -> CurrentState`（恢复原布局）；
5. 提交 + `vkWaitForFences`，`vmaInvalidateAllocation`，拷出；
6. `B8G8R8A8_*` 就地做 `BGRA → RGBA` 交换（`R8G8B8A8_*` 原样）。

> **为什么不会破坏状态追踪**：`Render.PresentPass` 本来就把最终呈现源留在 `TransferSrc`，默认参数正是它；
> 若调用方传入别的状态，函数会在拷贝后**恢复**该状态，因此下一次该图自己的 barrier 仍然匹配。

### 3.2 `RenderKit::CaptureFrameToRgba8 / CaptureFrameToPng`

- 抓靶规则与 present 一致：该 slot 有 `GameCompositeColor` 就抓它，否则抓 `Scene3DColor`（无 UI 的进程照样能截图）；
- PNG 编码走 `IStandardAssetCodecs::EncodePngBytes`（`stb_image_write`），**路径规则与资产层一致**：
  首字符 `'/'` 走 `IVirtualFileSystem::WriteFile`，否则按物理路径写（父目录按需创建）；
- UTF-8 路径转换带 `try/catch` 回退（`std::filesystem::path(u8string)` 遇到非 UTF-8 的 argv 路径会抛
  `system_error`；回退到窄字符构造），因此 `.../<非ASCII目录>/...` 与命令行传入的路径都能写。

### 3.3 实测数据（`--test-capture`，640×360）

| 配置 | 颜色数 | 非黑像素 | 非背景像素 | 结论 |
|---|---|---|---|---|
| editor Debug Desktop | 1691 | 230400 | 18368 | 真画面，非全黑/非纯色 |
| editor Debug Mobile | 1691 | 230400 | 18377 | 同上 |
| editor Release Desktop | 1693 | 230400 | 18369 | 同上 |
| editor Release Mobile | 1694 | 230400 | 18380 | 同上 |
| editor Debug Headless Desktop | 1691 | 230400 | 18381 | 同上 |
| editor Release Headless Mobile | 1676 | 230400 | 18339 | 同上 |

硬断言全部通过：`DecodeImageBytes` 解回尺寸 **=** `RenderExtent`；`DistinctColors > 100`；`MaxLuminance > 16`；
`NonBackgroundPixels > 1000`；VFS `"/Saved/AgentHostTest/AgentHostCaptureVfs.png"` 分支同样出文件。

---

## 4. `.mscene` 场景序列化 + PlayMode

### 4.1 格式（`GameWorld/Public/GameWorld/IGameWorld.h`）

```cpp
enum class ESceneComponentMask : std::uint32_t { None, Transform, Velocity, Mesh, Camera, All };

struct FSceneEntityRecord {          // 一个实体 = 掩码 + 四个组件载荷
    std::uint32_t        ComponentMask = 0;
    FTransformComponent  Transform{};
    FVelocityComponent   Velocity{};
    FMeshRenderComponent Mesh{};
    FCameraComponent     Camera{};
};

struct FSceneDocument {              // 整份文档
    std::uint32_t                   SchemaVersion = 1;
    std::string                     Name;
    std::vector<FSceneEntityRecord> Entities;
};
```

两份类型都注册进 `Reflect`，文档由 `IArchiveService` 的 JSON 后端写出，所以 `.mscene` 是
**人类可读、可 diff、Agent 可写**的文本（`"$type": "FSceneDocument"` / `"$version"` / 2 空格缩进）。

### 4.2 `FMeshRenderComponent` 的持久身份

`Components/StandardComponents.h` 增补两个 `FAssetGuid`（各 16 字节，`static_assert` 仍是 `trivially copyable`）：

- `MeshAssetGuid` —— 静态网格资产身份（`{}` = 内置 Cube/Plane/Sphere）；
- `AlbedoAssetGuid` —— 反照率贴图身份。

`AlbedoTexture`（`FRHITextureHandle`）在反射表里标 `bTransient = true`：**设备句柄永不进文件**，
存档靠 guid，读档时 `ApplyRecordAssets` 通过 `Asset + RenderKit` 重新解析 GPU 句柄。
`SpawnPrefab` / `SpawnPrefabByGuid` 现在同时写入这两个 guid。

### 4.3 API 语义

| 方法 | 语义 |
|---|---|
| `SaveSceneToString(std::string&)` | 遍历活动容器（**空 archetype 也包含**，所以零组件实体不会漏），逐实体按掩码写记录，`SerializeJson` 出文档 |
| `LoadSceneFromString(Json, bClearFirst=true)` | `DeserializeJson` → 幂等注册 4 组件 → 按 `Transform,Velocity,Mesh,Camera` **固定顺序**建实体（同掩码必落同一 archetype）→ 解析 GPU 句柄 |
| `SaveSceneFile(path)` / `LoadSceneFile(path)` | 首字符 `'/'` 走 VFS，否则物理路径（父目录按需创建） |
| `EnterPlayMode()` | 建独立 `"PlayWorld"` registry，克隆活动容器全部实体与组件载荷，切换活动 registry；重复调用幂等 |
| `ExitPlayMode()` | 销毁 `"PlayWorld"`，切回**进入时捕获的**那个 registry；不在试玩态返回 `false` |
| `IsInPlayMode()` | 活动容器是否为 `"PlayWorld"` |

> **实体句柄不跨 registry 保留**（设计如此）：一个 registry 的 `{Index,Generation}` 在另一个里没有意义，
> 克隆的是**组件载荷**，因此试玩能随意 spawn/destroy 而不影响编辑态。

### 4.4 实测（`MahoSandbox::TestSceneSerializationAndPlayMode`，全 5 矩阵）

1. 4 实体（相机 / 全组件 / 仅 Transform / 零组件）→ `SaveSceneToString` → 文档含 `MeshAssetGuid`、
   **不含** `AlbedoTexture`，`ComponentMask` 存在，`$type` 正确；
2. 物理路径 + VFS 路径各写一次；**清空 → 读盘 → 再存 == 第一次的字节**（逐字节相同，最强断言）；
3. `bClearFirst=false` 为合并（实体数翻倍）；
4. `EnterPlayMode` → 2 个 registry、克隆实体数相等、重复调用幂等 → 改坐标 + 建 4 个 + 销毁 1 个 →
   `ExitPlayMode` → 1 个 registry、活动容器回到默认、**再存的 `.mscene` 与试玩前逐字节相同**。

---

## 5. 新宿主：`Samples/AgentHost`（`MahoAgentHost.exe`）

- 仅 `MAHO_TARGET_TYPE == Editor` 构建（`return()` 早退），因此 runtime 目录里**永远没有** `*AgentHost*`；
- `Config/AgentHost.ini`：`r.FramesInFlight=3` / `r.VSync=1` / `640x360` / `"Maho Agent Host"`；
- 22 个匿名插件**乱序** `InstallBatch`（Reflect/Archive/VFS/LuaScript/Script/AssimpImporter/UIFeature/UI/
  MeshFeature/RenderKit/StandardAssets/Asset/Render/RHI/SceneMirror/GameWorld/ECS/Platform/Log/Config/Name/Paths）；
- 场景：相机 + 棋盘地面 + 48 个旋转物体；HUD 是声明式视图（`Game.Hud`，零 ImGui 调用）；
- Lua：`Saved/AgentHostTest/<non-ascii>/behavior_actor.lua`，三个 C++ 桥函数（`Game.GetEntityCount` /
  `GetPositionY` / `SetPositionY`），每帧 `Actor:OnUpdate(dt)`；
- 开关：`--test-assets` / `--test-capture` / `--test-scene` / `--test-playmode` / `--test-hotreload` /
  `--test-resize` / `--dump-trace=<path>` / `--headless` / `--feature-level=desktop|mobile|highend` / `--frames=N`。

### 5.1 trace 顺序断言（防回归）

导出 Chrome Trace 后流式扫描 `"name":"..."`（**零分配、零异常**），用状态机断言：
**每一条 `UIFeature.DrawUI` 之前必须出现过 `MeshFeature.DrawMeshes`**。
`--test-hotreload` 期间 `MeshFeature` 被卸载 5 帧，此时 UI 会在没有 3D pass 的帧上合成（这是设计），
因此该场景下断言改为 `Violations == (UiSpans - MeshSpans)` —— **任何一条“乱序”都不被允许**，
“少一条 3D pass”必须与卸载帧数严格对上。

---

## 6. 全量验收实测（2026-12-02，本机）

### 6.1 全 5 矩阵编译（只用 `cmake --preset runtime|editor`）

| 矩阵 | 结果 |
|---|---|
| `runtime` / Debug | 0 error / 0 warning |
| `runtime` / Release | 0 error / 0 warning |
| `runtime` / Shipping | 0 error / 0 warning |
| `editor` / Debug | 0 error / 0 warning |
| `editor` / Release | 0 error / 0 warning |

### 6.2 可执行文件

| 可执行文件 | 配置 | checks | failures | validation E/W |
|---|---|---|---|---|
| `MahoSandbox` | runtime Debug | 1471 | 0 | — |
| `MahoSandbox` | runtime Release | 1471 | 0 | — |
| `MahoSandbox` | runtime Shipping | 1470 | 0 | — |
| `MahoSandbox` | editor Debug | 1471 | 0 | — |
| `MahoSandbox` | editor Release | 1471 | 0 | — |
| `MahoAgentHost` | editor Debug Desktop（窗口） | 171 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Debug Mobile（窗口） | 171 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Debug Desktop（headless） | 163 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Debug Mobile（headless） | 163 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Release Desktop（窗口） | 171 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Release Mobile（窗口） | 171 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Release Desktop（headless + trace） | 178 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Release Mobile（headless） | 163 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Debug `--frames=30`（无开关） | 84 | 0 | 0 / 0 |
| `MahoAgentHost` | editor Release `--headless --frames=30` | 82 | 0 | 0 / 0 |
| `MahoScene3DDemo` | runtime Debug Desktop | 147 | 0 | 0 / 0 |
| `MahoScene3DDemo` | runtime Debug Mobile | 147 | 0 | 0 / 0 |
| `MahoScene3DDemo` | runtime Shipping Desktop | 146 | 0 | 0 / 0 |
| `MahoRHIDemo` | runtime Debug Desktop | 60 | 0 | 0 / 0 |
| `MahoRHIDemo` | runtime Debug Mobile | 59 | 0 | 0 / 0 |
| `MahoWindowDemo` | runtime Debug | 26 | 0 | — |

### 6.3 红线

| 检查 | 结果 |
|---|---|
| `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 vs `build/redline_b3_after.sha256` | 45/45 存在，**0 差异** |
| `build/runtime/bin` 下 `*Editor*` / `*Assimp*` / `*AgentHost*` | **0 个**（只有 4 个 runtime exe × 3 档 + 插件 DLL） |
| PE 导入表（25 个插件 DLL，`dumpbin /DEPENDENTS`） | **无任何插件导入另一个插件**；`MahoAgentHost.exe` 只导入 `MahoRuntime.dll` + `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `Projects/DefaultGame/Plugins/Editor/` | 只剩 `AssimpImporter/` |
| 临时 PNG / `.mscene` / trace / 构建日志 | 已清理（`Saved/AgentHostTest` 由宿主自己在退出时删除并断言不存在） |

---

## 7. 踩过的坑（写给下一个人）

1. **UTF-8 路径 × `std::filesystem::path`**：`path(std::string)` 按进程 ANSI 代码页解码，`.../<非ASCII目录>/...`
   会变成 mojibake，于是「刚写的文件 `exists()` 为 false」。反过来 `path(u8string)` 对**非 UTF-8** 的
   argv 路径会抛 `system_error`（表现为 `Maho CRASH (exception e06d7363)`）。
   **正确写法**：先试 `u8string`，`catch` 后回退窄字符构造。`GameWorld` / `RenderKit` / `AgentHost` 三处都已按此实现。
2. **`bTransient` 是序列化的唯一开关**：`AlbedoTexture` 一旦忘了标 `bTransient`，`.mscene` 会把设备句柄
   写进文件（跨进程无意义，且会让 `trivially copyable` 的组件看起来“可序列化”）。
3. **试玩必须克隆载荷、不克隆句柄**：两个 `IECSRegistry` 的句柄空间互不相干，按句柄拷贝会得到一堆
   “看起来有效其实指错实体”的组件。
4. **trace 顺序断言不能只查名字**：所有节点名都齐全时，UI 早于 3D 依然会“正常”出一个全清屏的合成结果。
5. **热插拔会合法地制造“没有 3D pass 的帧”**：顺序断言必须把这种帧与真正的乱序区分开（见 §5.1）。

---

## 8. 下一步（M2 预留）

- `Projects/DefaultGame/Plugins/Editor/CMakeLists.txt` 里追加 `MahoMCP`（`TYPE Editor`）；
- 现有的三件武器已经就位：`CaptureFrameToPng` 给 Agent 画面，`.mscene` 给 Agent 场景读写，
  `EnterPlayMode/ExitPlayMode` 给 Agent 安全试错。

> **M2 已交付**（2026-12-02）：上面三条全部落地，并追加了标准 MCP 协议层、25 个工具 / 6 个资源、
> 3 种传输与真 TCP 端到端验收 —— 见下面的 **§9**。

---

# M6-M2 交付总账：内置标准 MCP 服务端 `MahoMCP.dll`

> **范围**：M6 的 **M2**（`Projects/DefaultGame/Plugins/Editor/MahoMCP/`，`MahoMCP.dll`，`TYPE Editor`）。
> **执行文档**：[M6_M2_MCP_SERVER_PLAN.md](M6_M2_MCP_SERVER_PLAN.md)。
> **结论**：全 5 矩阵 **0 Error / 0 Warning**；全部可执行文件 **0 Failures / 0 Validation Error /
> 0 Validation Warning**；`Engine/Core` + `Engine/Runtime` 45 文件 SHA256 **0 差异**；
> `build/runtime/bin` **0 个** `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*`；
> `dumpbin /DEPENDENTS MahoMCP.dll` = **`WS2_32.dll + MahoCore.dll + KERNEL32.dll + CRT`**。

## 9.1 一句话总结

引擎自己成了一个**标准 MCP（Model Context Protocol，JSON-RPC 2.0）服务端**：agent 通过 `stdio` 或
`127.0.0.1` TCP 发标准 JSON-RPC，`PumpRequests()` 在主循环**帧安全点**执行工具，于是它可以在**同一帧边界**
内创建实体、改字段、存/读 `.mscene`、执行 Lua、进出试玩、读回**真正呈现的那一帧**，并把每一次场景写入
记进 `Transaction` —— 一条 `history.undo` 就能完整回滚。

## 9.2 新增文件（全部在 `Projects/DefaultGame/Plugins/Editor/MahoMCP/`）

| 文件 | 职责 |
|---|---|
| `CMakeLists.txt` | `maho_add_plugin(NAME MahoMCP TYPE Editor ...)`；全部依赖都是 header-only `*.Interfaces`；`ws2_32` 仅 Windows PRIVATE |
| `Public/MahoMCP/IMCP.h` | `EMCPTransportType` / `FMCPFrameControl` / `IMCPService` / `GetMCPService()`。**零 `<Windows.h>`、零 `<winsock2.h>`、零三方、零 `Delegate`、零 `Kind`**；只 include `<Core/Module/ServiceRegistry.h>` + 标准库 |
| `Private/MiniJson.h` | 手写 RFC-8259 DOM：严格解析（尾随字节 / 孤立代理 / 深度 64 / 重复键全部拒绝）+ 转义序列化（`%.17g`、非有限值 → `null`） |
| `Private/McpTransport.h` | `stdio` 换行 JSON-RPC + `127.0.0.1` Winsock2 服务端（`Port==0` 自动端口）；`Stop()` 先 `shutdown()` 再 join，循环一律 5–10 ms 超时 |
| `Private/McpTools.h` | 25 个工具 + 6 个资源 + 描述符（完整 JSON Schema）+ `Transaction` 包装 |
| `Private/MahoMCPModule.cpp` | 协议分发（`initialize` / `notifications/initialized` / `ping` / `tools/list` / `tools/call` / `resources/list` / `resources/read`）、错误码、`PumpRequests()` 帧安全点、`ProcessJsonRpc()` |

修改：`Projects/DefaultGame/Plugins/Editor/CMakeLists.txt`（追加 `add_subdirectory(MahoMCP)`）、
`Samples/AgentHost/{CMakeLists.txt,Private/Main.cpp}`（`Transaction` / `FileWatch` / `MahoMCP` 三插件 + `--test-mcp`）、
`Scripts/RunRegressionMatrix.ps1`（4 条 editor 行加 `--test-mcp`，帧预算 40 → 220）。

## 9.3 协议方法（标准 MCP，JSON-RPC 2.0）

| 方法 | 结果 |
|---|---|
| `initialize` | `protocolVersion: "2024-11-05"`、`capabilities: { tools: {}, resources: {} }`、`serverInfo: { name: "Maho-MCP", version: "1.0.0" }`、`instructions` |
| `notifications/initialized` | notification（无 id）→ **不回包** |
| `ping` | `{}` |
| `tools/list` | 25 个 `{ name, description, inputSchema }`（**完整 JSON Schema**） |
| `tools/call` | `{ content: [{ type: "text", text: "<payload JSON>" }], isError: bool }` |
| `resources/list` | 6 个 `{ uri, name, description, mimeType }` |
| `resources/read` | `{ contents: [{ uri, mimeType, text }] }` |
| `resources/templates/list` | `{ resourceTemplates: [] }` |

错误码（实测）：`-32700` 解析失败 / `-32601` 方法不存在 / `-32602` 参数非法（含未知工具、未知组件名）/
`-32002` 资源不存在。**每一个错误之后服务器仍然正常应答 `ping`**。

## 9.4 5 组工具（25 个）

> M2 的原始清单。**M3 追加了第 6 组 `engine.*`（`engine.shutdown`）→ 26 个工具**，并把
> `inspect.capture_frame` 升级为"任意机位当场重绘一帧"；差异见 §10.1 / §10.3。

| 工具 | 参数 | 行为 |
|---|---|---|
| `scene.list_entities` | — | `{entityCount, playMode, entities:[{index,generation,hasTransform,hasVelocity,hasMesh,hasCamera,position}]}` |
| `scene.get_entity` | `index`, `generation?` | 用 `Archive::SerializeRaw(..., Json)` 导出该实体**全部拥有的组件** |
| `scene.create_entity` | `position? rotation? scale? meshId? color? visible? camera?` | 建实体 + **`Transaction` 记录**（Undo 销毁 / Redo 用同一 payload 重建） |
| `scene.patch_component` | `index, generation?, component, patch` | `Archive` 二进制 Before → `DeserializeJson(patch)` → 二进制 After → `RecordReflectedChangeRaw`（**逐字段 Undo/Redo**） |
| `scene.destroy_entity` | `index, generation?` | 先把四个组件的载荷快照进 `Transaction`，再销毁（Undo 可还原） |
| `scene.spawn_prefab` | `guid, position?` | 未驻留则 `RequestLoadAsync` + `WaitForAll`，再 `SpawnPrefabByGuid`；整体一条 `Transaction` |
| `scene.save` / `scene.load` | `path` (`clearFirst?`) | `SaveSceneFile` / `LoadSceneFile`（首字符 `'/'` 走 VFS） |
| `asset.import_dcc` | `sourcePath, outputDir, uniformScale?, flipUVs?` | `AssimpImporter->ImportModelToContent` → guid / 文件表 |
| `asset.import_image` | `sourcePath, outputDir` | `ImportImageToContent` |
| `asset.scan_content` | `dir` | `Asset->ScanContentRoot` |
| `asset.list_registry` | `filterType?` | `Asset->ListRegistryEntries` |
| `asset.reload` | `guid` | `ResolveGuidHandle` → `ReloadAssetAsync` |
| `script.exec_lua` | `code` | `Script->ExecuteString` → `{succeeded, type, value, error}` |
| `script.reload_file` | `path` | `Script->ExecuteFile` |
| `sim.enter_play` / `sim.exit_play` | — | `EnterPlayMode` / `ExitPlayMode` + 实体数 |
| `sim.step_frames` | `frames, dt?` | 写 `FMCPFrameControl::{PendingStepFrames, FixedStepDt}` |
| `inspect.capture_frame` | `outputPath, cameraPosition?, cameraTarget?` | 可选摆主相机 → `CaptureFrameToPng(LastRenderedSlot, path)` → **回读 PNG IHDR** 报 `{path,width,height,bytes,slot}` |
| `inspect.gpu_timings` | — | `Render->GetLastFrameGpuTimings` → `{available, passCount, totalMs, passes[]}` |
| `inspect.memory_snapshot` | — | `FMemory::CaptureSnapshot()` → `{tags:[{tag,currentBytes,peakBytes,allocCount,freeCount}], totals}` |
| `inspect.recent_logs` | `maxCount?` (默认 50) | `ILog::CopyRecentEntries` 尾部 `{sequence,level,timestamp,category,message}` |
| `history.undo` / `history.redo` | — | `Transaction->Undo/Redo` + 栈状态 |
| `history.list` | — | 两个栈 + `ExportHistoryJson()`（解析成对象嵌入） |

## 9.5 6 个只读资源

`maho://scene/summary` · `maho://scene/document` · `maho://assets/registry` ·
`maho://profiler/gpu_timings` · `maho://memory/snapshot` · `maho://history/transactions`

## 9.6 三种传输与「帧安全点」

```
transport thread  ──push(line)──▶  FRequestQueue (mutex + deque)  ◀──drain──  PumpRequests()
                                                                              （帧线程，Tasks->Wait 之后）
```

- **`stdio`**：`StartStdio()`；管道用 `PeekNamedPipe` + 5 ms 事件等待（不阻塞），控制台回退到
  阻塞 `ReadFile` + `CancelSynchronousIo`；stdout **只写协议帧**（日志级别自动抬到 `Error`）。
- **TCP**：`StartTcp(Port)`，`Port == 0` → `getsockname` 报真实端口；`127.0.0.1` 严格回环；
  每连接一个线程，`select` 5 ms 超时轮询；`Stop()` 先 `shutdown(SD_BOTH)` 唤醒再 join。
- **同进程**：`ProcessJsonRpc(json, Control)`；notification 返回空串。

## 9.7 全 5 矩阵编译（只用 `cmake --preset runtime|editor`）

| 矩阵 | 结果 |
|---|---|
| `runtime` / Debug | 0 error / 0 warning |
| `runtime` / Release | 0 error / 0 warning |
| `runtime` / Shipping | 0 error / 0 warning |
| `editor` / Debug | 0 error / 0 warning（含 `MahoMCP.vcxproj`） |
| `editor` / Release | 0 error / 0 warning |

## 9.8 可执行文件实测（2026-12-02，本机）

| 可执行文件 | 配置 | checks | failures | validation E/W |
|---|---|---|---|---|
| `MahoAgentHost`（`--test-mcp`，headless Desktop） | editor Debug | 229 | 0 | 0 / 0 |
| `MahoAgentHost`（全开 7 开关，真窗口 Desktop） | editor Debug | 333 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，真窗口 Mobile） | editor Debug | 318 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，headless Desktop） | editor Debug | 325 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，headless Mobile） | editor Debug | 310 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，真窗口 Desktop） | editor Release | 333 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，headless Desktop） | editor Release | 325 | 0 | 0 / 0 |
| `MahoAgentHost`（无开关 `--frames=30`） | editor Debug/Release | 89 / 87 | 0 | 0 / 0 |
| `MahoSandbox` | runtime Debug/Release/Shipping + editor Debug/Release | 1471 / 1471 / 1470 / 1471 / 1471 | 0 | — |
| `MahoScene3DDemo` | runtime Debug Desktop/Mobile、Shipping Desktop | 164 / 147 / 146 | 0 | 0 / 0 |
| `MahoRHIDemo` | runtime Debug Desktop/headless | 60 / 57 | 0 | 0 / 0 |
| `MahoWindowDemo` | runtime Debug 窗口/headless | 26 / 26 | 0 | — |

TCP 客户端矩阵的实测计数（每一次真机运行都一样）：`mcpTools=25`、`mcpResources=6`、
`mcpRequests=53`、`mcpPumped=53`；`StopServer()` 实测 **0.379 – 11.107 ms**（最坏一次 11.107 ms，
硬上限 100 ms），第二次 `StopServer()` 瞬时返回（幂等）。

## 9.9 红线核查

| 检查 | 结果 |
|---|---|
| `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 vs `build/redline_b3_after.sha256` | 45/45 存在，**0 差异** |
| `build/runtime/bin` 下 `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*` | **0 个**（`cmake --preset runtime` 只打印 `[Maho] Skipping Editor-only plugin: MahoMCP`） |
| `dumpbin /DEPENDENTS MahoMCP.dll`（Debug / Release） | `WS2_32.dll + MahoCore.dll + KERNEL32.dll + CRT`，**零跨插件 `.lib`** |
| `dumpbin /DEPENDENTS MahoAgentHost.exe` | `MahoRuntime.dll + MahoCore.dll + WS2_32.dll + KERNEL32.dll + CRT` |
| 临时 PNG / `.mscene` / trace / 构建日志 | 已清理（`Saved/AgentHostTest` 由宿主自己删除并断然不存在） |

## 9.10 踩过的坑（写给下一个人）

1. **Windows 路径不是合法 JSON。** 客户端把 `C:\Users\...` 原样塞进 `"sourcePath"` 时，`\U` 是**非法转义**
   → 服务器（正确地）回 `-32700`，整条链路"静默失败"。**每一条路径都必须过 JSON 转义**；这也是为什么
   真 TCP 测试比同进程直调有价值。
2. **`Transaction` 里记录的闭包是「本模块的代码」。** `MahoMCP` 最后安装、最先卸载，若它记录的
   `FTransactionAction::DoFn/UndoFn` 还在撤销栈上，`Transaction.dll` 之后析构时会调用**已卸载镜像**里的
   deleting destructor（静默 `0xC0000005`，栈里只剩 `Transaction_xxxx_xx.dll+0x...`）。
   **修法**：`FMCPModule::Shutdown()` 里 `GetTransactionService()->ClearHistory()`（在模块仍被映射时销毁它们）。
3. **`winsock2.h` 会带进 `windows.h`，把引擎成员名宏掉。** `IPlatform::CreateWindow(desc)` 会被展开成
   `CreateWindowA(...)`（编译错误 `C4003`）。宿主在本文件里 `#undef CreateWindow` 等一批会撞名的宏。
4. **`--frames=N` 是预算不是墙。** MCP 客户端是**逐帧**往返的，所以 `--test-mcp` 时主循环会跑过预算
   （有 3000 帧的硬宽限），否则测试会被"帧数用完"提前掐死。
5. **客户端与帧线程不能共用一个计数器。** 客户端有自己的 `FCheckTracker`，join 之后才合并 —— 否则两个
   线程同时对 `checks/failures` 做 `++` 是数据竞争。

---

# M6-M3 交付总账：双模 `MahoAgentHost.exe` + 零 `stdout` 污染 + 任意机位即时重拍 + 外部真进程实战验收

> **一句话**：M3 把 M2 那个"引擎里有 MCP 服务端"变成了"**任何真实 MCP 客户端都能把整个引擎当子进程挂上，用 26 个工具改世界、用两个机位各截一张真图、再让它自己优雅退出**"。

## 10.1 四个改动点（每一条都对应一个可复现的实测）

| # | 改动 | 落点 | 为什么必须这样 |
|---|---|---|---|
| 1 | `ELogConsoleStreamType { Stdout, Stderr, None }` + `ILog::SetConsoleStream/GetConsoleStream` + 启动时读 `MAHO_LOG_STDERR` | `Plugins/Common/Log/` | MCP 客户端**按行**解析子进程 `stdout`。只要 `InstallBatch` 期间有一行 `[INFO ]` 落进去，协议立刻断。环境变量由 `Log.dll` **自己在构造/启动时**读，所以"进程第一条日志起就写 `stderr`"是插件属性，不是宿主的承诺 |
| 2 | 第 26 个工具 `engine.shutdown` + `FMCPFrameControl::RenderOneFrameFn` | `Projects/DefaultGame/Plugins/Editor/MahoMCP/` | 没有 `shutdown` 就只能杀进程（渲染器会被扯断）；没有"渲染一帧"的钩子，`cameraPosition` 只能影响**下一帧**，返回的永远是上一张图 |
| 3 | `stdio` 管道 EOF → `IsPeerClosed()` → `PumpRequests` 置 `bExitRequested` | `McpTransport.h` / `MahoMCPModule.cpp` | 父进程被 `Ctrl-C` 掉时子进程必须自己走，否则留下一个占着 Vulkan 设备的孤儿 |
| 4 | `--mcp-stdio` / `--mcp-port=N` / `--empty-scene` + 自由漫游相机 + MCP 计数 HUD | `Samples/AgentHost/Private/Main.cpp` | 这是"AI 宿主"的三个人类接口：**挂载 / 握手 / 空白画布**，外加人类导演随时转视角的权利 |

## 10.2 `--mcp-stdio` 的零污染链条（逐层可查）

```
argv 里出现 --mcp-stdio
  └─ main() 在 Runtime.Initialize() **之前**  _putenv_s("MAHO_LOG_STDERR", "1")
       └─ Log.dll 的 FLogModule 构造函数读 _dupenv_s("MAHO_LOG_STDERR") → ConsoleStream = Stderr
            └─ StartUp 再读一次（同一结论）→ bStdoutAnsi/bStderrAnsi 分别探测
                 └─ WriteEntryOnServer() 每行都按 ConsoleStream 选 FILE*（stdout / stderr / nullptr）
  └─ Runtime 起来后：Log->SetConsoleStream(Stderr)（并把 GetConsoleStream()==Stderr 断言成一条 check）
       └─ 宿主自己的每一句诊断都走 PrintHostDiagnostic(bStdoutIsProtocol=true) → stderr
            └─ 最终摘要（level=... failures=...）也写 stderr
  └─ stdout 从此只由 FStdioTransport::SendResponse() 写（fwrite + '\n' + fflush）
```

实测证据（`Scripts/McpClientSmokeTest.ps1` 模式 A）：**`stdout` 22 行，全部是合法 JSON-RPC 2.0，`id` 逐条对齐，
0 行杂音**；宿主的 `level=... failures=0 ... mcpMode=stdio` 摘要行出现在 `stderr`。

## 10.3 任意机位即时重拍（`inspect.capture_frame` 的新语义）

`FMCPFrameControl` 增加两个字段，且**结构体仍是平凡可拷贝的值聚合**（不是 `std::function`，不跨 DLL 拥有任何东西）：

```cpp
using FRenderOneFrameFn = bool (*)(void* UserData);
FRenderOneFrameFn RenderOneFrameFn       = nullptr;
void*             RenderOneFrameUserData = nullptr;
```

工具侧的顺序（`McpTools.h::ToolInspectCaptureFrame`）：

1. 找活动世界的**主相机**（`FCameraComponent::bPrimary`），**保存** `Transform.Position` 与 `Lens.Target`；
2. 写入 `cameraPosition` / `cameraTarget`（允许只给其中一个）；
3. `Control.RenderOneFrameFn(Control.RenderOneFrameUserData)` —— 宿主在**帧线程**上 `Clock->Tick()` →
   `Tasks->Advance(Frame)` → `World->BuildFrame` → `Render->BuildFrame` → `Tasks->Wait(submit)`，
   并把新的 ring slot 写回 `Control.LastRenderedSlot`；
4. `Kit->CaptureFrameToPng(Control.LastRenderedSlot, path)`；
5. **无条件还原**机位（`renderedNow` 与 `cameraOverridden` 都写进返回的 JSON）。

宿主的实现是 `RenderOneFrameForCapture`（`Samples/AgentHost/Private/Main.cpp`）：一个自由函数 + 一个上下文结构体，
零分配、零所有权。**引擎里没有任何"截图模式"的状态** —— 于是它不可能与帧图调度打架。

实测（模式 A / B 两次都一样）：

| 断言 | 结果 |
|---|---|
| 两次调用 `renderedNow` | `true` / `true` |
| 宿主摘要 `captureFrames` | **2**（钩子真被调用了两次，每个机位一次） |
| 两次的 ring `slot` | 仅信息性：环只有 `K` 个槽，两次相隔 `K` 帧时**合法地**落在同一个槽，不构成契约 |
| 两张 PNG 的 IHDR 尺寸 | 都等于工具回报的 `width/height`（640×360） |
| 两张 PNG 的最大亮度 | 198.8 / 94.2（都远大于 16，**非全黑**） |
| 两张 PNG 的非黑像素 | 230400 / 230400 |
| 两张 PNG 的采样颜色数 | 74 / 26（都不是纯色填充） |
| 两张 PNG 的**像素 SHA256** | 不同（`9869BBEA…` vs `96B35918…`） |

> 最后一行才是"任意机位即时重拍真的生效"的证明：如果服务器只是把上一帧换个文件名，两张图的像素哈希**必然相同**。

## 10.4 `engine.shutdown` 与"回答必须先送到客户端"

工具只做一件事：`Control.bExitRequested = true`（宿主拥有退出的权力）。宿主侧的三段保护：

1. 宿主在帧尾看到 `bExitRequested` 后**再服务 2 帧**（`KMcpExitGraceFrames`）才 `Runtime.RequestExit()`；
2. `FTcpTransport::Stop()` 在 `shutdown(SD_BOTH)` **之前**先把每个连接 `Outbound` 里排队的应答 `send()` 出去；
3. `STDIO` 的回答本来就是 `fwrite + fflush` 同步写。

`stdio` 下还有**第二条**退出路径：父进程关掉 `stdin` → 读线程退出 → `FStdioTransport::IsPeerClosed()` →
下一次 `PumpRequests` 置 `bExitRequested`。两条路径都由实战脚本覆盖（模式 A 会主动 `Close()` stdin）。

## 10.5 外部真进程实战脚本 `Scripts/McpClientSmokeTest.ps1`

它不是"又一个单测"：客户端是一个**独立的 PowerShell 进程**，只认识"一行 JSON-RPC 2.0"，
连引擎的头文件都不 include。

| 模式 | 启动 | 关键断言 |
|---|---|---|
| A：`stdio` 管道 | `--mcp-stdio --headless --empty-scene --feature-level=desktop` | `stdout` 每行合法 JSON-RPC（0 杂音）→ `initialize` → `tools/list` **== 26** → `resources/list` **== 6** → 地面 + 3 个不同颜色/坐标物体 → `patch_component`(4.5,3.0,-1.5) → `undo`（精确回 (‑2,0.5,0)）→ `redo`（精确回 (4.5,3.0,-1.5)） → `script.exec_lua`（`6*7==42` + `Game.GetEntityCount()`）→ **两个机位各一张真 PNG**（见 §10.3）→ `scene.save`（真 `.mscene`，5 KB，含 `FSceneDocument`）→ `engine.shutdown` → **`exit 0`** |
| B：真窗口 + TCP | `--mcp-port=0 --empty-scene --feature-level=desktop` | 从 `stderr` 解析 `MCP_TCP_READY port=<P>` → 真 `TcpClient` 连 `127.0.0.1:<P>` → 同一套闭环 + `inspect.gpu_timings` / `memory_snapshot` / `recent_logs` → `engine.shutdown` → **窗口宿主 `exit 0`**（实测 0.26 s） |

脚本自带一个**不依赖 `System.Drawing`** 的 PNG 解码器（IHDR + zlib inflate + 5 种 scanline 过滤器），
所以"非全黑 / 颜色数 / 像素哈希"这三条断言在两代 PowerShell 上都成立。

## 10.6 全 5 矩阵编译（`--clean-first`，2026-12-03 01:10–01:16 本机实测）

只用 `cmake --preset runtime|editor` 与 `build/{runtime,editor}`，每个格子都是**从零编译**：

| 矩阵 | 结果 | 耗时 |
|---|---|---|
| `runtime` / Debug | **0 error / 0 warning** | 111 s |
| `runtime` / Release | **0 error / 0 warning** | 123 s |
| `runtime` / Shipping | **0 error / 0 warning** | 117 s |
| `editor` / Debug（含 `MahoMCP.vcxproj` + `MahoAgentHost.vcxproj`） | **0 error / 0 warning** | 150 s |
| `editor` / Release | **0 error / 0 warning** | 163 s |

> 过程中修掉的两个**编译期**问题（都不在本步的设计里，而是"从零编译才会暴露"的那一类）：
> ① `LogModule.cpp` 的 `getenv`（C4996）与局部变量 `ConsoleStream` 遮蔽同名成员（C4458）→ 改用 `_dupenv_s` + 局部改名 `Stream`；
> ② `Render/Private/RDGBuilder.cpp` 的 `ImportExternalTexture(std::string_view Name, ...)` 只在日志里用 `Name`，
> Shipping 下日志编译掉 → C4100，改为显式 `(void)Name;`。

## 10.7 可执行文件实测（2026-12-03，本机）

| 可执行文件 | 配置 | checks | failures | validation E/W |
|---|---|---|---|---|
| **`Scripts/McpClientSmokeTest.ps1`（模式 A + B）** | editor **Debug** | **221** | **0** | 0 / 0 |
| **`Scripts/McpClientSmokeTest.ps1`（模式 A + B）** | editor **Release** | **221** | **0** | 0 / 0 |
| `MahoAgentHost`（全开 7 开关，真窗口 Desktop） | editor Debug / Release | 344 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，真窗口 Mobile） | editor Debug / Release | 329 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，headless Desktop） | editor Debug / Release | 336 | 0 | 0 / 0 |
| `MahoAgentHost`（全开，headless Mobile） | editor Debug / Release | 321 | 0 | 0 / 0 |
| `MahoAgentHost`（无开关 `--frames=30`） | editor Debug / Release | 90 / 88 | 0 | 0 / 0 |
| `MahoSandbox` | runtime Debug / Release / Shipping | 1485 / 1485 / 1484 | 0 | — |
| `MahoSandbox` | editor Debug / Release | 1485 / 1485 | 0 | — |
| `MahoScene3DDemo` | runtime Debug Desktop/Mobile、headless、Shipping Desktop | 164 / 147 / 137 / 119 | 0 | 0 / 0 |
| `MahoRHIDemo` | runtime Debug Desktop / headless | 89 / 86 | 0 | 0 / 0 |
| `MahoWindowDemo` | runtime Debug 窗口 / headless | 26 / 26 | 0 | — |

`RunRegressionMatrix.ps1` 的 14 行在 **Debug 与 Release 各跑一遍**，两次都是
`RESULT : PASS (every run: 0 failures / 0 validation errors / 0 validation warnings)`。

MCP 侧的关键计数（实战脚本每次运行都一样）：`tools/list = 26`、`resources/list = 6`、模式 A **22 行 `stdout`
全部是合法 JSON-RPC**、宿主摘要 `captureFrames=2`、`mcpStopMs` 0.2–7 ms（硬上限 100 ms）。

## 10.8 红线核查

| 检查 | 结果 |
|---|---|
| `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 vs `build/redline_b3_after.sha256` | 45/45 存在，**0 差异** |
| `build/runtime/bin`（Debug 60 / Release 30 / Shipping 30 个文件）下 `*MCP*` / `*Editor*` / `*Assimp*` / `*AgentHost*` | **0 个** |
| `dumpbin /DEPENDENTS MahoMCP.dll`（Debug / Release） | `WS2_32.dll + MahoCore.dll + KERNEL32.dll + CRT`，**零跨插件 `.lib`** |
| `dumpbin /DEPENDENTS MahoAgentHost.exe` | `MahoRuntime.dll + WS2_32.dll + MahoCore.dll + KERNEL32.dll + CRT` |
| `dumpbin /DEPENDENTS Log.dll` | `MahoCore.dll + KERNEL32.dll + CRT`（新 API 没有引入任何链接依赖） |
| 临时 PNG / `.mscene` / trace / 构建日志 / `build/mcp_smoke` | 已清理 |

## 10.9 踩过的坑（M3 新增，写给下一个人）

1. **`StreamReader` 一次只能有一个挂起的异步读。** 第一版脚本用 `ReadLineAsync().Wait(ms)` 做超时，
   超时后就把那个 Task 扔了 —— 下一次读直接抛"流正在由其上的前一操作使用"，而且被扔掉的 Task 还会偷走下一行。
   修法：**每个流一个通道对象**，把未完成的 Task 存起来复用（`New-LineChannel` / `Read-ChannelLine`）。
2. **别在同一个流上同时用 `ReadToEndAsync()` 和逐行读。** 模式 A 的 `stderr` 一开始既做"持续排空"又做
   "握手读行"，两者抢同一个 `StreamReader`。正确做法是**只逐行读**，并在每次请求后 `Drain` 一次。
3. **stderr 不排空会把子进程憋死。** `--mcp-stdio` 下整个启动日志都在 `stderr`（这正是我们想要的），
   但管道只有几 KB 缓冲；握手阶段必须边读边等到 `MCP_STDIO_READY`，之后每次请求都要 `Drain`。
4. **管道里丢的数据无法"补读"。** 进程被 `Kill()` 时，C stdio 缓冲区里没 flush 的日志会永远消失 ——
   调试"宿主为什么没输出"时，先确认它是不是还活着，而不是相信最后一行日志。
5. **`tools/list` 的 `result` 在外层，工具的 `payload` 在 `content[0].text` 里（还是字符串）。**
   客户端的两次反序列化必须分开写，否则 `result.protocolVersion` 这种"看起来该有"的字段会是 `null`。
6. **`maho://` 之外的路径必须过 JSON 转义。** 中文目录 + Windows 反斜杠是最常见的 `-32700` 来源。

---

# 11. M1–M3 收官总览：这条路线的终态

## 11.1 三步各解决了什么

| 步 | 一句话 | 交付物 |
|---|---|---|
| **M1** | 砍掉重型编辑器壳，留下"能看、能存、能试玩"的引擎 | `UIFeature` 单上下文 Game UI、`RenderKit` 2-RT、`IRHI::ReadbackTexture` + `CaptureFrameToPng`（AI 的眼睛）、`.mscene` 序列化、`EnterPlayMode/ExitPlayMode`、`Samples/AgentHost` |
| **M2** | 把引擎变成一个**标准 MCP 服务端** | `MahoMCP.dll`（`TYPE Editor`）：JSON-RPC 2.0 信封、三种传输、**帧安全点** `PumpRequests`、25 工具 / 6 资源、写操作自动 `Transaction` |
| **M3** | 把"服务端存在"变成"**任何真实客户端都能挂上并完整跑一轮**" | `Log` 的 `SetConsoleStream` + `MAHO_LOG_STDERR`（`--mcp-stdio` 零污染）、`engine.shutdown`（第 26 工具）、`FMCPFrameControl::RenderOneFrameFn`（任意机位即时重拍）、`stdio` EOF 自动退出、双模宿主（`--mcp-stdio` / `--mcp-port=N` / `--empty-scene` / 自由漫游相机 / MCP 计数 HUD）、`Scripts/McpClientSmokeTest.ps1`、`docs/MCP_CLIENT_GUIDE.md` |

## 11.2 今天的"完整一轮"长什么样

```
$ .\MahoAgentHost.exe --mcp-port=0 --empty-scene          （或由 MCP 客户端以 --mcp-stdio 挂载）
[AgentHost] MCP_TCP_READY port=49812

客户端（Claude / Cursor / 任意 Python·PowerShell 脚本）：
  initialize                  → 2024-11-05 + 26 工具 / 6 资源
  scene.list_entities         → 世界只有 camera + ground（--empty-scene）
  scene.create_entity   ×3    → 三个不同颜色/坐标的物体（每个都进撤销栈）
  scene.patch_component       → 反射差量：Position (4.5, 3.0, -1.5)
  history.undo / redo         → 精确回滚 / 精确重放
  script.exec_lua             → return 6 * 7  → 42；Game.GetEntityCount() 桥可用
  inspect.capture_frame ×2    → 正面机位 + 俯视机位，各**当场重绘一帧**，两张真 PNG（像素哈希不同、非全黑）
  inspect.gpu_timings / memory_snapshot / recent_logs
  scene.save                  → 真 .mscene（含 FSceneDocument）
  engine.shutdown             → 宿主把回答写出去，然后 exit 0
```

## 11.3 三条"看起来该坏、但其实不会坏"的性质

1. **`stdout` 纯净不是约定，是进程属性。** 环境变量在 `Runtime.Initialize` 之前导出，`Log.dll` 在自己构造函数里
   读它；宿主之后还会 `SetConsoleStream(Stderr)` 并把它断言成一条 check。任何"新加一句 printf"都会在实战脚本里
   立刻变成一条 `[FAIL]`（22 行协议行，0 杂音）。
2. **截图不需要"截图模式"。** `RenderOneFrameFn` 让工具在帧线程上**当场**渲染一帧，机位在同一个调用里被保存/还原；
   引擎里没有任何跨帧的"正在截图"状态，所以它不可能和帧图调度打架。
3. **进程不会变成孤儿。** `engine.shutdown`、`stdio` 的 EOF、`ESC`、窗口关闭四条路都通向同一个
   `Runtime.RequestExit()`；而"最后一条回答先送到客户端"由"再服务 2 帧 + `Stop()` 前先 flush 应答"保证。

## 11.4 复审入口（reviewer 从这五个点开始）

| 问题 | 看哪里 |
|---|---|
| `stdout` 真的干净吗？ | `Scripts/McpClientSmokeTest.ps1` 模式 A 的"ZERO non-JSON-RPC lines"，以及 `Plugins/Common/Log/Private/LogModule.cpp` 的 `ConsoleStreamFromEnvironment` |
| 26 个工具都在？ | `McpTools.h::BuildToolCatalogue`（6 组 26 条）+ 脚本的 `tools/list == 26` |
| 任意机位真的重绘了？ | `McpTools.h::ToolInspectCaptureFrame` 的 5 步 + `Main.cpp::RenderOneFrameForCapture` + 脚本的两张 PNG 像素哈希 |
| 退出真的优雅？ | `engine.shutdown` 工具 + 宿主 `KMcpExitGraceFrames` + `FTcpTransport::Stop()` 的 pre-shutdown flush |
| 红线没破？ | `Engine/Core` + `Engine/Runtime` 45 文件 SHA256 0 差异；`build/runtime/bin` 0 个 `*MCP*`/`*Editor*`/`*Assimp*`/`*AgentHost*` |

## 11.5 下一步（不属于 M6，留作参考）

- **MCP 侧**：resource subscription / `notifications/tools/list_changed`、`progress` 通知、多客户端会话隔离；
- **宿主侧**：把 `--mcp-port` 做成可配置的 `0.0.0.0` 白名单（当前严格 `127.0.0.1`）、HUD 里的"当前选中实体"面板；
- **引擎侧**：`inspect.capture_frame` 的序列帧 / GIF（现在是一次一帧）。
