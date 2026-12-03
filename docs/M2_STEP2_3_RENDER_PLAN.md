# Maho — M2 第三阶段（Step 2.3：`Render.dll` 扁平 RDG + `MeshFeature.dll` + `Samples/Scene3DDemo/`）执行文档

> **前置基线**：Step 2.1（接口冻结 + `World.dll`）、插件边界重构（`Engine/` 纯底座 + 顶层 `Plugins/`）以及 Step 2.2（`RHI.dll` Desktop Vulkan 1.3 + Mobile Vulkan 1.1 双轨后端 + `MahoRHIDemo`）均已通过全 5 矩阵验收。  
> **本阶段目标**：完成 M2 里程碑端到端闭环：
> 1. **顺手收口 Step 2.2 验收的 3 处小瑕疵**（`FVulkanResourceManager::Shutdown` 活跃句柄兜底释放、`RecordImageBarrier` 多 mip 范围、`FVulkanSwapchain::Initialize` 传入 `ReadVSyncRequest()`）；
> 2. **微调并定型 `Public/Render/IRender.h`**（为 `ReadTexture`/`WriteTexture` 增加目标状态参数、补 `CreateTransientTexture`、支持 `GetOrCreateGraphicsPipeline` PSO 缓存查询）；
> 3. **实现匿名插件 `Render.dll`**（`Plugins/GameEngine/Render/`）：
>    - 基于宿主唯一 `FTaskSystem` 的**扁平 RDG**（零嵌套 Graph、零私有 WorkerPool）；
>    - 串行 `Setup` 阶段自动推导每个 Pass 的精确 `OldState -> NewState` 屏障列表（Feature 零手写 `TransitionTexture`、多核录制零状态竞争）；
>    - 瞬态/持久纹理池（跨帧复用显存、代次防悬垂）；
>    - 内置基础静态网格（`Cube`、`Plane`、`Sphere`）；
>    - 基于 Vulkan SDK 自带 `shaderc_combined` 静态隔离的 `CompileGlslToSpirv`（`Render.dll` 外部零三方依赖）；
>    - PSO 缓存（按 Shader 字节码哈希 + 状态去重）；
> 4. **实现独立匿名插件 `MeshFeature.dll`**（`Plugins/GameEngine/MeshFeature/`）：
>    - 零第三方依赖、零链接 `Render.lib`/`World.lib`/`RHI.lib`；
>    - 读取 `ISceneMirror` 不可变快照，用 Set 0 Binding 0 Per-Slot UBO（`ViewProj + CameraPos + LightDir`）+ 80B PushConstants（`Model + BaseColor`）批量绘制全部 3D 网格（带方向光 Lambert 着色 + 深度测试），严格满足 Mobile 128B PushConstant 上限与 Vulkan Y-down 绕序；
>    - **完整支持运行期 F5 热卸载/热重装**（`RegisterFeature` 在 Render 已初始化时立即触发 `InitializeResources`，`UnregisterFeature` 立即触发 `ReleaseResources`）；
> 5. **实现端到端 3D 演示与自动化回归工程 `Samples/Scene3DDemo/`**（`MahoScene3DDemo.exe`）：
>    - 乱序安装全部 9 个匿名插件：`Paths / Name / Config / Log / Platform / World / RHI / Render / MeshFeature`；
>    - 生成 100~300 个带位置/旋转速度/颜色/多种 `EBuiltinMesh` 的 3D 实体 + 可控相机；
>    - 同时在 **Desktop（Vulkan 1.3）与 Mobile（Vulkan 1.1）双档**真机跑通 3D 绘制 + 窗口 Resize + 程序化热卸载/重装 `MeshFeature.dll` + `FTaskTrace` 导出完整一帧（ECS + RDG + RHI）Chrome Trace JSON + 全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Failures**。

---

## 0. 必须死守的架构红线

1. **单一扁平 `FTaskSystem`，严禁“大 Graph 套小 Graph”**：
   - `Render.dll` 绝对**不得**拥有私有 `FTaskGraph` 或 `FWorkerPool`；
   - `IRDGBuilder::AddPass` 直接调用宿主 `FTaskSystem::AddTask`，Pass 依赖完全通过 RDG 纹理槽位对应的账本令牌（`B.Read(Token)` / `B.Write(Token)`）交由宿主 `FMemoryAccessLedger` 自动推导。
2. **零跨插件 `.lib` 链接（PE 导入表必查！）**：
   - `Render.dll` 仅链接 `PRIVATE`：`RHI.Interfaces`、`Platform.Interfaces`、`Config.Interfaces`、`Log.Interfaces`、`Math` 以及静态库 `shaderc_combined`；**PE 导入表绝对不得出现 `RHI.dll` / `Platform.dll` / `Log.dll` / `World.dll`**；
   - `MeshFeature.dll` 仅链接 `PRIVATE`：`Render.Interfaces`、`SceneMirror`、`World.Interfaces`、`RHI.Interfaces`、`Log.Interfaces`、`Math`；**PE 导入表绝对不得出现 `Render.dll` / `World.dll` / `RHI.dll` / `vulkan-1.dll`**；
   - `MahoScene3DDemo.exe` 仅链接 `MahoRuntime` + 各 `*.Interfaces` / `Math` / `SceneMirror`；通过 `add_dependencies(...)` 保证构建顺序，**PE 导入表绝对不得出现任何业务插件 DLL**。
