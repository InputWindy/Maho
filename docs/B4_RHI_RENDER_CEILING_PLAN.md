# Maho — 架构底座 B4 执行文档（RHI/Render 工业上限补完：可释放几何句柄池 + Compute/SSBO/StorageImage + GPU Timestamp 剖析）

> **目标**：补齐 `Plugins/RHI/` 与 `Plugins/Render/` 的最后 3 块工业级渲染底座能力（全在 Desktop 1.3 与 Mobile 1.1 双档同步实现且 0 Validation Error）：
> 1. **可释放几何池（`DestroyMeshGeometry` + 代次安全复用）**：解决之前 `Render::UploadMeshGeometry` 显存只能随 `Shutdown` 释放的唯一真泄漏，联动 `RenderKit::ReleaseAssetMirror` 让网格镜像在资产 `Unloading` 时**真正释放全部 Vertex/Index GPU 缓冲**！
> 2. **Compute Shader + Storage Buffer（SSBO）+ Storage Image + `Dispatch` + Buffer Readback**：让 RHI 和 Render 完整支持现代 GPU 计算管线（GPU 剔除、后处理、IBL 预滤波、粒子、Compute 蒙皮全部畅通无阻）；
> 3. **GPU Timestamp Query（每帧 RDG Pass 真实 GPU 毫秒耗时剖析）**：基于 Vulkan `VkQueryPool(TIMESTAMP)` 按 Ring Slot 异步读回（零 `vkDeviceWaitIdle` 卡顿），通过 `IRenderService::GetLastFrameGpuTimings` 输出每个 Pass 的真实 GPU 耗时！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**（与 `build/redline_b3_after.sha256` 逐文件校验 0 差异）；
2. **零 `vulkan.h` 泄露**：`Plugins/RHI/Public/RHI/IRHI.h` 和 `Plugins/Render/Public/Render/IRender.h` 绝对不含任何 Vulkan 头文件或类型；
3. **Desktop 1.3 + Mobile 1.1 双档严格同步**：
   - `ComputePipeline`、`StorageBuffer`、`StorageImage`、Compute 屏障（`BufferBarrier` / `General` 图像布局转换）与 `VkQueryPool(TIMESTAMP)` 必须在 **Desktop（Sync2 + DynamicRendering）** 与 **Mobile（Vulkan 1.1 legacy `vkCmdPipelineBarrier` + `VkRenderPass`）** 两档同时工作且 **0 Validation Error / 0 Validation Warning**！
4. **向后兼容 + 零跨插件 `.lib` 导入**：
   - `MeshId`（`uint32_t`）继续作为外部轻量槽索引（兼容 `EBuiltinMesh::Cube=0/Plane=1/Sphere=2` 与 ECS `FMeshRenderComponent::MeshId`），同时在 `Render` 内部用代次安全槽位池管理，并新增 `DestroyMeshGeometry(std::uint32_t MeshId)` 与 `GetLiveMeshGeometryCount()`；
   - `dumpbin /DEPENDENTS` 核查 `RHI.dll`、`Render.dll`、`RenderKit.dll` 零非法依赖；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要修改的文件清单

