# Maho — M2 交接与开发计划文档

> **给新窗口 AI / 开发者的交接入口**：读完本文档即可直接无缝接手 M2 开发，无需回溯上一轮长对话。  
> 项目根目录：``（老引擎参考源码仍在上一级 `../Source/` 和 `../Plugins/`，可查阅但**不得把老引擎的旧架构债务搬进 ``**）。

---

## 一、当前进度基线（M0 + M1 + Step 2.1 + Step 2.2 + Step 2.3 已全部验收通过）

### 1.1 宿主环境实测事实
- **OS / 编译器**：Windows 11 + Visual Studio 2022 + CMake 3.25+；构建由 `cmake/MahoBuildConfig.cmake` **自动锁定 MSVC 14.44.35207**（见 7.6 §4 的根因：Vulkan SDK 自带的 `shaderc_combined(d).lib` 需要 14.40+ 的 STL `__std_*` 向量化算法符号，14.38 链接会产生 7 个无法解析外部符号；锁定对使用者透明，`cmake --build --preset ...` 无需任何额外参数）。
- **Vulkan SDK 已就绪**：`VULKAN_SDK=C:\VulkanSDK\1.4.357.0`
  - 已确认自带：`vulkan/vulkan.h`、`vma/vk_mem_alloc.h`（**无需 FetchContent 拉 VMA！**）、`glslc.exe`、`glslangValidator.exe`、`glslang.dll`、`shaderc_combined.lib` / `shaderc_combinedd.lib`、`shaderc/shaderc.hpp`
- **构建命令（普通 CMD / PowerShell 直接可用，无需配置 PATH）**：
  ```bat
  cd Maho
  cmake --preset runtime
  cmake --build --preset runtime-debug
  build\runtime\bin\Debug\MahoSandbox.exe
  build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
  build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10
  build\runtime\bin\Debug\MahoWindowDemo.exe --frames=10
  build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
  ```
- **验收基线（全矩阵 5 组合零 Error / 零 Warning）**：
  - `runtime` × `Debug` / `Release` / `Shipping`：`MahoSandbox` 1076 checks 0 fail（`Shipping` 1075，被裁剪的检查项不计数）；`MahoWindowDemo` CLI(20) / Headless(26) / Win32(26) 全 0 fail；`MahoScene3DDemo` 见 7.3。
  - `editor` × `Debug` / `Release`：全 0 fail。

### 1.2 Step 2.2 实测基线（2026-12-01，本机 RTX 5070 真机）

- **`RHI.dll` 已落地**：`Plugins/GameEngine/RHI/Private/` 按 6 个模块拆分（`VulkanContext` / `VulkanRenderPassCache` / `VulkanSwapchain` / `VulkanResources` / `VulkanCommandList` / `VulkanRHIModule` + 仅头文件的 `VulkanTypes.h`），`Public/RHI/IRHI.h` 仍为零三方头。
- **双轨 Vulkan 真机跑通**（Vulkan Validation Layer 全开，Debug / Release 均 **0 Validation Error / 0 Warning**）：
  - `Mobile`：实例 `apiVersion = 1.1`、设备链**不启用** `dynamicRendering` / `synchronization2`，走 `VkRenderPass` + `VkFramebuffer` 缓存 + 传统 `vkCmdPipelineBarrier`；
  - `Desktop`：实例 `1.3` + `dynamicRendering` + `synchronization2`，走 `vkCmdBeginRendering` + `vkCmdPipelineBarrier2`；
  - `HighEnd`：`Desktop` + `descriptor_indexing`（Bindless）+ `bufferDeviceAddress`；本机 RTX 5070 实测 `bBindless/bBufferDeviceAddress/bRayTracing/bMeshShaders` 全为 **true**。
- **验收矩阵**：runtime × Debug/Release/Shipping + editor × Debug/Release 全 **0 Error / 0 Warning**；`MahoRHIDemo` 共 14 组用例（真窗口 / Headless × 三档 + `--test-resize` + `r.VSync` 热切）全部 `failures=0`、`validationErrors=0`。
- **PE 导入表**：`RHI.dll` 仅 `vulkan-1.dll + MahoCore.dll + KERNEL32 + CRT`（**无** `Platform/Config/Log.dll`）；`MahoRHIDemo.exe` 仅 `MahoRuntime.dll + MahoCore.dll + KERNEL32 + CRT`（**无** `RHI.dll` / `vulkan-1.dll`）。
- **回归**：`MahoSandbox`（Debug/Release/Shipping/Editor）1076/1076/1075/1076 checks 0 fail；`MahoWindowDemo` CLI(20) / Headless(26) 0 fail。

### 1.3 已落地的目录与资产

> **边界铁律**：`Engine/` 里只有 `Core/` 与 `Runtime/`。所有具体功能（含 `Math`、`World`、`RHI`、`Render` 等业务/渲染概念）全部平级外挂到顶层 `Plugins/`，每个插件在自身 `Public/<PluginName>/` 下维护纯接口头，并通过自动生成的纯头文件 `INTERFACE` 目标 `<PluginName>.Interfaces` 对外暴露（**零跨插件 `.lib` 链接**）。