3. **第三方库严格隔离**：
   - `shaderc/shaderc.hpp` 只允许出现在 `Plugins/GameEngine/Render/Private/ShaderCompiler.cpp` 中；
   - `Render/Public/Render/IRender.h` 与 `MeshFeature/` 保持绝对零三方头；
   - `Engine/Core/` 与 `Engine/Runtime/` **完全不修改**，继续对所有业务概念不可见。
4. **单源 `K`（`FramesInFlight`）与投影纵横比归属**：
   - `Render` 与 `MeshFeature` 全部使用宿主传入的 `FramesInFlight` 与 `Adv.Slot = Frame % K`；
   - 投影矩阵 `Perspective(Cam.FovYRadians, Aspect, Cam.NearZ, Cam.FarZ)` 由 `MeshFeature` / `Render` 按 `Ctx.ViewportExtent` 实时计算，严禁写死纵横比。
5. **命名与编译规范**：
   - 类别字段用 **`Type`** 不用 `Kind`；
   - MSVC `/W4 /permissive- /Zc:preprocessor /utf-8` 全 5 矩阵 **0 Error / 0 Warning**；
   - `Shipping` 构建（`MAHO_DO_CHECK == 0`、`MAHO_WITH_TRACE == 0`、`MAHO_WITH_LOGGING == 0`）必须 0 告警编译并通过全部测试。

---

## 1. 需要新增 / 修改的文件清单

### 修改文件
1. `Plugins/GameEngine/RHI/Private/VulkanTypes.h`（收口瑕疵 #2：`levelCount = VK_REMAINING_MIP_LEVELS`）
2. `Plugins/GameEngine/RHI/Private/VulkanResources.h` & `.cpp`（收口瑕疵 #1：`TVulkanHandlePool::DrainAll` 兜底释放未销毁活跃句柄 + Warn）
3. `Plugins/GameEngine/RHI/Private/VulkanSwapchain.h` & `.cpp`、`VulkanRHIModule.cpp`（收口瑕疵 #3：`Swapchain.Initialize` 传入 `ReadVSyncRequest()`）
4. `Plugins/GameEngine/Render/Public/Render/IRender.h`（微调 RDG 接口：带默认状态参数的 `ReadTexture`/`WriteTexture`、`CreateTransientTexture`、PSO 缓存 `GetOrCreateGraphicsPipeline`）
5. `Plugins/GameEngine/Render/CMakeLists.txt`（升级为 `maho_add_plugin(NAME Render ...)` + 静态链接 Vulkan SDK `shaderc_combined`）
6. `Plugins/GameEngine/CMakeLists.txt`（追加 `add_subdirectory(MeshFeature)`）
7. `CMakeLists.txt`（在 `MAHO_BUILD_SAMPLES` 下追加 `add_subdirectory(Samples/Scene3DDemo)`）
8. `docs/M2_HANDOFF.md`（完成后同步更新 M2 全部验收基线与 Step 2.3 完成报告）

### 新增文件
1. `Plugins/GameEngine/Render/Private/ShaderCompiler.h`
2. `Plugins/GameEngine/Render/Private/ShaderCompiler.cpp`（唯一引入 `<shaderc/shaderc.hpp>` 的 TU）
3. `Plugins/GameEngine/Render/Private/BuiltinMeshes.h`
4. `Plugins/GameEngine/Render/Private/BuiltinMeshes.cpp`（Cube / Plane / Sphere 几何生成器）
5. `Plugins/GameEngine/Render/Private/RDGBuilder.h`
6. `Plugins/GameEngine/Render/Private/RDGBuilder.cpp`（扁平 RDG + 自动 Barrier 推导 + 瞬态纹理池）
7. `Plugins/GameEngine/Render/Private/RenderModule.cpp`（`IRenderService` + PSO 缓存 + Feature 生命周期 + `MAHO_IMPLEMENT_MODULE`）
8. `Plugins/GameEngine/MeshFeature/CMakeLists.txt`
9. `Plugins/GameEngine/MeshFeature/Private/MeshFeatureModule.cpp`（独立匿名插件：3D Lambert Shader + Per-Slot UBO + PushConstants 批量绘制）
10. `Samples/Scene3DDemo/CMakeLists.txt`
11. `Samples/Scene3DDemo/Config/DefaultEngine.ini`
12. `Samples/Scene3DDemo/Private/Main.cpp`

---

## 2. Step 2.2 瑕疵收口（前置小改，~40 行）

1. **`VulkanTypes.h`**：
   - `RecordImageBarrier` 中 Sync2 和 Legacy 两条路径的 `subresourceRange.levelCount` 均改为 `VK_REMAINING_MIP_LEVELS`（layerCount 保持 `1` 或 `VK_REMAINING_ARRAY_LAYERS`）。
2. **`VulkanResources.h` & `.cpp`**：
   - 给 `TVulkanHandlePool<TEntry, TTag>` 增加 `std::vector<TEntry> DrainAll()`（持独占锁，收集所有 `Generation != 0` 且有效句柄对应的活跃条目并清空 `Slots`/`FreeIndices`）；
   - 在 `FVulkanResourceManager::Shutdown()` 中，先 `FlushAllDeferredDeletes()`，再分别对 `Buffers`、`Textures`、`Pipelines` 调用 `DrainAll()`；若任一非空，打 `MAHO_LOG_WARN("RHI.Resources", "Shutdown reclaimed {} leaked ...", Count)` 并通过 `ReleaseDeferred` 逐个销毁，确保 VMA 销毁时 0 泄漏断言绝不触发。
