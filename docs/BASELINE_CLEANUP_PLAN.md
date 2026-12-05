# Maho Baseline 清理与降级包袱移除执行单（Clean 3A Open-World Baseline）

> **文档类型**：架构清理执行规范
> **工作目录**：`<repo-root>`
> **目标**：彻底清除历史错误原型、非 3A 临时项目、已证伪 PCG 造景插件、以及虚假的 Vulkan 1.1 Mobile 降级分支与旧式渲染兼容路径，收敛出一个**极度干净、全 5 矩阵 0 Error / 0 Warning、0 Vulkan Validation Error/Warning** 的 3A 大世界基座（Baseline），为下一步原生 `Plugins/Material` 终极材质系统与外部 DCC 资产管线扫清全部障碍。

---

## 一、硬性架构红线（绝不可违背）

1. **`Engine/Core/` 与 `Engine/Runtime/` 零改动**。
2. **严格五层单向隔离 + 零跨插件 `.lib` 导入**：
   - `MahoCore.dll` → `MahoRuntime.dll` → `Plugins/` → `Projects/DefaultGame/` → `Samples/`；
   - 所有保留插件的 PE 导入表必须保持 `MahoCore.dll + CRT + KERNEL32.dll`（`RHI.dll` 允许 `vulkan-1.dll`），不得引入任何跨插件 `.lib`。
3. **编辑纪律**：
   - 修改 C++ / GLSL / CMake / PowerShell 文件优先使用 `edit` 或 `write` 工具，严禁用 PowerShell `.Replace()` / `Set-Content` 破坏源码编码。
   - 删除目录与文件前必须核对绝对路径位于仓库根目录内（可使用 `pwsh` 执行 `Remove-Item -Recurse -Force` 仅针对下面明文列出的目录/文件）。
4. **不要执行 `git commit`**（留给架构师独立验收后决定）。
5. **0 Error / 0 Warning（MSVC `/W4`）**，全 5 构建矩阵（`runtime-debug`, `runtime-release`, `runtime-shipping`, `editor-debug`, `editor-release`）全部绿灯，**0 Vulkan Validation Error / 0 Validation Warning**，**0 泄漏 GPU 句柄**。

---

## 二、明文清理清单（删除范围）

### 2.1 删除的目录与文件

1. **独立原型项目（整目录删除）**：
   - `Projects/JimaoGame/`（全部子目录与文件）
   - `Projects/FantasyWorld/`（全部子目录与文件）
2. **已证伪/项目特化的 PCG 插件与非核心 WorldFX（整目录删除）**：
   - `Plugins/GameEngine/PCG/PCGGeom/`
   - `Plugins/GameEngine/PCG/PCGMaterial/`
   - `Plugins/GameEngine/PCG/PCGTex2D/`
   - `Plugins/GameEngine/PCG/PCGAudio/`
   - `Plugins/GameEngine/WorldFX/GPUParticles/`
   - **保留**：`Plugins/GameEngine/PCG/PCGScatter/`（解耦对 `PCGGeom` 的依赖，见第 3 节）和 6 个 WorldFX（`Atmosphere`, `PostProcess`, `Terrain`, `Water`, `Foliage`, `VolumetricCloud`）。
3. **冗余早期 Demo（整目录删除）**：
   - `Samples/WindowDemo/`
   - `Samples/Scene3DDemo/`
4. **Vulkan 1.1 Mobile 专属缓存文件（删除）**：
   - `Plugins/RHI/Private/VulkanRenderPassCache.h`
   - `Plugins/RHI/Private/VulkanRenderPassCache.cpp`
5. **仓库根目录历史遗留构建日志（删除）**：
   - `build3.log`, `build4.log`, `build5.log`, `build_fix4_rhi.log`, `build_fix4_samples.log`, `build_fix4_shipping2.log`, `build_release.log`, `build_release2.log`, `build_shipping.log`

