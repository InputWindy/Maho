# Maho — M2 第二阶段（Step 2.2：`RHI.dll` 分级架构 + Desktop/Mobile 双轨 Vulkan 后端）执行文档

> **目标读者**：新开窗口的 AI / 开发者。  
> **前置基线**：Step 2.1 与插件边界重构已全矩阵通过（`Engine/` 仅含 `Core/` 与 `Runtime/`；所有插件位于顶层 `Plugins/`，以 `<Name>.Interfaces` 零 `.lib` 暴露接口）。  
> **本阶段目标**：全新设计并实现独立匿名插件 **`RHI.dll`**（`Plugins/GameEngine/RHI/`），彻底摒弃老引擎 4300 行单体与 20 个裸指针虚基类，一步到位建成：
> 1. **UE 风格的 `ERHIFeatureLevel` 分级体系**（`Mobile` / `Desktop` / `HighEnd`）+ 真实硬件能力探测 `FRHICapabilities` + `r.RHI.MaxFeatureLevel` 降级开关；
> 2. **PC (`Desktop` / `HighEnd`) 路径**：Vulkan 1.3 Core **`Dynamic Rendering` + `Synchronization2`**；
> 3. **移动兼容 (`Mobile`) 路径**：Vulkan 1.1 Core **`VkRenderPass` / `VkFramebuffer` 自动缓存 + 传统 `vkCmdPipelineBarrier`**（对上层渲染器 100% 透明，在开发机 PC 上可强制降级并用 Vulkan Validation Layer 实测证明不触碰任何 1.3 API）；
> 4. **全档位通用零锁多核命令录制**：`PerSlot[K] × PerWorker[W]` 独立 `VkCommandPool` + 瞬态 Set 0 `VkDescriptorPool`；
> 5. **端到端验证程序 `MahoRHIDemo`**：在真机上同时跑通 `Desktop` 与 `Mobile` 双档（真 Win32 窗口渲染 + 动态 Resize + 0×0 最小化安全 + Headless 离屏真 GPU 提交 + 0 Validation Error）。
>
> **本阶段不做**：不实现 `Render.dll`、`MeshFeature.dll`、`Scene3DDemo`（属于 Step 2.3），不实现光追 / Bindless / DLSS 运行体（本阶段只冻结能力字段与扩展留口）。

---

## 0. 必须死守的架构红线

1. **绝不搬运老引擎 RHI 代码**：老引擎 `Plugins/GameEngine/RenderCore/RHI/` 是历史债务，严禁抄写其 `IDynamicRHI` 四层转发、`FRHIResource` 继承树、全局状态机 `RequireUsage` 或裸指针资源。
2. **第三方库严格隔离**：
   - `vulkan/vulkan.h`、`vma/vk_mem_alloc.h`、`Windows.h` **只允许出现在 `Plugins/GameEngine/RHI/Private/` 内部**；
   - `Public/RHI/IRHI.h` 保持 **零三方头、零跨 DLL 裸指针 `delete`**；
   - CMake 中 `Vulkan::Vulkan`、`VK_USE_PLATFORM_WIN32_KHR=1` 等必须为 **`PRIVATE`**。
3. **零跨插件 `.lib` 链接**：
   - `RHI.dll` 只能链接 `PRIVATE` 的 `Platform.Interfaces`、`Config.Interfaces`、`Log.Interfaces`（绝不链接 `Platform.lib` / `Config.lib` / `Log.lib`），运行期通过 `Maho::GetService<...>()` 匿名查找；
   - 消费者（`MahoRHIDemo` / 未来 `Render`）只链接 `RHI.Interfaces`，PE 导入表不得出现 `RHI.dll`。
4. **RHI 是无状态异步处理器（老引擎血泪经验）**：
   - 内部持有独立 `FThreadedServer("RHI")`，所有 `vkQueueSubmit` / `vkQueuePresentKHR` / `vkAcquireNextImageKHR` / Swapchain 创建与重建 / 资源销毁全部串行落在这条线程上；
   - **禁止加 `bExiting` 拒活开关**：关停顺序由宿主 `FTaskSystem::Wait()` 排空，再调 `RHI->WaitIdle()` → `RHI->ShutdownDevice()`；
   - `RenderFinishedSemaphores` 必须按 **`SwapchainImages.size()`** 建环（绝不按 `K` 建环，否则 Vulkan 1.3 Validation Layer 会直接报错）；
   - `InFlightFences` 与 `ImageAvailableSemaphores` 按单源 **`K`**（`FramesInFlight`）建环；
   - `FRHITextureCopyRegion::Extent` 保持显式默认 `{0, 0, 0}`；
   - **Shipping 构建（`MAHO_DO_CHECK == 0`）**：绝不加载 Validation Layer，零告警编译通过。
5. **命名与编译规范**：
   - 用 **`Type`** 不用 `Kind`；
   - MSVC `/W4 /permissive- /Zc:preprocessor /utf-8` 下 **0 Error / 0 Warning**（引入 `vma/vk_mem_alloc.h` 时仅在该头包含处用 `#pragma warning(push, 0)` / `#pragma warning(pop)` 屏蔽三方头告警，绝不全局关警告）。

---

## 1. 需要新增 / 修改的文件清单

### 修改文件
1. `Plugins/GameEngine/RHI/Public/RHI/IRHI.h`：补齐分级枚举、能力表、原生互操作留口、Set 0 UniformBuffer 绑定与录制契约说明。
2. `Plugins/GameEngine/RHI/CMakeLists.txt`：从 `maho_add_interface_plugin` 升级为 `maho_add_plugin(NAME RHI ...)`（自动生成 `RHI.Interfaces`），链接 `PRIVATE Vulkan::Vulkan`。
3. `CMakeLists.txt`：在 `MAHO_BUILD_SAMPLES` 中接入 `add_subdirectory(Samples/RHIDemo)`。