3. **`VulkanSwapchain.h/.cpp` & `VulkanRHIModule.cpp`**：
   - `FVulkanSwapchain::Initialize(FVulkanContext& InContext, std::uint32_t Width, std::uint32_t Height, int InitialVSync = 1)`；
   - `FVulkanRHIModule::InitializeOnServer` 传入 `ReadVSyncRequest()`，消除 `r.VSync=0` 时首帧多重建一次 Swapchain 的现象。

---

## 3. `Public/Render/IRender.h` 精准定型规范

在现有 `Plugins/GameEngine/Render/Public/Render/IRender.h` 基础上仅做向后兼容的极小增补（保留所有已有结构体和命名）：

1. **`IRDGPassBuilder`**（让 RDG 自动管理纹理 Barrier，Feature 彻底不手写 `TransitionTexture`）：
   ```cpp
   class IRDGPassBuilder
   {
   public:
       virtual ~IRDGPassBuilder() = default;

       /// @brief 声明本 Pass 读取该 RDG 纹理，并指定本 Pass 入口需要的 RHI 状态。
       ///        RDG 会在串行 Setup 阶段自动推导 OldState -> DesiredState 屏障，并向 FTaskBuilder 注册 TRead。
       virtual void ReadTexture(FRDGTextureHandle Handle,
           ERHITextureState DesiredState = ERHITextureState::ShaderRead) = 0;

       /// @brief 声明本 Pass 写入该 RDG 纹理，并指定本 Pass 入口需要的 RHI 状态。
       ///        当 DesiredState == ERHITextureState::Undefined 时，自动按纹理格式选择
       ///        ColorAttachment 或 DepthStencilAttachment；同时向 FTaskBuilder 注册 TWrite。
       virtual void WriteTexture(FRDGTextureHandle Handle,
           ERHITextureState DesiredState = ERHITextureState::Undefined) = 0;

       [[nodiscard]] virtual FTaskBuilder& GetTaskBuilder() noexcept = 0;
   };
   ```
2. **`IRDGBuilder`** 增加瞬态纹理分配：
   ```cpp
   /// @brief 在当前帧的 RDG 瞬态资源池中声明一张帧内纹理（同描述跨帧复用显存，代次防跨帧悬垂）。
   virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;
   ```
3. **`IRenderService`** 增加 PSO 缓存查询与同步辅助：
   ```cpp
   /// @brief 按内容哈希（SPIR-V 字节码 + 顶点布局 + 格式 + 深度/剔除/绕序状态）去重创建/复用 GraphicsPipeline。
   ///        Render 关闭时统一释放缓存管线（Feature 无需销毁缓存返回的句柄，也可按需走 RHI::CreateGraphicsPipeline）。
   [[nodiscard]] virtual FRHIPipelineHandle GetOrCreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) = 0;

   /// @brief 返回已提交的最后一帧的 Present/Submit 任务句柄（供宿主在帧尾/热卸载前需要时 Wait）。
   [[nodiscard]] virtual FTaskHandle GetLastSubmitTaskHandle() const noexcept = 0;

   /// @brief 当前是否已初始化。
   [[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

   /// @brief 统计信息（供 Demo 与回归断言验证 RDG Pass 数量与瞬态复用情况）。
   [[nodiscard]] virtual std::size_t GetFeatureCount() const noexcept = 0;
   [[nodiscard]] virtual std::size_t GetCachedPipelineCount() const noexcept = 0;
   ```

---

## 4. `Render.dll` 内部 4 模块实现规范（`Plugins/GameEngine/Render/`）

### 4.1 `Plugins/GameEngine/Render/CMakeLists.txt`

> **关键细节**：通过 `find_package(Vulkan REQUIRED)` 找到 Vulkan SDK 根目录，用 `$<$<CONFIG:Debug>:shaderc_combinedd>$<$<NOT:$<CONFIG:Debug>>:shaderc_combined>` 静态链接 `shaderc_combined`（Windows MSVC 下 `Debug` 使用 `/MDd` 必须链接 `shaderc_combinedd.lib`，`Release` / `Shipping` 使用 `/MD` 链接 `shaderc_combined.lib`，**绝不可混用 CRT**！）。

```cmake
find_package(Vulkan REQUIRED)

# Resolve Vulkan SDK lib dir robustly (Vulkan_INCLUDE_DIRS -> parent/Lib, or $ENV{VULKAN_SDK}/Lib)
get_filename_component(_maho_vk_root "${Vulkan_INCLUDE_DIRS}" DIRECTORY)
set(_maho_shaderc_release "${_maho_vk_root}/Lib/shaderc_combined.lib")
set(_maho_shaderc_debug   "${_maho_vk_root}/Lib/shaderc_combinedd.lib")

maho_add_plugin(
	NAME Render
	TYPE Runtime
	HEADERS
		Public/Render/IRender.h
	SOURCES
		Private/ShaderCompiler.cpp
		Private/BuiltinMeshes.cpp
		Private/RDGBuilder.cpp
		Private/RenderModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)

target_include_directories(Render PRIVATE "${Vulkan_INCLUDE_DIRS}")
target_link_libraries(Render PRIVATE
	$<$<CONFIG:Debug>:${_maho_shaderc_debug}>
	$<$<NOT:$<CONFIG:Debug>>:${_maho_shaderc_release}>
)
```
> 若遇到 `shaderc_combined.lib` 找不到，CMake 直接 `message(FATAL_ERROR ...)` 清晰报错，不要静默跳过。

