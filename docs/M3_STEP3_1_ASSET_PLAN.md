# Maho — M3 Step 3.1 执行文档（RHI 纹理采样/AlphaBlend + 异步 `Asset.dll` + 3D 贴图 + ECS 补丁）

> **红线**：严禁改 `Engine/Core/` 与 `Engine/Runtime/`；零跨插件 `.lib` 导入；三方/OS 库仅隔离在插件 `Private/`；用 `Type` 不用 `Kind`；全 5 矩阵 0 Error / 0 C++ Warning / 0 Validation Error。

---

## 1. 任务清单

### 1.1 顺手修补 Step 3.0 唯一小隐患（~10 行）
- `Plugins/GameEngine/World/Private/ArchetypeStorage.h` & `.cpp`：
  - 给 `FComponentRecord` 增加 `bool bLayoutRegistered = false;`；
  - `GetOrCreateLedgerToken` 建占位记录时置 `bLayoutRegistered = false`；
  - `RegisterComponent` 遇到已存在记录且 `!bLayoutRegistered` 时，填入真实 `Size`/`Alignment`/`Name` 并置 `bLayoutRegistered = true`（只有 `bLayoutRegistered == true` 且布局不同才报冲突）；
  - 在 `MahoSandbox` 补 1 条断言：对未注册组件先调用 `GetComponentLedgerToken<T>()`，再 `RegisterComponent<T>()`（非空结构体）必须成功。

### 1.2 RHI 最小增量补强（Desktop 1.3 & Mobile 1.1 双档同步实现！）
文件：`Plugins/GameEngine/RHI/Public/RHI/IRHI.h` 及 `Private/` 对应模块。

1. **`Public/RHI/IRHI.h` 增量（零三方头）**：
   - `enum class ERHISamplerType : std::uint8_t { LinearRepeat = 0, LinearClamp = 1, NearestRepeat = 2, NearestClamp = 3 };`
   - `inline constexpr std::uint32_t KMaxSampledTextureBindings = 4;`（Set 0 中紧接 UBO 之后：`binding = KMaxUniformBindings + slot`，即 `binding = 4..7`，**或者**放在 Set 0 `binding = 4..7` / Set 1？**明确约定**：放 **Set 0 `binding = 4..7`**，全档位只绑 1 个 Set 0！`FRHIGraphicsPipelineDesc` 新增：
     - `std::uint32_t SampledTextureBindingCount = 0;`（`0..KMaxSampledTextureBindings`，映射到 GLSL `layout(set = 0, binding = 4 + i) uniform sampler2D ...`）
     - `bool bAlphaBlend = false;`（`true` 时开启标准 Alpha 混合：`SrcAlpha / OneMinusSrcAlpha`，Alpha 通道 `One / OneMinusSrcAlpha`）
   - `IRHICommandList` 新增：
     - `virtual void BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture, ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;`（`Binding` 为 `0..KMaxSampledTextureBindings-1`，映射到 Set 0 `binding = KMaxUniformBindings + Binding`）
   - `IRHI` 新增：
     - `virtual bool UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData, const FRHITextureCopyRegion& Region = {}, ERHITextureState FinalState = ERHITextureState::ShaderRead) = 0;`
     - **语义**：RGBA8（4 字节/像素）或按格式大小，若 `Region.Extent == {0,0,0}` 则解析为该 mip 的完整宽高（`max(1, Width >> Mip)` × `max(1, Height >> Mip)`，绝不上传 1 纹素！）；在 RHI 线程通过临时 Staging Buffer 录一次性 Copy：`Undefined -> TransferDst -> vkCmdCopyBufferToImage -> FinalState`（遵循 `bSynchronization2` 双轨 Barrier），提交并等待 `UploadFence` 完成，再销毁 Staging Buffer。