> **注意**：不要删除 `docs/` 下的历史文档，不要删除 `Saved/`、`ThirdParty/`、`build/` 之外的源码目录；也不要删除 `Samples/Sandbox`、`Samples/SandboxPlugin`、`Samples/SandboxInterfaces`、`Samples/RHIDemo`、`Samples/AgentHost`。

---

## 三、逐模块精简与去降级改造规范

### 3.1 顶层与子目录 CMake 清理

1. **`CMakeLists.txt`**：
   - 删除 `add_subdirectory(Projects/JimaoGame)`
   - 删除 `add_subdirectory(Projects/FantasyWorld)`
   - 删除 `add_subdirectory(Samples/WindowDemo)`
   - 删除 `add_subdirectory(Samples/Scene3DDemo)`
2. **`Plugins/GameEngine/PCG/CMakeLists.txt`**：
   - 仅保留 `add_subdirectory(PCGScatter)`，更新顶部注释。
3. **`Plugins/GameEngine/WorldFX/CMakeLists.txt`**：
   - 删除 `add_subdirectory(GPUParticles)`，更新注释移除 Mobile 1.1 fallback 与 GPUParticles 描述。
4. **`Plugins/RHI/CMakeLists.txt`**：
   - 删除 `Private/VulkanRenderPassCache.cpp`，更新注释说明硬件基线为 Vulkan 1.3（Desktop / HighEnd）。

---

### 3.2 `Plugins/RHI/` — 彻底移除 Vulkan 1.1 Mobile 降级路径（基线统一到 Vulkan 1.3 Core）

**目标**：引擎 RHI 基线统一为 **Vulkan 1.3 Core（Dynamic Rendering + Synchronization2）**，`ERHIFeatureLevel` 只保留 `Desktop` 与 `HighEnd`（移除 `Mobile`）。

1. **`Plugins/RHI/Public/RHI/IRHI.h`**：
   - `ERHIFeatureLevel` 移除 `Mobile`，保留：
     ```cpp
     enum class ERHIFeatureLevel : std::uint8_t
     {
         Desktop = 0, ///< Vulkan 1.3 Core: Dynamic Rendering + Synchronization2 + MDI + DrawIndirectCount
         HighEnd = 1, ///< Vulkan 1.3 Core + Bindless (descriptor_indexing) + BDA (+ optional RT/MeshShader)
     };
     ```
   - `ToString(ERHIFeatureLevel)` 移除 `Mobile` 分支。
   - `FRHICapabilities::FeatureLevel` 默认值改为 `ERHIFeatureLevel::Desktop`。
   - 更新注释：移除“Mobile 1.1 no-op stub”、“VkRenderPass cache”、“legacy vkCmdPipelineBarrier”等过时表述。
2. **`Plugins/RHI/Private/VulkanContext.h` & `VulkanContext.cpp`**：
   - `HardwareLevel` 默认值改为 `ERHIFeatureLevel::Desktop`，`ApiVersion` 固定 `VK_API_VERSION_1_3`；
   - `CreateProbeInstance` 要求 loader 至少 `VK_API_VERSION_1_3`；
   - `QueryDeviceSupport` 要求设备支持 `apiVersion >= VK_API_VERSION_1_3` 且 `dynamicRendering == VK_TRUE && synchronization2 == VK_TRUE`（否则在 `ProbeHardware` / `PickPhysicalDevice` 中跳过该设备并报错）；
   - `CreateLogicalDevice` 无条件启用 `Features13.dynamicRendering = VK_TRUE`、`Features13.synchronization2 = VK_TRUE`，并按硬件能力启用 `multiDrawIndirect`、`drawIndirectFirstInstance`、`drawIndirectCount`；在 `HighEnd` 启用 `descriptorIndexing` / `bufferDeviceAddress`；
   - `FillCapabilities` 中 `Caps.bDynamicRendering = true; Caps.bSynchronization2 = true;`，彻底删除所有 `EffectiveLevel == ERHIFeatureLevel::Mobile` 判断。
