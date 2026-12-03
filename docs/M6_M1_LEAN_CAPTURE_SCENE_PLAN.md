# Maho — AI-Native MCP 路线 M1 执行文档（砍重型 ImGui 编辑器壳 + 瘦身 Game UI + `ReadbackTexture` PNG 截屏 + `.mscene` 场景序列化 & PlayMode）

> **目标**：为 AI-Native MCP 引擎架构完成关键减负与三大核心前置能力：
> 1. **砍掉重型 ImGui 编辑器面板壳，保留清爽的游戏 UI 系统**：
>    - 彻底删除 `EditorCore`、`EditorViewport`、`EditorInspector`、`EditorConsole`、`EditorPlugins` 5 个重型 ImGui 编辑器面板插件与 `Samples/EditorApp`（留作 M3 升级为轻量 `MahoAgentHost`；本步先保留或新建极简 `Samples/AgentHost` 验证 Editor 预设与 `AssimpImporter`！——**本步直接用 `Samples/AgentHost`（产物 `MahoAgentHost.exe`，仅 `MAHO_TARGET_TYPE == Editor` 构建）替代旧 `Samples/EditorApp`，同时删除 `Samples/EditorApp`！**）；
>    - 保留 `Plugins/UI/`（纯机制声明式游戏 UI 注册表），并将 `Projects/DefaultGame/Plugins/UIFeature/` 瘦身为纯粹的**单上下文 Game UI 渲染器**（保留全部声明式游戏 UI 能力与 `Scene3DColor → GameCompositeColor` 无反馈环双 RT，删除双 ImGuiContext / EditorDockSpace / 3-RT EditorCanvasColor / ForwardGameInputFromEditor / MainMenuBar 等重型编辑器壳代码！），同时清理 `Plugins/UI/Public/UI/IUI.h` 和 `RenderKit` 中专供 ImGui 编辑器面板的冗余 API；
> 2. **给 AI 装上眼睛：`IRHI::ReadbackTexture` + `IRenderKitService::CaptureFrameToPng`**：
>    - 在 `Plugins/RHI/` 实现 `ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8)`（内部经 staging `GpuToCpu` 缓冲 + `vkCmdCopyImageToBuffer`，严格处理 `B8G8R8A8` → `RGBA8` 通道重排与 `TransferSrc` 布局转换，**Desktop 1.3 + Mobile 1.1 双档 0 Validation Error / Warning！**）；
>    - 在 `RenderKit` 提供 `CaptureFrameToRgba8(std::size_t Slot, ...)` 与 `CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath)`（利用 `StandardAssets::EncodePngBytes` 直接写出可由人类与多模态 Agent 查看的真 PNG 文件！）；
> 3. **`.mscene` JSON 场景序列化 + 多 `ECS Registry` `EnterPlayMode / ExitPlayMode`**：
>    - 在 `StandardComponents.h` 为 `FMeshRenderComponent` 增补可选 `FAssetGuid MeshAssetGuid{}` 与 `FAssetGuid AlbedoAssetGuid{}`（保持 `trivially copyable`！），让场景存盘能无损持久化外部资产引用；
>    - 在 `GameWorld` 为 4 种标准组件（`FTransformComponent`、`FVelocityComponent`、`FMeshRenderComponent`、`FCameraComponent`）全部注册 `Reflect` 元数据，并基于 `Archive(JSON)` 实现 **`SaveSceneJson` / `LoadSceneJson`**（支持物理路径和 VFS `"/..."` 路径，导出人类 & AI 可直接阅读/diff 的 `.mscene` JSON！）；
>    - 在 `GameWorld` 基于 `ECS` 多 Registry 能力实现 **`EnterPlayMode()` / `ExitPlayMode()` / `IsInPlayMode()`**：进入试玩时创建隔离的 `"PlayWorld"` Registry 并完整克隆编辑态实体与组件，切换活动世界到 `"PlayWorld"`；退出试玩时切回编辑态 Registry 并销毁 `"PlayWorld"`，编辑态场景丝毫无损！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异）；
2. **只配置并构建 `build/runtime` 和 `build/editor` 预设**（严禁在 `build` 根目录跑 `cmake ..`！）；
3. **零 `vulkan.h` / 零 `Windows.h` / 零 `imgui.h` 泄露到任何 `Public/` 头文件**；
4. **`build/runtime/bin` 下依然 0 个 `*Editor*` / `*Assimp*` / `*AgentHost*` 文件**；
5. **Desktop 1.3 + Mobile 1.1 双档 0 Validation Error / 0 Validation Warning**；
6. **PE 导入表清白**（全部零跨插件 `.lib` 导入）；类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Failures**。