2. **RHI `Private/` 实现要点**：
   - **4 个内置静态 `VkSampler`**（`LinearRepeat / LinearClamp / NearestRepeat / NearestClamp`）：在 `FVulkanResourceManager::Initialize` 创建、`Shutdown` 销毁；
   - **Set 0 Layout 缓存**：按 `(UniformCount, SampledTexCount)`（`5 × 5 = 25` 种，惰性或初始化创建）缓存 `VkDescriptorSetLayout`：`0..UniformCount-1` 为 `VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER`，`KMaxUniformBindings .. KMaxUniformBindings + SampledTexCount - 1` 为 `VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER`（`VK_SHADER_STAGE_FRAGMENT_BIT`）；
   - **`FVulkanCommandList` 瞬态 `VkDescriptorPool`**：`poolSizes` 同时包含 `UNIFORM_BUFFER (1024)` 和 `COMBINED_IMAGE_SAMPLER (1024)`；`FlushPendingDescriptors()` 在 `Draw`/`DrawIndexed` 前统一写入已绑定的 Uniform 和 CombinedImageSampler 并绑定 Set 0；
   - **`CreateGraphicsPipeline`**：当 `Desc.bAlphaBlend == true` 时设置 `ColorBlendAttachment.blendEnable = VK_TRUE`、`srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA`、`dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA`、`colorBlendOp = VK_BLEND_OP_ADD`、`srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE`、`dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA`、`alphaBlendOp = VK_BLEND_OP_ADD`；
   - **PSO 缓存哈希**：同步把 `SampledTextureBindingCount` 与 `bAlphaBlend` 纳入 `RenderModule.cpp` 的 `HashPipelineDesc` 与 `FPipelineCacheEntry`！

### 1.3 新增独立匿名插件 `Asset.dll`（`Plugins/GameEngine/Asset/`）
- **目录与 CMake**：
  - `Plugins/GameEngine/Asset/CMakeLists.txt`（挂入 `Plugins/GameEngine/CMakeLists.txt`）：
    - `maho_add_plugin(NAME Asset TYPE Runtime HEADERS Public/Asset/IAsset.h SOURCES Private/ImageDecoder.cpp Private/ObjLoader.cpp Private/AssetModule.cpp INTERFACE_DEPS RHI.Interfaces Render.Interfaces PRIVATE_DEPS Paths.Interfaces Name.Interfaces Log.Interfaces Math)`
    - Win32 下 `target_link_libraries(Asset PRIVATE windowscodecs ole32)`（仅 `PRIVATE`！零三方源码，零外网下载）。
  - 模块依赖：`{ "Paths", "Name", "Log", "RHI", "Render", nullptr }`。
- **`Public/Asset/IAsset.h`**（纯值句柄，零裸指针 `delete`）：
  - `enum class EAssetType : std::uint8_t { Unknown = 0, Texture2D = 1, StaticMesh = 2 };`
  - `enum class EAssetLoadState : std::uint8_t { Invalid = 0, Loading = 1, Ready = 2, Failed = 3 };`
  - `struct FAssetHandle { std::uint32_t Index = 0; std::uint32_t Generation = 0; constexpr bool IsValid() const noexcept { return Generation != 0; } ... };`
  - `struct FAssetInfo { FAssetHandle Handle; EAssetType Type; EAssetLoadState State; std::string Path; std::uint32_t Width = 0; std::uint32_t Height = 0; std::uint32_t MeshId = KInvalidMeshId; FRHITextureHandle TextureHandle{}; };`
  - `class IAssetService`：
    - `virtual bool Initialize() = 0;` / `virtual void Shutdown() = 0;`
    - `virtual FAssetHandle LoadTextureAsync(std::string_view VirtualOrPhysicalPath) = 0;`（幂等：同规范路径复用已有句柄；投递到独立 `FThreadedServer("AssetIO")` 异步解码 PNG/JPG/BMP 为 RGBA8，完成结果压入 `TMailbox`）
    - `virtual FAssetHandle LoadMeshAsync(std::string_view VirtualOrPhysicalPath) = 0;`（同上，异步解析 `.obj` 为 `FStaticMeshVertex` + `uint32_t` 索引）
    - `virtual FAssetHandle CreateCheckerTexture(std::string_view Name, std::uint32_t Width, std::uint32_t Height, std::uint32_t TileSize = 16) = 0;`（程序化生成并立即上传 GPU，供默认测试与无外部文件环境使用）
    - `virtual void PumpCompletedLoads() = 0;`（帧安全点调用：排干 `TMailbox`，把已解码的像素/网格通过 `IRHI::CreateTexture+UploadTexture` / `IRenderService::UploadStaticMesh` 上传到 GPU，更新句柄状态为 `Ready`）
    - `virtual void WaitForAllLoads() = 0;`（`AssetIO.Flush()` + `PumpCompletedLoads()`，供自动化测试同步等待）
    - `virtual bool ReleaseAsset(FAssetHandle Handle) = 0;`（销毁对应 GPU 纹理并递增代次）
    - `[[nodiscard]] virtual EAssetLoadState GetState(FAssetHandle Handle) const noexcept = 0;`
    - `[[nodiscard]] virtual FRHITextureHandle GetTexture(FAssetHandle Handle) const noexcept = 0;`
    - `[[nodiscard]] virtual std::uint32_t GetMeshId(FAssetHandle Handle) const noexcept = 0;`
    - `[[nodiscard]] virtual std::vector<FAssetInfo> ListAssets() const = 0;`
    - `[[nodiscard]] virtual std::size_t GetAssetCount() const noexcept = 0;`
    - `inline IAssetService* GetAssetService() noexcept { return GetService<IAssetService>(); }`
