# Maho — M3 Step 3.2 执行文档（声明式组件树 `UI.dll` + 经由 `IRHI` 渲染的 `UIFeature.dll`）

> **红线**：严禁改 `Engine/Core/` 与 `Engine/Runtime/`；**`UI.dll` 与其 `Public/UI/IUI.h` 绝对零 `<imgui.h>`、零 `Delegate`**；ImGui 1.91.9 Docking 源码仅隔离在 `ThirdParty/imgui/` 且仅供 `UIFeature.dll` `PRIVATE` 编译；**禁止使用 `imgui_impl_vulkan`**，必须纯经由 `IRHI` 渲染以天然支持 Desktop 1.3 + Mobile 1.1 双档；零跨插件 `.lib` 导入；用 `Type` 不用 `Kind`；全 5 矩阵 0 Error / 0 C++ Warning / 0 Validation Error。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `ThirdParty/imgui/`：从仓库既有缓存 `Intermediate/_deps/imgui-src/` 复制核心 11 个文件（`imconfig.h`, `imgui.h`, `imgui_internal.h`, `imstb_rectpack.h`, `imstb_textedit.h`, `imstb_truetype.h`, `imgui.cpp`, `imgui_draw.cpp`, `imgui_tables.cpp`, `imgui_widgets.cpp`，不需要 `imgui_demo.cpp`）——零外网下载！
2. `Plugins/GameEngine/UI/CMakeLists.txt`
3. `Plugins/GameEngine/UI/Public/UI/IUI.h`（声明式组件树节点、`FUIBuilder`、`FUIEvent`、`IUIService`、`IUIFeatureService`）
4. `Plugins/GameEngine/UI/Private/UIModule.cpp`（线程安全 `IUIService` 实现，零 ImGui）
5. `Plugins/GameEngine/UIFeature/CMakeLists.txt`
6. `Plugins/GameEngine/UIFeature/Private/UIRenderer.h` & `.cpp`（纯 `IRHI` 绘制 `ImDrawData`：字体图集上传、UI Shader、Per-Slot 动态 VB/IB、Scissor、`BindSampledTexture`）
7. `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp`（ImGui 1.91.9 Docking 上下文 + 独立游标输入消费 + `FUINode` 树递归翻译 + Dockspace 宿主 + `IRenderFeature` + `IUIFeatureService`）

### 修改文件
1. `Plugins/GameEngine/CMakeLists.txt`：接入 `add_subdirectory(UI)` 与 `add_subdirectory(UIFeature)`。
2. `Samples/Scene3DDemo/CMakeLists.txt` & `Private/Main.cpp`：加入 `"UI"`、`"UIFeature"`（13 个匿名插件乱序安装），挂载一个声明式 HUD View（显示 FeatureLevel / 实体数 / 帧数 + VSync Checkbox + 棋盘格贴图缩略图），验证真实 UI 绘制 + 热插拔 `UIFeature.dll` + Desktop 1.3 & Mobile 1.1 双档 0 Validation Error。
3. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：新增 `UI.dll` 无窗口纯逻辑测试（注册 View、多线程并发 `UpdateViewTree` + `SnapshotViewsForScope`、`PushEvent` / `DrainEvents` 闭环、卸载注销）。
4. `docs/M3_HANDOFF.md`：追加 Step 3.2 完成报告。

---

## 2. `Plugins/GameEngine/UI/Public/UI/IUI.h` 详细规范

