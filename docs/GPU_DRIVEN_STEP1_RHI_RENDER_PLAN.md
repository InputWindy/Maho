# Maho — GPU-Driven Step 1 执行计划（RHI Indirect / Bindless + Render RDG Buffer）

> **仓库根目录**：`<repo-root>`  
> **目标**：为后续独立引擎插件 `Plugins/GPUDriven`（SoA MegaGeometryPool + GPUScene + HZB 2-Pass Compute 剔除 + MDI）补齐底层纯机制原语。  
> **快速开发期验收矩阵**：本阶段仅构建并验收 **`runtime-release`**（保留 `MAHO_DO_CHECK` 与 Vulkan Validation 层，0 Error / 0 Warning）；待整个 GPU-Driven 大阶段收官时再统一跑全 5 矩阵。

---

## 一、架构红线（严禁违反）

1. **严格分层**：`Engine/Core/` 与 `Engine/Runtime/` **0 行改动**。
2. **零业务泄漏**：`Plugins/RHI` 与 `Plugins/Render` 只能是纯机制——绝不出现 `MegaGeometryPool`、`GPUScene`、`HZB`、`Meshlet`、`Cull` 等上层概念（那些属于后续独立的 `Plugins/GPUDriven` 插件）。
3. **零三方头泄漏**：`Plugins/RHI/Public/RHI/IRHI.h` 与 `Plugins/Render/Public/Render/IRender.h` 严禁出现 `vulkan/vulkan.h`、`Windows.h` 或 `shaderc`。
4. **Mobile 1.1 策略**：接口统一补齐，Mobile 1.1 分支在实现里保留安全空实现（no-op / 返回 `KInvalidBindlessIndex`），确保 0 崩溃、0 Validation Error。
5. **命名规范**：所有分类枚举/字段使用 `Type`，禁止使用 `Kind`。
6. **编译质量**：MSVC `/W4 /permissive-` 下 **0 Error / 0 Warning**；注意任何仅用于 `MAHO_LOG_*` 的参数（如 `Name`）需显式 `(void)Name;`，保证后续 Shipping 构建也零警告。
7. **头文件依赖注意**：本仓库生成的 VS 工程不会自动追踪跨模块头文件改动；修改 `IRHI.h` / `IRender.h` 后，请对 `Plugins/RHI`、`Plugins/Render`、`Samples/RHIDemo` 下的 `.cpp` 刷新时间戳后再执行 `cmake --build --preset runtime-release --parallel`。

---

## 二、当前已就位的部分（请先 read 核对，勿重复造轮子）

架构师已预先完成以下文件的接口与主体骨架，请先读取确认无遗漏/无 bug：

- `Plugins/RHI/Public/RHI/IRHI.h`：已新增 `bMultiDrawIndirect` / `bDrawIndirectCount` / `MaxBindlessTextures`、`KInvalidBindlessIndex` / `KMaxBindlessTextures(4096)`、`ERHIBufferUsage::Indirect`、`ERHIBufferState::IndirectRead`、`bUseBindlessSet1`（Graphics + Compute）、`FRHIDrawIndexedIndirectCommand` / `FRHIDispatchIndirectCommand`、`DrawIndexedIndirect` / `DrawIndexedIndirectCount` / `DispatchIndirect` / `FillBuffer`、`RegisterBindlessTexture` / `UnregisterBindlessTexture`。
- `Plugins/RHI/Private/VulkanTypes.h` / `VulkanContext.h/.cpp` / `VulkanResources.h/.cpp` / `VulkanCommandList.h/.cpp` / `VulkanRHIModule.cpp`：已接入上述 RHI 能力的 Desktop/HighEnd 实现与 Mobile 1.1 空实现。
  - **请务必重点审查并修复潜在细节**：
    1. `FVulkanCommandList::FillBuffer` / `DrawIndexedIndirect` / `DrawIndexedIndirectCount` / `DispatchIndirect` 的边界检查与 Validation 合法性（例如 `vkCmdFillBuffer` 要求 `Offset` 和 `SizeBytes` 4 字节对齐，`DrawIndexedIndirectCount` 在 `MaxDrawCount` 校验，Bindless `UpdateAfterBind` 标志是否完整）。
    2. `FVulkanContext::CreateLogicalDevice` 开启 `descriptorBindingSampledImageUpdateAfterBind` / `descriptorBindingPartiallyBound` / `runtimeDescriptorArray` / `shaderSampledImageArrayNonUniformIndexing` / `drawIndirectCount` / `multiDrawIndirect` / `drawIndirectFirstInstance` 在真机 Vulkan Validation 层下是否为 0 Error / 0 Warning。
    3. `FVulkanResourceManager::UnregisterBindlessTexture`：注意避免正在飞行中的帧引用已被立刻复用的槽位（可先简单回收或确认释放时序，同时确保 `Shutdown` 无泄漏）。