### 4.2 `Private/ShaderCompiler.h/.cpp`
- 唯一 `#include <shaderc/shaderc.hpp>` 的编译单元（包裹 `#pragma warning(push, 0)` / `pop` 防三方头告警）；
- 线程安全（函数内部创建轻量的 `shaderc::Compiler` + `shaderc::CompileOptions` 或 `thread_local`）；
- 编译选项：
  - 目标环境：`shaderc_target_env_vulkan`、`shaderc_env_version_vulkan_1_1`（**注意选 Vulkan 1.1 目标 SPIR-V 1.3**！这样编译出的 SPIR-V **同时 100% 兼容 Mobile Vulkan 1.1 和 Desktop/HighEnd Vulkan 1.3**，不会被 Validation Layer 报 SPIR-V 版本过高！）；
  - `SetOptimizationLevel(shaderc_optimization_level_performance)`（非 Debug 或全部均可）；
- 编译失败时通过 `MAHO_LOG_ERROR("Render.Shader", "GLSL compile failed: {}", Result.GetErrorMessage())` 输出完整行号诊断并返回 `false`。

### 4.3 `Private/BuiltinMeshes.h/.cpp`
- 负责生成并上传 3 种内置静态网格（严格对应 `World/IWorld.h` 中的 `EBuiltinMesh` 编号 `0 = Cube`、`1 = Plane`、`2 = Sphere`，注意 `Render` 无需依赖 `World.Interfaces`，只需保证顺序 `0, 1, 2` 一致并在注释写明）：
  - **`0` — Cube（边长 1，中心原点 `[-0.5, 0.5]^3`）**：24 顶点（6 面 × 4 顶点，每面独立外向法线 + UV）、36 索引，**右手系外向逆时针（CCW）绕序**（配合 `IMath::Perspective` 的 Vulkan Y 翻转，管线使用 `FrontFace = Clockwise` + `CullMode = Back` 时从外部看恰好全部正面朝外！）；
  - **`1` — Plane（XZ 平面，大小 `2x2`，法线 `+Y`）**：4 顶点、6 索引，外向逆时针（CCW）绕序；
  - **`2` — UV Sphere（半径 `0.5`，16 stacks × 24 slices）**：外向法线 + UV + 外向逆时针（CCW）索引；
- 校验规则：每个三角形 `(p0, p1, p2)` 在模型空间下 `(p1 - p0).Cross(p2 - p0).Dot(n0) > 0`（可以在写生成器时直接算对绕序，避免任何一面反向被背面剔除！）。
- 通过 `IRHI::CreateBuffer`（`GpuOnly`，`Vertex | TransferDst` 与 `Index | TransferDst`）+ `UploadBuffer` 上传，并记录在 `StaticMeshes` 数组；`UploadStaticMesh` 追加新网格并返回 0-based `MeshId`（注意：现有 `IRender.h` 注释写了 `0 when failed`，而 `EBuiltinMesh::Cube == 0`，请明确约定：内置 `Cube=0, Plane=1, Sphere=2` 占前 3 槽，用户上传失败返回 `UINT32_MAX` 或 `KInvalidMeshId = 0xFFFFFFFFu`，并在 `IRender.h` 注释中修正，避免与 `Cube=0` 冲突！）。

### 4.4 `Private/RDGBuilder.h/.cpp`（扁平 RDG 核心）
- **每个 Ring Slot (`0..K-1`) 拥有一份 `FFrameRDGState`**（在 `Render::Initialize` 时按 `K` 分配好，永不 `resize`，保证账本锚点地址跨帧稳定！）：
  - `FRDGSlotResource`：
    - `std::uint8_t LedgerToken = 0;`（**地址稳定的 1 字节锚点**，专供 `FTaskBuilder::Read/Write` 挂接宿主 `FMemoryAccessLedger`！）
    - `FRHITextureHandle RHIHandle;`
    - `FRHITextureDesc Desc;`
    - `std::uint32_t Generation = 1;`
    - `ERHITextureState TrackedState = ERHITextureState::Undefined;`（在串行 `Setup` 阶段被推进，Execute 阶段绝不碰！）
    - `bool bPersistent = false;` / `bool bActive = false;`
  - 预留固定容量数组（如 `KMaxRDGTexturesPerSlot = 32`）和 `PassCommandHandles`（如 `KMaxPassesPerFrame = 64`）：固定 `std::array` 地址永不搬家，彻底杜绝 `std::vector` 扩容导致 `FTaskBuilder` 悬垂地址！