- 仅依赖 `MahoCore`、`Math`、`RHI.Interfaces`（为了 `FVec4` 与 8 字节值句柄 `FRHITextureHandle`），**严禁包含 `<imgui.h>`**！
- **枚举与节点（全部用 `Type`）**：
  ```cpp
  enum class EUIOwnership : std::uint8_t
  {
      SameThread  = 0,
      CrossThread = 1,
  };

  enum class EUIWidgetType : std::uint8_t
  {
      Text = 0,
      Button,
      Checkbox,
      SliderFloat,
      DragFloat,
      DragFloat3,
      ColorEdit4,
      Image,
      InputText,
      Selectable,
      Separator,
      SameLine,
      TreeNode,
      CollapsingHeader,
      ProgressBar,
      Spacing,
  };

  enum class EUIEventType : std::uint8_t
  {
      None = 0,
      Clicked,
      BoolChanged,
      FloatChanged,
      Vec3Changed,
      ColorChanged,
      TextSubmitted,
      Selected,
      ViewportResized,
      WindowClosed,
      MenuAction,
  };

  struct FUIEvent
  {
      EUIEventType Type = EUIEventType::None;
      std::string  ViewId;
      std::string  NodeId;
      bool         BoolValue  = false;
      float        FloatValue = 0.0f;
      FVec3        Vec3Value{};
      FVec4        Vec4Value{};
      std::string  StringValue;
      float        Width  = 0.0f;
      float        Height = 0.0f;
  };

  struct FUINode
  {
      EUIWidgetType        Type = EUIWidgetType::Text;
      std::string          Id;
      std::string          Label;
      std::string          TextValue;
      bool                 BoolValue      = false;
      bool                 bSelected      = false;
      bool                 bDefaultOpen   = false;
      bool                 bFillAvailable = false; // true = Image 铺满面板可用内容区，尺寸变化时发 ViewportResized 事件！
      bool                 bHasColorTint  = false;
      float                FloatValue     = 0.0f;
      float                MinValue       = 0.0f;
      float                MaxValue       = 1.0f;
      float                Speed          = 0.1f;
      FVec3                Vec3Value{};
      FVec4                Vec4Value{ 1.0f, 1.0f, 1.0f, 1.0f };
      FRHITextureHandle    Texture{};
      float                Width          = 0.0f;
      float                Height         = 0.0f;
      std::vector<FUINode> Children;
  };

  struct FUIViewDesc
  {
      std::string  Id;
      std::string  Title;
      std::string  RenderScope   = "Default"; // "Game" / "Editor" 等，空字符串 = 全部作用域可见
      EUIOwnership Ownership     = EUIOwnership::SameThread;
      bool         bVisible      = true;
      bool         bOverlay      = false;     // true = 无边框透明/半透明 HUD 浮层
      bool         bNoPadding    = false;     // true = Viewport 面板零边距
      bool         bClosable     = false;
      float        DefaultPosX   = 16.0f;
      float        DefaultPosY   = 16.0f;
      float        DefaultWidth  = 360.0f;
      float        DefaultHeight = 240.0f;
  };

  struct FUIViewSnapshot
  {
      FUIViewDesc          Desc;
      std::vector<FUINode> Children;
  };
  ```
- **`FUIBuilder`**（头文件内纯值树构造器，零虚函数、零 ImGui）：
  - 提供便捷构造：`Text(Label)`、`ColoredText(Label, Color)`、`Button(Id, Label)`、`Checkbox(Id, Label, Value)`、`SliderFloat(Id, Label, Value, Min, Max)`、`DragFloat(Id, Label, Value, Speed, Min, Max)`、`DragFloat3(Id, Label, Value, Speed)`、`ColorEdit4(Id, Label, Value)`、`Image(Id, Texture, W, H, bFillAvailable = false)`、`InputText(Id, Label, InitialText)`、`Selectable(Id, Label, bSelected)`、`Separator()`、`SameLine()`、`Spacing()`、`ProgressBar(Fraction, OverlayText)`；
  - 容器节点：`FUINode& AddCollapsingHeader(Id, Label, bDefaultOpen = true)`、`FUINode& AddTreeNode(Id, Label, bDefaultOpen = false)`，并支持 `FUIBuilder Sub(Node.Children)` 嵌套构建！
  - `std::vector<FUINode> TakeNodes()` 移交根节点列表。