- `Plugins/Render/Public/Render/IRender.h`：已声明 `FRDGBufferHandle`、`FRDGPassContext::ResolveBuffer` / `GetRHIBuffer`、`IRDGPassBuilder::ReadBuffer` / `WriteBuffer`、`IRDGBuilder::CreateTransientBuffer` / `ImportExternalBuffer` / `GetBufferSize`。

---

## 三、本次必须完成的实现任务

### 任务 1：补齐 `Plugins/Render` 的 RDG Buffer 跟踪与 PSO 缓存字段

1. **`Plugins/Render/Private/RDGBuilder.h` & `RDGBuilder.cpp`**：
   - 增加每槽位固定大小的 Buffer 账本数组（与 Texture 同样采用 address-stable 固定 `std::array`，严禁 `std::vector` 扩容导致 `FMemoryAccessLedger` 悬垂指针）：
     - `KMaxRDGTransientBuffersPerSlot = 32`
     - `KMaxRDGExternalBuffersPerSlot  = 32`
     - `KMaxRDGBuffersPerSlot = KMaxRDGTransientBuffersPerSlot + KMaxRDGExternalBuffersPerSlot`
     - `KMaxRDGBufferBarriersPerPass = 24`
   - 新增 `FRDGSlotBuffer`（含 `std::uint8_t LedgerToken`、`FRHIBufferHandle RHIHandle`、`FRHIBufferDesc Desc`、`std::uint32_t Generation`、`ERHIBufferState TrackedState`、`bool bExternal`、`bool bActive`）与 `FRDGBufferBarrier` / `FRDGPassBufferBarrierList`。
   - `FRDGBuilder::Initialize` / `Shutdown` / `BeginFrame` 正确管理 transient buffer 生命周期（`Shutdown` 释放 transient buffer，绝不释放 external buffer；`BeginFrame` 递增 generation 并重置 `bActive` / `TrackedState`）。
   - 实现：
     - `CreateTransientBuffer(const FRHIBufferDesc& Desc)`：按 `(SizeBytes, Usage, Memory)` 精确匹配复用旧 slot（`DebugName` 忽略），无匹配则销毁旧的并创建新的。
     - `ImportExternalBuffer(std::string_view Name, FRHIBufferHandle Buffer, const FRHIBufferDesc& Desc, ERHIBufferState InitialState)`：同帧重复导入同一 `FRHIBufferHandle` 幂等返回同一 handle；`(void)Name;` 防 Shipping 警告。
     - `GetBufferSize(FRDGBufferHandle Handle)`。
     - `FPassSetup::ReadBuffer` / `WriteBuffer`：
       - 通过 `TaskBuilderRef.Read(Buffer->LedgerToken)` / `TaskBuilderRef.Write(Buffer->LedgerToken)` 注册主机账本依赖；
       - 推导 `TrackedState -> DesiredState` 的 `FRDGBufferBarrier`；
       - **关键细节**：对于 `StorageReadWrite -> StorageReadWrite`（两个 Compute Pass 连续写/读同一 SSBO，或 FillBuffer 后接 StorageReadWrite），即使 `OldState == NewState == StorageReadWrite`，也**必须**发射一条 `BufferBarrier(StorageReadWrite -> StorageReadWrite)`（UAV 内存屏障，否则写后读数据竞争！）；其他纯只读同态（如 `ShaderRead -> ShaderRead`、`IndirectRead -> IndirectRead`）不发多余屏障。
     - `AddPass` 的 execute lambda 在 `TransitionTexture` 循环旁同步回放所有 `BufferBarriers`（调用 `CommandList->BufferBarrier(...)`），并把 `&FRDGBuilder::ResolveBuffer` 填入 `FRDGPassContext`。

2. **`Plugins/Render/Private/RenderModule.cpp`**：
   - `FPipelineCacheEntry`、`HashPipelineDesc`、`GetOrCreateGraphicsPipeline`：把 `bUseBindlessSet1` 纳入哈希与相等比较！
   - `FComputePipelineCacheEntry`、`HashComputePipelineDesc`、`GetOrCreateComputePipeline`：同样把 `bUseBindlessSet1` 纳入哈希与相等比较！
   - `ShaderCompiler.cpp`：确认 `CompileGlslStageToSpirv` 能正常编译含 `#extension GL_EXT_nonuniform_qualifier : enable` 与 `layout(set = 1, binding = 0) uniform sampler2D uBindlessTextures[];` 的着色器（若 `shaderc_env_version_vulkan_1_1` 报错，仅对含 `GL_EXT_nonuniform_qualifier` 或统一升级到安全兼容的 SPIR-V 目标，确保不影响 Mobile/Desktop 既有着色器）。

### 任务 2：审查并修复 `Plugins/RHI` 编译与校验问题