```text

├── CMakeLists.txt                       # 顶层入口：Engine/Core -> Plugins -> Engine/Runtime -> Samples
├── CMakePresets.json                    # runtime / editor (默认 VS2022) + ninja-* 预设
├── README.md                            # 新开发者实操指南
├── cmake/
│   ├── MahoBuildConfig.cmake            # 双轴矩阵 Runtime|Editor x Debug|Release|Shipping
│   ├── MahoPlugin.cmake                 # maho_add_plugin() 自动生成 <Name>Api.h + <Name>.Interfaces
│   │                                    # maho_add_interface_plugin() 纯头文件插件（Math / SceneMirror / *.Interfaces）
│   └── PluginApi.h.in
├── Engine/                              # 纯引擎底座（零业务概念）
│   ├── Core/                            # MahoCore.dll（零第三方依赖）
│   │   ├── Public/Core/Base/            # Export, Fatal(+Win32栈回溯+ErrorSink), TypeList, TypeToken, UniqueFunction(64B SBO)
│   │   ├── Public/Core/Module/          # Assembly(UTF-8+ShadowCopy), ServiceRegistry(GetService<T>), Module(FModuleManager+InstallBatch+Reload)
│   │   └── Public/Core/Task/            # WorkerPool(Work-Stealing), ThreadedServer(独立亲和线程+可重入Invoke),
│   │                                    # TaskHandle(8B), TaskGraph(无中心原子DAG+尾调用+StallWatchdog),
│   │                                    # TaskTrace(Chrome JSON/DOT), Access(TRead/TWrite+TReadSpan/TWriteSpan),
│   │                                    # AccessLedger(Pimpl+字节区间冲突+防泄漏GC), EventChannel(TEventChannel/TParallelEventSink/TMailbox),
│   │                                    # TaskBuffer(Mode 1+线性Arena), TaskBuilder(Mode 2), TaskSystem(含Mode 3 ParallelFor)
│   └── Runtime/                         # MahoRuntime.dll（极简宿主壳：只可见 Platform.Interfaces）
│       └── Public/Runtime/              # CommandLine.h, FrameClock.h, EngineRuntime.h
├── Plugins/                             # 所有具体功能平级外挂（每个插件自带 Public/<PluginName>/）
│   ├── Common/
│   │   ├── Paths/                       # Paths.dll   + Paths.Interfaces   (Public/Paths/IPaths.h)
│   │   ├── Name/                        # Name.dll    + Name.Interfaces    (Public/Name/IName.h)
│   │   ├── Config/                      # Config.dll  + Config.Interfaces  (Public/Config/IConfig.h, +CVar)
│   │   └── Log/                         # Log.dll     + Log.Interfaces     (Public/Log/ILog.h, C++20 std::format + 异步FThreadedServer)
│   ├── Platform/                        # 可选匿名 DLL：Platform.dll + Platform.Interfaces
│   │                                    # (Win32 + Headless, 独立FThreadedServer亲和消息泵, 16槽FInputFrame环)
│   ├── Math/                            # 纯头文件数学插件（INTERFACE-only，甚至不链 MahoCore）: Public/Math/IMath.h
│   └── GameEngine/                      # 游戏与渲染插件套件（Engine 层完全不可见）
│       ├── SceneMirror/                 # 纯接口协议插件（INTERFACE-only）: Public/SceneMirror/ISceneMirror.h
│       ├── World/                       # World.dll + World.Interfaces: Public/World/IWorld.h
│       ├── RHI/                         # ✅ Step 2.2：RHI.dll（6 模块 Private/ + 零三方头 IRHI.h + RHI.Interfaces）
│       ├── Render/                      # ✅ Step 2.3：Render.dll（Public/Render/IRender.h + Private/ 扁平 RDG）
│       └── MeshFeature/                 # ✅ Step 2.3：MeshFeature.dll（纯实现插件，无 Public/，零插件 .lib 链接）
└── Samples/
    ├── SandboxInterfaces/ & SandboxPlugin/ & Sandbox/   # M0 压测 + 匿名插件热重载闭环
    ├── WindowDemo/                                      # M1 双模演示（--cli-only 无 Platform / --headless / 真 Win32 窗口）
    ├── RHIDemo/                                         # ✅ Step 2.2：MahoRHIDemo（--feature-level / --headless / --test-resize / --frames=N）
    └── Scene3DDemo/                                     # ✅ Step 2.3：MahoScene3DDemo（--feature-level / --headless / --test-hotreload / --test-resize / --dump-trace）
```

---

## 二、Maho 核心架构铁律（M2 开发必须严格遵守）

1. **单一扁平 `FTaskSystem`，彻底禁止“大 Graph 套小 Graph（二房东套娃）”**：
   - 全引擎按帧推进的子系统（`Platform` / `World` / `Render` / `MeshFeature` / 未来 `UI` & `Editor`）**全部扁平贡献任务到宿主唯一的 `FTaskSystem`**；
   - `World` 和 `Render` **自己不拥有 `FTaskGraph`、不拥有 `FWorkerPool`、也不自己 `LoadLibrary` 子插件**；
   - 所有插件均由宿主 `FModuleManager::InstallBatch(...)` 统一拓扑安装，卸载由 `UninstallCascade` / `UninstallAll` 统一排空卸载。
2. **零手写依赖宏、零同步多播 Delegate**：
   - 域内任务同步只走 `TRead`/`TWrite`/`TReadSpan`/`TWriteSpan` + `FMemoryAccessLedger`（以及域内 `TEventChannel<T>` / `TParallelEventSink<T>`）；
   - 跨域（`FTaskSystem` ↔ `FThreadedServer("RHI")` / 后台 IO）严禁共享可变内存，只走 **`TMailbox<T>`（move-only 所有权移交）**、**不可变快照（`std::shared_ptr<const T>`）** 或少数控制面 **`Invoke`/`Flush`**；
   - **严禁重新引入 `TMulticastEvent` / `Delegate`**。
3. **纯接口解耦与 DLL 边界**：
   - **每个插件在自身 `Public/<PluginName>/` 下维护纯接口头**（如 `Plugins/GameEngine/World/Public/World/IWorld.h`），由 `MahoPlugin.cmake` 自动生成纯头文件 `INTERFACE` 目标 **`<PluginName>.Interfaces`** 对外暴露；
   - 消费者（其他插件 / 宿主 / Sample）**只能链接 `<PluginName>.Interfaces`**（只带 include 路径，**绝不链接 `<PluginName>` 动态库 / `.lib`**），跨插件一律通过 `Maho::GetService<IXXX>()` 匿名解析；
   - 构建顺序仅用 `add_dependencies(MyExe World Log ...)` 保证 DLL 与可执行文件同目录，运行期靠 `FModuleManager::InstallBatch` 装配；
   - **`Engine/Core` 与 `Engine/Runtime` 完全不感知 `Math` / `SceneMirror` / `World` / `RHI` / `Render`**：Runtime 只接收 `Platform.Interfaces`（Public 头用到 `FWindowDesc`）与 `Config.Interfaces` / `Log.Interfaces`（仅 Private 实现）；
   - 第三方库（如 Vulkan、VMA、glslang）**只能隔离在对应插件的 `Private/` 内部**，绝不污染 `Engine/Core/` 或任何插件的 `Public/` 接口头；
   - `MahoCore` 保持**绝对零第三方依赖**；纯头文件插件（`Math` / `SceneMirror`）用 `maho_add_interface_plugin()` 声明，`Math` 甚至不链 `MahoCore`。
4. **单源 `K`（`FramesInFlight`）与绝对帧号**：
   - `K` 由 `Config` 插件的 `r.FramesInFlight`（`ReadOnly | Shipping`）唯一决定；
   - `Render` 与 `RHI` 的每槽资源环全部使用宿主传入的 `Adv.Slot = Frame % K`，严禁各自维护独立的帧计数器或私自定 `K`。
5. **从老引擎踩坑继承的硬性经验**：
   - **RHI 是无状态异步处理器**：拥有自己的 `FThreadedServer("RHI")`，接收命令列表并按序提交；**不要给 RHI 加 `bExiting` 拒活开关**，关停时由 `Render` 先 `Wait()` 排空，再调 `RHI->WaitIdle()` 优雅收尾。
   - **拷贝区域结构体不要继承尺寸的 `{1,1,1}` 默认值**：类似 `FRHITextureCopyRegion` 的 extent 默认值必须为 `{0,0,0}`（表示整张 mip），防止只拷贝 1 个纹素的静默黑/灰屏 Bug。
   - **投影纵横比（Aspect Ratio）属于渲染目标侧，不属于游戏侧**：`World` 发布相机位姿 + FOV/Near/Far，由 `Render` 按当前目标 RT 尺寸计算投影矩阵（兼容未来 M3 编辑器任意比例 Viewport）。
   - **Shipping 构建必须零告警可编译运行**：Validation Layer 在 `Shipping` 下不启用（`MAHO_DO_CHECK == 0`）。

---

## 三、M2 总体目标与模块拆解

**M2 目标**：在 M0+M1 之上，以纯匿名插件形式建成 **ECS 游戏世界（`World`） + Vulkan GPU 后端（`RHI`） + 扁平 RDG 渲染管线（`Render` + `MeshFeature`）**，跑通 **3D 窗口渲染 + 多核 ECS 模拟 + RDG 并行命令录制 + 跨帧 `K` 流水线**。