- **`IUIService`**（由 `UI.dll` 注册）：
  - `RegisterView(const FUIViewDesc& Desc)` / `UnregisterView(std::string_view ViewId)` / `SetViewVisible(std::string_view ViewId, bool bVisible)`
  - `UpdateViewTree(std::string_view ViewId, std::vector<FUINode> Children)`（独占写锁替换树）
  - `PushEvent(FUIEvent Event)`（入队到对应 View 的事件队列）
  - `DrainEvents(std::string_view ViewId, std::vector<FUIEvent>& OutEvents)`（所有者线程排干）
  - `SnapshotViewsForScope(std::string_view RenderScope, std::vector<FUIViewSnapshot>& OutViews) const`（共享读锁拷贝快照；`RenderScope` 为空或 View 的 `RenderScope` 为空或相等即命中）
  - `[[nodiscard]] virtual std::size_t GetViewCount() const noexcept = 0;`
  - 便捷：`inline IUIService* GetUIService() noexcept { return GetService<IUIService>(); }`
- **`IUIFeatureService`**（定义在同一头中，由 `UIFeature.dll` 实现并注册，供未来 `EditorCore` 与 Demo 控制 UI 渲染）：
  - `SetRenderScope(std::string_view Scope)` / `GetRenderScope() const`
  - `SetDockspaceEnabled(bool bEnabled)` / `IsDockspaceEnabled() const noexcept`
  - `SetMainMenuItems(std::vector<std::pair<std::string, std::vector<std::pair<std::string, std::string>>>> Menus)`（极简声明式顶栏菜单：MenuTitle → `{ ActionId, ItemLabel }`，点击时向 `"__MainMenu__"` View 推送 `EUIEventType::MenuAction` 事件，让 `EditorCore` 也 0 行 ImGui！）
  - `[[nodiscard]] virtual bool WantCaptureMouse() const noexcept = 0;`
  - `[[nodiscard]] virtual bool WantCaptureKeyboard() const noexcept = 0;`
  - 便捷：`inline IUIFeatureService* GetUIFeatureService() noexcept { return GetService<IUIFeatureService>(); }`

---

## 3. `UIFeature.dll` 实现规范（`Plugins/GameEngine/UIFeature/`）

### 3.1 `CMakeLists.txt`
- `maho_add_plugin(NAME UIFeature TYPE Runtime SOURCES Private/UIRenderer.cpp Private/UIFeatureModule.cpp ${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui.cpp ${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_draw.cpp ${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_tables.cpp ${CMAKE_SOURCE_DIR}/ThirdParty/imgui/imgui_widgets.cpp PRIVATE_DEPS UI.Interfaces Render.Interfaces RHI.Interfaces Platform.Interfaces Log.Interfaces Math)`；
- `target_include_directories(UIFeature PRIVATE "${CMAKE_SOURCE_DIR}/ThirdParty/imgui")`；
- 对 ImGui 4 个第三方 `.cpp` 用 `set_source_files_properties(... PROPERTIES COMPILE_OPTIONS "/W0")`（MSVC 下只静默第三方源码，本项目自己的 `UIRenderer.cpp` / `UIFeatureModule.cpp` 仍严格保持 `/W4` 0 Warning！）。
- 模块依赖：`{ "Render", "UI", "Platform", "RHI", "Log", nullptr }`。

### 3.2 `UIRenderer.h/.cpp`（纯 `IRHI` 渲染 `ImDrawData`，零 `imgui_impl_vulkan`！）
1. **ImTextureID ↔ `FRHITextureHandle` 零指针编解码**：
   ```cpp
   inline ImTextureID EncodeTextureId(FRHITextureHandle Handle) noexcept
   {
       return static_cast<ImTextureID>((static_cast<std::uint64_t>(Handle.Generation) << 32) | Handle.Index);
   }
   inline FRHITextureHandle DecodeTextureId(ImTextureID Id) noexcept
   {
       const auto Raw = static_cast<std::uint64_t>(Id);
       return FRHITextureHandle{ static_cast<std::uint32_t>(Raw & 0xFFFFFFFFu),
                                 static_cast<std::uint32_t>(Raw >> 32) };
   }
   ```
