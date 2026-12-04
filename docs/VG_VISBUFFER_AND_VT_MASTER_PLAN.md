# 总体架构执行单：Step 0 共用原语 + 独立插件 ① Visibility Buffer 虚拟几何 + 独立插件 ② VirtualTexture (SVT + RVT)

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `9b3803d`（NanoMesh `.masset` + DefaultGame NanoMesh+GPUDriven 已验收提交）

---

## 一、核心原则：严格独立功能模块（铁律）

1. **零 `Engine/` 修改**：严禁修改 `Engine/` 目录下任何文件。
2. **虚拟几何（VG）与虚拟纹理（VT）100% 互不感知**：
   - `Plugins/NanoMesh`、`Plugins/GPUDriven` **严禁** `#include <VirtualTexture/...>` 或链接 `VirtualTexture.Interfaces`；
   - `Plugins/VirtualTexture` **严禁** `#include <NanoMesh/...>` 或 `#include <GPUDriven/...>` 或链接它们的 `.Interfaces`；
   - 两边共同依赖的仅是引擎底层机制（`RHI.Interfaces` / `Render.Interfaces` / `VFS.Interfaces` / `Log.Interfaces` / `Math`）；
   - 所有插件 DLL（`RHI.dll` / `NanoMesh.dll` / `GPUDriven.dll` / `VirtualTexture.dll`）的 PE 导入表只能有 `MahoCore.dll + CRT + KERNEL32.dll`（`RHI.dll` 允许 `vulkan-1.dll`）。
3. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！必须全部使用 `edit` 或 `write` 工具。
4. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
5. **100% 向后兼容**：所有既有测试（`MahoSandbox` 2074+、`MahoRHIDemo` HighEnd 380+ / Mobile 305+、`MahoScene3DDemo`、`MahoAgentHost`）必须全部继续通过。
6. **不要执行 `git commit`**（留给架构师逐阶段验收后统一提交）。

---

## 二、阶段 ①：Step 0 底层共用原语（极小、零破坏性）

**允许改动的文件（严格限定）**：
- `Plugins/RHI/Public/RHI/IRHI.h`
- `Plugins/RHI/Private/VulkanTypes.h`
- `Plugins/RHI/Private/VulkanCommandList.h`
- `Plugins/RHI/Private/VulkanCommandList.cpp`
- `Plugins/RHI/Private/VulkanResources.cpp`
- `Samples/RHIDemo/Private/Main.cpp`（新增 Step 0 单元测试）

### 精确改动清单
1. **新增 2 个无符号整数纹理格式（`ERHIFormat`，严格追加到枚举末尾）**：
   - `R32_UInt`（4 B/px，`VK_FORMAT_R32_UINT`）：用于 **VT 页表纹理** & 压缩索引缓冲；
   - `R32G32_UInt`（8 B/px，`VK_FORMAT_R32G32_UINT`）：用于 **Nanite 终极形态 Visibility Buffer**（`r = PackedInstanceAndCluster`, `g = TriangleId` 或 `r = InstanceId + 1`, `g = PrimitiveId`）！
   - 同步更新：
     - `VulkanTypes.h`：`ToVkFormat` / `FromVkFormat`；
     - `VulkanResources.cpp`：`GetFormatBytesPerPixel`（`R32_UInt -> 4`, `R32G32_UInt -> 8`），**不要**把它们加入 `IsCapturableRgba8Format`（保持 RGBA8 捕获白名单纯净！）；
     - `VulkanCommandList.cpp`：`BeginRendering` 清除整数颜色附件时，对整数格式（`R32_UInt / R32G32_UInt`）将 `clearValue.color.uint32[0..3]` 写入（例如 `Attachment.ClearValue` 保持兼容，当 `Resolved.Format == R32_UInt || R32G32_UInt` 时用 `static_cast<std::uint32_t>(Attachment.ClearValue.R/G/B/A)` 填 `clearValue.color.uint32`，避免把 float bit-pattern 塞给 uint attachment 导致清出垃圾值！）；
     - `VulkanResources.cpp`：`CreateGraphicsPipeline` 中，对整数颜色格式（`IsIntegerColorFormat(Desc.ColorFormat)`）强制关闭 `ColorBlendAttachment.blendEnable = VK_FALSE`（Vulkan 规范禁止对整数附件开启混合，即使误传 blend flag 也保持合法）。