- **瞬态纹理复用机制**：
  - 每帧 `BeginFrame(Slot, SceneColorHandle, SceneColorDesc, SceneDepthHandle, SceneDepthDesc)`：
    - 槽位 `0` 固定绑定 `SceneColor[Slot]`（`TrackedState = Undefined`），槽位 `1` 固定绑定 `SceneDepth[Slot]`（`TrackedState = Undefined`）；
    - 对其余瞬态槽位（`2..N-1`）：把 `bActive = false`，递增 `Generation`（防上一帧瞬态句柄跨帧偷用），但**保留底层 `RHIHandle` 与 `Desc`**；
    - 当本帧调用 `CreateTransientTexture(Desc)` 时，优先复用同 `Desc` 且 `!bActive` 的空闲槽位（0 `vkCreateImage`！）；若无匹配则新建（若槽位原先持有不同 `Desc` 的旧纹理，通过 `RHI->DestroyTexture` 走两轮延迟销毁再建新的）。
- **单 Pass 调度流程（`AddPass`）**：
  1. 在串行 Setup 线程执行 `SetupFn(PassBuilder)`，收集：
     - `PassBarriers`（每个声明读写的 RDG 纹理，若 `Res.TrackedState != DesiredState`，记录 `{ Res.RHIHandle, Res.TrackedState, DesiredState }` 并更新 `Res.TrackedState = DesiredState`）；
     - 同时把 `ReadTexture` → `TaskBuilder.Read(Res.LedgerToken)`、`WriteTexture` → `TaskBuilder.Write(Res.LedgerToken)`；
     - 分配 `PassIndex = PassCount++`，同时 `auto OutCmdSlot = TaskBuilder.Write(State.PassCommandHandles[PassIndex])`。
  2. 提交给宿主 `FTaskSystem::AddTask(Name, ...)`，返回 `FTaskHandle` 并记录进 `State.PassTaskHandles`。
  3. **Worker 线程 Execute 阶段（完全无锁并行！）**：
     - `IRHICommandList* Cmd = RHI->AcquireCommandList(Slot, Pool.GetCurrentParallelSlot());`
     - `Cmd->Begin();`
     - 按 `PassBarriers` 依次执行 `Cmd->TransitionTexture(B.Tex, B.OldState, B.NewState);`
     - 调用 `ExecuteFn(FRDGPassContext{ *Cmd, Extent, Slot, FrameNumber, ResolveFn, &State })`；
     - `Cmd->End();`
     - `*OutCmdSlot = Cmd->GetHandle();`
- **末尾 `PresentPass`（自动收尾提交）**：
  1. 在 `Render::BuildFrame` 末尾自动添加 `"Render.PresentPass"`：
     - Setup 阶段对 `SceneColor` 做 `ReadTexture(SceneColor, ERHITextureState::TransferSrc)`（因此自动生成 `ColorAttachment -> TransferSrc` 屏障！），并对 `State.PassTaskHandles` 中每个前驱调 `TaskBuilder.DependsOn(H)`，同时 `ReadSpan` 覆盖 `State.PassCommandHandles[0..PassCount]`；
     - Execute 阶段：若需要为 `SceneColor` 录最终的 `TransferSrc` 屏障，单独录一根极轻的 `TransitionCmd` 追加到末尾；收集全部有效 `FRHICommandListHandle`，一把调用 `RHI->SubmitFrameAndPresent(Slot, Handles, SceneColorRHI)`！
  2. 将 `PresentPass` 的 `FTaskHandle` 保存到 `LastSubmitTaskHandle`。

### 4.5 `Private/RenderModule.cpp`
- 模块声明：
  ```cpp
  static constexpr const char* KRenderDependencies[] = { "RHI", "Platform", "Log", nullptr };
  MAHO_IMPLEMENT_MODULE(FRenderModule, "Render", KRenderDependencies)
  ```
- **窗口 Resize 与最小化自动适配**：
  - `EnsureTargetsForExtent(NewExtent)`：
    - 若 `RHI->IsHeadless()`，使用初始目标尺寸（如 `Platform->GetWidth()/GetHeight()`，保底 `960x540`）；
    - 若窗口模式：`SwapExtent = RHI->GetSwapchainExtent()`；若 `SwapExtent == {0, 0}`（最小化），保留当前离屏靶尺寸照常执行清理/渲染并走无 Present 提交（0 崩溃）；一旦 `SwapExtent != {0, 0}` 且 `SwapExtent != CurrentRenderExtent`，销毁旧的 `PerSlot[K]` `SceneColor/SceneDepth`（走 RHI 两轮延迟销毁）并创建新尺寸的离屏靶！
- **内置 `SceneClearPass`**：
  - 每帧第一个 Pass：声明 `WriteTexture(SceneColor, ColorAttachment)` + `WriteTexture(SceneDepth, DepthStencilAttachment)`；
  - 执行 `BeginRendering`（`LoadOp::Clear`，深蓝灰背景色 `{0.08f, 0.10f, 0.14f, 1.0f}`，深度 `1.0f`）→ `EndRendering`。
  - 后续 Feature（如 `MeshFeature`）声明 `WriteTexture(SceneColor, ColorAttachment)` + `WriteTexture(SceneDepth, DepthStencilAttachment)` 时，RDG 看到 `TrackedState` 已经是 `ColorAttachment` / `DepthStencilAttachment`，**不会插入多余冗余屏障**，只需用 `LoadOp::Load` 叠加绘制！