---

## 1. 需要删除 / 新增 / 修改的文件清单

### 删除目录（彻底减负，不留空壳！）
1. `Projects/DefaultGame/Plugins/Editor/EditorCore/`
2. `Projects/DefaultGame/Plugins/Editor/EditorViewport/`
3. `Projects/DefaultGame/Plugins/Editor/EditorInspector/`
4. `Projects/DefaultGame/Plugins/Editor/EditorConsole/`
5. `Projects/DefaultGame/Plugins/Editor/EditorPlugins/`
6. `Samples/EditorApp/`（由 `Samples/AgentHost/` 取代）
7. `Scripts/DragResizeStress.ps1` 与 `RunRegressionMatrix.ps1`：如引用旧 `MahoEditorApp.exe`，更新为指向 `MahoAgentHost.exe`！

### 新增文件
1. `Samples/AgentHost/CMakeLists.txt`（仅 `MAHO_TARGET_TYPE == Editor` 构建，生成 `MahoAgentHost.exe`，调用 `maho_attach_global_new`）
2. `Samples/AgentHost/Config/AgentHost.ini`（`r.FramesInFlight=3`，窗口 `640x360` 方便人眼与截屏）
3. `Samples/AgentHost/Private/Main.cpp`（轻量实时 3D 预览窗 + 自由相机 + Game UI HUD + 完整 M1 自动化回归开关：`--headless`、`--feature-level=desktop|mobile`、`--frames=N`、`--test-assets`、`--test-scene`、`--test-capture`、`--test-playmode`、`--test-hotreload`、`--test-resize`、`--dump-trace`）
4. `docs/M6_MCP_HANDOFF.md`（新建 AI-Native MCP 阶段交付总账，记录 M1）

### 修改文件
1. `CMakeLists.txt`：`add_subdirectory(Samples/EditorApp)` → `add_subdirectory(Samples/AgentHost)`
2. `Projects/DefaultGame/Plugins/Editor/CMakeLists.txt`：只保留 `add_subdirectory(AssimpImporter)`（M2 将在这里追加 `MahoMCP`！）
3. `Plugins/UI/Public/UI/IUI.h`：清理重型编辑器专用类型（`EUIDockZoneType`、`EUIInputOwnerType`、`FUIForwardedGameInput`、`KUIMainMenuViewId`、`SetDockspaceEnabled`、`SetMainMenuItems`、`SetEditorHostEnabled`、`ForwardGameInputFromEditor`、`SetViewportScreenRect` 等），保留干净的声明式 Game UI 契约（`FUINode`、`FUIBuilder`、`FUIViewDesc`、`FUIEvent`、`EUIThemeType`、`IUIService`、`IUIFeatureService`）！
4. `Projects/DefaultGame/Plugins/UIFeature/Private/UIFeatureModule.cpp` & `UIRenderer.*`：瘦身为干净的**单上下文 Game UI 渲染器**（移除 `EditorContext`、`BuildEditorDockSpace`、`BuildMainMenuBar`、`EditorInputCursor`、双 Stream 里的 Editor Stream；保留完整的 Game UI 翻译、主题切换与 `Scene3DColor → GameCompositeColor` 无反馈环双 RT 合成，大幅瘦身千余行冗余代码！）
5. `Projects/DefaultGame/Plugins/RenderKit/Public/RenderKit/IRenderKit.h` & `Private/RenderKitModule.cpp`：
   - 清理 `KRTEditorCanvas`、`SetViewportRenderMode` / `IsViewportRenderMode` / `GetViewportExtent` / `GetViewportColorTexture` / `GetEditorCanvasTexture` 等旧 ImGui 编辑器面板专用接口；
   - 保留清爽的 **2-RT 管线**：`KRTScene3DColor` + `KRTScene3DDepth` → `KRTGameComposite`（Game UI 采样 `Scene3DColor` 写入 `GameCompositeColor` 并设为 PresentSource；无 UIFeature 时 PresentSource 自动回落 `Scene3DColor`）；
   - 新增 AI 视觉截屏接口：
     - `CaptureFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) -> bool`（读取当前最终呈现靶 `GameCompositeColor` 或 `Scene3DColor`）
     - `CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath) -> bool`（编码并写出 PNG，支持物理路径与 VFS `"/..."` 路径！）
