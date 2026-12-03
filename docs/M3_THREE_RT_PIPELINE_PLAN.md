# Maho — 对齐老 Maho 的三层独立 RT 合成管线执行文档

> **核心目标**：彻底对齐老 Maho 的离屏合成架构，**杜绝任何 3D 场景与 UI 在同一张 RT 上叠加绘制**——无论是否开启 Editor，3D 画面永远画在独立的 3D RT 上，再由 UI 通过 `ImGui::Image` 采样合成到独立的 UI RT 上。

---

## 1. 目标三层独立 RT 管线（对标老 Maho `UIFeature.cpp` + `ExampleEditor.cpp`）

```text
[Pass 1: 3D 场景]   MeshFeature   ───► Scene3DColor (纯 3D 画面 RT + Scene3DDepth，绝不叠画 UI！)
                                             │ (RDG 自动插入 ColorAttachment -> ShaderRead)
[Pass 2: Game UI]   UIFeature     ───► GameCompositeColor (Clear 黑底 -> 全屏 ##SceneBackground 用
                                             AddImage 采样 Scene3DColor -> 上面画 Scope="Game" UI)
                                             │
                       ┌─────────────────────┴─────────────────────┐
                       ▼ (未开 Editor)                              ▼ (开了 Editor，ShaderRead 采样)
            PresentSource = GameCompositeColor        [Pass 3: Editor UI] UIFeature (EditorContext)
            (热卸载 UIFeature 时自动回退 Scene3DColor)   ───► EditorCompositeColor (Clear 老 Maho 深黑底板
                                                               -> 主菜单 + 主 DockSpace + 固定中心 Viewport
                                                                  用 UI::Image 采样 GameCompositeColor + 四周面板)
                                                                            │
                                                                            ▼
                                                                 PresentSource = EditorCompositeColor
```

---

## 2. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Plugins/Editor/*` 与 `Plugins/GameEngine/UI/Public/` 绝对零 `<imgui.h>`、零 `ImGui::*`、零 `Delegate`**；
3. **零跨插件 `.lib` 导入**（`dumpbin /DEPENDENTS` 核查）；
4. **保持 `Samples/EditorApp/Config/EditorApp.ini` 默认窗口 `150x150` 不变**；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**；
6. **Desktop 1.3 + Mobile 1.1 双档同步通过**（注意 `FUIRenderer::Draw` 的 `LoadOp` 改为支持 `ERHILoadOp::Clear` 传清屏色，这样 `GameCompositeColor` 和 `EditorCompositeColor` 都无需单独的 ClearPass，直接由 UI Pass 自己 Clear + 画底图 + 画控件，一步到位且 Mobile RenderPassCache 自动适配！）。

---

## 3. 精确修改设计

### 3.1 `Render` 接口与实现（`Plugins/GameEngine/Render/`）

1. **`Public/Render/IRender.h`**：
   - `IRDGBuilder` 提供清晰的 3 层 RT 句柄与可切换 Present 源：
     - 保留原有 `GetSceneColor()` / `GetSceneDepth()` / `GetRenderExtent()` / `GetViewportColor()` / `GetViewportDepth()` / `GetViewportExtent()` / `IsViewportSeparate()` 以兼容既有调用，同时明确语义或新增：
       - `GetViewportColor()` / `GetViewportDepth()` / `GetViewportExtent()`：**纯 3D 场景 RT**（`Scene3DColor`/`Scene3DDepth`，Usage 必须包含 `ColorAttachment | Sampled | TransferSrc`！Game 模式下尺寸等于窗口尺寸，Editor 模式下尺寸等于 Viewport 面板尺寸）；
       - `GetGameCompositeColor()`：**Game 最终合成 RT**（与 `Scene3DColor` 同尺寸，Usage = `ColorAttachment | Sampled | TransferSrc`，每帧由 `UIFeature` 用 `AddImage(Scene3DColor)` + Game UI 合成）；
       - `GetSceneColor()`：**最终主窗口画布 RT**（窗口尺寸，Usage = `ColorAttachment | TransferSrc`，Editor 模式下即 `EditorCompositeColor`）；
       - `SetPresentSource(FRDGTextureHandle Handle)` / `GetPresentSource() const noexcept`：动态指定本帧 `Render.PresentPass` 要 Blit 到 Swapchain 的 RDG 纹理句柄！（默认指向 `GetViewportColor()`，保证即使热卸载 `UIFeature.dll` 也能直接呈现纯 3D 画面，绝不黑屏！）
   - `IRenderService` 新增：
     - `[[nodiscard]] virtual FRHITextureHandle GetGameCompositeTexture(std::size_t Slot) const noexcept = 0;`（返回该 Slot 的 `GameCompositeColor` 句柄；若 `UIFeature` 未安装或未产出合成结果，可由 `EditorViewport` 回退取 `GetViewportColorTexture(Slot)`）。