2. **新增命令录制级异步局部纹理上传 `IRHICommandList::CopyBufferToTexture`（非阻塞零 `WaitIdle` 的 VT / VG 局部更新核心！）**：
   - 在 `IRHICommandList` 新增虚函数：
     ```cpp
     /// @brief Records `vkCmdCopyBufferToImage` into the frame's command list (NON-BLOCKING, zero WaitIdle).
     /// @note Caller owns the barriers (`TransferDst` on `Dst`, `TransferSrc` on `Src` if GPU-written).
     ///       `Region.Extent == {0,0,0}` resolves to the full mip extent of `Region.MipLevel`.
     virtual void CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
         const FRHITextureCopyRegion& Region = {}, std::uint64_t SrcBufferOffset = 0) = 0;
     ```
   - 在 `FVulkanCommandList` 实现：
     - 检查 `bRecording && !bRendering`、校验 `Src` / `Dst` 句柄有效、`Region.MipLevel < Dst.MipLevels`、解析 `{0,0,0}` 默认完整 mip 尺寸、校验目标偏移+尺寸不越界、`SrcBufferOffset + CopyBytes <= Src.Size`；
     - 录制 `vkCmdCopyBufferToImage(CommandBuffer, Source.Buffer, Destination.Image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &Copy)`（不改变 `BlockingUploadCounter`！这是异步帧内录制，零 `vkDeviceWaitIdle`！）。
3. **验证既有非阻塞环形 `GpuToCpu` 读回与 `VFS::ReadFileRange`**：
   - 核实 `VulkanResources.cpp:990`：`ReadbackBuffer` 对 `ERHIMemoryUsage::GpuToCpu` 已经走持久映射 `vmaInvalidateAllocation + memcpy`（**完全不递增 `BlockingReadbackCounter`，零 `WaitIdle`！**）。
   - 核实 `VulkanResources.cpp:860`：`UploadBuffer` 对 `ERHIMemoryUsage::CpuToGpu` 已经走持久映射 `memcpy + vmaFlushAllocation`（**完全不递增 `BlockingUploadCounter`，零 `WaitIdle`！**）。
   - 核实 `VFS`：`IVirtualFileSystem::ReadFileRange` 已完整支持 Physical / Memory / Pak 后端！
4. **RHIDemo Step 0 单元测试（`S0_Step0`）**：
   - 创建 `R32G32_UInt` 纹理与 `R32_UInt` 纹理，用 `CpuToGpu` staging + `List.CopyBufferToTexture` 在 RDG Pass 内局部上传（校验 `BlockingUploadCounter` 增量为 **0**！）；
   - 在 Compute Shader 中读取该 `usampler2D`（或 `uimage2D`）写入 `GpuToCpu` 环形缓冲，等待该帧提交完成后用 `ReadbackBuffer` 读回（校验 `BlockingReadbackCounter` 增量为 **0**！）并断言读回的 `uint32` 值与局部上传内容逐字节一致；
   - 销毁临时资源，断言 `validationErrors == 0`、`0 leaked handles`。

---

## 三、阶段 ②：按路线 B 直奔 Nanite 终极形态 — Visibility Buffer + 虚拟几何分页流送

> 严格守住独立模块原则：完全不引用、不感知 `VirtualTexture`！

### 1. `Plugins/NanoMesh`：分页流送结构（Root Page + Streaming Pages）
**修改文件**：
- `Plugins/NanoMesh/Public/NanoMesh/INanoMesh.h`
- `Plugins/NanoMesh/Public/NanoMesh/NanoMeshCodec.h`
- `Plugins/NanoMesh/Private/NanoMeshBuilder.h`
- `Samples/Sandbox/Private/Main.cpp`