2. **字体图集上传**：
   - `io.Fonts->GetTexDataAsRGBA32(&Pixels, &W, &H)` → `RHI.CreateTexture({ W, H, 1, R8G8B8A8_UNorm, Sampled | TransferDst })` → `RHI.UploadTexture(FontTex, span, {}, ShaderRead)` → `io.Fonts->SetTexID(EncodeTextureId(FontTex))`。
3. **UI GLSL 450 着色器**（经 `Render.CompileGlslToSpirv`，自动编成 Vulkan 1.1 兼容的 SPIR-V 1.3）：
   - Vertex：
     - `layout(location = 0) in vec2 aPos;`
     - `layout(location = 1) in vec2 aUV;`
     - `layout(location = 2) in uint aColor;`（注意 `ImDrawVert::col` 为 32 位 packed RGBA/ABGR，`ERHIVertexFormat::UInt32`；在 VS 中手动解包：`vec4((aColor & 0xFFu), ((aColor >> 8u) & 0xFFu), ((aColor >> 16u) & 0xFFu), ((aColor >> 24u) & 0xFFu)) / 255.0` — 避免额外扩展 `ERHIVertexFormat`！）
     - `layout(push_constant) uniform UIPush { vec2 uScale; vec2 uTranslate; } uPC;`（16 字节！）
     - `gl_Position = vec4(aPos * uPC.uScale + uPC.uTranslate, 0.0, 1.0);`
   - Fragment：
     - `layout(set = 0, binding = 4) uniform sampler2D uFontTex;`
     - `OutColor = vColor * texture(uFontTex, vUV);`
4. **Pipeline 配置**：
   - `ColorFormat = Render.GetSceneColorFormat()`、`DepthFormat = ERHIFormat::Unknown`（注意 UI Pass **只绑 Color 附件、不绑 Depth 附件**，所以 `DepthFormat` 必须为 `Unknown`，在 Mobile 1.1 兼容 RenderPass 与 Desktop 1.3 Dynamic Rendering 下都 100% 匹配！）；
   - `bDepthTest = false`、`bDepthWrite = false`、`bAlphaBlend = true`、`CullMode = ERHICullMode::None`；
   - `PushConstantBytes = 16`、`UniformBindingCount = 0`、`SampledTextureBindingCount = 1`。
5. **Per-Slot 动态 VB/IB + 录制**：
   - 每个 `Slot (0..K-1)` 维护 `VertexBuffer` / `VertexCapacityBytes`、`IndexBuffer` / `IndexCapacityBytes`（`CpuToGpu`，`Vertex` / `Index`）；若本帧 `TotalVtxCount * sizeof(ImDrawVert)` 超过容量则按 2 倍扩容（旧缓冲调 `RHI.DestroyBuffer` 走两轮延迟销毁）；
   - 在 `SetupPasses` 里先于 Worker 线程完成 ImGui 帧构建（`ImGui::NewFrame()` → 翻译所有 View 快照 → `ImGui::Render()`），并将当前帧的 `ImDrawData` 打包成一份轻量的值快照 `FUIDrawPacket`（`Vertices`, `Indices`, `DrawCommands`, `DisplayPos`, `DisplaySize`, `Scale`, `Translate`）移动进 RDG Pass Execute 闭包（**这样 ImGui 上下文严格只在提交线程单线程访问，Worker 线程零触碰 `ImGuiContext*`，彻底杜绝线程安全问题！**）；
   - Execute 阶段：上传 `Vertices`/`Indices` 到 `Slot` 缓冲 → `BeginRendering`（仅 Color 附件 `LoadOp::Load`、`StoreOp::Store`，`DepthAttachment = nullptr`）→ `SetViewport` → `BindPipeline` → `PushConstants(16B)` → `BindVertexBuffer(0, VB)` → `BindIndexBuffer(IB, 0, sizeof(ImDrawIdx) == 4)` → 逐 `DrawCommand` 裁切 `SetScissor`（跳过宽或高 <= 0 的空裁切！）→ `BindSampledTexture(0, Cmd.Texture, ERHISamplerType::LinearClamp)` → `DrawIndexed(...)` → `EndRendering`。