3. **`Plugins/RHI/Private/VulkanTypes.h`**：
   - 删除 `FVulkanStateMapping` / `FVulkanBufferStateMapping` 中的 `LegacyStage`、`LegacyAccess` 字段；
   - `RecordImageBarrier` 与 `RecordBufferBarrier` 始终使用 Vulkan 1.3 Synchronization2（`vkCmdPipelineBarrier2`），可简化掉 `bool bUseSync2` 参数（同步更新所有调用点，主要在 `VulkanCommandList.cpp`、`VulkanResources.cpp`、`VulkanSwapchain.cpp`）。
4. **`Plugins/RHI/Private/VulkanResources.h` & `VulkanResources.cpp`**：
   - 删除 `FVulkanRenderPassCache* RenderPassCache` 成员、`Initialize` 参数与 `InvalidateImageView` 调用；
   - `CreateGraphicsPipeline` 删除 `else` 的 `CompatibleRenderPass` 分支，始终走 `VkPipelineRenderingCreateInfo`（Dynamic Rendering）。
5. **`Plugins/RHI/Private/VulkanCommandList.h` & `VulkanCommandList.cpp`**：
   - 删除 `FVulkanRenderPassCache` 引用与成员；
   - `BeginRendering` / `EndRendering` 删除 `else` 的 `VkRenderPass`/`VkFramebuffer` 分支，始终走 `vkCmdBeginRendering` / `vkCmdEndRendering`；
   - 删除 `DispatchIndirect`、`FillBuffer`、`DrawIndexedIndirect`、`DrawIndexedIndirectCount` 中的 `if (Context.Capabilities().FeatureLevel == ERHIFeatureLevel::Mobile) return;` 空操作拦截。
6. **`Plugins/RHI/Private/VulkanRHIModule.cpp`**：
   - 删除 `VulkanRenderPassCache.h` 包含与 `RenderPassCache` 成员；
   - `ParseFeatureLevel` 移除 `"Mobile"`（仅认 `"Desktop"` / `"HighEnd"`，默认 `"HighEnd"`）；更新 `r.RHI.MaxFeatureLevel` CVar 描述为 `"Highest allowed RHI feature level: Desktop | HighEnd."`；
   - `RegisterBindlessTexture` / `UnregisterBindlessTexture` 删除 `FeatureLevel == ERHIFeatureLevel::Mobile` 判断（仅检查 `bInitialized && Context.Capabilities().bBindless`）。

---

### 3.3 `Plugins/GameEngine/PCG/PCGScatter/` — 解耦 `PCGGeom`，转为通用几何烘焙接口

- **`Plugins/GameEngine/PCG/PCGScatter/CMakeLists.txt`**：
  - 从 `INTERFACE_DEPS` 移除 `PCGGeom.Interfaces`（`PCGScatter` 零依赖 `PCGGeom`）。
- **`Plugins/GameEngine/PCG/PCGScatter/Public/PCGScatter/IPCGScatter.h`**：
  - 移除 `#include <PCGGeom/IPCGGeom.h>`；
  - 在 `IPCGScatter.h` 内直接定义轻量纯值网格输入结构 `FScatterSourceMesh`（完全兼容原来的字段：`Positions`, `Normals`, `Tangents`, `UV0`, `Colors`, `Indices` + `IsValid()`，零外部依赖，既可由外部 Assimp 导入的 `FStaticMeshAsset` 填充，也可由任意程序化网格填充）；
  - 将 `FPCGBakeRequest::SourceMesh` 类型改为 `FScatterSourceMesh`；
  - 将 `EPCGScatterArchetypeType` 的注释清理，不再绑定不存在的 `PCGGeom::MakeTree` 名称。