**精确设计**：
- 在 `INanoMesh.h` 新增纯值分页元数据（全部 `trivially_copyable`）：
  ```cpp
  /// @brief One self-contained streaming page of a Cluster-LOD DAG.
  ///
  /// Page 0 is ALWAYS the **Root Page** (coarsest top-level clusters, permanently resident in VRAM so an
  /// object NEVER pops in or leaves a hole). Pages `1..N-1` are **Streaming Pages** (progressively finer
  /// clusters packed by LOD descending -> spatial order), streamed on demand from disk / VFS byte ranges.
  struct FNanoMeshPageDesc
  {
      std::uint32_t PageIndex    = 0;
      std::uint32_t FirstCluster = 0;  ///< Offset into `FNanoMeshAsset::Clusters`
      std::uint32_t ClusterCount = 0;
      std::uint32_t FirstIndex   = 0;  ///< Offset into `FNanoMeshAsset::Indices`
      std::uint32_t IndexCount   = 0;
      std::uint32_t FirstVertex  = 0;  ///< Page-local vertex slice start in `Positions` (when packed) or global range
      std::uint32_t VertexCount  = 0;
      std::uint32_t MinLodLevel  = 0;
      std::uint32_t MaxLodLevel  = 0;
      std::uint32_t bIsRootPage  = 0;  ///< 1 for Page 0 (permanently resident), 0 for streaming pages
      std::uint64_t FileOffset   = 0;  ///< Byte offset of this page's payload inside a paged `.masset` (0 if in-memory)
      std::uint64_t ByteSize     = 0;  ///< Byte size of this page's payload
  };
  ```
- 在 `FNanoMeshAsset` 中追加 `std::vector<FNanoMeshPageDesc> Pages;` 与 `std::uint32_t RootPageCount = 0;`（`Clear()` 同步清空）。
- 在 `NanoMeshBuilder.h` 中：
  - 构建完 DAG 后，生成确定性的 `Pages` 分区表：
    - **Page 0（Root Page）**：包含最高粗级（`LodLevel == LodCount - 1`）的全部 Cluster（`bIsRootPage = 1`），保证单页极小、永远常驻；
    - **Streaming Pages（Page `1..M`）**：按从粗到细（`LodCount - 2` 下至 `0`）、每页上限 `MaxClustersPerPage`（默认 8 个 Cluster，或 `Options.MaxClustersPerPage`）切分成独立流送页（`bIsRootPage = 0`）；
    - 将 `Clusters` 与 `Indices` 按页顺序紧密重排（同步更新 `Group.FirstCluster` 或确保每页连续范围），使每一页的 `[FirstIndex, FirstIndex + IndexCount)` 是一段连续字节！
    - 校验不变量：所有 `Pages` 的 `ClusterCount` 之和 `== Clusters.size()`，`RootPageCount >= 1`，页内索引严格覆盖全部 Cluster 且零重叠。
- 在 `NanoMeshCodec.h` 中升级到 `KNanoMeshPayloadVersion = 2`（同步兼容 V1 或统一升 V2，更新 Sandbox 断言）：
  - 在文件头写出 `PageCount` 与 `Pages[]` 目录（含每页精确 `FileOffset / ByteSize`），支持：
    - `DecodePageDirectory(Bytes, OutPages)`：只读文件头即可拿到分页目录；
    - `DecodeSinglePage(PageBytes, OutPageIndices)`：配合 `VFS::ReadFileRange(Path, Page.FileOffset, Page.ByteSize, Bytes)` 实现**只读单页字节、不读全文件**！
- 在 `MahoSandbox` 中新增分页目录 + `VFS::ReadFileRange` 局部按页读取单测。

### 2. `Plugins/GPUDriven`：Visibility Buffer 终极形态 + 虚拟几何物理页池 & 非阻塞 Feedback 流送
**修改文件**：
- `Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h`
- `Plugins/GPUDriven/Public/GPUDriven/IGPUDrivenStage.h`
- `Plugins/GPUDriven/Private/GPUDrivenInternal.h`
- `Plugins/GPUDriven/Private/GPUDrivenShaders.h`
- `Plugins/GPUDriven/Private/GPUDrivenModule.cpp`
- `Samples/RHIDemo/Private/Main.cpp`（新增 `P3.5` Visibility Buffer + 虚拟几何流送验收）

**精确架构设计（两条硬核能力全部真落地）**：

