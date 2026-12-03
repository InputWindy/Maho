# Maho — M3 Step 3.3 执行文档（`Render` 独立 Viewport 靶 + `TYPE Editor` 框架与 4 个热插拔面板插件）

> **红线**：
> 1. 严禁修改 `Engine/Core/` 或 `Engine/Runtime/`；
> 2. **全部 5 个编辑器插件必须标 `TYPE Editor`**（`runtime` 预设自动跳过，零编辑器产物）；
> 3. **全部 5 个编辑器插件绝对零 `<imgui.h>`、零 `ImGui::*` 调用、零 `Delegate`**——所有 UI 100% 通过 `UI/IUI.h` 的 `FUIBuilder` 组件树与 `FUIEvent` 队列声明；
> 4. 零跨插件 `.lib` 导入（只链 `*.Interfaces` / `Math` / `Components`）；
> 5. 类别字段用 `Type` 不用 `Kind`；全 5 矩阵 0 Error / 0 Warning / 0 Validation Error。

---

## 1. 关键渲染升级：`Render` 独立 Viewport 离屏靶（零反馈环！）

为什么必须加这个：Editor 模式下 `EditorViewport` 面板要把 3D 场景作为 `UI::Image` 嵌进窗口里；如果 3D 和 UI 共用同一张 `SceneColor`，`UIFeature` 边采样 `SceneColor` 边往 `SceneColor` 渲染就会触发 Vulkan 读写反馈环 Validation Error！

### 1.1 `Plugins/GameEngine/Render/Public/Render/IRender.h` 增量
- `IRDGBuilder` 新增（非 Viewport 模式下直接返回 `SceneColor/SceneDepth/RenderExtent`，**100% 向后兼容**）：
  ```cpp
  [[nodiscard]] virtual FRDGTextureHandle GetViewportColor() const noexcept = 0;
  [[nodiscard]] virtual FRDGTextureHandle GetViewportDepth() const noexcept = 0;
  [[nodiscard]] virtual FRHIExtent2D      GetViewportExtent() const noexcept = 0;
  [[nodiscard]] virtual bool              IsViewportSeparate() const noexcept = 0;
  ```
- `IRenderService` 新增：
  ```cpp
  /// @brief 开启/关闭独立 3D Viewport 离屏靶（供 EditorViewport 嵌入 UI::Image，避免读写反馈环）。
  virtual void SetViewportRenderMode(bool bEnabled, FRHIExtent2D ViewportExtent = {}) = 0;
  [[nodiscard]] virtual bool              IsViewportRenderMode() const noexcept = 0;
  [[nodiscard]] virtual FRHIExtent2D      GetViewportExtent() const noexcept = 0;
  /// @brief 返回当前帧槽位的 ViewportColor RHI 纹理句柄（供 EditorViewport 放进 UI::Image）。
  [[nodiscard]] virtual FRHITextureHandle GetViewportColorTexture(std::size_t Slot) const noexcept = 0;
  ```

### 1.2 `Render.dll` + `MeshFeature.dll` + `UIFeature.dll` 联动（改动极小、极其优雅）
1. **`RDGBuilder` & `RenderModule.cpp`**：
   - 当 `bViewportRenderMode == true` 时：
     - `RenderModule` 维护 `ViewportColors[K]`（`R8G8B8A8_UNorm`, `ColorAttachment | Sampled`）与 `ViewportDepths[K]`（`D32_SFloat`, `DepthStencilAttachment`），尺寸跟随 `SetViewportRenderMode` 传入的 `ViewportExtent`（最小保底 64×64）；
     - 每帧 `BeginFrame` 额外把 `ViewportColor[Slot]` / `ViewportDepth[Slot]` 绑定到 RDG 持久槽位 `2` 和 `3`（`KRDGPersistentSlots = 4` 当启用时，或固定预留槽位 0=SceneColor, 1=SceneDepth, 2=ViewportColor, 3=ViewportDepth，瞬态从 4 开始！）；
     - `SceneClearPass` 同时清理 `SceneColor`（窗口底色）和 `ViewportColor/ViewportDepth`（3D 场景底色 + 深度）；
     - `Render::Shutdown()` 统一销毁 `ViewportColors` / `ViewportDepths`。