1. `Plugins/RHI/Public/RHI/IRHI.h`：
   - `ERHITextureUsage` 追加 `Storage = 1u << 5`；
   - `ERHITextureState` 追加 `StorageWrite`（对应 `VK_IMAGE_LAYOUT_GENERAL` + Compute/Shader 读写同步）；
   - 新增 `ERHIBufferState { Undefined, TransferDst, TransferSrc, ShaderRead, StorageReadWrite, VertexInput, IndexInput, UniformRead }`；
   - 新增 `FRHIComputePipelineDesc { std::span<const std::uint32_t> ComputeSpirv; std::uint32_t PushConstantBytes = 0; std::uint32_t UniformBindingCount = 0; std::uint32_t SampledTextureBindingCount = 0; std::uint32_t StorageBufferBindingCount = 0; std::uint32_t StorageImageBindingCount = 0; std::string_view DebugName; }`；
   - 新增 `FRHIComputePipelineHandle`（8 字节代次句柄，或复用 `FRHIPipelineHandle` 并标注 `bCompute` —— **推荐独立类型 `FRHIComputePipelineHandle`**，编译期杜绝把 Compute 管线误绑到 Graphics！）；
   - Set 0 固定槽位约定（清晰无冲突、零反射复杂度、全档统一）：
     - `binding 0..3`：`UniformBuffer`（`KMaxUniformBindings = 4`）
     - `binding 4..7`：`CombinedImageSampler`（`KMaxSampledTextureBindings = 4`）
     - `binding 8..11`：`StorageBuffer`（`KMaxStorageBufferBindings = 4`）
     - `binding 12..15`：`StorageImage`（`KMaxStorageImageBindings = 4`）
   - `IRHICommandList` 新增：
     - `BindComputePipeline(FRHIComputePipelineHandle Pipeline)`
     - `BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0, std::uint64_t Range = 0)`
     - `BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture)`
     - `PushComputeConstants(FRHIComputePipelineHandle Pipeline, std::uint32_t Offset, std::uint32_t SizeBytes, const void* Data)`
     - `Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY = 1, std::uint32_t GroupCountZ = 1)`
     - `BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState, ERHIBufferState NewState)`
     - `CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst, std::uint64_t SizeBytes, std::uint64_t SrcOffset = 0, std::uint64_t DstOffset = 0)`
     - `WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe)`（将时间戳写入当前 Slot 的 `VkQueryPool`！）
   - `IRHI` 新增：
     - `CreateComputePipeline(const FRHIComputePipelineDesc& Desc) -> FRHIComputePipelineHandle`
     - `DestroyComputePipeline(FRHIComputePipelineHandle Pipeline)`
     - `ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData, std::uint64_t SrcOffset = 0) -> bool`（用于 `GpuToCpu` 读回缓冲，供 Compute 验证与未来 GPU 回读）
     - `GetTimestampPeriodNs() const noexcept -> double`（来自 `VkPhysicalDeviceLimits::timestampPeriod`）
     - `GetMaxTimestampQueriesPerSlot() const noexcept -> std::uint32_t`（例如 `64`，支持每帧最多 32 个 Pass 的 Start+End！）
     - `ReadFrameTimestamps(std::size_t Slot, std::span<std::uint64_t> OutTicks) const -> std::uint32_t`（在 `BeginFrameSlot(Slot)` 等完该 Slot Fence 后读回上一轮该 Slot 的真实 GPU ticks，零额外 GPU stall！）
2. `Plugins/RHI/Private/{VulkanTypes.h,VulkanContext.cpp,VulkanResources.h,VulkanResources.cpp,VulkanCommandList.h,VulkanCommandList.cpp,VulkanRHIModule.cpp}`：
   - Set 0 DescriptorSetLayoutCache 支持 4 维计数按需动态缓存（`unordered_map<uint64_t, VkDescriptorSetLayout>` 替代原 5×5 固定数组，支持任意 `(U, S, SB, SI)` 组合且零浪费！）；
   - `VulkanCommandList` 描述符池补充 `VK_DESCRIPTOR_TYPE_STORAGE_BUFFER` 与 `VK_DESCRIPTOR_TYPE_STORAGE_IMAGE` 配额；实现 `BindComputePipeline`、`FlushPendingComputeDescriptors`、`Dispatch`、`BufferBarrier`、`CopyBuffer`、`WriteTimestamp`；
   - `VulkanRHIModule` 按 `FramesInFlight` 创建每 Slot 一套 `VkQueryPool(VK_QUERY_TYPE_TIMESTAMP, KMaxTimestampQueriesPerSlot)`；在 `BeginFrameSlot(Slot)` 等待 Fence 后先 `vkGetQueryPoolResults` 把该 Slot 上一帧的 ticks 快照到 CPU 数组，再用 `vkResetQueryPool`（Vulkan 1.2+ 可直接 host reset，为兼容 **Mobile Vulkan 1.1**，在每帧提交首条重置命令或记录在第一个命令列表开头 `vkCmdResetQueryPool`！**强烈注意：Mobile 1.1 没有 `hostQueryReset` 特性，因此必须在 CommandBuffer 里用 `vkCmdResetQueryPool` 复位当前 Slot 的 QueryPool，避免 Mobile 1.1 出现 VUID 校验错误！**）；
   - **同时兼容图形管线访问 SSBO**：`BindStorageBuffer` 在 Graphics 和 Compute 两种管线均可用。