#### A. Visibility Buffer 渲染模式（Nanite 终极形态，完全与传统 Forward 并存不破坏回归！）
1. **公开开关与模式（`IGPUDriven.h`）**：
   - 在 `FGPUDrivenViewDesc` 新增：
     ```cpp
     /// @brief `true` enables the Nanite-style Visibility Buffer pipeline for this view:
     ///   Pass 1 (`GPUDriven.VisBuffer`): rasterizes visible clusters into an `R32G32_UInt` Visibility
     ///     Buffer (`r = InstanceId + 1` where `0` = sky/empty, `g = (MeshRangeId << 16) | (PrimitiveId & 0xFFFF)`)
     ///     with hardware depth testing — ZERO material / texture / lighting work during rasterization!
     ///   Pass 2 (`GPUDriven.VisResolve`): full-screen Compute pass that reads the Visibility Buffer,
     ///     fetches the 3 triangle vertices from the MegaPool SSBOs (Position/Normal/UV0/Color), computes
     ///     exact perspective-correct barycentrics + analytical screen-space `dUV/dx, dUV/dy` via ray-plane
     ///     intersection, and shades each visible pixel ONCE (zero 2x2 quad overdraw!).
     ///   Note: `GPUDriven` still knows ZERO about `VirtualTexture` — the Visibility Buffer texture is
     ///   also exposed via `IGPUDrivenVisibilityAccess` so ANY external shading pass (including a project's
     ///   VT / Deferred / PBR pass) can consume it directly!
     bool bUseVisibilityBuffer = false;
     ```
   - 在 `IGPUDrivenStage.h` 新增纯接口 **`IGPUDrivenVisibilityAccess`**（通过 `GetGPUDrivenVisibilityAccess()` 匿名解析）：
     - `[[nodiscard]] virtual FRHITextureHandle GetVisibilityTexture(std::uint32_t ViewIndex = 0) const noexcept = 0;`（返回当前帧的 `R32G32_UInt` Visibility Buffer 句柄，供上层独立着色/VT 模块直接消费！）
     - `[[nodiscard]] virtual FRHIBufferHandle GetPoolPositionBuffer() const noexcept = 0;`
     - `[[nodiscard]] virtual FRHIBufferHandle GetPoolNormalBuffer() const noexcept = 0;`
     - `[[nodiscard]] virtual FRHIBufferHandle GetPoolUV0Buffer() const noexcept = 0;`
     - `[[nodiscard]] virtual FRHIBufferHandle GetPoolIndexBuffer() const noexcept = 0;`
     - `[[nodiscard]] virtual FRHIBufferHandle GetMeshRangeBuffer() const noexcept = 0;`
     - `[[nodiscard]] virtual FRHIBufferHandle GetInstanceBuffer(std::size_t Slot) const noexcept = 0;`
     - （看这多干净！任何未来的外部 `DeferredShading` / `VirtualTextureShading` 模块只要拿这几个只读 RHI 句柄，就能在不耦合 `GPUDriven` 内部实现的条件下做任意自定义 Visibility Shading！）