2. **`RDGBuilder.h/.cpp` & `RenderModule.cpp`**：
   - RDG 固定 5 个持久槽（`KRDGPersistentSlots = 5`，瞬态纹理从槽 5 开始）：
     - 槽 `0`：`SceneColor`（窗口尺寸，Editor 模式下即 `EditorCompositeColor`）
     - 槽 `1`：`SceneDepth`（窗口尺寸，Game 模式 3D 深度）
     - 槽 `2`：`ViewportColor`（Editor 模式下独立 3D 颜色 RT，Usage = `ColorAttachment | Sampled | TransferSrc`）
     - 槽 `3`：`ViewportDepth`（Editor 模式下独立 3D 深度 RT）
     - 槽 `4`：`GameCompositeColor`（与当前 3D 尺寸一致：**Game 模式 = 窗口尺寸，Editor 模式 = Viewport 面板尺寸**！Usage = `ColorAttachment | Sampled | TransferSrc`；当窗口或 Viewport 尺寸变化时同步重建，走两轮延迟销毁！）
   - **确保 `SceneColor` 的 Usage 也包含 `ERHITextureUsage::Sampled`**（在 Game 模式下 `GetViewportColor()` == `SceneColor`，`UIFeature` 要对它做 `ShaderRead` 采样到 `GameCompositeColor`！）；
   - 每帧 `BeginFrame` 默认把 `PresentSource = GetViewportColor()`（纯 3D RT）；
   - `AddPresentPass` 读取 `Builder.GetPresentSource()`（而不是写死 `SceneColors[Slot]`！）：
     - 对 `PresentHandle = Builder.GetPresentSource()` 声明 `Pass.ReadTexture(PresentHandle, ERHITextureState::TransferSrc)`；
     - 解析其底层 `FRHITextureHandle PresentRHI` 传给 `RHI->SubmitFrameAndPresent(Slot, Submit, PresentRHI)`！
   - `SceneClearPass` / `ViewportClearPass`：
     - Game 模式下（`!bViewportSeparate`）：只清 `SceneColor + SceneDepth`（3D 蓝灰底色 + 深度 `1.0`）；
     - Editor 模式下（`bViewportSeparate`）：`ViewportClearPass` 清 `ViewportColor + ViewportDepth`（3D 蓝灰底色 + 深度 `1.0`）；`SceneClearPass` 可保留清 `SceneColor` 为 Editor 深黑底色（或由 `UIFeature.DrawUI` Clear）。

### 3.2 `UIFeature`（`Plugins/GameEngine/UIFeature/`）— 真正用 `AddImage` 采样 3D RT！

1. **`UIRenderer.h/.cpp`**：
   - `FUIRenderer::Draw(...)` 增加参数 `ERHILoadOp LoadOp = ERHILoadOp::Clear` 和 `FRHIClearColor ClearColor = { 0.0f, 0.0f, 0.0f, 1.0f }`；
   - 渲染时使用调用方传入的 `LoadOp` 和 `ClearColor`（不再硬编码 `LoadOp::Load`！因为 `UIFeature` 现在画的是自己独立的 `GameCompositeColor` / `EditorCompositeColor`，必须 Clear 干净后再把底图和 UI 画上去，绝不残留上一帧脏像素！）；
   - 确认即使 `Packet.IsEmpty()`，当 `LoadOp == Clear` 时也执行一次 `BeginRendering(Clear) / EndRendering()`，保证目标纹理处于合法已初始化内容！