- **`Private/ImageDecoder.cpp`（Windows WIC）**：
  - 在 `AssetIO` 线程初始化/反初始化 `CoInitializeEx(nullptr, COINIT_MULTITHREADED)`，用 `IWICImagingFactory` 读取 PNG / JPG / BMP 并转换为 `GUID_WICPixelFormat32bppRGBA`；同时提供一个小型辅助函数 `WriteTestPng(path, w, h, rgba)`（或用 WIC 编码 PNG）供自动化测试生成临时真实 PNG 文件做端到端异步加载验证！
- **`Private/ObjLoader.cpp`**：
  - 轻量 `.obj` 解析器（支持 `v`、`vn`、`vt`、`f` 三角形/四边形扇形拆分，缺法线自动按面法线计算，保证生成合法 `FStaticMeshVertex` + 索引）。

### 1.4 `Components` + `SceneMirror` + `MeshFeature` 接通可选 2D 贴图
- `Components/Public/Components/StandardComponents.h`：
  - `FMeshRenderComponent` 增加 `FRHITextureHandle AlbedoTexture{};`（默认无效句柄 = 使用 1×1 纯白贴图，100% 兼容既有场景！需包含 `<RHI/IRHI.h>`，故 `Components/CMakeLists.txt` 给 `DEPS` 加上 `RHI.Interfaces`）。
- `SceneMirror/Public/SceneMirror/ISceneMirror.h` & `SceneMirrorModule.cpp`：
  - `FRenderPrimitive` 增加 `FRHITextureHandle AlbedoTexture{};`（保持 trivially copyable，并在 `WritePrimitives` 透传 `Meshes[Row].AlbedoTexture`）。
- `MeshFeatureModule.cpp`：
  - `InitializeResources` 创建一个 1×1 纯白 `R8G8B8A8_UNorm` 纹理（`Sampled | TransferDst` + `UploadTexture`）；`ReleaseResources` 销毁之；
  - Fragment Shader 新增 `layout(set = 0, binding = 4) uniform sampler2D uAlbedoMap;`，采样 `texture(uAlbedoMap, vUV)` 与 `vBaseColor` 相乘；
  - `PipelineDesc.SampledTextureBindingCount = 1`；
  - 绘制循环中按 `Primitive.AlbedoTexture`（无效则用 1×1 白纹理）调用 `Commands.BindSampledTexture(0, EffectiveTex, ERHISamplerType::LinearRepeat)`（尽量避免连续相同纹理重复绑定）。

---

## 2. 验收要求（全部必须本机实测通过）

1. **`MahoScene3DDemo` 升级**：
   - 安装列表中加入 `"Asset"`（11 个匿名插件乱序 `InstallBatch`）；
   - 初始化 `Asset->Initialize()`，创建 1 张程序化棋盘格纹理（绑定给地面 Plane 与一半 3D 物体），并在自动化测试中生成 1 张临时真实 `.png` + 1 个临时真实 `.obj` 通过 `LoadTextureAsync` / `LoadMeshAsync` → `WaitForAllLoads()` 异步加载并断言 `State == Ready`、纹理与 MeshId 有效且参与真实绘制（退出时清理临时文件与 `Asset->Shutdown()`）；
   - **Desktop（Vulkan 1.3）与 Mobile（Vulkan 1.1）双档** + `--headless` + `--test-hotreload` + `--test-resize` + `--dump-trace` 全部 **0 Failures / 0 Validation Error / 0 Validation Warning**！
2. **全 5 构建矩阵**（`runtime` Debug/Release/Shipping + `editor` Debug/Release）：0 Error / 0 C++ Warning；
3. **PE 导入表验证（`dumpbin /DEPENDENTS`）**：`Asset.dll` 仅含 `MahoCore.dll` + Windows 系统 DLL（`ole32`/`windowscodecs`/`KERNEL32`/CRT），绝不含 `RHI.dll` / `Render.dll` / `Paths.dll` / `Log.dll` / `Name.dll`；`MeshFeature.dll` / `MahoScene3DDemo.exe` 依然零插件导入；
4. **全量既有回归**：`MahoSandbox`（含新的先 Token 后注册断言）、`MahoWindowDemo`、`MahoRHIDemo` 全绿；
5. 同步更新 `docs/M3_HANDOFF.md` 写入 Step 3.1 交付摘要。