- **PSO 缓存（`GetOrCreateGraphicsPipeline`）**：
  - 按 `VertexSpirv` 内容 FNV-1a 64-bit 哈希 + `FragmentSpirv` 哈希 + `VertexBindings` + `VertexAttributes` + `ColorFormat` + `DepthFormat` + `PushConstantBytes` + `UniformBindingCount` + 深度/剔除/绕序状态做组合 Key；
  - 命中直接返回缓存的 `FRHIPipelineHandle`，未命中则调 `RHI->CreateGraphicsPipeline` 并缓存；`Render::Shutdown()` 统一 `RHI->DestroyPipeline` 释放。
- **Feature 热插拔生命周期**：
  - `RegisterFeature(Feature)`：去重加入列表；若 `bInitialized == true`（运行期热重装场景！），立即调用 `Feature->InitializeResources(*this, *RHI)`；
  - `UnregisterFeature(Feature)`：若 `bInitialized == true`，立即调用 `Feature->ReleaseResources(*RHI)`，再从列表移除；
  - `Shutdown()`：先逆序对所有已注册 Feature 调用 `ReleaseResources(*RHI)`，再释放所有内置网格、PSO 缓存、离屏靶和瞬态纹理，最后 `RHI->WaitIdle()`（不销毁 RHI 设备本身，设备生命周期由宿主/RHI 负责，或由宿主在 `Render->Shutdown()` 后调用 `RHI->ShutdownDevice()`）。

---

## 5. `MeshFeature.dll` 实现规范（`Plugins/GameEngine/MeshFeature/`）

### 5.1 `CMakeLists.txt`
```cmake
maho_add_plugin(
	NAME MeshFeature
	TYPE Runtime
	SOURCES
		Private/MeshFeatureModule.cpp
	PRIVATE_DEPS
		Render.Interfaces
		SceneMirror
		World.Interfaces
		RHI.Interfaces
		Log.Interfaces
		Math
)
```
> 注意：`MeshFeature` 是纯实现插件（无 `Public/` 目录，零第三方库，零链接 `Render.lib` / `World.lib` / `RHI.lib`）。

### 5.2 `Private/MeshFeatureModule.cpp`
- 模块声明：
  ```cpp
  static constexpr const char* KMeshFeatureDependencies[] = { "Render", "World", nullptr };
  MAHO_IMPLEMENT_MODULE(FMeshFeatureModule, "MeshFeature", KMeshFeatureDependencies)
  ```
- `Startup`：查 `GetRenderService()` 并调用 `Render->RegisterFeature(this)`；
- `Shutdown`：若 `GetRenderService()` 非空，调用 `Render->UnregisterFeature(this)`；
- **GLSL 450 着色器（内嵌字符串常量，由 `Render.CompileGlslToSpirv` 编译）**：
  - **Vertex Shader**：
    - Inputs：`location=0 vec3 InPos`、`location=1 vec3 InNormal`、`location=2 vec2 InUV`；
    - `layout(set = 0, binding = 0) uniform SceneUBO { mat4 ViewProj; vec4 CameraPos; vec4 LightDirAndAmbient; } uScene;`
    - `layout(push_constant) uniform ObjectPC { mat4 Model; vec4 BaseColor; } uObj;`（总计 **80 字节**，全档位兼容！）
    - 计算 `gl_Position = uScene.ViewProj * uObj.Model * vec4(InPos, 1.0);`，世界法线 `normalize(mat3(uObj.Model) * InNormal)`（均匀缩放下足够，或用逆转置）与 `BaseColor` 传给 Fragment；
  - **Fragment Shader**：
    - 方向光 Lambert + 轻微半球环境光 + 极简 Blinn-Phong 高光，输出带立体感的 3D 着色颜色。
- **`InitializeResources(IRenderService& Render, IRHI& RHI)`**：
  - 调用 `Render.CompileGlslToSpirv` 编译 VS & FS；
  - 通过 `Render.GetOrCreateGraphicsPipeline(Desc)`（或 `RHI.CreateGraphicsPipeline`）创建 3D 管线：
    - `ColorFormat = Render.GetSceneColorFormat()`、`DepthFormat = Render.GetSceneDepthFormat()`；
    - `PushConstantBytes = 80`、`UniformBindingCount = 1`；
    - `bDepthTest = true`、`bDepthWrite = true`、`DepthCompareOp = Less`；
    - `CullMode = Back`、`FrontFace = ERHIFrontFace::Clockwise`（匹配 `IMath::Perspective` 的 Vulkan Y-down 翻转 + CCW 几何！）；
  - 创建 `PerSlot[K]` 的 `CpuToGpu` Uniform Buffer（每个 `sizeof(FSceneUniform)` = 96B，`ERHIBufferUsage::Uniform`）。
- **`ReleaseResources(IRHI& RHI)`**：
  - 销毁自己创建的 Per-Slot Uniform Buffers（若管线走 `GetOrCreateGraphicsPipeline` 缓存则由 Render 统一管，若自建则一并销毁）并清空句柄。