6. `Plugins/RHI/Public/RHI/IRHI.h` & `Private/{VulkanRHIModule.h,VulkanRHIModule.cpp,VulkanResources.h,VulkanResources.cpp}`：
   - 新增 `IRHI::ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) -> bool`；
   - 实现要点（在 RHI 专属线程 `Server.Invoke` 同步执行，确保安全零竞态）：
     - 先 `WaitDeviceIdle()` 确保 GPU 已写完该纹理；
     - 创建临时 `GpuToCpu` staging buffer（`Width * Height * 4` 字节）；
     - 录制一次性命令：
       - 注意原纹理当前布局！离屏最终呈现靶经过 `Render.PresentPass` 后处于 `VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`（如果调用方传入其他状态如 `ColorAttachment`/`ShaderRead`，可以给 `ReadbackTexture` 增加可选参数 `ERHITextureState CurrentState = ERHITextureState::TransferSrc` 并在拷贝后自动恢复回 `CurrentState`！**这样完全不会破坏任何已有状态追踪且 0 Validation Error！**）；
       - `vkCmdCopyImageToBuffer` 拷贝整张 mip 0；
       - 若原状态不是 `TransferSrc`，拷贝后恢复原布局；
       - 提交并等待完成；
     - 读出像素，若纹理格式为 `B8G8R8A8_UNorm` / `B8G8R8A8_SRGB` 自动做 `BGRA → RGBA` 通道交换，写入 `OutRgba8`，销毁临时 staging buffer，返回 `true`！
7. `Projects/DefaultGame/Plugins/Components/Public/Components/StandardComponents.h` & `CMakeLists.txt`：
   - `FMeshRenderComponent` 增补 `FAssetGuid MeshAssetGuid{}` 与 `FAssetGuid AlbedoAssetGuid{}`（引入 `Asset.Interfaces` 纯头，依然 `static_assert(std::is_trivially_copyable_v<FMeshRenderComponent>)`！）；
   - `Components/CMakeLists.txt` 在 `DEPS` 加上 `Asset.Interfaces`；