2. **Visibility Buffer 两步真 GPU 实现（HighEnd / Desktop）**：
   - **VisBuffer 纹理**：按需为 `bUseVisibilityBuffer == true` 的视图创建与 `Color` 同分辨率的 `ERHIFormat::R32G32_UInt` 纹理（`ColorAttachment | Sampled | Storage`，在 `ReleaseGpuResources` 销毁，零泄漏！）。
   - **Pass 1：`GPUDriven.VisBuffer`（Graphics MDI Pass）**：
     - 使用 `PositionOnly` 顶点流（8 B/顶点！）+ 极简 `KVisBufferVertexShader`（输出 `flat out uint vInstanceId; flat out uint vRangeId;`）+ 极简 `KVisBufferFragmentShader`（输出 `layout(location = 0) out uvec2 oVis = uvec2(vInstanceId + 1u, (vRangeId << 16u) | (uint(gl_PrimitiveID) & 0xFFFFu));`），清零值 `{0, 0}`；
     - 同样参与 Two-Phase HZB 遮挡剔除（Phase 1 Draw1 写 VisBuffer + Depth → HZB Build → Phase 2 Cull → Draw2 补画 VisBuffer + Depth！）。
   - **Pass 2：`GPUDriven.VisResolve`（Full-Screen Compute Pass）**：
     - 绑定：
       - UBO 0：Resolve View 块（`InvViewProj`、`ViewProj`、`LightDir`、`CameraPos`、`ScreenSize`、`InvScreenSize`）；
       - Storage Image 0（binding 16）：目标 `Color`（注意：`Color` 目标需支持 `Storage` 或改用**全屏三角形 Graphics Resolve Pass**！**架构师关键避坑**：`RenderKit` 的 `Scene3DColor` 或 `RHIDemo` 的 `GPUDrivenTestColor` 是 `ColorAttachment | Sampled | TransferSrc`，**不一定带 `Storage` usage 位**！因此 **Pass 2 必须实现为全屏三角形 Graphics Pass（`Draw(3, 1, 0, 0)`，无顶点缓冲，depth test off，读取 `usampler2D uVisBuffer` + SSBO 0..3，写出 `ColorAttachment`）**！这样无需改任何外部 RenderTarget 的 Usage 位，HighEnd / Desktop / Mobile 全通用，零 Validation Error！）；
     - **Bindless / SSBO 槽位精算（Set 0 最多 4 个 StorageBuffer 槽 12..15！）**：
       - Resolve FS 需要访问：Instances、MeshRanges、Materials、IndexBuffer + VertexStreams！一共超过 4 个 SSBO 怎么办？
       - **架构师关键设计（用 BDA 或 2 个压缩打包！本机 RHI 在 HighEnd 已原生支持 `GetBufferDeviceAddress` + `GL_EXT_buffer_reference`！）**：
         - HighEnd（`bBufferDeviceAddress == true`）：在 Resolve UBO 里传入 6 个 `uint64_t` BDA 指针（`InstancesAddr / RangesAddr / MaterialsAddr / IndicesAddr / PositionsAddr / NormalsAddr / UVsAddr / ColorsAddr`），**连 1 个 SSBO 槽都不占**，完美展示工业级 BDA Visibility Buffer！
         - 如何在 GLSL 编译时触发 Vulkan 1.2？`ShaderCompiler.cpp` 检测到 `GL_EXT_buffer_reference` 或 `GL_EXT_nonuniform_qualifier` 时会重试 Vulkan 1.2（请先 `read Plugins/Render/Private/ShaderCompiler.cpp` 确认关键字列表！如果没列 `GL_EXT_buffer_reference`，可以在 Resolve FS 开头加 `#extension GL_EXT_nonuniform_qualifier : enable`——它在 HighEnd 上本来就需要采 Bindless Albedo 贴图——即可 100% 触发 Vulkan 1.2 target，零改动 `Plugins/Render/`！）。
         - **在 Resolve FS 中**：
           1. `uvec2 Vis = texelFetch(uVisBuffer, ivec2(gl_FragCoord.xy), 0).rg;` 若 `Vis.x == 0u` 则 `discard;`（保留背景色！）；
           2. 解出 `InstId = Vis.x - 1u`、`RangeId = Vis.y >> 16u`、`TriId = Vis.y & 0xFFFFu`；
           3. 通过 BDA 读 `Inst`、`Range` 和三角形 3 个索引 `i0, i1, i2`（`Indices[Range.FirstIndex + TriId * 3 + k]`），加 `Range.VertexBase` 读 3 个量化顶点 `P0/P1/P2`（解码 `Min + UNORM16 * Extent`）、3 个法线 `N0/N1/N2`（八面体解码）、3 个 UV `UV0/UV1/UV2`；
           4. 将 3 个世界顶点投影到 Clip Space `C0/C1/C2`，用屏幕 NDC 坐标精确求出**透视校正重心坐标 `(b0, b1, b2)`** 以及解析屏幕空间偏导 **`dUV/dx, dUV/dy`**（`textureGrad(uAlbedo[nonuniformEXT(Mat.AlbedoSlot)], UV, dUVdx, dUVdy)`，彻底消除全屏 Resolve 下无 `dFdx` 导致的 Mip 失真！）；
           5. 计算与 Forward 完全一致的 Lambert + Material + Bindless Albedo + Tint，输出到 `ColorAttachment`！
         - **Mobile 1.1 / 无 BDA 设备回退**：若 `!bBufferDeviceAddress` 或 `!bIndirectSupported`，`bUseVisibilityBuffer` 自动优雅回退到既有 Forward 路径（不崩溃、不黑屏）。

#### B. 虚拟几何固定页池 + GPU 非阻塞 Feedback + LRU 按需流送（`GPUDriven`）
1. **固定预算物理页池 + 页状态表（`GPUDriven`）**：
   - 在 `IGPUDrivenService` 新增极简流送控制 API：
     - `virtual void SetGeometryPoolBudgetBytes(std::uint64_t MaxBytes) = 0;`（默认 64 MB；测试可压到极小预算如 64 KB 逼出真实 LRU 淘汰换出！）
     - `virtual FGPUDrivenNanoMeshHandle RegisterStreamingNanoMesh(const FNanoMeshAsset& RootAndMeta, std::string_view VirtualPath) = 0;`（**仅把 Page 0 Root Page 立刻上传进物理页池**，其余 Streaming Pages `1..N-1` 标记为 `NotResident`，并记录该资产的 `VirtualPath` 与 `Pages[]` 目录！）
     - `virtual FGPUDrivenStreamingStats GetStreamingStats() const noexcept = 0;`（返回 `ResidentPages / TotalPages / StreamedInPages / EvictedPages / FeedbackRequestsTotal / PoolUsedBytes / PoolBudgetBytes` — 全部可量化断言！）