- **`SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)`**：
  - 向扁平 RDG 添加 `"MeshFeature.DrawMeshes"`：
    - Setup 声明：
      - `Pass.WriteTexture(RDG.GetSceneColor(), ERHITextureState::ColorAttachment);`
      - `Pass.WriteTexture(RDG.GetSceneDepth(), ERHITextureState::DepthStencilAttachment);`
    - Execute 阶段：
      1. 从 `GetSceneMirror()->AcquireLatestSnapshot()` 拿到不可变快照 `Snapshot`（空或无图元则直接跳过）；
      2. 按 `Ctx.ViewportExtent` 实时计算 `Aspect = float(W) / float(H)`，拼 `ViewProj = FMat4::Perspective(Cam.FovYRadians, Aspect, Cam.NearZ, Cam.FarZ) * Cam.ViewMatrix`；
      3. 更新 `SceneUniformBuffers[Slot]`（`RHI->UploadBuffer`：因 `CpuToGpu` 直接写 persistent mapped 指针，零阻塞、零锁；确保每个 `Slot` 独立缓冲区，不与在飞帧冲突）；
      4. `Cmd.BeginRendering`（`SceneColor` + `SceneDepth` 均为 `LoadOp::Load` / `StoreOp::Store`）；
      5. `Cmd.SetViewport` / `Cmd.SetScissor` / `Cmd.BindPipeline(Pipeline)` / `Cmd.BindUniformBuffer(0, SceneUniformBuffers[Slot])`；
      6. 按 `MeshId` 尽量避免重复 `BindVertexBuffer`/`BindIndexBuffer`，遍历 `Snapshot->Primitives`，逐个 `PushConstants`（80B `Model + BaseColor`）+ `DrawIndexed`；
      7. `Cmd.EndRendering()`。

> **线程安全提醒（必看！）**：`MeshFeature::Execute` 在 `FWorkerPool` 线程执行，如果调用 `RHI->UploadBuffer(UniformBuffer[Slot], ...)` 会走 `Server.Invoke`（在 RHI 线程同步执行，完全线程安全，且耗时微秒级）。不过要确保在 `SetupPasses` 阶段或 `Execute` 阶段不会与同一 `Slot` 的上一次 GPU 执行重叠——因为 `Render::BuildFrame` 已经先跑了 `RHI->BeginFrameSlot(Slot)` 等完该 `Slot` 的 Fence，所以写入 `SceneUniformBuffers[Slot]` **100% 无 GPU 读写竞争**！

---

## 6. 端到端验证工程：`Samples/Scene3DDemo/`

### 6.1 `CMakeLists.txt`
- 可执行文件名：**`MahoScene3DDemo`**；
- `add_dependencies(MahoScene3DDemo Paths Name Config Log Platform World RHI Render MeshFeature)`（仅构建顺序，零插件 `.lib` 链接）；
- `target_link_libraries(MahoScene3DDemo PRIVATE MahoRuntime Paths.Interfaces Name.Interfaces Config.Interfaces Log.Interfaces Platform.Interfaces Math SceneMirror World.Interfaces RHI.Interfaces Render.Interfaces)`；
- 复制独立配置 `Config/Scene3DDemo.ini`（或在 `DefaultEngine.ini` 同时保留合理配置，推荐 `Scene3DDemo` 读取 `Config/Scene3DDemo.ini` 避免与 `WindowDemo`/`RHIDemo` 的 `DefaultEngine.ini` 互相覆盖！）。

### 6.2 命令行与交互能力
- `--feature-level=mobile|desktop|highend`（默认 `highend`）：测试 PC 1.3 与 Mobile 1.1 双档完整 3D 着色绘制！
- `--headless`：无窗口真 GPU 离屏 3D 渲染；
- `--frames=N`：跑 `N` 帧后自动退出并输出断言统计（`0` = 持续交互模式）；
- `--test-hotreload`：自动化回归开关！在帧循环中程序化执行热插拔闭环：
  - Frame 1..10：`MeshFeature` 已安装，正常绘制 3D 立方体阵列（断言 `Render->GetFeatureCount() == 1`）；
  - Frame 10 结束：`Tasks->Wait()` → `Modules.Uninstall("MeshFeature")`（断言卸载成功、`!Modules.IsInstalled("MeshFeature")`、`Render->GetFeatureCount() == 0`）；
  - Frame 11..15：无 `MeshFeature`，仅清屏渲染 5 帧（断言 0 崩溃、0 Validation Error）；
  - Frame 15 结束：`Tasks->Wait()` → `Modules.Install("MeshFeature")`（断言重装成功、`Render->GetFeatureCount() == 1`、`Render->GetCachedPipelineCount() >= 1`）；
  - Frame 16..N：恢复 3D 绘制直到结束！
- `--test-resize`：程序化 `Resize(0,0)` → 最小化 2 帧 → `Resize(800,450)` → 验证离屏靶自动跟随重建；
- `--dump-trace=<path>`：开启 `Maho::GetTaskTrace()` 录制若干帧（包含 `World.IntegrateMotion` + `World.PublishSceneMirror` + `Render.SceneClearPass` + `MeshFeature.DrawMeshes` + `Render.PresentPass`），结束时导出 Chrome Trace JSON 文件并断言 `RecordedEventCount() > 0`（在 `MAHO_WITH_TRACE == 1` 下；Shipping 下安全跳过）；
- **交互快捷键**：
  - `W/A/S/D` + `Q/E`：移动相机位置；
  - `F5`：运行期热卸载 / 热重装 `MeshFeature.dll`（需要 `Config.bEnableShadowCopy = true`）；
  - `V`：热切换 `r.VSync`；
  - `ESC`：优雅退出。