### 3.3 `UIFeatureModule.cpp`（输入映射 + 树翻译 + Dockspace）
- 消费 `IPlatform::ReadInputFrames(InputCursor, Scratch)`：把 Win32 `VK_*` 映射为 `ImGuiKey`（覆盖字母、数字、方向键、Backspace/Delete/Enter/Tab/Escape/Ctrl/Shift/Alt/F1-F12）、`CharInput` → `io.AddInputCharacter`、`MouseMove` / `MouseButtonDown/Up` / `MouseWheel` / `WindowFocus`；
- 禁用磁盘 `.ini` 写乱临时目录：`io.IniFilename = nullptr;`；
- `InputText` 状态缓存：每个 `(ViewId, NodeId)` 在翻译器侧保有一份编辑缓冲区（只在节点未聚焦时从 `Node.TextValue` 同步），按 Enter 提交时推送 `EUIEventType::TextSubmitted`；
- `Image` 节点带 `bFillAvailable == true` 时，取 `ImGui::GetContentRegionAvail()`，尺寸变化（且 > 0）时推送 `EUIEventType::ViewportResized`（带 `Width`, `Height`），并用 `ImGui::Image(EncodeTextureId(Node.Texture), Avail)` 绘制；
- 若 `bDockspaceEnabled` 开启，在翻译所有 View 前调用 `ImGui::DockSpaceOverViewport(0, ImGui::GetMainViewport(), ImGuiDockNodeFlags_PassthruCentralNode)`，若有 `MainMenuItems` 则绘制 `ImGui::BeginMainMenuBar()`。

---

## 4. 验收要求（全部本机实测）

1. **`MahoSandbox`**：新增 `TestUIPluginStandalone()`（无窗口、无 ImGui，验证 `UI.dll` 注册/更新树/跨线程并发快照/事件队列 `PushEvent`+`DrainEvents`/安全卸载）；
2. **`MahoScene3DDemo`**：
   - 安装全部 13 个匿名插件（含 `"UI"`、`"UIFeature"`）；
   - 注册一个 `"Scene3D.HUD"` Overlay View（显示 FeatureLevel、实体数、帧数、VSync Checkbox、以及棋盘格贴图缩略图 `Image`），每帧 `UpdateViewTree` + `DrainEvents`；
   - 在 `--test-hotreload` 中同时验证 `MeshFeature` 和 `UIFeature` 运行期热卸载与热重装（0 崩溃、0 Validation Error）；
   - **Desktop 1.3 & Mobile 1.1 双档** + `--headless` + `--test-hotreload` + `--test-resize` + `--dump-trace`（Trace 中应同时出现 `Motion.Integrate`、`SceneMirror.PublishSnapshot`、`Render.SceneClearPass`、`MeshFeature.DrawMeshes`、`UIFeature.DrawUI`、`Render.PresentPass`、`Render.SubmitFrame`！）全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
3. **全 5 矩阵编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
4. **PE 导入表验证（`dumpbin /DEPENDENTS`）**：
   - `UI.dll` 仅含 `MahoCore.dll` + CRT/KERNEL32（零 ImGui、零 RHI/Render）；
   - `UIFeature.dll` 仅含 `MahoCore.dll` + CRT/KERNEL32（零 `UI.dll` / `Render.dll` / `RHI.dll` / `Platform.dll` / `vulkan-1.dll`）；
   - `MahoScene3DDemo.exe` 零插件导入；
5. 更新 `docs/M3_HANDOFF.md` 追加 Step 3.2 报告。