### 新增文件（严格按职责拆成清爽小文件，禁止写单体巨文件）
1. `Plugins/GameEngine/RHI/Private/VulkanTypes.h`
2. `Plugins/GameEngine/RHI/Private/VulkanContext.h`
3. `Plugins/GameEngine/RHI/Private/VulkanContext.cpp`（唯一定义 `VMA_IMPLEMENTATION` 的 TU）
4. `Plugins/GameEngine/RHI/Private/VulkanRenderPassCache.h`
5. `Plugins/GameEngine/RHI/Private/VulkanRenderPassCache.cpp`
6. `Plugins/GameEngine/RHI/Private/VulkanSwapchain.h`
7. `Plugins/GameEngine/RHI/Private/VulkanSwapchain.cpp`
8. `Plugins/GameEngine/RHI/Private/VulkanResources.h`
9. `Plugins/GameEngine/RHI/Private/VulkanResources.cpp`
10. `Plugins/GameEngine/RHI/Private/VulkanCommandList.h`
11. `Plugins/GameEngine/RHI/Private/VulkanCommandList.cpp`
12. `Plugins/GameEngine/RHI/Private/VulkanRHIModule.cpp`
13. `Samples/RHIDemo/CMakeLists.txt`
14. `Samples/RHIDemo/Config/DefaultEngine.ini`
15. `Samples/RHIDemo/Private/Main.cpp`

---

## 2. 对 `Public/RHI/IRHI.h` 的精准增补规范

在现有 `Plugins/GameEngine/RHI/Public/RHI/IRHI.h` 基础上，保持已有类型完全兼容，补充以下 4 块极简契约：

### 2.1 三级 FeatureLevel 与能力表

```cpp
/// @brief 硬件渲染能力档位（类 UE FeatureLevel）。
///        上层 RDG / Feature 依据此档位决策渲染管线，底层 RHI 依据此档位选择 Vulkan 机制。
enum class ERHIFeatureLevel : std::uint8_t
{
	/// @brief Vulkan 1.1 基线：后端内部自动管理 VkRenderPass/VkFramebuffer 缓存 + 传统 Barrier + 瞬态 DescriptorPool。
	Mobile = 0,

	/// @brief Vulkan 1.3 Core 基线：原生 Dynamic Rendering + Synchronization2 + 瞬态 DescriptorPool。
	Desktop = 1,

	/// @brief Vulkan 1.3 + 高端扩展：在 Desktop 基础上探测并上报 Bindless / BDA / 光追 / MeshShader 能力。
	HighEnd = 2,
};

struct FRHICapabilities
{
	ERHIFeatureLevel FeatureLevel         = ERHIFeatureLevel::Mobile;
	bool             bDynamicRendering    = false; // true = Desktop/HighEnd 走 vkCmdBeginRendering；false = Mobile 走 RenderPassCache
	bool             bSynchronization2    = false; // true = vkCmdPipelineBarrier2；false = vkCmdPipelineBarrier
	bool             bBindless            = false; // descriptor_indexing（HighEnd 探测）
	bool             bBufferDeviceAddress = false; // BDA（HighEnd 探测）
	bool             bRayTracing          = false; // acceleration_structure + ray_query/pipeline（HighEnd 探测）
	bool             bMeshShaders         = false; // VK_EXT_mesh_shader（HighEnd 探测）
	std::uint32_t    MaxPushConstantBytes = 128;
	std::uint32_t    MaxTextureDimension2D = 4096;
};

/// @brief 仅用于外挂第三方原生互操作插件（如未来 DLSS / FSR / ImGui 后端）的不透明句柄表。
///        使用纯 void* 避免向公共头泄露 vulkan.h。
struct FRHINativeVulkanHandles
{
	void*         Instance                 = nullptr; // VkInstance
	void*         PhysicalDevice           = nullptr; // VkPhysicalDevice
	void*         Device                   = nullptr; // VkDevice
	void*         GraphicsQueue            = nullptr; // VkQueue
	std::uint32_t GraphicsQueueFamilyIndex = 0;
	std::uint32_t ApiVersion               = 0;
};
```

### 2.2 全档位 Set 0 UniformBuffer 绑定（告别“描述符五件套”地狱）

为解决 3D 光照（`ViewProj + Model + BaseColor + LightDir` > 128B PushConstant 下限）且同时兼容 Mobile 与 Desktop，在 `IRHI.h` 增加极简的 Set 0 UniformBuffer 槽位约定：

- 常量：`inline constexpr std::uint32_t KMaxUniformBindings = 4;`（Set 0 的 `binding = 0..3`，对所有档位 100% 通用）。
- 在 `FRHIGraphicsPipelineDesc` 中新增字段：
  ```cpp
  std::uint32_t UniformBindingCount = 0; // Set 0 中连续的 UniformBuffer 槽位数（0..KMaxUniformBindings）
  ```
- 在 `IRHICommandList` 中新增方法：
  ```cpp
  /// @brief 绑定 Set 0 指定槽位的 Uniform Buffer（Range == 0 表示从 Offset 到缓冲区末尾）。
  /// @note 全档位（Mobile / Desktop / HighEnd）均由本 Worker 专属瞬态 DescriptorPool 零锁分配并绑定，
  ///       在 Draw / DrawIndexed 之前生效；下一次 BeginFrameSlot 自动重置复用。
  virtual void BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
      std::uint64_t Offset = 0, std::uint64_t Range = 0) = 0;
  ```