2. **`UIFeatureModule.cpp`**：
   - **Game UI 构建（无论是 Game 模式还是 Editor 模式，逻辑完全统一！）**：
     - 在 `GameContext` 的 `ImGui::NewFrame()` 之后，**第一时间插入全屏背景采样窗口 `##SceneBackground`**（逐字对齐老 Maho `UIFeature.cpp:877-895`）：
       ```cpp
       if (Scene3DTexture.IsValid())
       {
           ImGui::SetNextWindowPos(ImVec2(0.0f, 0.0f), ImGuiCond_Always);
           ImGui::SetNextWindowSize(IO.DisplaySize, ImGuiCond_Always);
           ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0.0f, 0.0f));
           ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
           ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
           const ImGuiWindowFlags BgFlags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize
               | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar
               | ImGuiWindowFlags_NoScrollWithMouse | ImGuiWindowFlags_NoCollapse
               | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs
               | ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoDocking
               | ImGuiWindowFlags_NoBackground;
           if (ImGui::Begin("##SceneBackground", nullptr, BgFlags))
           {
               const ImVec2 P0 = ImGui::GetWindowPos();
               const ImVec2 P1 = ImVec2(P0.x + ImGui::GetWindowWidth(), P0.y + ImGui::GetWindowHeight());
               const auto Encoded = (static_cast<std::uint64_t>(Scene3DTexture.Generation) << 32)
                   | static_cast<std::uint64_t>(Scene3DTexture.Index);
               ImGui::GetWindowDrawList()->AddImage(
                   static_cast<ImTextureID>(Encoded), P0, P1,
                   ImVec2(0.0f, 0.0f), ImVec2(1.0f, 1.0f), IM_COL32(255, 255, 255, 255));
           }
           ImGui::End();
           ImGui::PopStyleVar(3);
       }
       ```
     - 随后照常 `TranslateViews(*UIService, Scope, false)` 绘制所有 Game UI 控件在其上方！
   - **`SetupPasses` 两条清晰路径（零反馈环！）**：
     - **Game 模式（`!bEditorHost` — 如 `MahoScene3DDemo`）**：
       - Pass 名保持 `"UIFeature.DrawUI"`（兼容既有 Trace 断言！）；
       - Setup 声明：
         - `Pass.ReadTexture(RDG.GetViewportColor(), ERHITextureState::ShaderRead);`（读取纯 3D 场景 RT `Scene3DColor`！）
         - `Pass.WriteTexture(RDG.GetGameCompositeColor(), ERHITextureState::ColorAttachment);`（写入独立合成靶 `GameCompositeColor`！）
       - `RDG.SetPresentSource(RDG.GetGameCompositeColor());`
       - Execute：用 `LoadOp::Clear`（纯黑底）把 `##SceneBackground (Scene3DColor)` + Game UI 绘制到 `GameCompositeColor`！
       - **效果**：即使在纯 Game 模式下，3D 场景与 UI 也彻底分离在两张 RT 上，3D 画面通过 `ImGui::Image` 采样呈现！
     - **Editor 模式（`bEditorHost == true` — 如 `MahoEditorApp`）**：
       - **Pass A — `"UIFeature.DrawGameUI"`**（当 `bViewportSeparate`）：
         - Setup 声明：`Pass.ReadTexture(RDG.GetViewportColor(), ERHITextureState::ShaderRead)` + `Pass.WriteTexture(RDG.GetGameCompositeColor(), ERHITextureState::ColorAttachment)`；
         - Execute：用 `LoadOp::Clear` 把 `##SceneBackground (ViewportColor)` + Game HUD 绘制到 `GameCompositeColor`！
       - **Pass B — `"UIFeature.DrawUI"`**（Editor 外壳）：
         - Setup 声明：
           - 若 `bViewportSeparate`：`Pass.ReadTexture(RDG.GetGameCompositeColor(), ERHITextureState::ShaderRead)`（注意采样的是合成好的 **`GameCompositeColor`**，含 3D + Game HUD！）；
           - `Pass.WriteTexture(RDG.GetSceneColor(), ERHITextureState::ColorAttachment)`（写入 `EditorCompositeColor`）；
         - `RDG.SetPresentSource(RDG.GetSceneColor());`
         - Execute：用 `LoadOp::Clear`（老 Maho 深黑底板 `{0.055, 0.055, 0.063, 1.0}`）绘制顶栏主菜单 + 主 DockSpace + 固定中心 `Viewport`（内部 `UI::Image` 采样 `GameCompositeColor`）+ Inspector / Console / Plugins 到 `SceneColor`！

### 3.3 `EditorViewportModule.cpp` 与 `Samples/EditorApp/Private/Main.cpp`
- **`EditorViewportModule.cpp`**：
  - `UI::Image("ViewportImage", ...)` 改为优先取 **`Render->GetGameCompositeTexture(Adv.Slot)`**（仅在 `UIFeature` 被卸载或未产出时回退 `Render->GetViewportColorTexture(Adv.Slot)`），这样 Viewport 面板里完整显示 3D 场景 + Game HUD！
- **`Samples/EditorApp/Private/Main.cpp`**：
  - 把之前遮住整个视口的 420×260 大框 `"Game.Hud"` 改为老 Maho 风格的小巧左上角 FPS HUD（`DefaultPosX = 8, DefaultPosY = 8, DefaultWidth = 150, DefaultHeight = 32`，仅 1 行 `"FPS ..."`），不遮挡 3D 画面；
  - 保留并验证所有既有断言 + 新增断言：`Render->GetGameCompositeTexture(0).IsValid()` 且 `GetGameCompositeTexture(0) != GetViewportColorTexture(0)`（硬证 3D RT 与 GameComposite RT 是两张独立的物理纹理，绝不共用！）。

---

## 4. 验收命令（全 5 矩阵实测）

1. 编译 `runtime-debug`、`runtime-release`、`runtime-shipping`、`editor-debug`、`editor-release`：**0 Error / 0 Warning**；
2. 实测：
   - `build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\three_rt_editor_desk.json`
   - `build\editor\bin\Debug\MahoEditorApp.exe --feature-level=mobile --frames=40 --test-assets --test-panels --test-hotreload --test-resize`
   - `build\editor\bin\Release\MahoEditorApp.exe --feature-level=desktop --frames=30 --test-assets --test-panels --test-hotreload --test-resize`
   - `build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=build\three_rt_game_desk.json`（特别验证：第 12 帧热卸载 `UIFeature` 后 `PresentSource` 自动回退 `Scene3DColor` 不报错、第 17 帧重装后恢复 `GameCompositeColor`！）
   - `build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile --frames=30 --test-hotreload --test-resize`
   - `build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=mobile --frames=30 --test-hotreload --test-resize`
   - `build\runtime\bin\Debug\MahoSandbox.exe`
3. 核查 0 Validation Error / 0 Validation Warning / 0 Failures、静态边界与 PE 导入表，更新 `docs/M3_HANDOFF.md`（清理临时 trace 文件）。