建议按以下 **5 个模块 + 1 个端到端 Demo** 分阶段落地：

### 模块 1：纯接口层扩展（各插件自己的 `Plugins/<Domain>/<PluginName>/Public/<PluginName>/`）
先冻结以下 4 个纯接口头（零 Vulkan / 零三方类型泄露），并按归属放进各自插件的 `Public/`：

| 接口头 | 所在插件目录 | 对外目标 |
|---|---|---|
| `Paths/IPaths.h` / `Name/IName.h` / `Config/IConfig.h` / `Log/ILog.h` | `Plugins/Common/<Plugin>/` | `<Plugin>.Interfaces` |
| `Platform/IPlatform.h` | `Plugins/Platform/` | `Platform.Interfaces` |
| `Math/IMath.h` | `Plugins/Math/`（INTERFACE-only） | `Math` |
| `SceneMirror/ISceneMirror.h` | `Plugins/GameEngine/SceneMirror/`（INTERFACE-only） | `SceneMirror` |
| `World/IWorld.h` | `Plugins/GameEngine/World/` | `World.Interfaces` |
| `RHI/IRHI.h` | `Plugins/GameEngine/RHI/` | `RHI.Interfaces` |
| `Render/IRender.h` | `Plugins/GameEngine/Render/` | `Render.Interfaces` |

1. **`IMath.h`（极简自包含数学库，零 GLM 依赖，约 200 行）**
   - `FVec2` / `FVec3` / `FVec4`、`FMat4`（列主序、Vulkan 右手裁剪空间 `[0, 1]` 深度）、`FTransform`（Position + Euler/Quat + Scale → `ToMatrix()`）、`LookAt`、`Perspective`、`MakeTRS`。
2. **`IWorld.h`**
   - `FEntity { uint32 Index, uint32 Generation }`、`FEntityRegistry`（可参考老引擎 `Entity.h`，非常干净）；
   - 基础组件：`FTransformComponent`、`FVelocityComponent`、`FMeshRenderComponent`（MeshId + MaterialColor/Id）、`FCameraComponent`；
   - `IWorldSystem` 接口：`void RegisterTasks(FTaskSystem& System, IWorld& World, const FFrameAdvance& Adv, double Dt)`；
   - `IWorld` 服务接口：实体创建/销毁、按类型取 SoA 组件池（供 `ParallelFor` / `TWriteSpan` 直接切片并行）、`RegisterSystem` / `UnregisterSystem`、`BuildFrame(FTaskSystem&, const FFrameAdvance&, double Dt)`。
3. **`ISceneMirror.h`（Game → Render 不可变快照通道，替代老 `PrimitiveRegistry`）**
   - `FRenderPrimitive`（POD：已算好的 `float ObjectMatrix[16]`、`FVec4 BaseColor`、`uint32 MeshId`、`uint32 EntityId`）；
   - `FRenderCamera`（`ViewMatrix[16]`、`FovYRadians`、`NearZ`、`FarZ`，不含 Aspect）；
   - `FRenderSceneSnapshot`（单份不可变结构体：`Primitives` + `Camera` + `FrameNumber`）；
   - 注册为 `TAccessOrdering<FRenderSceneSnapshot, void> = EAccessOrdering::Snapshot`（或通过 `std::shared_ptr<const FRenderSceneSnapshot>` 原子发布，供 Render 侧无撕裂读取）。
4. **`IRHI.h` & `IRender.h`**
   - **`IRHI.h`**（后端无关，零 `vulkan.h`）：
     - 句柄值类型：`FRHIBufferHandle`、`FRHITextureHandle`、`FRHIPipelineHandle`、`FRHICommandListHandle`（均为轻量 `(Index, Gen)` 值句柄，**彻底告别老引擎跨 DLL 裸指针 `delete` 风险**！）；
     - 枚举与描述：`ERHIFormat`、`ERHITextureUsage`、`ERHIBufferUsage`、`ERHITextureState`、`FRHIBufferDesc`、`FRHITextureDesc`、`FRHIGraphicsPipelineDesc`、`FRHIClearColor`；
     - `FRHICommandList` 录制接口（每个 Pass 独占一根，支持在 `FWorkerPool` 上多核并行录制！）：`Begin` / `End`、`TransitionTexture`、`BeginRendering` / `EndRendering`、`SetViewport` / `SetScissor`、`BindPipeline`、`BindVertexBuffer` / `BindIndexBuffer`、`PushConstants`、`Draw` / `DrawIndexed`；
     - `IRHI` 服务接口：`InitializeForPlatform(K)`、`Resize(W, H)`、`AcquireCommandList(Slot)`、`SubmitFrameAndPresent(Slot, CmdLists, PresentSrcTexture)`、`CreateBuffer`/`DestroyBuffer`、`CreateTexture`/`DestroyTexture`、`CreateGraphicsPipeline`/`DestroyPipeline`、`UploadBuffer`、`WaitIdle`、`GetSwapchainFormat`、`GetSwapchainExtent`。
   - **`IRender.h`**（扁平 RDG 渲染门面）：
     - `FRDGTextureHandle`（带 Generation 防跨帧悬垂）；
     - `FRDGBuilder`：对外暴露 `AddPass(Name, SetupFn)`（内部直接转发到宿主 `FTaskSystem::AddTask`，自动按 RDG 资源读写生成 DAG 边！）、`GetSceneColor(Slot)`、`GetSceneDepth(Slot)`、`GetSwapchainExtent()`；
     - `IRenderFeature`：`void SetupPasses(FRDGBuilder& RDG, const FFrameAdvance& Adv)`；
     - `IRenderService`：`RegisterFeature` / `UnregisterFeature`、`BuildFrame(FTaskSystem&, const FFrameAdvance&)`、`UploadStaticMesh(...)`。

---

### 模块 2：`World.dll`（`Plugins/GameEngine/World/`）
- **依赖**：`Dependencies = { "Log", nullptr }`（纯数据 + CPU 并行，**零 Platform / 零 RHI 依赖**，CLI/服务端也能跑！）。
- **SoA 组件池**：连续数组存储，天然适配 M0 的 **`System.ParallelFor(..., GrainSize, B.WriteSpan(...))`**；
- **内置系统**：
  - 旋转/运动更新系统（`ParallelFor` 并行更新 `FTransformComponent`）；
  - `PublishSceneMirror` 任务（读全部 `FTransformComponent` + `FMeshRenderComponent` + `FCameraComponent`，在游戏侧拼好 `ObjectMatrix`，原子发布 `FRenderSceneSnapshot`）。

---

### 模块 3：`RHI.dll`（`Plugins/GameEngine/RHI/`，Vulkan 1.3 Dynamic Rendering + VMA）—— ✅ **Step 2.2 已完成**