3. `Plugins/Render/Public/Render/IRender.h` & `Private/{ShaderCompiler.h,ShaderCompiler.cpp,RDGBuilder.h,RDGBuilder.cpp,RenderModule.cpp}`：
   - **ShaderCompiler**：新增 `EShaderStageType { Vertex, Fragment, Compute }` 及 `CompileGlslStageToSpirv(Source, EShaderStageType, OutSpirv)`（保留原 `CompileGlslToSpirv` 兼容调用）；
   - **Compute PSO 缓存**：`IRenderService::GetOrCreateComputePipeline(const FRHIComputePipelineDesc& Desc) -> FRHIComputePipelineHandle`（按内容哈希缓存、`Shutdown` 统一回收）；
   - **可释放多流几何池**：
     - `IRenderService::DestroyMeshGeometry(std::uint32_t MeshId) -> bool`（销毁该槽位的全部 Vertex Stream Buffer 与 Index Buffer，标为空槽加入 `FreeMeshIds` 复用队列，再次 `GetMeshGeometry(MeshId)` 返回空无效结构体！）；
     - `[[nodiscard]] virtual std::size_t GetLiveMeshGeometryCount() const noexcept = 0;`
   - **RDG GPU Timestamp 自动采集**：
     - 新增 `struct FRDGPassGpuTiming { std::string PassName; double DurationMs = 0.0; };`；
     - `IRenderService::GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const`；
     - `RDGBuilder` 为每个 Pass 分配一对 `(StartQuery = 2*PassIdx, EndQuery = 2*PassIdx + 1)`，在每个 Pass 命令列表开头（`Begin()` 后、`TransitionTexture` 前）写 `WriteTimestamp(Start, false)`，在 `End()` 前写 `WriteTimestamp(End, true)`；并且在该帧第 1 个 Pass（或专门的轻量 `Render.ResetQueriesPass` 依赖于 `Admission` 且先于所有其他 Pass！）执行 `ResetQueryPool`；在下一轮复用同一 `Slot` 时通过 `RHI->ReadFrameTimestamps(Slot, ...)` 计算 `(End - Start) * TimestampPeriodNs / 1e6` 发布为 `LastFrameGpuTimings`！
4. `Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp`：
   - `ReleaseAssetMirror(Handle)` 遇到网格镜像时，现在**真正调用 `Render->DestroyMeshGeometry(MeshId)` 释放显存缓冲**（彻底消灭 Step 4.4 遗留的网格显存不可回收限制！）；
   - 保护内置网格 `0/1/2` 永不被 `ReleaseAssetMirror` 误删。
5. **测试与真机验收**：
   - `Samples/RHIDemo/Private/Main.cpp` 新增真实 **Compute Shader + SSBO + StorageImage + GPU Timestamp** 端到端测试（Desktop 1.3 & Mobile 1.1 双档真机运行！）：
     - 编译一段真实 GLSL `#version 450` Compute Shader（`layout(local_size_x = 64)`，读取输入 SSBO + PushConstants 乘数、写出输出 SSBO `Out[i] = In[i] * Scale + Offset` 并写入一张 `StorageImage`）；
     - 走 `CreateComputePipeline` → `BindComputePipeline` → `BindStorageBuffer` → `BindStorageTexture` → `Dispatch` → `BufferBarrier` → `CopyBuffer` 到 `GpuToCpu` 读回缓冲 → `WaitIdle()` → `ReadbackBuffer` 逐项精确断言 256 个浮点数 100% 与 CPU 期望值一致！
   - `Samples/EditorApp/Private/Main.cpp`：
     - 验证 **`Render->GetLiveMeshGeometryCount()`** 在 `ReleaseLoadRequest` + `RenderKit->SyncAssetMirrors()` 之后**真实下降**（网格显存真正被回收，不再只是丢映射！）；
     - 验证跑满多帧后 `Render->GetLastFrameGpuTimings(Timings)` 返回非空 Pass 列表，包含 `MeshFeature.DrawMeshes` / `UIFeature.DrawUI` 且所有 `DurationMs >= 0.0`（且总 GPU 时间有限、非 NaN）！
6. 更新 `docs/M5_FOUNDATION_HANDOFF.md`（追加 B4 交付章节）与 `README.md`。

---

## 2. 验收清单（全部本机实测）

1. **Desktop 1.3 + Mobile 1.1 双档实测（0 Validation Error / 0 Validation Warning！）**：
   - `MahoRHIDemo`（Desktop Win32 + Mobile Win32 + Headless）：Compute Shader SSBO 计算读回 256 个 float 逐位精确通过 + StorageImage 写入 0 Validation Error；
   - `MahoEditorApp`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless 全开关）：网格镜像随 `Unloading` 事件真正调用 `DestroyMeshGeometry` 递减 `GetLiveMeshGeometryCount()` + `GetLastFrameGpuTimings` 真实返回各 Pass GPU 毫秒耗时；
   - `MahoScene3DDemo`（Desktop / Mobile / Shipping）、`MahoSandbox`（×5）、`MahoWindowDemo`、`Scripts/DragResizeStress.ps1` 全部 PASS；
2. **全 5 矩阵编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **红线与 PE 审计**：
   - `Engine/Core/` 与 `Engine/Runtime/` 45 文件 SHA256 与 `build/redline_b3_after.sha256` 0 差异；
   - `Plugins/RHI/Public/` 与 `Plugins/Render/Public/` 零 `vulkan.h` / 零 `Kind`；
   - `dumpbin /DEPENDENTS`：`RHI.dll` 仅 `vulkan-1 + MahoCore + CRT + KERNEL32`，`Render.dll` / `RenderKit.dll` 仅 `MahoCore + CRT + KERNEL32`；
   - `build/runtime/bin` 零 `*Editor*` / `*Assimp*`。