- **录制语义补充说明（写入注释）**：
  - `AcquireCommandList(Slot, ParallelWorkerSlot)` **允许同一帧内对同一 `(Slot, ParallelWorkerSlot)` 多次调用**（例如多个 RenderPass 恰好调度到同一个 Worker 线程上），每次返回一根独立可录制的 `IRHICommandList*`；下一次 `BeginFrameSlot(Slot)` 等完 Fence 后统一 `vkResetCommandPool` 归零复用。
  - `SubmitFrameAndPresent(Slot, CommandLists, PresentSrcTexture)` 契约：
    - 若 `PresentSrcTexture.IsValid()` 且非 Headless：调用方必须保证其最新 CommandList 已把 `PresentSrcTexture` 转换到 **`ERHITextureState::TransferSrc`**；RHI 内部在专属 Present 命令缓冲中把 Swapchain 图像从 `Undefined -> TransferDst`，用 `vkCmdBlitImage` 线性拷贝 `PresentSrcTexture` 到 Swapchain，再转到 `Present`，并与 `CommandLists` 合并在**同一次 `vkQueueSubmit`** 中提交，随后 `vkQueuePresentKHR`；
    - 若 `!PresentSrcTexture.IsValid()` 或 `IsHeadless()`：只提交 `CommandLists` 并触发 `InFlightFences[Slot]`，跳过 Swapchain 获取与 Present。

### 2.3 `IRHI` 新增只读查询方法
```cpp
[[nodiscard]] virtual ERHIFeatureLevel        GetFeatureLevel() const noexcept = 0;
[[nodiscard]] virtual const FRHICapabilities& GetCapabilities() const noexcept = 0;
[[nodiscard]] virtual FRHINativeVulkanHandles GetNativeVulkanHandles() const noexcept = 0;
```

---

## 3. `RHI.dll` 内部 6 模块详细实现规范（`Plugins/GameEngine/RHI/Private/`）

### 3.1 `Plugins/GameEngine/RHI/CMakeLists.txt`

替换原有 `maho_add_interface_plugin`，改为 `maho_add_plugin`（会自动生成 `RHI.Interfaces`，**零 `RHI.lib` 传递**）：

```cmake
find_package(Vulkan REQUIRED)

maho_add_plugin(
	NAME RHI
	TYPE Runtime
	HEADERS
		Public/RHI/IRHI.h
	SOURCES
		Private/VulkanContext.cpp
		Private/VulkanRenderPassCache.cpp
		Private/VulkanSwapchain.cpp
		Private/VulkanResources.cpp
		Private/VulkanCommandList.cpp
		Private/VulkanRHIModule.cpp
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)

target_link_libraries(RHI PRIVATE Vulkan::Vulkan)

if(WIN32)
	target_compile_definitions(RHI PRIVATE
		VK_USE_PLATFORM_WIN32_KHR=1
		WIN32_LEAN_AND_MEAN
		NOMINMAX
	)
endif()
```

### 3.2 `VulkanTypes.h`（内部公共类型与格式/状态映射）
- `ToVkFormat(ERHIFormat)` / `FromVkFormat(VkFormat)`（双向精确映射，未知格式一律返回 `ERHIFormat::Unknown`，不猜测 sRGB）；
- `IsDepthFormat(ERHIFormat)`（`D32_SFloat` / `D24_UNorm_S8_UInt`）；
- `GetAspectFlags(ERHIFormat)`（Depth 用 `VK_IMAGE_ASPECT_DEPTH_BIT`，Color 用 `VK_IMAGE_ASPECT_COLOR_BIT`）；
- `ToVkImageUsage(ERHITextureUsage)`、`ToVkBufferUsage(ERHIBufferUsage)`、`ToVkCompareOp`、`ToVkCullMode`、`ToVkFrontFace`、`ToVkLoadOp`、`ToVkStoreOp`、`ToVkVertexFormat`；
- 统一的布局/阶段/访问映射结构体 `FVulkanStateMapping`：
  - 同时提供 **Sync2 版本**（`VkPipelineStageFlags2`, `VkAccessFlags2`, `VkImageLayout`）和 **Legacy Vulkan 1.1 版本**（`VkPipelineStageFlags`, `VkAccessFlags`, `VkImageLayout`），覆盖全部 7 种 `ERHITextureState`（`Undefined`、`ColorAttachment`、`DepthStencilAttachment`、`ShaderRead`、`TransferSrc`、`TransferDst`、`Present`）。
- 统一的辅助函数 `RecordImageBarrier(VkCommandBuffer Cmd, VkImage Image, VkImageAspectFlags Aspect, ERHITextureState OldState, ERHITextureState NewState, bool bUseSync2)`：
  - `bUseSync2 == true`：调用 `vkCmdPipelineBarrier2`；
  - `bUseSync2 == false`：调用 `vkCmdPipelineBarrier`（**Mobile 路径绝不触碰任何 Sync2 结构体或函数**）。

### 3.3 `VulkanContext.h/.cpp`（设备、分级探测、Validation、VMA）
1. **CVar 驱动的 FeatureLevel 上限解析**：
   - `r.RHI.MaxFeatureLevel`（默认 `"HighEnd"`，`ECVarFlags::Shipping`）：解析 `"Mobile"` / `"Desktop"` / `"HighEnd"`（大小写不敏感）。