> **实施结果**：`Private/` 已按 6 模块落地（`VulkanContext` 设备/分级探测/Validation/VMA、`VulkanRenderPassCache` Mobile 降级、`VulkanSwapchain` Resize/VSync/0×0、`VulkanResources` 代次句柄池 + Per-Slot 延迟销毁、`VulkanCommandList` `PerSlot×PerWorker` 零锁录制、`VulkanRHIModule` 模块入口 + `FThreadedServer("RHI")`），`Samples/RHIDemo` 已验证 Desktop / Mobile / HighEnd × 真窗口 / Headless × `--test-resize`。实测数据见本文件 **第六节**。
> Step 2.1 已在该目录提供 `Public/RHI/IRHI.h` + `RHI.Interfaces` 目标；Step 2.2 只需在此追加 `Private/` 与 `maho_add_plugin(NAME RHI ...)`。
- **依赖**：`Dependencies = { "Platform", "Config", "Log", nullptr }`。
- **第三方依赖（全部来自已安装的 `VULKAN_SDK`，零外网下载！）**：
  - `find_package(Vulkan REQUIRED)` 链接 `Vulkan::Vulkan`（`PRIVATE`！绝不 `PUBLIC` 泄露）；
  - VMA 直接 `#include <vma/vk_mem_alloc.h>`（来自 `$ENV{VULKAN_SDK}/Include`，在唯一 TU 定义 `VMA_IMPLEMENTATION`）；
  - `VK_USE_PLATFORM_WIN32_KHR=1`（`PRIVATE`）。
- **架构要点**：
  - 内部持有独立 **`FThreadedServer("RHI")`**，所有 `vkQueueSubmit` / `vkQueuePresentKHR` / `vkAcquireNextImageKHR` / Swapchain 重建全部串行落在这条线程上；
  - **Vulkan 1.3 Dynamic Rendering（`VK_KHR_dynamic_rendering` / Core 1.3）**：省掉繁琐的 `VkRenderPass` + `VkFramebuffer` 对象管理，代码量直接减半；
  - **多核并行录制支持**：按 `PerWorkerSlot × K` 分配独立 `VkCommandPool`，任何 `FWorkerPool` 线程录制自己的 `FRHICommandList` 时按 `Pool.GetCurrentParallelSlot()` 取本线程专属池，**零锁并行录 CommandBuffer**！
  - **自动处理 `Headless` / 最小化（0×0）/ 窗口 Resize**：`IPlatform::IsHeadless()` 时 RHI 优雅降级为无 Swapchain 空后端（或离屏渲染），窗口缩放时通过 `Server.Invoke` 重建 Swapchain；
  - **Validation Layer**：仅在 `MAHO_DO_CHECK == 1`（Debug / Release）且 CVar `r.RHI.Validation=1` 时启用，`Shipping` 自动关闭；
  - **VSync CVar**：注册 `r.VSync`（默认 `1`，`Shipping` 标志），支持热切换重建 Swapchain。

---

### 模块 4：`Render.dll` + 独立 Feature 插件（`Plugins/GameEngine/Render/` 与 `Plugins/GameEngine/MeshFeature/`）
> `MeshFeature` 是**新建**的独立插件目录（与 `Render/` 平级），由 `Plugins/GameEngine/CMakeLists.txt` 追加 `add_subdirectory(MeshFeature)` 挂接；`Render` 的 `Public/Render/IRender.h` + `Render.Interfaces` 目标已在 Step 2.1 就位。
- **`Render.dll`**（`Dependencies = { "RHI", "Platform", "Log", nullptr }`）：
  - 拥有 `PerSlot[K]` 离屏靶（`SceneColor` + `SceneDepth`）、内置静态网格缓冲管理（如 Cube / Plane / Sphere 基础几何，零资产系统即可跑 3D 场景）、内置 SPIR-V 编译/加载（可调用 SDK 的 `glslc` 离线预编译或在 `Private/` 内接 SDK 自带的 `glslang` 运行期编译 GLSL → SPIR-V）；
  - `BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv)`：
    1. 调度 `SceneClearPass`（清理 `SceneColor[Slot]` / `SceneDepth[Slot]`）；
    2. 遍历所有注册的 `IRenderFeature::SetupPasses(RDG, Adv)`，各自往同一张 `FTaskSystem` 添加 Pass 任务（自动并行录制 CommandList）；
    3. 调度末尾 `PresentPass`（读 `SceneColor[Slot]`，自动等所有 Pass 录完，把录好的 CommandList 列表 + `SceneColor[Slot]` 交给 `RHI->SubmitFrameAndPresent(...)`）。
- **`MeshFeature.dll`**（`Dependencies = { "Render", "World", nullptr }`，独立匿名插件演示扩展性！）：
  - `Startup` 向 `IRenderService` 注册自己，`Shutdown` 注销；
  - `SetupPasses` 注册 `MeshDrawPass`：读取 `FRenderSceneSnapshot`，通过 PushConstants 或 Per-Slot Uniform Buffer 批量绘制全部 3D 网格（带简单方向光 Lambert 着色 + 深度测试）。

---

### 模块 5：端到端验证工程（`Samples/Scene3DDemo/`）
- **安装列表**：`InstallBatch({ "Paths", "Name", "Config", "Log", "Platform", "World", "RHI", "Render", "MeshFeature" })`（依然乱序传参验证自动拓扑排序）；
- **场景内容**：生成一批（例如 100~1000 个）带位置、旋转速度与颜色的 3D 立方体 + 相机；
- **运行验证**：
  - 交互模式：打开真实 960×540 Vulkan 窗口，看到流畅旋转的 3D 彩色立方体阵列；支持窗口拖拽缩放、键盘移动相机（消费 `FInputFrame`）、按 `F5` 运行期热卸载/重装 `MeshFeature.dll`（画面网格消失→按 `F5` 重新出现，证明渲染插件真热插拔！）、按 `ESC` 优雅退出且零 Vulkan Validation 报错；
  - 自动化回归模式：`Scene3DDemo.exe --headless --frames=30` 与 `Scene3DDemo.exe --frames=30`（真 Vulkan 渲染 30 帧后自动退出并断言 0 validation error / 0 failures），支持 Debug / Release / Shipping 全矩阵自动回归。

---

## 四、推荐的 M2 实施步骤（给新窗口的执行顺序）

建议拆成 **3 个可独立编译验收的小步**（每步都能跑通测试，避免一次性写太多一起调）：

1. **Step 2.1 — 接口冻结 + `World.dll`（纯 CPU ECS + `IMath.h` + `ISceneMirror.h`）**
   - 写完 `IMath.h`、`IWorld.h`、`ISceneMirror.h`、`IRHI.h`、`IRender.h`；
   - 实现 `World.dll`，在沙盒里跑通 1000 实体 `ParallelFor` 模拟 + `FRenderSceneSnapshot` 发布。
2. **Step 2.2 — `RHI.dll`（Vulkan 1.3 + VMA + `FThreadedServer("RHI")` + 并行 CommandPool）** —— ✅ **已完成并通过全矩阵验收**（见第六节；`docs/M2_STEP2_2_RHI_PLAN.md` 的 DoD 全部满足）
   - 代码写在 **`Plugins/GameEngine/RHI/`**：追加 `Private/`（Vulkan/VMA 全隔离在此）与 `maho_add_plugin(NAME RHI ...)`，`RHI.Interfaces` 保持只暴露 `Public/RHI/IRHI.h`；
   - 先跑通“打开 Win32 窗口 → Vulkan 清屏渐变色 → 窗口 Resize → 零 Validation Error 优雅退出”。