2. **`MeshFeatureModule.cpp`**（只改 ~5 行）：
   - 改为写入 `RDG.GetViewportColor()`、`RDG.GetViewportDepth()`，视口尺寸使用 `RDG.GetViewportExtent()`（Game 模式下与原先完全一致，Editor 模式下自动画到独立 `ViewportColor` 并按面板纵横比计算 `Perspective`！）。
3. **`UIFeatureModule.cpp`**（只改 ~4 行）：
   - 在 `UIFeature.DrawUI` 的 Setup 阶段，若 `RDG.IsViewportSeparate()`，自动追加一行：
     `Pass.ReadTexture(RDG.GetViewportColor(), ERHITextureState::ShaderRead);`
   - 效果：RDG 串行 Setup 自动推导 `MeshFeature`（写 `ViewportColor` at `ColorAttachment`）→ `UIFeature`（自动插 `ColorAttachment -> ShaderRead` 屏障并只读采样 `ViewportColor`，同时画 UI 到 `SceneColor`）→ `PresentPass`（`SceneColor` 转 `TransferSrc` 并 Blit 到 Swapchain）！
   - **Desktop 1.3 & Mobile 1.1 双档天然 0 Validation Error！**

---

## 2. 5 个 `TYPE Editor` 匿名插件设计（`Plugins/Editor/`）

新建 `Plugins/Editor/CMakeLists.txt`（并在 `Plugins/CMakeLists.txt` 末尾 `add_subdirectory(Editor)`）：
```cmake
add_subdirectory(EditorCore)
add_subdirectory(EditorViewport)
add_subdirectory(EditorInspector)
add_subdirectory(EditorConsole)
add_subdirectory(EditorPlugins)
```
> 注意：`maho_add_plugin(... TYPE Editor ...)` 在 `MAHO_TARGET_TYPE == Runtime` 时会自动跳过（不生成目标），但在 `Editor` 构建时正常生成动态库与 `<Name>.Interfaces`！

### 2.1 `Plugins/Editor/EditorCore/`（`EditorCore.dll` + `EditorCore.Interfaces`）
- **CMake**：`maho_add_plugin(NAME EditorCore TYPE Editor HEADERS Public/EditorCore/IEditor.h SOURCES Private/EditorCoreModule.cpp INTERFACE_DEPS UI.Interfaces World.Interfaces PRIVATE_DEPS Render.Interfaces RHI.Interfaces Asset.Interfaces Config.Interfaces Platform.Interfaces Log.Interfaces)`
- **模块依赖**：`{ "UI", "UIFeature", "Render", "World", "Log", nullptr }`
- **`Public/EditorCore/IEditor.h`**（纯接口，零 ImGui）：
  - `class IEditorPanel`：
    - `[[nodiscard]] virtual std::string_view GetId() const noexcept = 0;`
    - `[[nodiscard]] virtual std::string_view GetTitle() const noexcept = 0;`
    - `virtual void OnAttach(IEditorService& Editor) = 0;`（注册 UI View）
    - `virtual void OnDetach(IEditorService& Editor) = 0;`（注销 UI View）
    - `virtual void TickPanel(IEditorService& Editor, const FFrameAdvance& Adv, double Dt) = 0;`（消费本面板事件、用 `FUIBuilder` 更新本面板组件树）
  - `class IEditorService`：
    - `virtual bool Initialize(FModuleManager& HostModules) = 0;`（保存宿主 `FModuleManager*` 引用用于 `EditorPlugins` 一键热插拔；开启 `UIFeature->SetRenderScope("Editor")` + `SetDockspaceEnabled(true)` + 声明式顶栏菜单；开启 `Render->SetViewportRenderMode(true, {640, 360})`）
    - `virtual void Shutdown() = 0;`（逆序 `OnDetach` 所有已注册面板、恢复 `Render->SetViewportRenderMode(false)`）
    - `virtual bool RegisterPanel(IEditorPanel* Panel) = 0;`（若已 `Initialize`，立即调用 `OnAttach` — 支持运行期热插拔面板！）
    - `virtual bool UnregisterPanel(IEditorPanel* Panel) = 0;`（立即调用 `OnDetach` 后移除）
    - `virtual void Tick(const FFrameAdvance& Adv, double Dt) = 0;`（处理主菜单 `MenuAction`、驱动全部注册面板的 `TickPanel`）
    - 共享编辑器上下文（面板间匿名协同，零互相依赖！）：
      - `virtual void SetSelectedEntity(FEntity Entity) noexcept = 0;`
      - `[[nodiscard]] virtual FEntity GetSelectedEntity() const noexcept = 0;`
      - `virtual void SetCameraEntity(FEntity Entity) noexcept = 0;`
      - `[[nodiscard]] virtual FEntity GetCameraEntity() const noexcept = 0;`
      - `[[nodiscard]] virtual FModuleManager* GetHostModules() noexcept = 0;`
      - `[[nodiscard]] virtual std::size_t GetPanelCount() const noexcept = 0;`
      - `[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;`
    - `inline IEditorService* GetEditorService() noexcept { return GetService<IEditorService>(); }`