2. **真实分级初始化（核心亮点 — 真机验证 Mobile 不走 1.3 捷径！）**：
   - 枚举可用物理设备（优先独显 `VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU`，其次集显，最后软件设备），找到支持 Graphics（且非 Headless 时支持 Present）的队列族；
   - **真实探测硬件支持**：
     - 检查物理设备 `apiVersion >= VK_API_VERSION_1_3` 且 `VkPhysicalDeviceVulkan13Features` 同时支持 `dynamicRendering` & `synchronization2` → 硬件具备 `Desktop`；
     - 进一步检查 `VkPhysicalDeviceVulkan12Features`（`descriptorIndexing`、`shaderSampledImageArrayNonUniformIndexing`、`runtimeDescriptorArray`、`descriptorBindingPartiallyBound`、`bufferDeviceAddress`）与设备扩展列表（`VK_KHR_acceleration_structure` + `VK_KHR_ray_query`/`VK_KHR_ray_tracing_pipeline`、`VK_EXT_mesh_shader`）→ 填充 `bBindless` / `bBufferDeviceAddress` / `bRayTracing` / `bMeshShaders`；若具备 `bBindless && bBufferDeviceAddress` 则硬件可达 `HighEnd`；
   - **与 `MaxFeatureLevel` 取最小值** 得到 `EffectiveLevel = min(HardwareLevel, RequestedMaxLevel)`：
     - **当 `EffectiveLevel == Mobile` 时**：
       - `VkInstance` 的 `apiVersion` 设为 **`VK_API_VERSION_1_1`**；
       - `VkDeviceCreateInfo` **不链接 `VkPhysicalDeviceVulkan13Features`**（**刻意关闭 `dynamicRendering` 和 `synchronization2`**！）；
       - `Capabilities.bDynamicRendering = false`、`Capabilities.bSynchronization2 = false`、`Capabilities.bBindless = false`、`Capabilities.bBufferDeviceAddress = false`、`Capabilities.bRayTracing = false`、`Capabilities.bMeshShaders = false`；
       - **价值**：此时若代码中任何一处误调了 `vkCmdBeginRendering` 或 `vkCmdPipelineBarrier2`，Vulkan Validation Layer 会**立刻报错**，从而在 PC 上 100% 实证 Mobile 路径完全合乎 Vulkan 1.1 规范！
     - **当 `EffectiveLevel >= Desktop` 时**：
       - `VkInstance` 的 `apiVersion` 设为 **`VK_API_VERSION_1_3`**；
       - 链接 `VkPhysicalDeviceVulkan13Features { .dynamicRendering = VK_TRUE, .synchronization2 = VK_TRUE }`；
       - 若 `EffectiveLevel == HighEnd` 且硬件支持，按需链接 `VkPhysicalDeviceVulkan12Features` 开启 `descriptorIndexing` / `bufferDeviceAddress` 等已探测到的能力。
3. **Validation Layer（严格遵守 Shipping 策略）**：
   - 仅当 `#if MAHO_DO_CHECK` 且 `r.RHI.Validation != 0` 且系统存在 `VK_LAYER_KHRONOS_validation` 时启用，并挂接 `VK_EXT_debug_utils` Messenger；
   - Callback 收到 `VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT` 时原子递增 `ValidationErrorCount`，并通过 `MAHO_LOG_ERROR("RHI.Validation", ...)` 输出；Warning 走 `MAHO_LOG_WARN`；
   - `#if !MAHO_DO_CHECK`（Shipping）：彻底不启用 Validation Layer，不查扩展。
4. **VMA 初始化**：
   - 本 TU 顶部仅包裹 VMA 头：
     ```cpp
     #define VMA_IMPLEMENTATION
     #if defined(_MSC_VER)
     #	pragma warning(push, 0)
     #endif
     #include <vma/vk_mem_alloc.h>
     #if defined(_MSC_VER)
     #	pragma warning(pop)
     #endif
     ```
   - `VmaAllocatorCreateInfo::vulkanApiVersion` 必须与 `EffectiveLevel` 的 `apiVersion` 一致（Mobile 为 `VK_API_VERSION_1_1`，Desktop/HighEnd 为 `VK_API_VERSION_1_3`）。
   - 若开启 `bBufferDeviceAddress`，加上 `VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT`。
5. **非 Headless vs Headless**：
   - Headless 模式（`IPlatform::IsHeadless()` 或 `GetNativeWindowHandle() == nullptr`）：
     - `VkInstance` **不请求** `VK_KHR_surface` / `VK_KHR_win32_surface`；
     - `VkDevice` **不请求** `VK_KHR_swapchain`；
     - 仍然创建真实的 `VkDevice` + `VmaAllocator` + Graphics Queue，让 Headless 自动化回归也能跑真 GPU 提交与 Validation Layer！

### 3.4 `VulkanRenderPassCache.h/.cpp`（Mobile 降级核心，约 180 行）

仅在 `Capabilities.bDynamicRendering == false`（即 `Mobile` 档）时激活，对外 100% 透明：

1. **布局一致铁律（确保 Mobile 与 Desktop 语义零偏差）**：
   - 因为调用方在 `BeginRendering` 之前已调用 `TransitionTexture(..., ColorAttachment / DepthStencilAttachment)`，本缓存生成的所有 `VkRenderPass` 满足：
     - Color 附件：`initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`、`finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL`；
     - Depth 附件：`initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`、`finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL`；
   - 这样无论是 `LoadOp::Clear` 还是 `LoadOp::Load`，进入/离开 RenderPass 后图像布局与 Dynamic Rendering 完全一致，绝不触发任何 Validation 布局不匹配！