3. **Step 2.3 — `Render.dll` + `MeshFeature.dll` + `Samples/Scene3DDemo/`** —— ✅ **已完成并通过全矩阵验收**（见第七节；`docs/M2_STEP2_3_RENDER_PLAN.md` 的 DoD 全部满足）
   - `Render.dll` 写在 **`Plugins/GameEngine/Render/`**（在既有 `Render.Interfaces` 之后追加 `Private/` 与 `maho_add_plugin(NAME Render ...)`）；
   - `MeshFeature.dll` 写在 **`Plugins/GameEngine/MeshFeature/`**（新建目录，并在 `Plugins/GameEngine/CMakeLists.txt` 追加 `add_subdirectory(MeshFeature)`）；
   - 接上扁平 RDG（基于 `FTaskSystem::AddTask`）+ 深度缓冲 + 3D 立方体 Shader + `World` 快照驱动；
   - 验证交互式 3D 窗口、窗口缩放、热插拔 `MeshFeature.dll`、`FTaskTrace` 导出完整一帧（ECS + RDG + RHI）的 Chrome Trace JSON，以及 Debug / Release / Shipping 全矩阵 0 警告全绿。

---

## 五、新窗口开场 Prompt（直接复制发送即可）

> 请先阅读 `docs/M2_HANDOFF.md` 与 `README.md`，了解 Maho 当前 M0+M1 的完成状态与架构红线。  
> 我们现在正式开始 **M2（World ECS + Vulkan 1.3 RHI + 扁平 RDG Render + MeshFeature + Scene3DDemo）**，请按交接文档第四节的 Step 2.1 → 2.2 → 2.3 节奏推进（可合理派发子 agent 并行写代码），每完成一步都在本机真机编译并运行测试验收。

---

## 六、Step 2.2 完成报告（`RHI.dll` 分级架构 + Desktop/Mobile 双轨 Vulkan 后端 + `MahoRHIDemo`）

> 执行文档：`docs/M2_STEP2_2_RHI_PLAN.md`。本节记录 **实际落地结果**、**真机实测数据**，以及三条值得下一窗口知道的设计取舍。

### 6.1 交付物清单

```text
Plugins/GameEngine/RHI/
├── CMakeLists.txt                     # maho_add_plugin(NAME RHI) + PRIVATE Vulkan::Vulkan / VK_USE_PLATFORM_WIN32_KHR
├── Public/RHI/IRHI.h                  # 零三方头：+ ERHIFeatureLevel / FRHICapabilities / FRHINativeVulkanHandles
│                                      #   + KMaxUniformBindings / UniformBindingCount / BindUniformBuffer
│                                      #   + GetFeatureLevel / GetCapabilities / GetNativeVulkanHandles
│                                      #   + GetValidationErrorCount / GetValidationWarningCount
└── Private/                           # 唯一允许出现 vulkan.h / VMA / windows.h 的地方
    ├── VulkanTypes.h                  # 格式·用法·状态映射（Sync2 与 Legacy 双拼写）+ 唯一 RecordImageBarrier
    ├── VulkanContext.h/.cpp           # 分阶段硬件探测 → 真分级 instance/device、Validation、VMA（唯一 VMA_IMPLEMENTATION）
    ├── VulkanRenderPassCache.h/.cpp   # Mobile 降级：VkRenderPass / VkFramebuffer 缓存 + InvalidateImageView
    ├── VulkanSwapchain.h/.cpp         # surface / 格式·present 选择 / Resize / r.VSync / 0×0 最小化
    ├── VulkanResources.h/.cpp         # 代次句柄池、Set 0 布局缓存、两轮 Per-Slot 延迟销毁、UploadBuffer
    ├── VulkanCommandList.h/.cpp       # PerSlot[K] × PerWorker[W] 池 + 瞬态 DescriptorPool + 双轨 BeginRendering
    └── VulkanRHIModule.cpp            # IRHI 实现 + FThreadedServer("RHI") + 帧提交协议

Samples/RHIDemo/
├── CMakeLists.txt                     # 只链 MahoRuntime + *.Interfaces（零插件 .lib）
├── Config/DefaultEngine.ini
└── Private/Main.cpp                   # --feature-level / --headless / --test-resize / --frames=N
```

### 6.2 关键机制（与执行文档逐条对应）

| 执行文档要求 | 落地方式 |
|---|---|
| 三级 `ERHIFeatureLevel` + 真实能力探测 | 先建**一次性 1.3 探测实例**枚举物理设备，取分最高者（独显 > 集显 > 虚拟 > CPU）算出 `HardwareLevel`；再 `EffectiveLevel = min(Hardware, r.RHI.MaxFeatureLevel)`；最后才建**真实实例**，其 `apiVersion` 由档位决定（Mobile=1.1 / Desktop·HighEnd=1.3） |
| Mobile 绝不走 1.3 捷径 | Mobile 实例 1.1 + 设备链**不含** `VkPhysicalDeviceVulkan13Features`；`Caps.bDynamicRendering/bSynchronization2=false` → `BeginRendering` 走 `vkCmdBeginRenderPass`、`RecordImageBarrier` 走 `vkCmdPipelineBarrier`。Validation 全开跑 30 帧 0 Error 即证明未触碰任何 1.3 API |
| Desktop = Dynamic Rendering + Sync2 | 实例 1.3 + `dynamicRendering`/`synchronization2` 显式开启；`vkCmdBeginRendering` + `vkCmdPipelineBarrier2` + 管线 `VkPipelineRenderingCreateInfo` |
| HighEnd 扩展留口 | 额外启用 `VkPhysicalDeviceVulkan12Features{descriptorIndexing, shaderSampledImageArrayNonUniformIndexing, runtimeDescriptorArray, descriptorBindingPartiallyBound, bufferDeviceAddress}`；光追 / MeshShader 仅探测上报（不申请扩展，留 Step 2.3+） |
| 零锁并行录制 | `Buckets[K × W]`，每个 bucket 一个 `VkCommandPool` + 惰性 `VkDescriptorPool`(256 sets/1024 UBO)；同 bucket 多列表依次分配；`BeginFrameSlot` 在等完 slot fence 后统一 reset |
| Set 0 UBO | 5 个静态 `VkDescriptorSetLayout`（0..4 binding），管线直接引用；`BindUniformBuffer` 记录脏标记，`Draw/DrawIndexed` 前从本 worker 瞬态池分配并绑定 |
| Per-Slot 延迟销毁 | 销毁即刻让句柄代次失效，底层 `Vk*` 进入 `Pending[当前slot]`；**两轮** ring 后释放（`Quarantine` 机制）——一轮不够，因为 entry 是压进"当前"slot 的队列，必须保证其余 K-1 个 slot 也都各等过一次 fence |
| Resize / 0×0 / VSync 热切 | `Resize(0,0)` 释放 swapchain 并置 `bMinimized`；恢复非零尺寸重建；`SubmitFrameAndPresent` 每帧比对 `r.VSync` 与 `Swapchain.ActiveVSync`，变化则 `vkDeviceWaitIdle` 后重建 |
| 信号量/围栏环 | `RenderFinishedSemaphores` 严格按 swapchain 图像数；`InFlightFences`/`ImageAvailableSemaphores` 按单源 `K`；`vkResetFences` 只在确认 `vkQueueSubmit` 必然发生之处调用（headless / 最小化 / OutOfDate 分支都保证 fence 被 Signal） |
| Shipping 无 Validation | `#if MAHO_DO_CHECK` 整块编译掉：不查层、不挂 messenger、不请求 `VK_EXT_debug_utils` |