- **`Plugins/GameEngine/PCG/PCGScatter/Private/AssetBakery.h`**（及 `PCGScatterModule.cpp`）：
  - 将 `FPCGMeshData` 替换为 `FScatterSourceMesh`，其余烘焙逻辑（`NanoMesh` Cluster-LOD DAG + `VoxelSDF` MeshSDF → `.masset` 写 VFS）100% 保留。

---

### 3.4 `Plugins/GameEngine/WorldFX/Foliage/` — 清除 Mobile 1.1 CPU 假渲染降级分支

- **`Plugins/GameEngine/WorldFX/Foliage/Public/Foliage/IFoliage.h`**：
  - 保留 CPU 参考算法函数（`PlanLayers`, `PlaceBladesCpu`, `FoliageEvaluateBladePlacementCpu`, `FoliageStepInteractionFieldCpu` 等纯数学验证函数，供 `MahoSandbox` 离线单测断言物理/数学性质！）；
  - 清理注释中关于 Mobile 1.1 no-op stub 的描述；
  - `IsGpuGenerationActive()` 在 `IsGpuReady()` 后恒为 `true`（GPU Compute + `DrawIndexedIndirect` 是唯一真实渲染路径）。
- **`Plugins/GameEngine/WorldFX/Foliage/Private/FoliageModule.cpp`**：
  - `EnsureGpuResources` 中去掉 `bGpuGenerate = (Caps.FeatureLevel != ERHIFeatureLevel::Mobile);`，固定走 GPU Compute 生成 + `GpuOnly` `BladeBuffer` + `DrawIndexedIndirect`（如果 `!Caps.bMultiDrawIndirect` 也可继续直接 `DrawIndexedIndirect(..., 1u)`，Vulkan Core 1.0 原生支持单次 indirect draw）；
  - 移除 `RecordGeneratePass` 与 `RecordFoliagePass` 中的 `!bGpuGenerate` CPU 回退绘制分支（`CpuDraws` 保持字段兼容或恒为 0）。

---

### 3.5 `Plugins/GPUDriven/` — 清理 Mobile 1.1 CPU 逐物体降级分支

- 检查 `Plugins/GPUDriven/Private/GPUDrivenModule.cpp`、`GPUDrivenInternal.h`、`GPUDrivenShaders.h`、`IGPUDriven.h`：
  - 清除注释里的 Mobile 1.1 描述；
  - 保留 `bIndirectSupported = Caps.bMultiDrawIndirect && Caps.bDrawIndirectCount`（桌面 Vulkan 1.3 上恒为 `true`），保留 `Desktop`（无 Bindless）与 `HighEnd`（Bindless）支持，移除已经变成死代码的 Mobile 1.1 CPU 逐物体 fallback 分支（确认 `Desktop` 与 `HighEnd` 都能正常通过 `RHIDemo` 与 `AgentHost`）。
  - **注意**：不要在这一步删改 `GPUDriven` 对外核心服务接口（`RegisterMesh`, `RegisterNanoMesh`, `SetInstances`, `SetView`, `bUseVisibilityBuffer`, `IGPUDrivenStageHook` 等），保证 `AgentHost` 与 `RHIDemo` 里的核心底座测试无缝编译通过。

---

### 3.6 `Samples/Sandbox/` — 删除被删插件的测试，保留全部纯底座与 6 大 WorldFX CPU 单测

- **`Samples/Sandbox/CMakeLists.txt`**：
  - 从 `add_dependencies` 和 `target_link_libraries` 移除：`PCGGeom`、`PCGTex2D`、`PCGAudio`、`GPUParticles` 及其 `.Interfaces`。