### 2.2 `Plugins/Editor/EditorViewport/`（`EditorViewport.dll`，`TYPE Editor`）
- **依赖**：`{ "EditorCore", "UI", "Render", "World", "Platform", "Log", nullptr }`
- **纯实现插件（无 `Public/`，0 行 ImGui）**：
  - 注册 View `"Editor.Viewport"`（`RenderScope = "Editor"`, `bNoPadding = true`, `DefaultSize = 640x420`）；
  - 每帧 `TickPanel`：
    1. 排干 `"Editor.Viewport"` 事件：收到 `EUIEventType::ViewportResized`（且 `W >= 64, H >= 64`）时调用 `Render->SetViewportRenderMode(true, { uint32(W), uint32(H) })`；
    2. 消费独立游标的 `IPlatform::ReadInputFrames`：支持鼠标右键按住拖拽旋转相机（更新 `Camera.Target` 朝向）+ `W/A/S/D/Q/E` 移动 `Editor->GetCameraEntity()` 的 `FTransformComponent`；
    3. 构造组件树：顶部一行紧凑状态条（显示当前 Viewport 分辨率、FeatureLevel 与相机位置）+ `Builder.Image("ViewportImage", Render->GetViewportColorTexture(Adv.Slot), 0, 0, true /* bFillAvailable */)`！

### 2.3 `Plugins/Editor/EditorInspector/`（`EditorInspector.dll`，`TYPE Editor`）
- **依赖**：`{ "EditorCore", "UI", "World", "Log", nullptr }`
- **纯实现插件（0 行 ImGui）**：
  - 注册 View `"Editor.Inspector"`（`RenderScope = "Editor"`）；
  - 每帧 `TickPanel`：
    1. 用 DOTS `World->Query().WithAll<FTransformComponent>().ForEach(...)` 枚举所有带变换的实体；
    2. 左侧/上方 `CollapsingHeader("Scene Entities")`：按钮 `"SpawnCube"` / `"SpawnSphere"` / `"DeleteSelected"` + 实体列表 `Selectable`（点选调用 `Editor->SetSelectedEntity(E)`）；
    3. 下方 `CollapsingHeader("Selected Inspector")`：若选中实体存活，实时展示并支持编辑：
       - `FTransformComponent`：`DragFloat3("Pos", ...)` / `DragFloat3("Rot", ...)` / `DragFloat3("Scale", ...)`；
       - 若有 `FMeshRenderComponent`：`Checkbox("Visible", ...)` + `ColorEdit4("BaseColor", ...)`；
       - 若有 `FVelocityComponent`：`DragFloat3("AngVel", ...)`；
    4. 排干事件，即时写回 `World->GetComponent<...>(Selected)`（注意结构增删操作由 `Editor->Tick` 在 `BuildFrame` 之前的帧边界执行，完全符合 ECS 帧边界契约！）。