2. **GPU 端自动回退父 Cluster + 非阻塞 Feedback 写回**：
   - 在 `FGPUDrivenMeshRangeGpu::Flags` 中新增 bit 1：`KMeshRangeFlagNotResident = (1u << 1)`（未驻留的流送页 Cluster），以及 bit 2：`KMeshRangeFlagHasUnresidentChildren = (1u << 2)`（其子页尚未驻留的父 Cluster）；
   - 当某个流送页尚未驻留时：
     - 它的 Cluster 带 `KMeshRangeFlagNotResident`，Cull Shader 跳过它，并往每槽位 `GpuToCpu` 持久映射的 **`StreamingFeedbackBuffer[Slot]`**（原子计数器 + `(AssetId << 16) | PageIndex` 环形槽，零阻塞！）写入缺失页请求；
     - 它的父 Cluster 带 `KMeshRangeFlagHasUnresidentChildren`（即允许在 `SelfProj <= Threshold` 时**忽略 `ParentProj` 上限或临时保留渲染**——更准确：该父 Cluster 的子组未驻留，因此即使按误差本应细化到子页，父 Cluster 在子页到达前**替代子页被绘制，保证 100% 零破洞、零黑块**！）。
3. **帧边界非阻塞 Pump（零 `WaitIdle`！）**：
   - 每帧 `SetupPassesForFrame` 开始时（当前 `Slot` 的 Fence 已被 `Render` 等待完毕！）：
     - 直接从 `StreamingFeedbackBuffer[Slot]` 调用 `RHI->ReadbackBuffer(...)`（因为它是 `GpuToCpu` 持久映射，**0 `WaitIdle`、不增加 `BlockingReadbackCounter`！**）；
     - 去重并按请求收集缺失 `(AssetId, PageIndex)`；
     - 受每帧上传预算限制（例如每帧最多流进 4 页）：若物理页池超出 `PoolBudgetBytes`，按 **LRU（最久未访问帧号）** 淘汰非 Root Page（归还池窗口 + 标记对应 Cluster 为 `NotResident` + 父 Cluster 恢复替补）；
     - 通过 `GetVFS()->ReadFileRange(VirtualPath, Page.FileOffset, Page.ByteSize, ...)`（或内存后备源）读出单页几何 → 量化写入物理页池 → `UploadPoolWindow` / 更新 `MeshRange` 标志为 `Resident` → 下一帧 GPU 立刻无缝切到高清页！

---

## 四、阶段 ③：直奔 VT 终极形态 — 独立插件 `Plugins/VirtualTexture/`（SVT + RVT 统一引擎）

> 严格守住独立模块原则：**零 `#include <NanoMesh/...>`、零 `#include <GPUDriven/...>`**！

### 1. 插件落位与 CMake
- 新建 `Plugins/VirtualTexture/CMakeLists.txt`：
  ```cmake
  maho_add_plugin(
      NAME VirtualTexture
      TYPE Runtime
      HEADERS
          Public/VirtualTexture/IVirtualTexture.h
          Public/VirtualTexture/VirtualTextureCodec.h
      SOURCES
          Private/VirtualTextureModule.cpp
      INTERFACE_DEPS
          RHI.Interfaces
          Render.Interfaces
          Math
      PRIVATE_DEPS
          VFS.Interfaces
          Log.Interfaces
  )
  ```
- 在 `Plugins/CMakeLists.txt` 中 `Render` 之后加入 `add_subdirectory(VirtualTexture)`（完全独立于 `NanoMesh` 和 `GPUDriven`）。
- PE 导入表必须只有 `MahoCore.dll + CRT + KERNEL32.dll`。