2. **两个互斥锁保护的哈希缓存**：
   - `GetOrCreateRenderPass(const FRenderPassKey& Key)`：Key 含 Color 附件数量、各 Color `(VkFormat, VkAttachmentLoadOp, VkAttachmentStoreOp)`、是否有 Depth 及 Depth `(VkFormat, LoadOp, StoreOp)`；
   - `GetOrCreateCompatibleRenderPass(VkFormat ColorFormat, VkFormat DepthFormat)`：用于 Mobile 模式下 `vkCreateGraphicsPipelines`（按 Vulkan 规范，只要格式与采样数一致即 RenderPass 兼容，Load/Store Op 不影响管线兼容性）；
   - `GetOrCreateFramebuffer(VkRenderPass RP, std::span<const VkImageView> Views, std::uint32_t Width, std::uint32_t Height)`：缓存对应 `VkFramebuffer`；
   - **`InvalidateImageView(VkImageView View)`**：每当某张纹理被实际销毁时调用，遍历并销毁所有引用该 `VkImageView` 的缓存 `VkFramebuffer`（防止驱动复用已销毁的 `VkImageView` 句柄值导致假命中！）；
   - `Shutdown(VkDevice)`：销毁全部缓存的 `VkFramebuffer` 和 `VkRenderPass`。

### 3.5 `VulkanSwapchain.h/.cpp`（Swapchain + Resize + VSync + 0×0 最小化）
- 创建 Win32 `VkSurfaceKHR`（`vkCreateWin32SurfaceKHR`），从 `IPlatform::GetNativeInstanceHandle()` 与 `IPlatform::GetNativeWindowHandle()` 取句柄；
- 格式优先选 `VK_FORMAT_B8G8R8A8_SRGB`（`VK_COLOR_SPACE_SRGB_NONLINEAR_KHR`），退化到 `VK_FORMAT_B8G8R8A8_UNORM` 或表面首个格式；
- PresentMode 统一由 `ChoosePresentMode(Available, VSync)` 决定：`VSync == 0` 优先 `MAILBOX` → `IMMEDIATE` → `FIFO`；`VSync != 0` 固定 `FIFO`；
- **`RenderFinishedSemaphores` 严格按 `SwapchainImages.size()` 创建**（每张 Swapchain 图像 1 个信号量）；
- **0×0 最小化防御**：当窗口最小化导致 `Width == 0 || Height == 0` 或 `SurfaceCapabilities.currentExtent == {0, 0}` 时，安全地暂不创建/标记 `bMinimized = true`，`AcquireNextImage` 返回“跳过本帧 Present”，等窗口恢复非零尺寸时自动重建 Swapchain，全程零崩溃、零 Validation Error；
- `ActiveVSync` 缓存当前 Swapchain 的 VSync 值，每帧 `SubmitFrameAndPresent` 前对比 `r.VSync`，变化时自动触发 `Recreate`。

### 3.6 `VulkanResources.h/.cpp`（代次句柄池 + Set 0 布局缓存 + Per-Slot 延迟销毁）
- 泛型句柄池 `TVulkanHandlePool<TEntry, TTag>`（带 `std::shared_mutex` 保护：多线程录制 `CommandList` 查句柄只加共享读锁，创建/销毁加独占写锁；或查句柄时拿到 `VkBuffer`/`VkImage`/`VkImageView`/`VkPipeline` 值拷贝后立刻释放锁）：
  - `FVulkanBuffer`：`VkBuffer`, `VmaAllocation`, `VmaAllocationInfo`, `FRHIBufferDesc`；
  - `FVulkanTexture`：`VkImage`, `VkImageView`, `VmaAllocation`, `FRHITextureDesc`, `VkFormat`, `VkImageAspectFlags`；
  - `FVulkanPipeline`：`VkPipeline`, `VkPipelineLayout`, `VkDescriptorSetLayout`, `std::uint32_t UniformBindingCount`, `std::uint32_t PushConstantBytes`；
- **Set 0 `VkDescriptorSetLayout` 缓存（0..`KMaxUniformBindings` 共 5 档）**：
  - 提前创建 5 个静态 `VkDescriptorSetLayout`（`Count = 0..4`，每个含 `Count` 个 `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`，`stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT`）；
  - 管线创建时直接引用对应档位 Layout，PushConstants Range 设为 `VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT`、`offset = 0`、`size = PushConstantBytes`；
  - **Mobile 管线创建**：`Desc.ColorFormat` / `Desc.DepthFormat` 通过 `RenderPassCache.GetOrCreateCompatibleRenderPass(...)` 拿到 `VkRenderPass` 填入 `VkGraphicsPipelineCreateInfo::renderPass`；
  - **Desktop / HighEnd 管线创建**：`renderPass = VK_NULL_HANDLE`，`pNext` 链入 `VkPipelineRenderingCreateInfo`。
- **Per-Slot 延迟销毁队列（防 GPU 悬垂引用核心机制）**：
  - `DestroyBuffer` / `DestroyTexture` / `DestroyPipeline` 立即将句柄槽位标为失效（递增 `Generation`，阻止后续新录制再用旧句柄），并将底层 `Vk*`/`VmaAllocation` 压入 `DeferredDeletes[CurrentActiveSlot]`；
  - 当下一次 `BeginFrameSlot(Slot)` 等完该 `Slot` 的 GPU Fence 后，调用 `FlushDeferredDeletes(Slot)` 安全释放（释放 `FVulkanTexture` 前若是 Mobile 档，同步通知 `RenderPassCache.InvalidateImageView(View)`）；
  - `ShutdownDevice()` 在 `vkDeviceWaitIdle` 后 `FlushAllDeferredDeletes()`，确保 VMA 销毁前 0 显存泄漏（VMA 销毁时自带泄漏断言）。