### 6.3 真机实测数据（Windows 11 / VS2022 19.44 / Vulkan SDK 1.4.357 / NVIDIA RTX 5070，驱动 api 1.4.341）

编译矩阵（`cmake --build --preset ...`，全量）：

| preset | 结果 |
|---|---|
| runtime-debug | 0 Error / 0 Warning |
| runtime-release | 0 Error / 0 Warning |
| runtime-shipping | 0 Error / 0 Warning |
| editor-debug | 0 Error / 0 Warning |
| editor-release | 0 Error / 0 Warning |

`MahoRHIDemo` 验收（Validation Layer 全开；Shipping 无 Validation）：

| 构建 | 参数 | 输出 |
|---|---|---|
| runtime/Debug | `--feature-level=desktop --frames=30 --test-resize` | `level=Desktop mode=Win32 frames=30 validationErrors=0 checks=45 failures=0 validationWarnings=0 presentSkips=3` |
| runtime/Debug | `--feature-level=mobile --frames=30 --test-resize` | `level=Mobile mode=Win32 ... validationErrors=0 checks=45 failures=0 presentSkips=3` |
| runtime/Debug | `--feature-level=highend --frames=20` | `level=HighEnd mode=Win32 ... validationErrors=0 checks=43 failures=0` |
| runtime/Debug | `--headless --feature-level=desktop --frames=20` | `level=Desktop mode=Headless ... validationErrors=0 checks=42 failures=0` |
| runtime/Debug | `--headless --feature-level=mobile --frames=20` | `level=Mobile mode=Headless ... validationErrors=0 checks=42 failures=0` |
| runtime/Release | desktop / mobile `--frames=30 --test-resize` | 均 `validationErrors=0 checks=45 failures=0 presentSkips=3` |
| runtime/Shipping | desktop / mobile `--frames=30 --test-resize` | 均 `validationErrors=0 checks=44 failures=0 presentSkips=3` |
| runtime/Shipping | `--headless --feature-level=mobile --frames=20` | `validationErrors=0 checks=41 failures=0` |
| editor/Debug · editor/Release | desktop / mobile `--frames=20` | 均 `validationErrors=0 checks=42 failures=0` |

压力补充（Debug，Validation 全开）：headless desktop/mobile 各 **120 帧**、真窗口 desktop/mobile 各 **60 帧 + resize + vsync 热切** → 全部 `validationErrors=0 / warnings=0 / failures=0`。

本机探测结论：`probed adapter 'NVIDIA GeForce RTX 5070' (api 1.4, hardware tier HighEnd)`；HighEnd 档 `bindless=true bda=true raytracing=true meshshaders=true`，`MaxPushConstantBytes=256`。

PE 导入表（`dumpbin /DEPENDENTS`，5 个 RHI.dll / 3 个 demo 全查）：

```text
RHI.dll            -> vulkan-1.dll, MahoCore.dll, KERNEL32.dll, CRT      (无 Platform/Config/Log/Paths/Name.dll)
MahoRHIDemo.exe    -> MahoRuntime.dll, MahoCore.dll, KERNEL32.dll, CRT   (无 RHI.dll / vulkan-1.dll / Platform.dll)
```

回归：`MahoSandbox` Debug 1076、Release 1076、Shipping 1075、editor Debug/Release 1076，全 0 fail；`MahoWindowDemo --cli-only` 20、`--headless` 26，全 0 fail。

### 6.4 三条值得记住的取舍（下一窗口直接受益）

1. **`FRHICommandListHandle` 的代次必须在每次 `Acquire` 时重刷**。列表对象跨 ring 周期复用（`VkCommandBuffer` 被 reset 后继续用），若建对象时把代次固化，第 2 轮之后所有句柄都会被自己的校验判成 stale。`FVulkanCommandList::RefreshGeneration()` 就是为此存在；`Per-Slot` 复用的对象**一律不要缓存"创建时代次"**。
2. **`VkImageView` 只在 usage 允许时创建**。`TRANSFER_DST`-only 的图像不能建 view（`VUID-VkImageViewCreateInfo-image-04441`），所以 `CreateTexture` 目前对纯传输纹理返回 `View == VK_NULL_HANDLE`；渲染/采样用纹理（Color/Depth/Sampled）照常建 view。延迟销毁时用 `View != VK_NULL_HANDLE` 守卫。
3. **演示程序每帧等待自己的 submit 任务**。命令池是 `PerSlot[K]` 复用的：同一 slot 的下一次 `BeginFrameSlot` 会 reset 该 slot 的池，所以"本帧的 submit 已发出"必须作为帧边界（`Tasks->Wait(SubmitHandle)`）。这既是 RHI 的契约，也让 `SubmitFrameAndPresent` 的代次校验始终有意义。

另有两点增补，均为纯增量、不破坏既有契约：
- `IRHI` 增加了 `GetValidationWarningCount()`（与 `Error` 计数对称），让"DoD 的 0 Warning"可被断言，而不是只能人眼看日志；
- `IRHI` 的档位枚举新增了 `ToString(ERHIFeatureLevel)`，供日志与验收输出共用。

### 6.5 明确留给 Step 2.3 的部分

- `CreateGraphicsPipeline` / `IRHICommandList::BindUniformBuffer` / `Draw*` 已按双轨实现（Mobile 走 `GetOrCreateCompatibleRenderPass`，Desktop 走 `VkPipelineRenderingCreateInfo`；Set 0 布局缓存 0..4 档），但**本阶段的验收 demo 不含着色器**，因此这条路径要到 `Render.dll` / `MeshFeature.dll` 接入时才被端到端执行——Step 2.3 第一次跑通时应重点回归：Mobile 的 pipeline↔renderPass 兼容性、Set 0 描述符绑定、以及 `vkCmdBlitImage` 在 sRGB swapchain 下的行为。（**Step 2.3 已全部跑通，结论见 §7.3 / §7.6**：Mobile 的 `VkRenderPass` 兼容管线 + Set 0 UBO + `vkCmdBlitImage` 在 30 帧真窗口 3D 场景下 0 Validation Error / 0 Warning。）
- `r.RHI.Validation`、`r.VSync`、`r.RHI.MaxFeatureLevel` 三个 CVar 已注册（前两个 Shipping 可见）；DLSS / Bindless / 光追运行体仍是"只上报能力、不接运行体"。

---

## 七、Step 2.3 完成报告（扁平 RDG `Render.dll` + `MeshFeature.dll` + `MahoScene3DDemo`）

> 执行文档：`docs/M2_STEP2_3_RENDER_PLAN.md`。本节记录**实际落地结果**、**真机实测数据**与本轮踩到的四个硬坑（下一窗口直接受益）。

### 7.1 交付物清单