### 2.4 `Plugins/Editor/EditorConsole/`（`EditorConsole.dll`，`TYPE Editor`）
- **依赖**：`{ "EditorCore", "UI", "Log", "Config", nullptr }`
- **纯实现插件（0 行 ImGui）**：
  - 注册 View `"Editor.Console"`（`RenderScope = "Editor"`）；
  - 每帧 `TickPanel`：
    1. 轮询 `ILog::CopyRecentEntries(LastLogSeq, NewEntries)` 追加到局部环形缓冲（上限 256 条），支持按最低级别过滤（All / Warn+ / Error+）和 `"Clear"` 按钮；
    2. 底部 `InputText("CVarCmd", "CVar (e.g. r.VSync 0)", ...)`：收到 `TextSubmitted` 时解析 `"<name>"`（打印当前值）或 `"<name> <value>"`（根据 `ECVarType` 调 `SetInt/SetFloat/SetBool/SetString` 实时生效并打日志）。

### 2.5 `Plugins/Editor/EditorPlugins/`（`EditorPlugins.dll`，`TYPE Editor`）
- **依赖**：`{ "EditorCore", "UI", "Asset", "Platform", "Log", nullptr }`
- **纯实现插件（0 行 ImGui）**：
  - 注册 View `"Editor.Plugins"`（`RenderScope = "Editor"`）；
  - 每帧 `TickPanel`：
    1. 排干 `Platform->DrainDroppedFiles(DroppedPaths)`：对 `.png/.jpg/.bmp` 自动调用 `Asset->LoadTextureAsync(Path)`，对 `.obj` 自动调用 `Asset->LoadMeshAsync(Path)`！
    2. `CollapsingHeader("Plugins (Hot-Plug)")`：列出 `HostModules->ListInstalled()`，对可安全热插拔的叶子模块（如 `MeshFeature`、`EditorConsole`、`EditorInspector`）提供 `"Unload"` / `"Reload"` 按钮（在安全点调用 `HostModules->Uninstall` / `Install`）；
    3. `CollapsingHeader("Assets")`：列出 `Asset->ListAssets()`，展示状态（Loading/Ready/Failed）、尺寸/MeshId，对已 Ready 的 Texture2D 显示 48×48 `Image` 缩略图，并提供 `"ApplyToSelected"` 按钮把纹理应用到当前选中实体的 `FMeshRenderComponent::AlbedoTexture`！

---

## 3. 本阶段验证要求

1. **全 5 矩阵编译**（`runtime` Debug/Release/Shipping + `editor` Debug/Release）：
   - `runtime` 预设日志必须打印 `[Maho] Skipping Editor-only plugin: EditorCore / EditorViewport / EditorInspector / EditorConsole / EditorPlugins`；
   - **`build/runtime/bin/{Debug,Release,Shipping}/` 目录下绝对不得存在任何 `Editor*.dll`**；
   - `build/editor/bin/{Debug,Release}/` 目录下必须生成全部 5 个 `Editor*.dll`；
   - 全 5 矩阵 **0 Error / 0 Warning**；
2. **PE 导入表核查**（`editor/Debug`）：全部 5 个 `Editor*.dll` 仅依赖 `MahoCore.dll` + CRT/KERNEL32（零互相 `.lib` 导入、零 `UI.dll`/`Render.dll`/`World.dll`/`Asset.dll` 导入）；
3. **静态边界核查**：`Plugins/Editor/` 全目录 `grep imgui` 为 0 命中（零 `ImGui::*`、零 `<imgui.h>`），`grep \bKind\b` 为 0 命中；
4. **既有回归全部通过**：`MahoSandbox`、`MahoWindowDemo`、`MahoRHIDemo`、`MahoScene3DDemo`（Desktop & Mobile 双档，验证 `Render` 改动 100% 向后兼容 Game 模式，0 Validation Error / 0 Warning）；
5. 更新 `docs/M3_HANDOFF.md` 追加 Step 3.3 报告。
