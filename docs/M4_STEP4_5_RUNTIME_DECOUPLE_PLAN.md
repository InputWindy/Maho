# Maho — M4 Step 4.5 执行文档（彻底解耦 `Engine/Runtime`：零 `Platform` / `Config` / `Log` 依赖）

> **目标**：把 `Engine/Runtime`（`MahoRuntime.dll`）中混入的所有插件概念（`Platform` 窗口创建/轮询/销毁、`Config` CVar 查找、`Log` 日志宏）彻底剥离，使 **`Engine/Runtime` 只依赖 `MahoCore`**，并恢复根 `CMakeLists.txt` 严格单向层次：`Engine/Core → Engine/Runtime → Plugins → Projects/DefaultGame → Samples`。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/`**（SHA256 逐文件对比零改动）；
2. **`Engine/Runtime/` 零插件引用（静态审计必过！）**：
   - `Engine/Runtime/CMakeLists.txt`：移除 `DEPS Platform.Interfaces` 和 `PRIVATE_DEPS Config.Interfaces Log.Interfaces`（只保留隐式 `MahoCore`）；
   - `Engine/Runtime/` 所有 `.h` / `.cpp` 中 **0 处** `#include <Platform/...>`、`#include <Config/...>`、`#include <Log/...>`、**0 处** `CreateWindow` / `WindowDesc` / `bCreateWindow` / `bWindowCreated` / `IPlatform` / `ICVarRegistry`；
   - `MahoRuntime.vcxproj` 的 `AdditionalIncludeDirectories` **绝不含 `Plugins\` 或 `Projects\`**；
   - `dumpbin /DEPENDENTS MahoRuntime.dll` 仅 `MahoCore.dll + CRT + KERNEL32.dll`；
3. **根 `CMakeLists.txt` 恢复严格单向顺序**：
   - `Engine/Core` → `Engine/Runtime` → `Plugins` → `Projects/DefaultGame` → `Samples`；
4. 全 5 矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要修改的文件清单

1. `CMakeLists.txt`：将 `add_subdirectory(Engine/Runtime)` 移到 `add_subdirectory(Plugins)` 之前（紧跟 `Engine/Core`）
2. `Engine/Runtime/CMakeLists.txt`：删除 `DEPS Platform.Interfaces` 与 `PRIVATE_DEPS Config.Interfaces Log.Interfaces`
3. `Engine/Runtime/Public/Runtime/EngineRuntime.h`：
   - 删除 `#include <Platform/IPlatform.h>`；
   - `FEngineConfig` 删除 `bCreateWindow` 与 `WindowDesc`；新增可选回调 `std::function<std::size_t(FEngineRuntime&)> ResolveFramesInFlight;`（在 `InstallBatch` 之后、`FTaskSystem` 创建之前调用，允许上层宿主按需从 `Config` 等任意插件读取 `K`，而 `FEngineRuntime` 本身零 `Config` 依赖！同时保留 `--frames-in-flight=K` 命令行覆写支持）；
   - 删除 `bool CreateWindow(const FWindowDesc& Desc);` 与私有成员 `bool bWindowCreated = false;`；
4. `Engine/Runtime/Private/EngineRuntime.cpp`：
   - 删除 `#include <Config/IConfig.h>`、`#include <Log/ILog.h>`、`#include <Platform/IPlatform.h>`；
   - `ResolveFramesInFlight` 仅按优先级：`Config.FramesInFlight > 0` → `--frames-in-flight` CLI（可选）→ `Config.ResolveFramesInFlight(*this)` → 默认 `2`；
   - `Initialize()` 删除 `MAHO_LOG_INFO` 与窗口创建块；
   - `Run()` 删除 `GetPlatform()->PollEvents` / `ShouldClose`（纯帧循环只负责 `Clock.Tick()` → `TaskSystem->Advance(Frame)` → `OnFrame(*this, Adv, Dt)` → 退出判定）；
   - `Shutdown()` 删除 `GetPlatform()->DestroyWindow()`（`Modules.UninstallAll()` 会自动反序卸载 `Platform` 并由 `Platform::Shutdown` 销毁窗口，窗口宿主也可在 `Shutdown()` 前显式 `Platform->DestroyWindow()`）；
5. 迁移全部 4 个使用 `FEngineRuntime` 的样本：
   - `Samples/WindowDemo/Private/Main.cpp`
   - `Samples/RHIDemo/Private/Main.cpp`
   - `Samples/Scene3DDemo/Private/Main.cpp`
   - `Samples/EditorApp/Private/Main.cpp`
   - 迁移规则（统一、清晰）：
     - 删掉 `Config.bCreateWindow = false;`；
     - 设置 `Config.ResolveFramesInFlight` 从 `Maho::GetCVarRegistry()` 读取 `"r.FramesInFlight"`（若不存在则注册默认值 2，100% 保留原有 `DefaultEngine.ini` / `EditorApp.ini` 读 `r.FramesInFlight=3` 作为单真源的行为与全部既有断言！）；
     - 用 `Platform->CreateWindow(WindowDesc)` 替代 `Runtime.CreateWindow(WindowDesc)`（`WindowDemo` 自己读 `Runtime.GetCommandLine().GetBool("headless", false)` 赋给 `WinDesc.bHeadless`，并在 `Runtime.Run` 回调开头加 `Platform->PollEvents(Adv.Frame); if (Platform->ShouldClose()) { Host.RequestExit(); return; }`）；
     - 在 `RHIDemo` / `Scene3DDemo` / `EditorApp` 的 teardown 中，保证 `RHI->ShutdownDevice()` 后、`Runtime.Shutdown()` 前，由 `Platform` 正常清理窗口（现有逻辑已安全，核对一遍）。
6. 更新 `docs/M4_HANDOFF.md` 与 `README.md` 记录 Step 4.5 `Engine/Runtime` 彻底解耦交付。

---

## 2. 验收清单（全部本机实测）

1. **静态隔离与单向依赖核查**：
   - `CMakeLists.txt` 中 `Engine/Runtime` 在 `Plugins` 之前；
   - `MahoRuntime.vcxproj` 的 `AdditionalIncludeDirectories` **零 `Plugins\`、零 `Projects\`**；
   - `Engine/Runtime/` 源码 grep `Platform|Config|Log|CreateWindow|WindowDesc` = **0 命中**（不含纯说明注释）；
   - `dumpbin /DEPENDENTS MahoRuntime.dll`（Debug / Release / Shipping）仅 `MahoCore.dll + CRT + KERNEL32.dll`；
   - `Engine/Core/` 全部文件 SHA256 与基线 100% 一致；
2. **全 5 矩阵重新 configure + 编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **全量真机运行（全部 0 Failures / 0 Validation Error / 0 Validation Warning）**：
   - `MahoWindowDemo`（`--cli-only`、`--headless`、Win32 三模式 × Debug/Release/Shipping，验证 `r.FramesInFlight == 3` 依然生效！）；
   - `MahoRHIDemo`（Win32 + Headless）；
   - `MahoScene3DDemo`（Desktop + Mobile + Shipping）；
   - `MahoEditorApp`（Desktop + Mobile + Release + Headless 全开关 + `DragResizeStress.ps1`）；
   - `MahoSandbox`（5 矩阵）。