```text
Plugins/GameEngine/Render/
├── CMakeLists.txt                     # maho_add_plugin(NAME Render) + PRIVATE 静态链接 shaderc_combined(d).lib
├── Public/Render/IRender.h            # 定型：Read/WriteTexture(DesiredState) / CreateTransientTexture /
│                                      #   GetOrCreateGraphicsPipeline / GetLastSubmitTaskHandle / IsInitialized /
│                                      #   GetFramesInFlight / GetFeatureCount / GetCachedPipelineCount / KInvalidMeshId
└── Private/
    ├── ShaderCompiler.h/.cpp          # 全仓库唯一 #include <shaderc/shaderc.hpp> 的 TU（Vulkan 1.1 目标 => SPIR-V 1.3）
    ├── BuiltinMeshes.h/.cpp           # Cube(0) / Plane(1) / Sphere(2) 生成器 + MAHO_DO_CHECK 下逐三角形绕序自检
    ├── RDGBuilder.h/.cpp              # 扁平 RDG：每 slot 固定 std::array 账本 + 串行 Setup 推导屏障 + 瞬态纹理池
    └── RenderModule.cpp               # IRenderService：PerSlot 离屏靶 / PSO 缓存 / Feature 热插拔 / 帧构造

Plugins/GameEngine/MeshFeature/
├── CMakeLists.txt                     # 无 Public/，PRIVATE_DEPS 只有 *.Interfaces / Math / SceneMirror
└── Private/MeshFeatureModule.cpp      # GLSL 450 Lambert 着色器 + Set0 UBO(96B) + 80B PushConstants + 热插拔

Samples/Scene3DDemo/
├── CMakeLists.txt                     # MahoScene3DDemo：只链 MahoRuntime + *.Interfaces + Math + SceneMirror
├── Config/Scene3DDemo.ini             # 独立配置（不与 WindowDemo / RHIDemo 的 DefaultEngine.ini 互相覆盖）
└── Private/Main.cpp                   # --feature-level / --headless / --frames / --test-hotreload /
                                       #   --test-resize / --dump-trace + WASD/QE/V/F5/ESC 交互
```

改动文件：`RHI/Private/{VulkanTypes.h,VulkanResources.h,VulkanResources.cpp,VulkanSwapchain.h,VulkanSwapchain.cpp,VulkanRHIModule.cpp}`（Step 2.2 三处瑕疵）、`Plugins/GameEngine/Render/{CMakeLists.txt,Public/Render/IRender.h}`、`Plugins/GameEngine/CMakeLists.txt`、`CMakeLists.txt`、`cmake/MahoBuildConfig.cmake`（MSVC 工具集锁定；`CMakePresets.json` 未改动）。

### 7.2 关键机制（与执行文档逐条对应）

| 执行文档要求 | 落地方式 |
|---|---|
| 零嵌套 Graph / 零私有 WorkerPool | `FRDGBuilder::AddPass` 直接 `FTaskSystem::AddTask`；Pass 依赖全部来自「1 字节稳定账本锚点」上的 `TRead`/`TWrite`（`FRDGSlotResource::LedgerToken`），由宿主 `FMemoryAccessLedger` 推导 |
| 自动 Barrier 推导 | `ReadTexture/WriteTexture(Handle, DesiredState)` 在**串行 Setup** 阶段推进 `TrackedState` 并生成 `OldState -> NewState` 列表；Execute 阶段只回放该列表，Feature 零手写 `TransitionTexture`，Worker 不写任何共享图状态 |
| 地址稳定性 | 每 slot 的资源/Pass 账本都是固定 `std::array`（32 纹理 / 64 Pass），`FramesInFlight` 上限 16，**永不 resize**；`BeginFrame` 抬升每张纹理的 `Generation`，跨帧旧句柄必然失效 |
| 瞬态纹理池 | `CreateTransientTexture` 先按「同描述 + 本帧未用」复用（0 `vkCreateImage`），无匹配才新建；换描述走 RHI 两轮延迟销毁。内置 `Render.TransientProbe`（`r.Render.TransientProbe`，默认 1）每帧真实使用它，实测第 2 帧 `created=2`、第 20 帧 `created=3 reused=17` |
| 末尾 Present | `Render.PresentPass` 只录 `ColorAttachment -> TransferSrc`（由声明推导）；`Render.SubmitFrame` 读全部 Pass 命令句柄并一次性 `SubmitFrameAndPresent`；`GetLastSubmitTaskHandle` 即 Submit 任务 |
| 内置网格 | `UploadStaticMesh` 追加式返回 `0..N-1`（`Cube=0/Plane=1/Sphere=2` 占前三槽），失败返回 `KInvalidMeshId`（修正了旧注释的「0 = 失败」与 `Cube=0` 冲突） |
| PSO 缓存 | FNV-1a 64 覆盖两段 SPIR-V + 顶点布局 + 颜色/深度格式 + PushConstant 大小 + Uniform 绑定数 + 深度/剔除/绕序状态；`Render::Shutdown` 统一释放。热重装后实测 **0 次新 miss（缓存命中）** |
| Feature 热插拔 | `RegisterFeature` 在 `bInitialized` 时立即 `InitializeResources`；`UnregisterFeature` 立即 `ReleaseResources` 后再摘除；`Shutdown` 先逆序释放全部 Feature |
| 窗口 Resize / 最小化 | 每帧 `ResolveTargetExtent()`：窗口模式跟 `RHI::GetSwapchainExtent()`，0x0（最小化）时**保留上一份离屏靶继续渲染**并走 RHI 的无 Present 提交；headless 用 Platform 尺寸（保底 960×540） |
| `shaderc` 隔离 | 唯一 TU、`#pragma warning(push, 0)` 只包三方头、目标 `shaderc_env_version_vulkan_1_1`（SPIR-V 1.3，Mobile 1.1 与 Desktop 1.3 通吃） |
| `MeshFeature` 零业务链接 | 只链 `Render.Interfaces / SceneMirror / World.Interfaces / RHI.Interfaces / Log.Interfaces / Math`；`PE` 导入表只有 `MahoCore.dll` + CRT |
| 3D 着色 | Set 0 Binding 0 Per-Slot UBO（`ViewProj + CameraPos + LightDir&Ambient` = 96B）+ 80B PushConstants（`Model + BaseColor`），方向光 Lambert + 半球环境光 + Blinn-Phong 高光，`FrontFace=Clockwise`（配 `IMath::Perspective` 的 Y 翻转）+ `CullMode=Back` + 深度测试 |
| 纵横比归属 | `Aspect = ViewportExtent.Width / Height` 每帧由渲染侧现算，游戏侧 `FRenderCamera` 无 Aspect 字段 |

### 7.3 真机实测数据（Windows 11 / MSVC 14.44.35207 / Vulkan SDK 1.4.357 / RTX 5070）

编译矩阵（`cmake --build --preset ...`，全量重建）：

| preset | 结果 |
|---|---|
| runtime-debug | 0 Error / 0 Warning |
| runtime-release | 0 Error / 0 Warning |
| runtime-shipping | 0 Error / 0 Warning |
| editor-debug | 0 Error / 0 Warning |
| editor-release | 0 Error / 0 Warning |

`MahoScene3DDemo` 验收（13 组，全部 `failures=0`；Debug/Release/Editor 带 Validation Layer）：