### 2. 核心设计（SVT + RVT 统一物理页图集 + 多 Mip 页表 + GPU 非阻塞 Feedback + LRU）
1. **统一常量与规范（`Public/VirtualTexture/IVirtualTexture.h`）**：
   - 逻辑页尺寸：`KVTPageSize = 128`（有效纹素 128×128）；
   - Border 保护边：`KVTPageBorder = 4`（物理槽尺寸 `KVTPhysicalTileSize = 136×136`，硬件双线性过滤无缝不渗边！）；
   - 物理页图集：可配置池大小（如 `8×8 = 64` 物理槽 → `1088×1088` RGBA8，或默认 `16×16 = 256` 物理槽 → `2176×2176`，支持 **Albedo + Normal + ORM 三层同槽索引物理图集**，或至少主图集 + 可选 Normal/ORM 图集）；
   - **虚拟纹理页表（Page Table）**：每张虚拟纹理配一张多 Mip `ERHIFormat::R32_UInt` 纹理（尺寸 `VirtualWidth / 128 × VirtualHeight / 128`，Mip 数 = `log2(Pages) + 1`）：
     - 每个 `uint32` 页表项打包：
       - `bits 0..11`：`PhysTileX`
       - `bits 12..23`：`PhysTileY`
       - `bits 24..30`：`ResidentMip`（实际驻留的 Mip 级别——当本级缺失时自动回填已驻留的最细父 Mip，**永远不黑块**！）
       - `bit 31`：`Valid`（1 = 合法）
   - **SVT 静态磁盘分块格式（`VirtualTextureCodec.h` — `.mvtex`）**：
     - 独立工具函数 `BuildVirtualTextureFile(VirtualWidth, VirtualHeight, TileGeneratorFn, OutBytes)`：把一张超大虚拟图（如 4096×4096 或 16384×16384）预先切成完整 Mip 链的 `136×136`（含 4 px clamp/wrap border）RGBA8 瓦片，头部写出 `Magic="MVTX"` + 尺寸 + 瓦片目录 `(Mip, PageX, PageY -> FileOffset, ByteSize)`；
     - 流送时通过 **`VFS::ReadFileRange(VirtualPath, Tile.FileOffset, Tile.ByteSize, ...)`** 只读单个 74 KB 瓦片，经 `CpuToGpu` staging 缓冲 + `List.CopyBufferToTexture`（**非阻塞，0 `WaitIdle`！**）写入物理页图集的 `(PhysTileX * 136, PhysTileY * 136)`！
   - **RVT 运行时按需 GPU 烘焙**：
     - 注册虚拟纹理时支持 `EVirtualTextureSourceType::StreamingFile`（SVT）与 `EVirtualTextureSourceType::RuntimeBake`（RVT）；
     - RVT 允许注册一个页面烘焙回调 `IVirtualTextureBakeProvider`（接收 `(CommandList, PhysicalAtlasTexture, PhysRect, VirtualTileCoord, MipLevel)`，把指定世界块的地形/多材质层混合结果按需渲染/Compute 写入物理页图集对应的 `136×136` 槽位，并支持 `MarkRegionDirty(VirtualTexId, MinPage, MaxPage)` 局部重烘！）；
     - 这样未来 `Terrain` 插件只需实现 `IVirtualTextureBakeProvider`，就能零侵入获得完整的 UE5 风格 RVT 地形材质缓存！
   - **GPU 非阻塞 Feedback + 预算受控 LRU 流送**：
     - `VirtualTexture` 注册为 `IRenderFeature`（`ERenderFeatureStage::Setup`），每帧维护环形 `FeedbackBuffers[Slot]`（`GpuToCpu` 持久映射，支持外部 Shader 写入 `(VtId, PageX, PageY, Mip)` 请求，也提供 `RequestPage(VtId, PageX, PageY, Mip)` CPU 触发口与 GPU Feedback Pass）；
     - 每帧 `SetupPasses`：
       1. 零阻塞读取 2 帧前已完成的 `FeedbackBuffers[Slot]`；
       2. 合并请求并按 Mip 由粗到细排序（优先保证粗 Mip 驻留），受 `MaxPagesUploadedPerFrame`（如 8 页/帧）预算限制；
       3. LRU 淘汰最久未用物理槽（永不淘汰每张 VT 的最粗根 Mip 页 `Mip == MaxMip`，保证 100% 兜底不黑块！）；
       4. 在同一帧的 `VirtualTexture.Update` RDG Pass 中，用 `List.CopyBufferToTexture` 把新瓦片非阻塞拷进物理图集 + 更新受影响的 Page Table `R32_UInt` 瓦片（或运行 RVT 烘焙回调），然后清零本帧 `FeedbackBuffers[Slot]` 供下阶段使用！
   - **对外提供标准 GLSL 采样片段常量（`KVirtualTextureSampleGlsl`）** + 纯 RHI 句柄查询接口：
     - `GetPhysicalAtlasTexture(std::uint32_t Layer = 0)`
     - `GetPageTableTexture(std::uint32_t VirtualTextureId)`
     - `GetFeedbackBuffer(std::size_t Slot)`
     - `GetStats()`（`PhysicalCapacityPages / ResidentPages / StreamedInPages / EvictedPages / RvtBakedPages / FeedbackRequests`）