- **`UploadBuffer` 实现**：
  - `ERHIMemoryUsage::CpuToGpu`：直接 `memcpy` 到 VMA persistent mapped 指针 + `vmaFlushAllocation`；
  - `ERHIMemoryUsage::GpuOnly`：在 RHI Server 线程创建临时 Staging Buffer，录一根一次性 Copy 命令提交并等待完成，再释放 Staging Buffer。

### 3.7 `VulkanCommandList.h/.cpp`（`PerSlot[K] × PerWorker[W]` 零锁并行录制）
- 每个 `(Slot, ParallelWorkerSlot)` 拥有独立 `FWorkerCommandBucket`：
  - `VkCommandPool CommandPool`（仅该 Worker 线程在录制阶段操作，**完全无锁**！）；
  - `VkDescriptorPool TransientDescriptorPool`（Vulkan 1.0 原生池，初始预留如 `MaxSets = 256`、`UniformBuffer = 1024`，每次 `BeginFrameSlot(Slot)` 一键 `vkResetDescriptorPool`，零碎片、全档位通用）；
  - `std::vector<std::unique_ptr<FVulkanCommandList>> Lists` + `std::size_t NextFreeIndex = 0`；
- **`AcquireCommandList(Slot, ParallelWorkerSlot)`**：
  - 若 `NextFreeIndex == Lists.size()`，向本 Bucket 的 `CommandPool` 分配新的 `VkCommandBuffer` 并追加一个 `FVulkanCommandList`（分配唯一 `FRHICommandListHandle`，把 `(Slot, WorkerSlot, LocalIdx)` 编码进 `Index` 并附带本轮 `SlotGeneration`，方便 `SubmitFrameAndPresent` O(1) 反查 `VkCommandBuffer`！）；
  - 返回 `Lists[NextFreeIndex++].get()`；
- **录制实现双轨分派**：
  - `TransitionTexture(Tex, Old, New)`：调用 `RecordImageBarrier(..., Context.Capabilities.bSynchronization2)`；
  - `BeginRendering(Info)` / `EndRendering()`：
    - `bDynamicRendering == true`（Desktop/HighEnd）：填 `VkRenderingAttachmentInfo` + `VkRenderingInfo`，调 `vkCmdBeginRendering` / `vkCmdEndRendering`；
    - `bDynamicRendering == false`（Mobile）：从 `RenderPassCache` 取 `(VkRenderPass, VkFramebuffer)`，填 `VkClearValue`，调 `vkCmdBeginRenderPass` / `vkCmdEndRenderPass`；
  - `BindPipeline(Handle)`：记录 `BoundPipeline` 元数据并 `vkCmdBindPipeline`，重置本 List 的 `PendingUniforms` 脏标记；
  - `BindUniformBuffer(Binding, Buffer, Offset, Range)`：记录到本 List 的 `PendingUniforms[Binding]` 并置 `bUniformsDirty = true`；
  - `FlushPendingUniforms()`（在 `Draw` / `DrawIndexed` 前自动调用）：若 `BoundPipeline.UniformBindingCount > 0 && bUniformsDirty`，从本 Bucket 的 `TransientDescriptorPool` 分配一个 `VkDescriptorSet`、`vkUpdateDescriptorSets`、`vkCmdBindDescriptorSets`，置 `bUniformsDirty = false`（若池满则安全扩容挂新池，并在 `Reset` 时回收）。
  - 注意 Viewport/Scissor 动态状态：管线开启 `VK_DYNAMIC_STATE_VIEWPORT` 与 `VK_DYNAMIC_STATE_SCISSOR`，`SetViewport` / `SetScissor` 直接调 Vulkan 动态设置。

### 3.8 `VulkanRHIModule.cpp`（模块入口、`FThreadedServer("RHI")`、帧提交）
- 模块声明：
  ```cpp
  static constexpr const char* KRHIDependencies[] = { "Platform", "Config", "Log", nullptr };
  MAHO_IMPLEMENT_MODULE(FVulkanRHIModule, "RHI", KRHIDependencies)
  ```
- `Startup`：
  - 注册 CVar：
    - `r.VSync`（int，默认 `1`，`ECVarFlags::Shipping`）；
    - `r.RHI.MaxFeatureLevel`（string，默认 `"HighEnd"`，`ECVarFlags::Shipping`）；
    - `r.RHI.Validation`（int，默认 `1`，`ECVarFlags::None`，Shipping 自动不注册）；
  - 启动 `FThreadedServer("RHI")`；
  - 向 `Context.Services.Register<Maho::IRHI>(this)` 注册服务。
- `Shutdown`：
  - 注销 `IRHI` 服务；
  - 调用 `ShutdownDevice()`（经 `Server.Invoke` 串行排空 GPU、释放 Swapchain/CommandPools/RenderPassCache/Resources/VMA/Device/Instance）；
  - 停止 `Server.Shutdown()`。
