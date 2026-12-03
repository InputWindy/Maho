# Maho — 编辑器渲染隔离、主 DockSpace 固定 Viewport 与 IO 接管修复执行文档

> **问题根因（对应用户反馈的 3 个缺陷）**：
> 1. **Game 画面与 Editor UI 叠在一起**：此前 `UIFeature` 只有一个单 `ImGuiContext`，开启 Editor 后只切了 `RenderScope="Editor"`（Game UI 消失），且所有面板全部未停靠成浮动窗、铺满窗口叠加在一起；正确的老 Maho 架构是 **Game（3D + Game UI）渲染到独立的 Game RT（`ViewportColor`）**，**Editor（独立 `EditorContext`）渲染到主窗口 `SceneColor`（用 Editor 深色底板清屏）**，并在固定 `Viewport` 面板内通过 `UI::Image` 展示 `ViewportColor`。
> 2. **`Viewport` 可被拖出、不是主 DockSpace**：此前 `UIFeature` 只调了裸 `DockSpaceOverViewport` 且从不调 `DockBuilder` / `SetNextWindowDockID`，也没锁死中心 `Viewport`，导致 `Viewport` 与其他面板全是浮动窗；正确行为是 **主全屏 DockSpace 承载固定嵌入中心节点的 `Viewport`（禁止拖出 `NoUndocking | NoMove | NoCollapse`），其余编辑器面板（Inspector / Console / Plugins）默认停靠并在 `Viewport` 周边 Dock**。
> 3. **ImGui IO 接管权未区分 Runtime 与 Editor**：原 Maho 在未加载 Editor 时由 Render（`UIFeature`）直接接管 ImGui IO；加载 Editor 插件后由 **Editor 接管原始 `IPlatform` IO**，并把落入 `Viewport` 面板矩形内的鼠标/键盘输入重映射到 Game 坐标空间转发给 Game UI 上下文；卸载 Editor 后 IO 权自动交还 Render。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Plugins/Editor/*` 与 `Plugins/GameEngine/UI/Public/` 绝对零 `<imgui.h>`、零 `ImGui::*`、零 `Delegate`**——全部 ImGui 双上下文（`GameContext` + `EditorContext`）与 `DockBuilder` 逻辑严格封装在唯一的 ImGui 边界 **`Plugins/GameEngine/UIFeature/Private/`** 内；
3. **零跨插件 `.lib` 导入**（`dumpbin /DEPENDENTS` 核查 `UIFeature.dll` / `EditorCore.dll` / `EditorViewport.dll` / `MahoEditorApp.exe`）；
4. **保持 `EditorApp` 默认窗口为 `150x150`**（用户上一轮明确要求，不可改回 `1280x720`；同时 `DockBuilder` 与视口矩形映射在 `150x150` 小窗口下必须 0 崩溃、0 Assert、0 Validation Error）；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**。

---

## 1. 需要修改的文件清单

1. `Plugins/GameEngine/UI/Public/UI/IUI.h`
2. `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp`（可按需拆辅助函数到私有头，保持清晰）
3. `Plugins/GameEngine/Render/Public/Render/IRender.h` & `Private/RenderModule.cpp`（支持设置主窗口清屏色，使 Editor 模式主窗口底板用老 Maho 深黑底色而非蓝灰 3D 背景）
4. `Plugins/Editor/EditorCore/Public/EditorCore/IEditor.h` & `Private/EditorCoreModule.cpp`
5. `Plugins/Editor/EditorViewport/Private/EditorViewportModule.cpp`
6. `Plugins/Editor/EditorInspector/Private/EditorInspectorModule.cpp`
7. `Plugins/Editor/EditorConsole/Private/EditorConsoleModule.cpp`
8. `Plugins/Editor/EditorPlugins/Private/EditorPluginsModule.cpp`
9. `Samples/EditorApp/Private/Main.cpp`（加入一条 Game HUD View 验证“Game 3D + Game UI 一起渲染到独立 Game RT，再嵌进固定 Viewport 面板”以及 IO 接管与主 DockSpace 断言！）
10. `docs/M3_HANDOFF.md`（追加本次修复记录）

---

## 2. 三大修复的精确设计规范

### 2.1 修复 ①：双 ImGui 上下文 + Game RT 与 Editor RT 彻底分离

1. **在 `UI/Public/UI/IUI.h` 增量（零 ImGui 类型）**：
   - 新增停靠区声明与窗口锁标志：
     ```cpp
     enum class EUIDockZoneType : std::uint8_t
     {
         None         = 0,
         CenterLocked = 1, // 主中心固定嵌入区（Viewport 专用：不可拖出、不可关闭、不可折叠）
         Left         = 2,
         Right        = 3,
         Bottom       = 4,
     };
     ```
   - 在 `FUIViewDesc` 新增字段（带默认值，向后兼容）：
     - `EUIDockZoneType DockZone = EUIDockZoneType::None;`
     - `bool bNoMove     = false;`
     - `bool bNoCollapse = false;`
     - `bool bLockDocked = false;`（`true` 时禁止从 DockSpace 拖出）
   - 在 `FUIEvent` 新增字段（或沿用 `X/Y/Width/Height`）：
     - `float PosX = 0.0f;`
     - `float PosY = 0.0f;`
     - `bool  bHovered = false;`
     - 当 `Image` 带 `bFillAvailable == true` 时，每帧（或尺寸/位置/悬停变化时）发 `EUIEventType::ViewportResized`（携带屏幕空间矩形 `PosX, PosY, Width, Height` 以及 `bHovered`），供 `EditorViewport` 上报给 `EditorCore` 做精确坐标重映射！
   - 新增 IO 接管状态与转发结构体（供 `EditorCore` 接管 ImGui IO）：
     ```cpp
     enum class EUIInputOwnerType : std::uint8_t
     {
         Render = 0, // 未加载 Editor：Render/UIFeature 直接消费 IPlatform IO 到 Game 上下文
         Editor = 1, // 已加载 Editor：Editor 接管原始 IPlatform IO 到 Editor 上下文，并重映射转发给 Game 上下文
     };

     struct FUIForwardedGameInput
     {
         bool  bValid        = false; // true = Viewport 矩形有效，鼠标坐标已重映射
         bool  bViewportHovered = false;
         float MouseX        = 0.0f;  // 已重映射到 Game RT 像素空间
         float MouseY        = 0.0f;
         bool  MouseButtons[3] = { false, false, false };
         float WheelDelta    = 0.0f;
     };
     ```
   - 在 `IUIFeatureService` 新增：
     - `virtual void SetEditorHostEnabled(bool bEnabled) = 0;`（开启/关闭 Editor 双上下文宿主模式：开启后 `InputOwner` 自动切为 `Editor`，同时渲染 Game UI 到 `ViewportColor` + Editor UI 到 `SceneColor`；关闭后恢复 `InputOwner = Render`，退回单上下文 Game 模式）
     - `[[nodiscard]] virtual bool IsEditorHostEnabled() const noexcept = 0;`
     - `[[nodiscard]] virtual EUIInputOwnerType GetInputOwner() const noexcept = 0;`
     - `virtual void ForwardGameInputFromEditor(const FUIForwardedGameInput& Input) = 0;`
     - `virtual void SetViewportScreenRect(float X, float Y, float W, float H, bool bHovered) = 0;`（也可由 `UIFeature` 自己直接从 `Viewport` Image 的 `GetItemRectMin/Size` 捕获并暴露只读查询 `GetViewportScreenRect(...)`，同时保留 `EditorCore` 显式写入接口，确保 0 帧延迟！）

2. **`UIFeatureModule.cpp` 双上下文与双 Pass 架构**：
   - `UIFeatureModule` 持有：
     - `ImGuiContext* GameContext`（始终存在，默认 `EUIThemeType::Default`，渲染 `RenderScope = "Game"`）；
     - `ImGuiContext* EditorContext`（在 `Startup` 创建，应用 `EUIThemeType::MahoEditorDark`，开启 `ImGuiConfigFlags_DockingEnable`，渲染 `RenderScope = "Editor"`；两个 Context 共用同一张字体图集 `FontTexture`！注意两个 Context 各自初始化自己的 `Fonts` 并上传或共享同尺寸图集 —— **最稳妥做法**：`FUIRenderer` 给每个 Context 各自调 `CreateFontTexture` 或确保两者都 `SetTexID(EncodeTextureId(FontTexture))` 且用默认无参数 `GetTexDataAsRGBA32` 生成完全相同的 512×64 图集后统一绑定 `FontTexture`，验证 0 Validation Error！）；
   - **`SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)` 精确流水线**：
     - **分支 A：非 Editor 模式（`!bEditorHostEnabled` — 如 `MahoScene3DDemo`）**：
       - `InputOwner == EUIInputOwnerType::Render`；
       - `GameContext` 直接从 `IPlatform::ReadInputFrames` 消费全部输入；
       - 调度 1 个 RDG Pass `"UIFeature.DrawUI"`：写 `RDG.GetSceneColor()`（`LoadOp::Load`），行为与既有 Runtime 100% 一致！
     - **分支 B：Editor 模式（`bEditorHostEnabled == true` — 如 `MahoEditorApp`）**：
       - `InputOwner == EUIInputOwnerType::Editor`；
       - **1) Game UI Pass（`"UIFeature.DrawGameUI"`）**：
         - 写入目标：**`RDG.GetViewportColor()`**（`Extent = RDG.GetViewportExtent()`），**绝不碰 `SceneColor`！**
         - `GameContext` 不直接读 `IPlatform` 原始鼠标，而是使用 Editor 转发的 `ForwardedGameInput`（坐标已在 `[0, ViewportW] × [0, ViewportH]` 内，只有 `bViewportHovered` 时响应悬停/点击；按键事件仅在 Viewport 聚焦/悬停时投递）；
         - 翻译 `RenderScope = "Game"` 的全部 View，绘制叠加在 `MeshFeature.DrawMeshes` 之后的 `ViewportColor` 上！
       - **2) Editor UI Pass（`"UIFeature.DrawEditorUI"`，兼容旧 Trace 名可保留 `"UIFeature.DrawUI"` 或额外保留两者，注意与 `EditorApp` Trace 检查对齐！）**：
         - Setup 声明：
           - `Pass.ReadTexture(RDG.GetViewportColor(), ERHITextureState::ShaderRead);`（RDG 自动在 `DrawGameUI` 后插入 `ColorAttachment -> ShaderRead` 屏障！）；
           - `Pass.WriteTexture(RDG.GetSceneColor(), ERHITextureState::ColorAttachment);`；
         - `EditorContext` 直接接管 `IPlatform::ReadInputFrames` 消费全部原始 OS 输入（DisplaySize = 窗口 `RDG.GetRenderExtent()`）；
         - 绘制主全屏 `DockSpace` + 顶栏主菜单 + `RenderScope = "Editor"` 的全部面板（其中固定在中心节点的 `Viewport` 面板用 `UI::Image` 采样 `ViewportColor`！）；
         - 把最终 Editor 画面画到 `SceneColor`（由 `SceneClearPass` 清成 Editor 深色底板 `#0E0E10`），再由 `PresentPass` Blit 到 Swapchain！

3. **`RenderModule.cpp` 清屏底色小支持**：
   - `IRenderService` 增加 `virtual void SetSceneClearColor(FRHIClearColor Color) noexcept = 0;`（默认保持 `{0.08f, 0.10f, 0.14f, 1.0f}`）；
   - `EditorCore::Initialize` 把主窗口 `SceneColor` 清屏色设为老 Maho 编辑器暗黑底板 `{ 0.055f, 0.055f, 0.063f, 1.0f }`（`ViewportColor` 仍保持 3D 场景的深蓝灰 `{ 0.08f, 0.10f, 0.14f, 1.0f }`），彻底区分编辑器外壳底板与 3D 场景画布！

---

### 2.2 修复 ②：Viewport 固定嵌入主 DockSpace，禁止拖出，其余面板只能围绕 Viewport Dock

在 `UIFeatureModule.cpp` 的 `EditorContext` 帧构建中（需要 `#include <imgui_internal.h>`，它已经存在于 `ThirdParty/imgui/`，且严格留在 `UIFeature/Private/` 内）：

1. **全屏主 DockSpace 宿主窗口（参考老 Maho `ExampleEditor.cpp:1139-1156`）**：
   - 先画顶栏主菜单 `BuildMainMenuBar()`（这样 `MainViewport->WorkPos / WorkSize` 自动扣掉菜单栏高度）；
   - 构造全屏无边框宿主窗 `"EditorMainDockHost"`：
     - `ImGui::SetNextWindowPos(VP->WorkPos)`、`ImGui::SetNextWindowSize(VP->WorkSize)`、`ImGui::SetNextWindowViewport(VP->ID)`；
     - Flags：`NoDocking | NoTitleBar | NoCollapse | NoResize | NoMove | NoBringToFrontOnFocus | NoNavFocus`；
     - `WindowRounding = 0, WindowBorderSize = 0, WindowPadding = (0, 0)`；
     - 内部调用 `ImGuiID MainDockId = ImGui::GetID("MahoEditorMainDockSpace");`
     - **首次布局构建（`!bDockLayoutBuilt`）**：
       ```cpp
       ImGui::DockBuilderRemoveNode(MainDockId);
       ImGui::DockBuilderAddNode(MainDockId, ImGuiDockNodeFlags_DockSpace);
       ImGui::DockBuilderSetNodeSize(MainDockId, VP->WorkSize);

       ImGuiID DockCenter = MainDockId;
       ImGuiID DockRight  = ImGui::DockBuilderSplitNode(DockCenter, ImGuiDir_Right,  0.26f, nullptr, &DockCenter);
       ImGuiID DockBottom = ImGui::DockBuilderSplitNode(DockCenter, ImGuiDir_Down,   0.26f, nullptr, &DockCenter);
       ImGuiID DockLeft   = ImGui::DockBuilderSplitNode(DockCenter, ImGuiDir_Left,   0.22f, nullptr, &DockCenter);

       // 锁死中心节点作为固定 Viewport 主区：禁止拖出、禁止关闭、始终保留中心区
       if (ImGuiDockNode* CenterNode = ImGui::DockBuilderGetNode(DockCenter))
       {
           CenterNode->LocalFlags |= ImGuiDockNodeFlags_CentralNode
                                  |  ImGuiDockNodeFlags_NoUndocking
                                  |  ImGuiDockNodeFlags_NoCloseButton;
       }
       ImGui::DockBuilderFinish(MainDockId);
       bDockLayoutBuilt = true;
       ```
       - 保存 `DockNodeCenter`, `DockNodeLeft`, `DockNodeRight`, `DockNodeBottom`！
     - 调用 `ImGui::DockSpace(MainDockId, ImVec2(0.0f, 0.0f), ImGuiDockNodeFlags_NoWindowMenuButton)`（注意**不要**加 `PassthruCentralNode` 让底层透明露馅，或让中心由 Viewport 填满！）。
2. **各面板按 `Desc.DockZone` 自动入位 + 锁死 `CenterLocked`**：
   - 当翻译 `Editor` 作用域的每个 View 时：
     - 若 `Desc.DockZone == EUIDockZoneType::CenterLocked`（即 `EditorViewport`）：
       - 强制 `ImGui::SetNextWindowDockID(DockNodeCenter, ImGuiCond_Always)`（**每帧绑定在中心主 Dock 节点，绝不可能漂浮或被拖离主 DockSpace！**）；
       - 设置 `ImGuiWindowClass WinClass{}; WinClass.DockNodeFlagsOverrideSet = ImGuiDockNodeFlags_NoUndocking | ImGuiDockNodeFlags_NoCloseButton; ImGui::SetNextWindowClass(&WinClass);`；
       - 加上 `ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse`；
       - 窗口标题用稳定标识 `Viewport###Editor.Viewport`。
     - 若 `Desc.DockZone` 为 `Left` / `Right` / `Bottom`：
       - 首次（`ImGuiCond_FirstUseEver`）调 `ImGui::SetNextWindowDockID(TargetZoneNode, ImGuiCond_FirstUseEver)`，让 `EditorInspector` 默认停靠右侧、`EditorConsole` 默认停靠底部、`EditorPlugins` 默认停靠左侧；
       - **并限制其余窗口只能停靠在主 DockSpace 内**：给它们设 `ImGuiWindowClass` 或不开启外部 Multi-Viewport（`ImGuiConfigFlags_ViewportsEnable` 本就未开），拖动这些面板时可以自由在 `Viewport` 上下左右或标签页之间重新 Dock，绝不会把 `Viewport` 拖散！
3. **面板声明同步更新**：
   - `EditorViewportModule.cpp`：`Desc.DockZone = EUIDockZoneType::CenterLocked; Desc.bNoMove = true; Desc.bNoCollapse = true; Desc.bLockDocked = true; Desc.bNoPadding = true;`；同时移除顶部那行占空间的 Text 状态条（或者极紧凑保留，推荐像老 Maho `EditorViewport.cpp` 一样让 3D Image 真正贴边铺满 Viewport，零多余文字遮挡画面！）；
   - `EditorInspectorModule.cpp`：`Desc.DockZone = EUIDockZoneType::Right;`；
   - `EditorConsoleModule.cpp`：`Desc.DockZone = EUIDockZoneType::Bottom;`；
   - `EditorPluginsModule.cpp`：`Desc.DockZone = EUIDockZoneType::Left;`。

---

### 2.3 修复 ③：Editor 接管 ImGui IO + 坐标重映射转发给 Game 上下文

1. **`EditorCore::Initialize`**：
   - 调用 `UIFeature->SetEditorHostEnabled(true)`（接管 ImGui IO：`GetInputOwner() == EUIInputOwnerType::Editor`）；
   - 开启 `Render->SetViewportRenderMode(true, KDefaultViewportExtent)`，并设置 `Render->SetSceneClearColor({ 0.055f, 0.055f, 0.063f, 1.0f })`；
2. **`EditorCore::Shutdown`**：
   - 调用 `UIFeature->SetEditorHostEnabled(false)`（将 ImGui IO 优雅交还给 Render：`GetInputOwner() == EUIInputOwnerType::Render`）；
   - 关闭 `Render->SetViewportRenderMode(false)` 并恢复默认清屏色；
3. **`EditorViewport` 相机输入门控与 Game IO 转发**：
   - `EditorViewport` 从 `"Editor.Viewport"` 的 `ViewportResized` 事件拿到最新屏幕空间矩形 `(VpX, VpY, VpW, VpH)` 和 `bHovered`；
   - **相机漫游仅在鼠标悬停/右键按在 Viewport 矩形内时响应**（点击 Inspector/Console/Plugins 时绝不误触 3D 相机！）；
   - 同时由 `EditorCore::Tick` / `EditorViewport` 把当前 `IPlatform` 鼠标位置按 `(MouseX - VpX) / VpW * GameRT_W`、`(MouseY - VpY) / VpH * GameRT_H` 夹取重映射后，通过 `UIFeature->ForwardGameInputFromEditor(...)` 喂给 `GameContext`（完全还原老 Maho `ExampleEditor::EditorInput` 的重映射契约！）。

---

## 3. 验收要求（全部本机实测）

1. **`MahoEditorApp` 增强自动化断言**：
   - 断言开启 Editor 后：`UIFeature->IsEditorHostEnabled() == true` 且 `UIFeature->GetInputOwner() == EUIInputOwnerType::Editor`；
   - 在 `MahoEditorApp` 中额外注册 1 个 `"Game.Hud"` View（`RenderScope = "Game"`, `bOverlay = true`），验证 **Game UI 渲染到 `ViewportColor`（而不是 `SceneColor`）**，且 Chrome Trace 中同时命中 `UIFeature.DrawGameUI` 与 `UIFeature.DrawUI`（Editor UI Pass，保持名称兼容）以及 `Render.ViewportClearPass`、`MeshFeature.DrawMeshes`、`Render.SceneClearPass`、`Render.PresentPass`、`Render.SubmitFrame`；
   - 断言退出 `Editor->Shutdown()` 后：`UIFeature->IsEditorHostEnabled() == false` 且 `UIFeature->GetInputOwner() == EUIInputOwnerType::Render`（IO 权完整交还 Render！）；
   - 在 `MahoScene3DDemo`（未加载 Editor）中验证 `UIFeature->GetInputOwner() == EUIInputOwnerType::Render` 且 Game 模式 100% 不受影响；
2. **编译与全矩阵实测**：
   - `editor-debug`、`editor-release`、`runtime-debug`、`runtime-release`、`runtime-shipping` 全部 **0 Error / 0 Warning**；
   - `MahoEditorApp`（`editor/Debug` Desktop & Mobile 40f、`editor/Release` Desktop 30f、Headless Mobile 40f，全开 `--test-assets --test-panels --test-hotreload --test-resize --dump-trace`）全部 **0 Failures / 0 Validation Error / 0 Validation Warning**（在默认 `150x150` 窗口和 `--width=1280 --height=720` 或常规窗口均稳定无错）；
   - 回归 `MahoScene3DDemo`（Desktop & Mobile）、`MahoSandbox` 全绿；
   - 静态核查：`Plugins/Editor/` 与 `UI/Public/` 零 `<imgui.h>`、零 `ImGui::`、零 `\bKind\b`；`Engine/Core/` 与 `Engine/Runtime/` 零改动；`dumpbin /DEPENDENTS` 零跨插件 `.lib` 导入；
3. 更新 `docs/M3_HANDOFF.md` 追加本次修复记录。