- **`Samples/Sandbox/Private/Main.cpp`**：
  - 移除 `#include <PCGGeom/IPCGGeom.h>`、`#include <PCGTex2D/IPCGTex2D.h>`、`#include <PCGAudio/IPCGAudio.h>`、`#include <GPUParticles/IGPUParticles.h>`；
  - 删除 `TestPCGGeomPlugin()`、`TestPCGTex2DAndAudioPlugins()`、`TestGPUParticlesPlugin()` 三个函数及其在 `main()` 中的调用；
  - 修改 `TestPCGScatterPlugin()`：
    - 移除对 `PCGGeom` 的安装与调用；
    - 用局部轻量辅助函数直接构造 1~2 个封闭几何体（如带 Normal/Tangent/UV0/Color 的细分球体或盒子，填充 `Maho::FScatterSourceMesh`），保留对 `PCGScatter` 蓝噪声散布、审计、以及 `BakePcgMeshToDisk`（NanoMesh + MeshSDF `.masset` 往返、确定性校验、非法输入拒收）的全部断言！
  - **保留**：其余全部底座、ECS、Asset、VFS、Reflect/Archive、Transaction/FileWatch、Script/Lua、Physics、NanoMesh、VirtualTexture、SpatialAccel、VoxelSDF、SurfaceCache、Atmosphere、PostProcess、Terrain、Water、Foliage、VolumetricCloud 单测。

---

### 3.7 `Samples/RHIDemo/` — 清理已删插件与巨无霸演示测试，瘦身为纯净 3A GPU 底座回归测试

- **`Samples/RHIDemo/CMakeLists.txt`**：
  - 从 `add_dependencies` 和 `target_link_libraries` 移除：`PCGMaterial`、`PCGGeom`、`PCGScatter`、`GPUParticles` 及其 `.Interfaces`。
- **`Samples/RHIDemo/Private/Main.cpp`**：
  - 移除 `#include <PCGMaterial/IPCGMaterial.h>`、`#include <PCGGeom/IPCGGeom.h>`、`#include <PCGScatter/IPCGScatter.h>`、`#include <GPUParticles/IGPUParticles.h>`；
  - 从 `Config.StartupModules` 移除 `"PCGMaterial"`, `"PCGGeom"`, `"PCGScatter"`, `"GPUParticles"`；
  - 删除以下已过时/已删模块的测试函数及其调用与相关 CLI 选项（`--dump-materials` / `--pcg-resolution`）：
    - `RunPCGMaterialBakeCheck`
    - `RunGPUParticlesTest`
    - `RunFantasyWorldPipelineTest`
  - 移除所有 `ERHIFeatureLevel::Mobile` 分支与 `KApiVersion11` 断言：
    - `ParseFeatureLevel` 仅支持 `desktop` / `highend`（默认 `highend`）；
    - `RunGpuDrivenPrimitivesTest` 移除 Mobile 1.1 no-op 分支；
    - `RunFoliageTest` 移除 Mobile CPU fallback 分支断言（恒断言 `Foliage->IsGpuGenerationActive()` 为 true）；
    - `RunGPUDrivenPoolTest` 及其他测试中的 Mobile 1.1 特判一并清理；
  - **保留**所有核心 3A GPU 底座与 6 大 WorldFX 单测：`RunComputeCeilingTest`、`RunMipmapAndBlendPipelineTest`、`RunStorageImageMipAndFormatTest`、`RunStep0PrimitivesTest`、`RunTexture3DAndCubeTest`、`RunGpuDrivenPrimitivesTest`、`RunGPUDrivenPoolTest`、`RunVirtualTextureTest`、`RunVoxelSdfTest`、`RunSurfaceCacheTest`、`RunAtmosphereTest`、`RunPostProcessTest`、`RunTerrainTest`、`RunWaterTest`、`RunFoliageTest`、`RunVolumetricCloudTest`。

---

### 3.8 `Samples/AgentHost/` & `Scripts/` — 移除 Mobile 1.1 与已删 Demo 回归条目

1. **`Samples/AgentHost/Private/Main.cpp`**：
   - `ParseFeatureLevel` 移除 `"mobile"` / `ERHIFeatureLevel::Mobile`（仅保留 `desktop` / `highend`，默认 `highend`）；
   - 更新注释，移除 Mobile 相关文字；
   - 保持 `--test-assets`、`--test-capture`、`--test-scene`、`--test-playmode`、`--test-mcp`、`--test-hotreload`、`--test-resize`、`--mcp-stdio`、`--mcp-port`、`--empty-scene` 全部功能完好。