- **核心帧流程（`BeginFrameSlot` + `SubmitFrameAndPresent`）**：
  - `BeginFrameSlot(Slot)`（在 `Server.Invoke` 中执行）：
    1. `vkWaitForFences(Device, 1, &InFlightFences[Slot], VK_TRUE, UINT64_MAX)`（初始创建时为 `VK_FENCE_CREATE_SIGNALED_BIT`，第一轮立即通过）；
    2. `Resources.FlushDeferredDeletes(Slot)`；
    3. 对该 `Slot` 的全部 `W` 个 Worker Bucket 执行 `vkResetCommandPool` + `vkResetDescriptorPool` + `NextFreeIndex = 0` + `++SlotGeneration`；
    4. 重置该 `Slot` 的 `PresentCommandPool[Slot]`。
  - `SubmitFrameAndPresent(Slot, CommandLists, PresentSrcTexture)`（在 `Server.Invoke` 中执行）：
    1. 校验并解析所有传入的 `CommandLists` 为 `VkCommandBuffer` 列表；
    2. **Headless 或无 Swapchain / 窗口最小化分支**：
       - `vkResetFences(Device, 1, &InFlightFences[Slot])`；
       - 直接 `vkQueueSubmit`（提交用户 `CommandLists`，无 Wait/Signal Semaphore，Signal `InFlightFences[Slot]`）；返回 `true`；
    3. **正常窗口 Present 分支**：
       - 检查 `r.VSync` 或 `bResizeRequested`：若变化，先 `vkDeviceWaitIdle` 再 `Swapchain.Recreate(Width, Height, VSync)`（若此时 0×0 最小化，退化到上面的无 Present 提交分支保证 Fence 正确触发，防止下一轮 `BeginFrameSlot` 死锁！）；
       - `vkAcquireNextImageKHR(..., ImageAvailableSemaphores[Slot], VK_NULL_HANDLE, &ImageIndex)`：若返回 `VK_ERROR_OUT_OF_DATE_KHR`，立即重建 Swapchain 并安全降级提交（同样保证 `InFlightFences[Slot]` 被 Signal，绝不留下 Unsignaled Fence！）；
       - 若 `PresentSrcTexture.IsValid()`：在 `PresentCommandBuffer[Slot]` 中录制：
         - `RecordImageBarrier(SwapchainImage, Undefined -> TransferDst, bUseSync2)`；
         - `vkCmdBlitImage`（`PresentSrcTexture` in `TransferSrc` → `SwapchainImage` in `TransferDst`，`VK_FILTER_LINEAR`）；
         - `RecordImageBarrier(SwapchainImage, TransferDst -> Present, bUseSync2)`；
         - 把 `PresentCommandBuffer[Slot]` 追加到提交列表末尾；
       - `vkResetFences(Device, 1, &InFlightFences[Slot])`；
       - 一次 `vkQueueSubmit`：Wait `ImageAvailableSemaphores[Slot]`（`VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT`），Signal `RenderFinishedSemaphores[ImageIndex]`，Signal `InFlightFences[Slot]`；
       - `vkQueuePresentKHR`：Wait `RenderFinishedSemaphores[ImageIndex]`；若返回 `VK_ERROR_OUT_OF_DATE_KHR` / `VK_SUBOPTIMAL_KHR`，标记 `bResizeRequested = true` 待下帧重建。

> **死锁防坑铁律**：`BeginFrameSlot(Slot)` 每次都会等 `InFlightFences[Slot]`。因此 `SubmitFrameAndPresent(Slot, ...)` **无论走哪条分支（正常、Headless、最小化、OutOfDate），都必须确保退出时 `InFlightFences[Slot]` 处于即将被 Signal 或已 Signaled 状态**——只在确认真正执行 `vkQueueSubmit` 的那一刻才调用 `vkResetFences`！

---

## 4. 端到端验证工程：`Samples/RHIDemo/`

新增独立验证可执行文件 **`MahoRHIDemo`**（不动 M1 的 `MahoWindowDemo`），**严禁链接任何插件 `.lib`**（`add_dependencies(MahoRHIDemo Paths Name Config Log Platform RHI)`，只链接 `MahoRuntime` + 各 `*.Interfaces`）。

### 4.1 命令行参数
- `--headless`：无窗口 Headless 真 Vulkan 离屏模式；
- `--frames=N`：跑 `N` 帧后自动退出（交互模式不传或 `--frames=0` 则持续运行直到按 `ESC` 或点关闭）；
- `--feature-level=mobile|desktop|highend`：在调用 `RHI->InitializeForPlatform` 前把参数写入 `r.RHI.MaxFeatureLevel` CVar，实现单可执行文件实测双档！
- `--test-resize`：在自动化帧循环中（如第 10 帧）执行 `RHI->Resize(0, 0)`（模拟最小化 3 帧）再 `RHI->Resize(800, 450)`，验证最小化与动态 Resize 全程 0 Validation Error！

### 4.2 每帧验证内容（真实演练多核并行录制 + UBO + GPU 资源生命周期）
1. 乱序安装匿名插件：`StartupModules = { "RHI", "Log", "Platform", "Config", "Name", "Paths" }`（验证拓扑自动排序）；
2. 创建 960×540 窗口（或 Headless 上下文），按命令行设置 `r.RHI.MaxFeatureLevel`，调用 `RHI->InitializeForPlatform(K, Pool->GetParallelSlotCount())`；
3. 验证 `Capabilities` 与请求的档位一致：
   - `--feature-level=mobile` 时断言：`GetFeatureLevel() == Mobile`、`!Caps.bDynamicRendering`、`!Caps.bSynchronization2`；
   - `--feature-level=desktop` 时断言（在本机 Vulkan 1.3 显卡上）：`GetFeatureLevel() == Desktop`、`Caps.bDynamicRendering`、`Caps.bSynchronization2`；
4. 创建资源：
   - `PerSlot[K]` 离屏 `SceneColor`（`R8G8B8A8_UNorm`，`ColorAttachment | TransferSrc`）+ `SceneDepth`（`D32_SFloat`，`DepthStencilAttachment`）；
   - 一块 `GpuOnly` Buffer + 一块 `CpuToGpu` Uniform Buffer，实测 `UploadBuffer` 成功；
   - 若为非 Headless，同时验证 `GetNativeVulkanHandles().Device != nullptr`；