- 检查 `Plugins/RHI/Private/*` 所有改动是否干净通过 MSVC `/W4` 编译，且在 Vulkan Validation 层开启下 **0 Error / 0 Warning**。
- 检查 `Samples/RHIDemo/Private/Main.cpp` 中现有断言是否与新能力位一致（不要破坏既有测试）。

### 任务 3：在 `Samples/RHIDemo` 中新增 GPU-Driven Step 1 实机端到端测试

在 `Samples/RHIDemo/Private/Main.cpp` 中新增独立测试函数 `RunGpuDrivenPrimitivesTest(Maho::IRHI& RHI, Maho::IRenderService& Render, FTaskSystem& Tasks, FCheckTracker& Checks)`（仅在 `Caps.FeatureLevel >= ERHIFeatureLevel::Desktop` 时执行完整 GPU-Driven 断言；在 `Mobile` 下只验证接口调用为安全 no-op 不崩溃）：

必须真实上 GPU 跑通并验证以下 4 项闭环：
1. **`FillBuffer` + `DispatchIndirect` + RDG Buffer 自动屏障**：
   - 在 `Render.BuildFrame` 的 RDG 中注册/执行多 Pass 链（或通过 `IRDGBuilder`）：
     - Pass 1：`FillBuffer` 把一个 `Indirect | Storage | TransferDst` 的 `Count/Args` Buffer 清零/写入 `{ GroupX = 4, GroupY = 1, GroupZ = 1 }`；
     - Pass 2（Compute）：读该 `DispatchIndirect` 参数（RDG `ReadBuffer(..., IndirectRead)` 自动插入 `TransferDst -> IndirectRead` 屏障）执行 `DispatchIndirect`，把 256 个 `uint32` 写入输出 SSBO；
     - 回读输出 SSBO，逐元素断言 256 个值 100% 精确匹配。
2. **`DrawIndexedIndirect` + `DrawIndexedIndirectCount`**：
   - 创建一个含 2 个三角形（6 索引）的几何缓冲，一个 `Indirect | Storage | TransferDst` 参数缓冲（含 2 条 `FRHIDrawIndexedIndirectCommand`），一个 4 字节 `CountBuffer`（写入 `uint32_t = 2`）；
   - 通过 Compute 或 Upload 准备好参数后，在一个渲染 Pass 中调用一次 `DrawIndexedIndirectCount`（`MaxDrawCount = 2`）画到离屏 `RGBA8` 目标；
   - `ReadbackTexture` 验证目标中有预期的非黑像素。
3. **Set 1 Bindless 纹理堆（当 `Caps.bBindless == true`）**：
   - 创建 2 张纯色 4×4 纹理（如纯红与纯绿），通过 `RHI.RegisterBindlessTexture` 注册到 Set 1，拿到两个不同的 `uint32_t` 索引 `IdxRed` / `IdxGreen`；
   - 创建一个 `bUseBindlessSet1 = true` 的 Graphics（或 Compute）管线，Shader 声明：
     ```glsl
     #extension GL_EXT_nonuniform_qualifier : enable
     layout(set = 1, binding = 0) uniform sampler2D uBindlessTextures[];
     ```
     通过 PushConstants 传入 `IdxRed` 和 `IdxGreen`，采样两张纹理并混合/写入结果；
   - 回读验证像素精确等于红/绿采样值；
   - 测试 `UnregisterBindlessTexture` 后槽位复用（重新注册返回有效索引且不泄漏）。
4. **RDG `CreateTransientBuffer` 跨帧复用验证**：
   - 连续跑 2 帧以上，确认同一描述符的 transient buffer 复用不泄漏、无 Validation Error。

---

## 四、完成定义（DoD）与必跑验证命令

在仓库根目录 `<repo-root>` 下执行：

```powershell
# 1) 刷新改动涉及的下游 .cpp 时间戳（避免 VS 工程漏编头文件变更）
Get-ChildItem Plugins\RHI, Plugins\Render, Samples\RHIDemo -Recurse -Include *.cpp | ForEach-Object { $_.LastWriteTime = Get-Date }

# 2) 构建 runtime-release（必须 0 Error / 0 Warning）
cmake --build --preset runtime-release --parallel

# 3) 实跑 RHIDemo HighEnd 无头验证（Release 开启了 MAHO_DO_CHECK + Vulkan Validation，必须 0 failures / 0 validation errors / 0 warnings）
.\build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend

# 4) 快速回归 MahoSandbox（确保既有引擎机制 0 回归）
.\build\runtime\bin\Release\MahoSandbox.exe
```

通过标准：
- `runtime-release` 构建退出码 0，对改动模块 **0 Error / 0 Warning**；
- `MahoRHIDemo.exe --headless --frames=6 --feature-level=highend` 退出码 0，`failures=0`，`validationErrors=0`，`validationWarnings=0`；
- `MahoSandbox.exe` 退出码 0，`failures=0`；
- `git diff --stat Engine/` 为空（0 行改动）。