### 6.3 场景内容
- 通过 `IWorld` 创建 1 个主相机（位于 `(0, 8, 18)` 看向 `(0, 0, 0)`）+ 1 个地面 `Plane`（缩放 `(24, 1, 24)` 在 `y = -2.5`）+ **200 个旋转的彩色 3D 物体**（网格阵列分布，混合 `EBuiltinMesh::Cube` 与 `EBuiltinMesh::Sphere`，带各自不同的角速度与彩虹色调），真实压测多核 `World::ParallelFor` + 扁平 RDG + GPU 深度测试与 Lambert 光照。

### 6.4 帧循环同步铁律（避免 `PerSlot` 重置竞态）
- 每帧顺序：
  1. `Adv = Tasks->Advance(Frame)`；
  2. `Platform->PollEvents(Frame)` + 消费输入（相机移动 / F5 热插拔 / ESC）；
  3. `World->BuildFrame(*Tasks, Adv, Dt)`（提交 ECS 并行模拟 + 不可变快照发布）；
  4. `Render->BuildFrame(*Tasks, Adv)`（提交 `BeginFrameSlot` + `SceneClearPass` + `MeshFeature.DrawMeshes` + `PresentPass`）；
  5. `Tasks->Wait(Render->GetLastSubmitTaskHandle())`（确保本帧 Submit 已发出，保证下一次同一 Slot 的 `BeginFrameSlot` 合法重置命令池）；
- 退出收尾顺序：
  1. `Tasks->Wait()`；
  2. `Render->Shutdown()`；
  3. `RHI->WaitIdle()` → `RHI->ShutdownDevice()`；
  4. 断言 `RHI->GetValidationErrorCount() == 0`（及 `MAHO_DO_CHECK` 下 `GetValidationWarningCount() == 0`）；
  5. `Runtime.Shutdown()` → 断言 `Runtime.GetModules().InstalledCount() == 0`。

---

## 7. 本机编译与全矩阵验收命令

```powershell
cd Maho

# 1. 配置 & 全 5 组合矩阵编译（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2. Step 2.3 核心验收：Desktop & Mobile 双档真 3D 渲染 + 热插拔 MeshFeature + Resize + Chrome Trace
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=build\scene3d_trace_desktop.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize --dump-trace=build\scene3d_trace_mobile.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=highend --frames=20 --test-hotreload
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=25 --test-hotreload
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=mobile  --frames=25 --test-hotreload

# 3. Release / Shipping / Editor 全矩阵验证
.\build\runtime\bin\Release\MahoScene3DDemo.exe  --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Release\MahoScene3DDemo.exe  --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --headless --feature-level=mobile --frames=20 --test-hotreload
.\build\editor\bin\Debug\MahoScene3DDemo.exe     --feature-level=desktop --frames=20 --test-hotreload
.\build\editor\bin\Debug\MahoScene3DDemo.exe     --feature-level=mobile  --frames=20 --test-hotreload
.\build\editor\bin\Release\MahoScene3DDemo.exe   --feature-level=desktop --frames=20 --test-hotreload

# 4. 全量回归原有 M0 / M1 / Step 2.1 / Step 2.2
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=desktop --frames=20 --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=mobile  --frames=20 --test-resize

# 5. PE 导入表硬核验证（dumpbin /DEPENDENTS）：
#    - Render.dll         仅含 MahoCore.dll + CRT/KERNEL32（绝不含 RHI.dll / Platform.dll / Log.dll / World.dll / vulkan-1.dll）
#    - MeshFeature.dll    仅含 MahoCore.dll + CRT/KERNEL32（绝不含 Render.dll / World.dll / RHI.dll / vulkan-1.dll）
#    - MahoScene3DDemo.exe 仅含 MahoRuntime.dll + MahoCore.dll + CRT/KERNEL32（绝不含任何业务插件 DLL）
```

---

## 8. 完成定义（DoD）

- [ ] Step 2.2 的 3 处小瑕疵已收口（资源兜底清理、`VK_REMAINING_MIP_LEVELS`、初始化 VSync）；
- [ ] `Render.dll` 实现扁平 RDG（零私有 Graph/Pool）、自动 Barrier 推导、瞬态纹理池、PSO 缓存、内置 Cube/Plane/Sphere 网格、静态隔离 `shaderc_combined` 编译 GLSL → SPIR-V 1.3；
- [ ] `MeshFeature.dll` 作为独立匿名插件实现 3D Lambert 渲染（Set 0 UBO + 80B PushConstants + 深度测试 + 正确绕序），支持运行期热卸载与热重装；
- [ ] `MahoScene3DDemo` 在 **Desktop（Vulkan 1.3）与 Mobile（Vulkan 1.1）双档**下均通过真 3D 绘制 + `--test-hotreload` + `--test-resize` + `--headless` + `--dump-trace`（导出合法非空 Chrome Trace JSON，包含 ECS 与 RDG 节点）；
- [ ] 全 5 构建矩阵（`runtime` Debug/Release/Shipping + `editor` Debug/Release）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**；
- [ ] PE 导入表验证全部通过（零跨插件 `.lib` 静态导入，零三方头泄露）；
- [ ] `docs/M2_HANDOFF.md` 已更新为 M2 完整验收状态。