---

## 五、本机真机验收清单（执行器必须全部亲跑）

### 阶段 ①（Step 0）验证
- `cmake --build --preset runtime-release --target RHI MahoRHIDemo --parallel`（0 error / 0 warning）
- `MahoRHIDemo` HighEnd + Mobile：`S0_Step0` 断言通过（`R32G32_UInt` / `R32_UInt` + `CopyBufferToTexture` 0 阻塞上传 + `GpuToCpu` 0 阻塞读回），`validation 0/0`，0 leaked handles。

### 阶段 ②（Visibility Buffer + 虚拟几何分页流送）验证
- `MahoSandbox`：新增 `NanoMesh` 分页目录 + `VFS::ReadFileRange` 单页局部读取单测全绿；
- `MahoRHIDemo` HighEnd + Mobile：
  - **`P3.5a` Visibility Buffer 端到端**：开启 `bUseVisibilityBuffer = true`，用 `R32G32_UInt` VisBuffer + BDA 全屏 Resolve Pass 渲染带 Bindless 红/绿 Albedo 贴图的场景，断言 `VisLit > 100 && VisRed > 20 && VisGreen > 20`、`GetVisibilityTexture().IsValid()`、`validation 0/0`、0 leaked handles；
  - **`P3.5b` 虚拟几何固定页池 + 非阻塞 Feedback + LRU 换出**：通过 VFS 写出多页 `.masset`，把 `SetGeometryPoolBudgetBytes` 压到只能容纳 Root Page + 部分 Streaming Page，近处相机跑多帧断言 GPU Feedback 自动触发流进高清页（`StreamedInPages > 0`），再切换多个资产/拉近逼出真实淘汰（`EvictedPages > 0`），全程稳态 **`BlockingReadbackCounter` 增量 == 0**、0 破洞、0 validation error、0 leaked handles！
- `MahoScene3DDemo` 与 `MahoAgentHost` 全绿回归。

### 阶段 ③（独立 `VirtualTexture` 插件 SVT + RVT）验证
- `MahoSandbox`：`.mvtex` 瓦片打包/目录解析 + `VFS::ReadFileRange` 局部单瓦片读取 + 4 px Border 像素校验全绿；
- `MahoRHIDemo`（安装独立 `VirtualTexture.dll`，**不依赖 `NanoMesh` / `GPUDriven`**）：
  - **`P3.6a` SVT 流送实测**：用 VFS 生成一张 2048×2048（16×16 页，5 级 Mip，每页颜色编码唯一）`.mvtex`，物理池压到极小（仅 `4×4 = 16` 个物理槽，远小于 256+ 总虚拟页！）；跑多帧用真实 Shader 采样 `PageTable (R32_UInt)` + `PhysicalAtlas (136×136/槽)` 并写入 `FeedbackBuffer`（`GpuToCpu`），验证：
    1. 首帧未流进细页时自动回退根页不黑屏；
    2. 2~4 帧后 GPU Feedback 驱动 `VFS::ReadFileRange` + `CopyBufferToTexture` 流进对应细页，画面采样颜色精确变成细页目标颜色；
    3. 扫视超过 16 个区域后逼出真实 **LRU 淘汰**（`EvictedPages > 0`），且全程 `BlockingUploadCounter` / `BlockingReadbackCounter` 增量均为 **0**！
  - **`P3.6b` RVT 运行时烘焙实测**：注册 RVT 虚拟纹理与 Compute 烘焙回调（写入棋盘/渐变图案到物理槽），标记脏区并渲染采样，回读断言目标像素精确匹配 RVT 烘焙颜色，再修改烘焙参数 + `MarkRegionDirty` 重烘，断言像素实时更新！
- 全矩阵构建（`runtime-release` / `runtime-shipping` / `editor-release`）**0 error / 0 warning**；
- `dumpbin /DEPENDENTS` 核实 `NanoMesh.dll`、`GPUDriven.dll`、`VirtualTexture.dll` 零跨插件 `.lib`，且 `GPUDriven` 与 `VirtualTexture` 零互相引用；
- `git diff --stat -- Engine/` 为空。
