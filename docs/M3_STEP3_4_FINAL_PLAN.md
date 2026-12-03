# Maho — M3 Step 3.4 终极收官执行文档（`Samples/EditorApp/` + 完整端到端回归 + M3 文档定稿）

> **目标**：把 Step 3.3 的最小原型 `Samples/EditorDemo/` 升级打磨为正式的 **`Samples/EditorApp/`（`MahoEditorApp.exe`，仅 `MAHO_TARGET_TYPE == Editor` 构建）**，补齐异步资产导入、Chrome Trace、面板交互闭环测试与完整 M3 文档，并完成全 5 矩阵终极回归。  
> **红线**：严禁改 `Engine/Core/` 与 `Engine/Runtime/`；零跨插件 `.lib` 导入；`runtime` 构建产物目录绝对零 `Editor*.dll` / `MahoEditorApp.exe`；全 5 矩阵 0 Error / 0 Warning / 0 Validation Error / 0 Failures。

---

## 1. 任务清单

### 1.1 将 `Samples/EditorDemo/` 升级重命名为正式 `Samples/EditorApp/`（删除旧 `Samples/EditorDemo/`，避免重复）
- **可执行文件**：`MahoEditorApp`（`CMakeLists.txt` 中仅在 `MAHO_TARGET_TYPE STREQUAL "Editor"` 时 `add_subdirectory(Samples/EditorApp)`）；
- **独立配置**：`Samples/EditorApp/Config/EditorApp.ini`（`r.FramesInFlight=3`, `r.VSync=1`, `[Window] Title=Maho Editor`, `Width=1280`, `Height=720`）；
- **18 个匿名插件乱序安装**（`Config.bEnableShadowCopy = true`）：
  `{ "EditorPlugins", "EditorConsole", "EditorInspector", "EditorViewport", "EditorCore", "UIFeature", "UI", "MeshFeature", "Asset", "Render", "RHI", "SceneMirror", "World", "Platform", "Log", "Config", "Name", "Paths" }`；
- **默认可玩 3D 场景**：
  - 1 主相机 `(0, 7, 16) -> (0, 0, 0)`（注册给 `Editor->SetCameraEntity`）；
  - 1 棋盘格地面 `Plane`（使用 `Asset->CreateCheckerTexture("EditorChecker", 128, 128, 16)` 贴图）；
  - 60 个彩色旋转 Cube/Sphere 阵列（一半带棋盘格贴图，一半纯色，并把第 1 个实体设为初始 `Editor->SetSelectedEntity`，打开即可在右侧 Inspector 直接拖拽修改！）；
- **自动化回归开关（全部支持 `--headless` 与真窗口，Desktop 1.3 & Mobile 1.1 双档通用！）**：
  - `--feature-level=mobile|desktop|highend`、`--headless`、`--frames=N`（0 = 持续交互）；
  - `--test-assets`：生成临时真实 `.png` + `.obj`，通过 `Asset->LoadTextureAsync` / `LoadMeshAsync` 异步加载 → `PumpCompletedLoads` / `WaitForAllLoads` → 断言 `State == Ready` 且新建实体使用该纹理与 MeshId 参与真实 3D 渲染 → 退出时清理临时文件；
  - `--test-panels`：通过 `IUIService::PushEvent` 程序化验证面板闭环：
    - 向 `"Editor.Console"` 推送 `TextSubmitted` `"r.VSync 0"`，下一帧断言 `r.VSync == 0`（再恢复为 `1`）；
    - 向 `"Editor.Inspector"` 推送 `Clicked` `"SpawnCube"`，断言实体数 `+1`；
  - `--test-hotreload`：同时验证运行期热卸载/重装 **`MeshFeature`** 与 **`EditorConsole`**（断言卸载后 `FeatureCount`/`PanelCount` 立即下降、重装后立即恢复且 0 崩溃 / 0 Validation Error）；
  - `--test-resize`：最小化 `Resize(0,0)` 保留离屏靶 → 恢复后断言 SceneColor 与 Swapchain 一致且独立 Viewport 靶不受污染；
  - `--dump-trace=<path>`：录制并导出 Chrome Trace JSON，在 `MAHO_WITH_TRACE == 1` 下解析断言同时包含：
    `Motion.Integrate`、`SceneMirror.PublishSnapshot`、`Render.SceneClearPass`、`Render.ViewportClearPass`、`MeshFeature.DrawMeshes`、`UIFeature.DrawUI`、`Render.PresentPass`、`Render.SubmitFrame`。

### 1.2 全 5 矩阵终极回归 & 清理临时文件
1. 删除任何残留的旧 `Samples/EditorDemo/` 源码与临时脚本/日志；
2. 重新 configure `runtime` 和 `editor` 预设，并执行全 5 矩阵构建（`runtime-debug`, `runtime-release`, `runtime-shipping`, `editor-debug`, `editor-release`），全部 **0 Error / 0 Warning**；
3. 硬核核查：
   - `build/runtime/bin/{Debug,Release,Shipping}/` 中 **0 个 `*Editor*` 文件**；
   - `dumpbin /DEPENDENTS` 核查 `MahoEditorApp.exe`（仅 `MahoRuntime.dll + MahoCore.dll + CRT/KERNEL32`）以及关键插件 DLL（零跨插件 `.lib` 导入）；
   - `Engine/Core/` 与 `Engine/Runtime/` 零改动；
4. 实测全部测试集（全部 0 Failures / 0 Validation Error / 0 Validation Warning）：
   - `MahoEditorApp`（`editor/Debug` & `editor/Release`：Desktop & Mobile 双档真窗口 + Headless，全开 `--test-assets --test-panels --test-hotreload --test-resize --dump-trace=...`）；
   - `MahoScene3DDemo`（`runtime` Debug/Release/Shipping Desktop & Mobile）；
   - `MahoSandbox`（5 组合全跑）；
   - `MahoWindowDemo`（CLI + Headless）；
   - `MahoRHIDemo`（Desktop + Mobile）；
5. 最终更新 `docs/M3_HANDOFF.md`（写入 Step 3.4 终极总结与醒来即用的交互命令）和 `README.md`（更新第 9 节目录树与试玩示例命令，反映 M0~M3 完整现状）。