5. 每帧在 `FTaskSystem` 中并行提交：
   - 先调用 `RHI->BeginFrameSlot(Adv.Slot)`；
   - 在 `FWorkerPool` 上用 `TaskSystem->AddTask` 提交 **2 个并行命令录制任务**（验证同一帧多线程无锁调用 `AcquireCommandList(Adv.Slot, Pool->GetCurrentParallelSlot())`）：
     - Task A（`RHI.ClearScene`）：清屏渐变色（随帧号平滑变色：HSV/Sin 彩虹渐变）渲染到 `SceneColor[Slot]` + 清理 `SceneDepth[Slot]`，再转 `SceneColor[Slot]` 到 `TransferSrc`；
     - Task B（`RHI.AuxCmdList`）：录制一根空/辅助命令列表（检验多命令列表有序拼接提交与同 Worker 多列表分配）；
   - Task C（`RHI.SubmitPresent`，读取 Task A & Task B 的命令列表句柄，自动排在两者之后）：调用 `RHI->SubmitFrameAndPresent(Adv.Slot, CmdHandles, SceneColor[Slot])`；
   - 交互快捷键：按 `V` 热切 `r.VSync`（0 ↔ 1），按 `ESC` 优雅退出；
6. 退出收尾断言：
   - `TaskSystem->Wait()` → 销毁创建的 Buffer/Texture → `RHI->WaitIdle()` → `RHI->ShutdownDevice()`；
   - **硬断言 `RHI->GetValidationErrorCount() == 0`**（Debug / Release 下真 Vulkan Validation Layer 0 报错！）；
   - 运行期结束时 `Runtime.GetModules().InstalledCount() == 0`；
   - 打印 `[RHIDemo] level=<Mobile|Desktop|HighEnd> mode=<Win32|Headless> frames=<N> validationErrors=<E> checks=<C> failures=<F>`。

---

## 5. 本机编译与全矩阵验收命令

执行以下命令，确保 **5 个构建组合全部 0 Error / 0 Warning**，且 **`Desktop` 与 `Mobile` 双档 + 真窗口 + Headless + Resize + PE 导入表全部通过**：

```powershell
cd Maho

# 1. 配置 & 全 5 矩阵编译（0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2. Step 2.2 核心验收：Desktop & Mobile 双档真窗口 + Resize + Headless（Debug 下完整开启 Vulkan Validation Layer！）
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=desktop --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=mobile  --frames=30 --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=highend --frames=20
.\build\runtime\bin\Debug\MahoRHIDemo.exe --headless --feature-level=desktop --frames=20
.\build\runtime\bin\Debug\MahoRHIDemo.exe --headless --feature-level=mobile  --frames=20

# 3. Release / Shipping / Editor 验证（Shipping 验证无 Validation Layer 可正常运行）
.\build\runtime\bin\Release\MahoRHIDemo.exe  --feature-level=desktop --frames=30 --test-resize
.\build\runtime\bin\Release\MahoRHIDemo.exe  --feature-level=mobile  --frames=30 --test-resize
.\build\runtime\bin\Shipping\MahoRHIDemo.exe --feature-level=desktop --frames=30 --test-resize
.\build\runtime\bin\Shipping\MahoRHIDemo.exe --feature-level=mobile  --frames=30 --test-resize
.\build\runtime\bin\Shipping\MahoRHIDemo.exe --headless --feature-level=mobile --frames=20
.\build\editor\bin\Debug\MahoRHIDemo.exe     --feature-level=desktop --frames=20
.\build\editor\bin\Debug\MahoRHIDemo.exe     --feature-level=mobile  --frames=20

# 4. 回归原有 M0/M1/Step2.1 测试（0 failures）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10

# 5. PE 导入表硬核验证（dumpbin /DEPENDENTS）：
#    - RHI.dll         仅含 MahoCore.dll + vulkan-1.dll + CRT/KERNEL32（绝不含 Platform.dll / Config.dll / Log.dll）
#    - MahoRHIDemo.exe 仅含 MahoRuntime.dll + MahoCore.dll + CRT/KERNEL32（绝不含 RHI.dll / vulkan-1.dll / Platform.dll）
```

---

## 6. 完成定义（DoD）

- [ ] `Public/RHI/IRHI.h` 补齐 `ERHIFeatureLevel`、`FRHICapabilities`、`FRHINativeVulkanHandles`、`BindUniformBuffer`，依然零三方头泄露；
- [ ] `Plugins/GameEngine/RHI/Private/` 按 6 模块清晰拆分，独立编译为匿名插件 `RHI.dll`；
- [ ] **`Desktop` 档（Vulkan 1.3 Dynamic Rendering + Sync2）** 与 **`Mobile` 档（Vulkan 1.1 `RenderPassCache` + `FramebufferCache` + Legacy `vkCmdPipelineBarrier`）** 均在本机真机编译运行通过，且在开启 Vulkan Validation Layer 的 Debug/Release 下均为 **0 Validation Error**；
- [ ] 多核并行 `AcquireCommandList`、Per-Slot 延迟销毁、窗口 Resize + 0×0 最小化防御、`r.VSync` 热切、Headless 真 GPU 离屏提交全部实测通过；
- [ ] 全 5 构建矩阵 0 Error / 0 Warning / 0 Test Failures，PE 导入表核查零跨插件 `.lib` 导入；
- [ ] 同步更新 `docs/M2_HANDOFF.md` 的进度基线，汇报实测数据（含本机探测到的 `HighEnd` 硬件能力结果）。