| 构建 | 参数 | 输出 |
|---|---|---|
| runtime/Debug | `--feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=...` | `level=Desktop mode=Win32 frames=30 objects=200 features=1 cachedPipelines=1 validationErrors=0 validationWarnings=0 checks=60 failures=0 traceEvents=295 reloads=2` |
| runtime/Debug | `--feature-level=mobile ...`（同上） | `level=Mobile mode=Win32 ... validationErrors=0 validationWarnings=0 checks=60 failures=0 traceEvents=295 reloads=2` |
| runtime/Debug | `--feature-level=highend --frames=20 --test-hotreload` | `level=HighEnd mode=Win32 ... checks=42 failures=0` |
| runtime/Debug | `--headless --feature-level=desktop --frames=25 --test-hotreload` | `level=Desktop mode=Headless ... checks=41 failures=0` |
| runtime/Debug | `--headless --feature-level=mobile --frames=25 --test-hotreload` | `level=Mobile mode=Headless ... checks=41 failures=0` |
| runtime/Release | desktop / mobile `--frames=30 --test-hotreload --test-resize` | 均 `validationErrors=0 validationWarnings=0 checks=49 failures=0 reloads=2` |
| runtime/Shipping | desktop / mobile `--frames=30 --test-hotreload --test-resize` | 均 `validationErrors=0 validationWarnings=0 checks=48 failures=0 reloads=2` |
| runtime/Shipping | `--headless --feature-level=mobile --frames=20 --test-hotreload` | `checks=40 failures=0` |
| editor/Debug | desktop / mobile `--frames=20 --test-hotreload` | 均 `checks=42 failures=0` |
| editor/Release | desktop `--frames=20 --test-hotreload` | `checks=42 failures=0` |

压力补充（Debug，Validation 全开）：真窗口 desktop **90 帧 + resize + 热插拔**、headless mobile **120 帧 + 热插拔** → 全部 `validationErrors=0 / warnings=0 / failures=0`。

热插拔实证（同一份日志）：`feature 'MeshFeature' unregistered (features=0)` → 5 帧只有 3 个 RDG Pass（无 `MeshFeature.DrawMeshes`）→ `feature 'MeshFeature' registered at runtime (features=1)`；整轮只有 **1 次** `PSO cache miss`（重装后命中缓存）。

Chrome Trace（`--dump-trace`，Debug 双档各一份，均 28.8 KB / 295 events，节点计数即证据）：

```text
scene3d_trace_desktop.json (28822 B, 295 events)
  World.IntegrateMotion=90   World.PublishSceneMirror=30
  Render.BeginFrameSlot=30   Render.SceneClearPass=30   Render.TransientProbe=30
  MeshFeature.DrawMeshes=25  Render.PresentPass=30     Render.SubmitFrame=30
```
（`MeshFeature.DrawMeshes` 恰好 30-5=25 次，与 `--test-hotreload` 在第 10 帧卸载、第 15 帧重装严格一致。）

Step 2.2 三处瑕疵的实测收口：
- **初始 VSync**：临时把 `Scene3DDemo.ini` 改成 `r.VSync=0` 后，swapchain **只创建一次**且 `presentMode=1 (MAILBOX), vsync=0`（修复前会先以 FIFO 建一次再重建）；
- **多 mip 屏障**：`RecordImageBarrier` 两条路径统一 `levelCount = VK_REMAINING_MIP_LEVELS`（层数仍为 1）；
- **句柄兜底释放**：`TVulkanHandlePool::DrainAll()` + `FVulkanResourceManager::Shutdown` 先 `FlushAllDeferredDeletes()` 再逐池回收并 `MAHO_LOG_WARN`（本轮 20+ 次运行全部零泄漏，故该告警从未触发——正常路径本就干净，它是最后一道保险）。

### 7.4 PE 导入表（`dumpbin /DEPENDENTS`，5 构建 × 3 二进制全查）

```text
Render.dll           -> MahoCore.dll + KERNEL32 + CRT                          (无 RHI/Platform/Log/World/vulkan-1/shaderc)
MeshFeature.dll      -> MahoCore.dll + KERNEL32 + CRT                          (无 Render/World/RHI/vulkan-1)
MahoScene3DDemo.exe  -> MahoRuntime.dll + MahoCore.dll + KERNEL32 + CRT        (无任何业务插件 DLL)
```
Debug 为 `MSVCP140D / VCRUNTIME140D / ucrtbased`，Release/Shipping 为 `MSVCP140 / VCRUNTIME140 / api-ms-win-crt-*`，均只有 CRT/KERNEL32。

### 7.5 回归

- `MahoSandbox`：Debug 1076、Release 1076、Shipping 1075、editor Debug 1076、editor Release 1076，全 0 fail；
- `MahoWindowDemo`：`--cli-only` 20、`--headless` 26，全 0 fail；
- `MahoRHIDemo`（Step 2.2）：desktop / mobile `--frames=20 --test-resize` 均 `validationErrors=0 checks=45 failures=0 presentSkips=3`。

### 7.6 四条值得记住的坑（下一窗口直接受益）

1. **Vulkan SDK 1.4.357 的 `shaderc_combined(d).lib` 需要 MSVC ≥ 14.40**。它用新版 STL 编译，引用了 `__std_search_1 / __std_remove_8 / __std_find_last_trivial_1 / __std_min_4u / __std_max_4u / __std_min_4i / __std_mismatch_4` 这批 14.40 才有的「向量化算法」符号；用 14.38 链接必然报 7 个 `LNK2019`（Debug/Release 都一样），而 `msvcp140.dll` 并不导出它们，所以**无法靠 import lib 兜住**。本机同时装有 14.38 与 14.44 两套工具集，`cmake/MahoBuildConfig.cmake` 因此自动把 MSBuild 的 `VCToolsVersion` 锁到「已安装的最新一套」（并显式校验 ≥ 14.40），既保住了 `shaderc_combined` 的静态链接（PE 表里不会出现 `shaderc_shared.dll`），也不需要任何手工环境变量。
2. **Win32 surface 的 `currentExtent` 等于窗口客户区**，所以 `RHI::Resize(800,450)` 会被 `min/maxImageExtent` 夹回 960×540——`--test-resize` 能验证的是「最小化 → 保留离屏靶继续渲染 → 恢复后离屏靶等于**实时** swapchain 尺寸」这条不变量（每帧都断言），而不是真的换一个尺寸。想真正跑一次靶重建，需要一个新的 `IPlatform::ResizeWindow`（本阶段没有，故未造）。
3. **RDG 的每 slot 账本只能在 Setup 阶段写**：`TrackedState` 与资源句柄是「串行 Setup 写、并行 Execute 读」的单向数据流。因此宿主的帧边界铁律不能省——`Tasks->Wait(Render->GetLastSubmitTaskHandle())` 既满足 RHI 的命令池复用前提，也保证下一帧 Setup 不会与同一 ring 位置的 Execute 撞车（`IRender.h` 的 `BuildFrame` 注释已把这条写成契约）。
4. **`MeshFeature` 的 `ReleaseResources` 绝不能销毁缓存管线**：管线由 `IRenderService::GetOrCreateGraphicsPipeline` 拥有、`Render::Shutdown` 统一释放，这正是「卸载再重装后只看到 1 次 `PSO cache miss`」的原因；反过来，Feature 自己的 Per-Slot UBO 必须在 `ReleaseResources` 里销毁，否则 `DrainAll` 会在关停时打泄漏告警。