8. `Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h` & `Private/GameWorldModule.cpp` & `CMakeLists.txt`：
   - 补齐 4 个标准组件的 `Reflect` 注册（`FTransformComponent`、`FVelocityComponent`、`FMeshRenderComponent`、`FCameraComponent`，其中 `FMeshRenderComponent::AlbedoTexture` 标 `bTransient = true` 因为运行期 RHI 句柄不序列化，改由 `AlbedoAssetGuid` 持久化！）；
   - 在 `IGameWorld` 新增 `.mscene` 序列化与 `PlayMode` API：
     - `SaveSceneToString(std::string& OutJson) const -> bool`
     - `LoadSceneFromString(std::string_view Json, bool bClearFirst = true) -> bool`
     - `SaveSceneFile(std::string_view VirtualOrPhysicalPath) const -> bool`（支持 VFS `"/..."` 与物理路径）
     - `LoadSceneFile(std::string_view VirtualOrPhysicalPath, bool bClearFirst = true) -> bool`
     - `EnterPlayMode() -> bool`（克隆当前编辑态 Registry 的所有实体与 4 种标准组件到独立 `"PlayWorld"` Registry 并切换活动 Registry！）
     - `ExitPlayMode() -> bool`（切回编辑态 Registry 并销毁 `"PlayWorld"`！）
     - `IsInPlayMode() const noexcept -> bool`
   - `SpawnPrefab` / `SpawnPrefabByGuid` 同时写入 `MeshAssetGuid` 与 `AlbedoAssetGuid`；`LoadSceneFromString` 读回后若 `MeshAssetGuid` / `AlbedoAssetGuid` 有效且 `Asset` + `RenderKit` 就绪，自动解析恢复 GPU `MeshId` 与 `AlbedoTexture`！
9. `Samples/Sandbox/Private/Main.cpp` & `Samples/Scene3DDemo/Private/Main.cpp`：
   - 清理 `Sandbox` 中对已删除的旧 `IUI.h` 编辑器字段引用；新增 **`.mscene` JSON 存盘/清空/读盘精确还原 + `EnterPlayMode / ExitPlayMode` 隔离回滚** 单测！
   - `Scene3DDemo` 适配清理后的 `RenderKit` / `UIFeature` 接口（代码更清爽！）。
10. `docs/M6_MCP_HANDOFF.md` & `README.md`：记录 M1 交付并更新文档。

---

## 2. 验收清单（全部本机实测）

1. **物理瘦身硬核检查**：
   - `EditorCore` / `EditorViewport` / `EditorInspector` / `EditorConsole` / `EditorPlugins` / `Samples/EditorApp` 均已物理删除（`Test-Path == False`）；
   - `Projects/DefaultGame/Plugins/Editor/` 下当前只有 `AssimpImporter/`；
   - `build/runtime/bin` 下 0 个 `*Editor*` / `*Assimp*` / `*AgentHost*` 文件；
2. **`MahoSandbox`（5 矩阵全绿）**：
   - `.mscene` JSON 存盘（含 4 种组件 + `MeshAssetGuid`/`AlbedoAssetGuid`）→ `Clear()` → 读盘还原逐字段精确一致；
   - `EnterPlayMode()` → 跑帧修改实体位置并新增/销毁实体 → `ExitPlayMode()` 断言编辑态实体数量和全部坐标**一丝不差完美恢复**！
3. **`MahoAgentHost.exe`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless 全开关实测！）**：
   - 跑通 3D 场景 + Game UI HUD + Lua 脚本驱动 + Assimp `.gltf` 导入 + `SpawnPrefabByGuid`；
   - **`--test-capture` 硬核像素验收（Desktop 1.3 & Mobile 1.1 双档！）**：调用 `RenderKit->CaptureFrameToPng(LastSlot, TempPng)` → 断言 PNG 文件存在、经 `StandardAssets->DecodeImageBytes` 解回 RGBA8 尺寸精确等于渲染靶、**画面绝非全黑/纯单色（统计不同颜色像素数 > 100 且包含非背景色像素！）**；
   - **`--test-scene` & `--test-playmode` 验收**：把含外部 `.gltf` 实体的运行中 3D 场景存成 `.mscene` JSON → 清空 → 重新加载还原继续渲染，以及 `EnterPlayMode / ExitPlayMode` 零 Validation Error！
4. **全 5 矩阵编译**（只用 `cmake --preset runtime` / `editor` 与 `build/{runtime,editor}`）：**0 Error / 0 Warning**；
5. **全量既有回归**：`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`（Desktop/Mobile）、`MahoWindowDemo`、`MahoSandbox`（×5）全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
6. **红线**：`Engine/Core` + `Engine/Runtime` 45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异；PE 导入表清白；更新 `docs/M6_MCP_HANDOFF.md` 与 `README.md`。