2. **`Scripts/RunRegressionMatrix.ps1`**：
   - 删除所有 `mobile` 行（`agenthost_mobile_all_switches`, `agenthost_headless_mobile`, `s3d_mobile_30f`）；
   - 删除已删 Demo 行（`s3d_desk_30f`, `s3d_headless_30f`, `windowdemo_win32_10f`, `windowdemo_headless_10f`）；
   - 保留并覆盖完整洁净矩阵：
     - `agenthost_highend_all_switches`（`--feature-level=highend` + 全 switches）
     - `agenthost_desk_all_switches`（`--feature-level=desktop` + 全 switches）
     - `agenthost_headless_highend`（`--headless --feature-level=highend` + 全 switches）
     - `agenthost_noargs_30f` / `agenthost_noargs_headless_30f`
     - `rhidemo_highend_30f`（`--feature-level=highend --frames=30 --test-resize`）
     - `rhidemo_desk_30f`（`--feature-level=desktop --frames=30 --test-resize`）
     - `rhidemo_headless_highend_30f`（`--headless --feature-level=highend --frames=30 --test-resize`）
     - `sandbox_cli`（`MahoSandbox.exe`）
3. **`Scripts/DragResizeStress.ps1`**：
   - 将注释示例里的 `MahoScene3DDemo.exe` 替换为 `MahoAgentHost.exe`（若脚本默认路径引用了 `MahoScene3DDemo.exe` 也一并改为 `MahoAgentHost.exe`）。
4. **`.gitignore`**：
   - 检查是否忽略根目录 `build*.log`，若无则追加 `build*.log`。

---

## 四、本机验收与完成定义（DoD，执行器必须亲跑全部）

执行器完成清理与修改后，必须在 `<repo-root>` 亲跑以下命令并确认全部成功：

```powershell
# 1. 重新配置并全 5 矩阵构建（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug --parallel
cmake --build --preset runtime-release --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor
cmake --build --preset editor-debug --parallel
cmake --build --preset editor-release --parallel

# 2. 运行洁净基座 CPU 单测（Debug + Release + Shipping）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe

# 3. 运行洁净基座 3A GPU 底座回归（Debug + Release + Shipping，HighEnd + Desktop，0 Validation Error / 0 Warning）
.\build\runtime\bin\Debug\MahoRHIDemo.exe --headless --feature-level=highend --frames=10
.\build\runtime\bin\Debug\MahoRHIDemo.exe --headless --feature-level=desktop --frames=10
.\build\runtime\bin\Release\MahoRHIDemo.exe --headless --feature-level=highend --frames=10
.\build\runtime\bin\Shipping\MahoRHIDemo.exe --headless --feature-level=highend --frames=10

# 4. 运行 AgentHost 全开关自测与外部 MCP 冒烟测试
.\build\editor\bin\Release\MahoAgentHost.exe --headless --feature-level=highend --frames=220 --test-assets --test-capture --test-scene --test-playmode --test-mcp --test-hotreload --test-resize
powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\McpClientSmokeTest.ps1 -Config Release
```

**完成标准**：
- 上述全部编译 0 Error / 0 Warning；
- 所有测试进程退出码为 0、`failures=0`、`validationErrors=0`、`validationWarnings=0`；
- 全仓库源码（`Plugins/`、`Projects/`、`Samples/`）中不再残留 `ERHIFeatureLevel::Mobile`、`VulkanRenderPassCache`、`Projects/JimaoGame`、`Projects/FantasyWorld`、`PCGGeom`、`PCGMaterial`、`PCGTex2D`、`PCGAudio`、`GPUParticles`、`WindowDemo`、`Scene3DDemo` 引用；
- `Engine/` 下无任何改动；未执行 `git commit`。
