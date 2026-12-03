# 执行单：① FNanoMeshAsset 持久化 + ② DefaultGame 改造成 NanoMesh + GPUDriven 管线

> 文档类型：架构设计与执行规范
> 工作目录：`<repo-root>`
> 前置基线：Commit `864e5b7`（NanoMesh 通用多属性流 + GPUDriven IVertexFactory 已验收提交）

---

## 一、硬性架构红线（全部不可违背）

1. **`Engine/`、`Plugins/Render/`、`Plugins/Asset/` 零改动**：严禁改动这三个目录下任何文件。
2. **纯 CPU 边界红线**：`Plugins/NanoMesh/` 严禁引入 `<RHI/IRHI.h>` 或 `<Render/VertexFactory.h>`；新增的持久化头 `Plugins/NanoMesh/Public/NanoMesh/NanoMeshCodec.h` 只允许包含 `<NanoMesh/INanoMesh.h>` 与 `<Asset/AssetContainer.h>`（纯值二进制头，零 RHI/零 Render/零三方库）。
3. **零跨插件 `.lib` 依赖**：`NanoMesh.dll`、`GPUDriven.dll`、`RenderKit.dll`、`MeshFeature.dll` 的 PE 导入表必须保持只有 `MahoCore.dll + CRT + KERNEL32.dll`。
4. **编辑纪律**：**严禁用 PowerShell `.Replace()` / `Set-Content` 修改任何 C++ / GLSL / CMake 文件**！必须全部使用 `edit` 或 `write` 工具。
5. **0 Error / 0 Warning（`/W4`）**，**0 Vulkan Validation Error / Warning**，**0 泄漏 GPU 句柄**。
6. **不要执行 `git commit`**（留给架构师统一验收后提交）。

---

## 二、任务 ①：`FNanoMeshAsset` 持久化（`.masset` 零解析二进制 Codec + Hub 注册）

### 设计原则
- **分离头文件以保纯度**：
  - `Plugins/NanoMesh/Public/NanoMesh/INanoMesh.h` 保持只依赖 `Math` + `Core`（零 `Asset` 依赖，纯计算调用方完全不受影响）；
  - 新建纯头文件 **`Plugins/NanoMesh/Public/NanoMesh/NanoMeshCodec.h`**（只 `#include <NanoMesh/INanoMesh.h>` 和 `<Asset/AssetContainer.h>`，复用 `AssetContainerDetail` 与 `PackMasset` / `UnpackMassetPayload` / `IsMassetBytes`）；
  - **`Plugins/NanoMesh/CMakeLists.txt`**：把 `Public/NanoMesh/NanoMeshCodec.h` 加入 `HEADERS`，并把 `Asset.Interfaces` 加入 `PRIVATE_DEPS`（**注意**：不要把 `Asset.Interfaces` 放 `INTERFACE_DEPS` 以免强制所有只用 `INanoMesh.h` 的目标拉入 Asset；只在需要持久化的模块里同时链接 `NanoMesh.Interfaces` + `Asset.Interfaces`，而 `Plugins/CMakeLists.txt` 里 `NanoMesh` 需在 `Asset` 之后，或者把 `NanoMesh` 挪到 `Asset` 之后、`GPUDriven` 之前——请检查 `Plugins/CMakeLists.txt`：`Asset` 在第 32 行、`Render` 在第 33 行、`GPUDriven` 在第 37 行，把 `add_subdirectory(NanoMesh)` 放到 `Asset` 之后、`GPUDriven` 之前即可让 `NanoMesh` 的 `PRIVATE_DEPS` 合法引用 `Asset.Interfaces`！）。

### 1. 二进制格式（`NanoMeshCodec.h`：`TAssetCodec<FNanoMeshAsset>`）
- `static constexpr std::string_view KTypeName = "FNanoMeshAsset";`
- `static constexpr std::uint32_t KNanoMeshPayloadVersion = 1;`
- **小端紧致零解析二进制 Payload 布局**：
  ```
  u32 Magic = 0x48534D4Eu ("NMSH")
  u32 Version = 1
  u32 LodCount
  f32 TotalBounds.Center.X, Y, Z, Radius   (16 B)
  u32 VertexCount
  u32 IndexCount
  u32 ClusterCount
  u32 GroupCount
  u32 AttributeStreamCount
  // Raw bulk arrays (zero-parse memcpy)
  FVec3[VertexCount]           Positions
  u32[IndexCount]              Indices
  // Cluster records (flat deterministic field-by-field OR verified trivially_copyable POD fields)
  For each Cluster (ClusterCount):
      u32 FirstIndex, IndexCount, VertexOffset, LodLevel, GroupId, GeneratingGroupId
      f32 Bounds(4), ParentBounds(4), SelfError, ParentError, NormalCone(4)
  For each Group (GroupCount):
      u32 FirstCluster, ClusterCount, LodLevel
      f32 Bounds(4), MaxParentError
  For each AttributeStream (AttributeStreamCount):
      u8  AttributeType
      u8  InterpolationType
      u16 Reserved (0)
      u32 ComponentCount   (must be in [1, 4])
      f32[VertexCount * ComponentCount] Data
  ```
- **严格校验（拒绝恶意/损坏/截断文件，绝不崩溃或越界分配）**：
  - 校验 Magic / Version / 剩余字节足够（防止 4GB OOM 攻击：`Reader.Has(...)` 必须在 `resize` 之前校验！）；
  - 校验 `VertexCount > 0 && IndexCount > 0 && (IndexCount % 3) == 0 && ClusterCount > 0`；
  - 校验所有 `Cluster.FirstIndex + Cluster.IndexCount <= IndexCount` 且所有 `Indices[i] < VertexCount`；
  - 校验所有 `AttributeStream` 的 `ComponentCount ∈ [1, 4]`、`AttributeType` 已知且无重复；
  - 解码成功后按 `AttributeType` 镜像还原 `Out.Normals` / `Out.UV0`（从 `Normal` / `UV0` 流拷贝，确保与 `BuildClusterHierarchy` 产出逐字节完全一致！）。
- **提供全部 3 个 `TAssetCodec` 入口**：
  - `EncodePayload(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)`（供 `IAssetService::ExportMassetAsync<FNanoMeshAsset>` 使用）
  - `Encode(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)`（封包成完整 `.masset` 字节供 `ExportAsync<FNanoMeshAsset>` 使用）
  - `Decode(std::span<const std::byte> Bytes, FNanoMeshAsset& Out)`（支持 `.masset` 封装输入）
- **运行时 Hub 自动注册（可选探测，零强依赖）**：
  - 在 `Plugins/NanoMesh/Private/NanoMeshModule.cpp` 中：
    - `Startup` 里探测 `if (IAssetService* Asset = GetAssetService()) { bCodecRegistered = Asset->RegisterAssetType<FNanoMeshAsset>(); }`；
    - `Shutdown` 里如果 `bCodecRegistered`，探测 `GetAssetService()` 并调用 `Asset->UnregisterAssetType<FNanoMeshAsset>()`；
    - **重要**：不要把 `"Asset"` 加进 `NanoMesh` 的强制模块依赖列表（保持 `NanoMesh` 可以脱离 `Asset` 独立安装运行，同时在 `Asset` 已安装时自动向 Hub 注册 `"FNanoMeshAsset"` 运行时解码器，从而支持 `RequestLoadAsync` 按 GUID/TypeName 流式加载！）。
    - **注意兼容性**：`Samples/Sandbox/Private/Main.cpp:3501` 在 `TestStandardAssetsHubStreaming` 里只安装了 `{Asset, StandardAssets, Log, Name, Paths, Config}`（未装 `NanoMesh`），所以 `GetRegisteredAssetTypeCount() == 4` 完全不受影响！

### 2. `MahoSandbox` 持久化端到端单测（`Samples/Sandbox/Private/Main.cpp`）
在 `TestNanoMeshPlugin()` 中新增持久化闭环验证：
1. **内存级 Pack / Unpack 往返**：
   - 将带 `Tangent / UV1 / Color / BoneIndices` 全部 6 条属性流的多层 `FNanoMeshAsset` 用 `TAssetCodec<FNanoMeshAsset>::Encode` → `Decode` 往返，逐字段断言：
     - `LodCount`、`TotalBounds`、`Positions`、`Normals`、`UV0`、`Indices`、`Clusters`、`Groups`、以及全部 6 条 `Attributes` 的类型/插值模式/分量数/原始浮点字节 **100% 逐字节一致**！
   - 负向校验：截断字节、篡改 Magic、篡改 Version、非法 `ComponentCount` 均安全返回 `false` 且清空输出。
2. **磁盘 `.masset` 异步落盘 + `ScanContentRoot` + `ImportByGuidAsync<FNanoMeshAsset>` + `RequestLoadAsync` 真实闭环**：
   - 联合安装 `{Paths, Config, Log, Name, Asset, NanoMesh}`，初始化 `IAssetService`；
   - 断言 `Asset->GetRegisteredAssetTypeCount() == 1`（`NanoMesh::Startup` 自动注册了 `"FNanoMeshAsset"`）；
   - 调用 `Asset->ExportMassetAsync<FNanoMeshAsset>(FilePath, Guid, {}, OriginalAsset)` 写入真实磁盘 `.masset` 文件并等待完成；
   - 调用 `Asset->ScanContentRoot(...)` 断言扫描到该 GUID 且 `TypeName == "FNanoMeshAsset"`；
   - 调用 `Asset->ImportByGuidAsync<FNanoMeshAsset>(Guid)` 异步加载回来，断言得到的 `LoadedAsset` 与 `OriginalAsset` **所有顶点/索引/Cluster/Group/6 条属性流逐字节相等**；
   - 卸载 `NanoMesh` 后断言 `Asset->GetRegisteredAssetTypeCount() == 0`（注销干净，无悬空 lambda）。

---

## 三、任务 ②：`DefaultGame` 正式改造成 `NanoMesh + GPUDriven` 管线

### 核心改造目标（消灭之前的 4 大短板）
此前 `MeshFeature::PublishToGPUDriven` 只是“演示性接管”：
1. 默认是 OFF（必须开 `MAHO_GPU_DRIVEN=1`），`DefaultGame` 默认还在走传统逐对象 `DrawIndexed`；
2. 把所有物体都硬编码画成了一个 8 顶点立方体（无视 `Plane` / `Sphere` / 导入的 `.obj` / `.gltf` 网格，也完全没用 `NanoMesh`）；
3. 完全无视 `Primitive.AlbedoTexture`（导致棋盘地面和 `.png` 贴图丢失）；
4. 忽略半透明/不透明区分，且 `GPUDriven` 在每帧 `AddDrawPass` 强制 `bClear = true`，会清掉 `RenderKit` 的深蓝背景（`KDefaultSceneClearColor = {0.08, 0.10, 0.14, 1.0}`）变成纯黑！

**本次改造全部彻底解决！**

### 1. 小幅增强 `Plugins/GPUDriven` 以支撑真实 `DefaultGame` 场景（不破坏任何既有测试！）
- **`Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h`**：
  - 在 `FGPUDrivenViewDesc` 增加一个带安全默认值的字段：
    ```cpp
    /// @brief Whether Phase 1 clears Color/Depth before drawing (`true` by default for standalone tests;
    ///        set `false` when an upstream Setup pass such as `RenderKit.SceneClearPass` already cleared
    ///        the targets with the project's backdrop colour).
    bool bClearTargets = true;
    ```
  - 在 `GPUDrivenModule.cpp`：
    - `FGPUDrivenViewState` 同步保存 `bClearTargets`；
    - `SetupPassesForFrame` 调用 `AddDrawPass(..., /*bClear=*/View.bClearTargets, ...)`！
    - **关键效果**：Standalone `RHIDemo` 默认 `bClearTargets = true`（零回归）；`DefaultGame` 设 `bClearTargets = false`，保留 `RenderKit` 清出的深蓝背景 `KDefaultSceneClearColor`，让 `AgentHost` 的 `captureOverBackdrop` 与背景色检测 100% 正常工作！
- **执行顺序保证（消除一帧延迟！）**：
  - 问题：`MeshFeature`（`Scene3D` 阶段）如果注册在 `GPUDriven` 之后，那么第 N 帧 `GPUDriven.SetupPassesForFrame` 先跑，读到的是上一帧（或首帧为空）的数据！
  - 解决：在 `Plugins/GPUDriven/Private/GPUDrivenModule.cpp` 或 `MeshFeature` 明确执行顺序——**最干净的方案**：
    - `RenderKit` 在 `ERenderFeatureStage::Setup` 阶段运行，`MeshFeature` 在 `Scene3D` 阶段运行。
    - 如果 `MeshFeature` 在 `Startup` 里注册时把 `MeshFeature` 的 `ERenderFeatureStage` 保持 `Scene3D`，而 `GPUDriven` 注册在 `Scene3D`：在 `StartupModules` 里只要 `MeshFeature` 先注册或 `GPUDriven` 怎么保证后跑？
    - **绝妙且与模块加载顺序完全无关的解法**：
      - 既然 `GPUDriven` 是被动的渲染引擎机制插件，让 `MeshFeature`（在 `Scene3D` 阶段）直接**控制何时发布**：或者在 `Plugins/GPUDriven/Public/GPUDriven/IGPUDriven.h` 增加一个可选的 `IGPUDrivenService::PublishFrameBeforeRender`？不，更简单！
      - 看 `Render.h`: `ERenderFeatureStage` 是 `Setup (0) -> Scene3D (1) -> PostProcess (2) -> UI (3)`！
      - `MeshFeature` 原本在 `SetupPasses` 里写的是“要么把数据推给 `GPUDriven`，要么自己录 `MeshFeature.DrawMeshes`”。如果 `MeshFeature` 走 `GPUDriven` 管线，只要在 `GPUDriven` 还没执行前把最新 Snapshot 推给它即可！
      - 怎么做到**完全无视模块加载顺序、同帧零延迟、且不改 `Plugins/Render/`**？
      - **看这里**：`GPUDriven` 的 `StageHook`（`EGPUDrivenStageType::Gather`）本来就是在 `GPUDriven::SetupPassesForFrame` 最开头运行的！但更直接的是：**在 `GPUDriven::SetupPassesForFrame` 最开头，在检查 `HasWork() || ViewCount == 0` 之前，先调用 `EGPUDrivenStageType::Gather` Hook！**
      - 验证一下这个架构有多漂亮：
        1. `MeshFeature` 在启用 `GPUDriven` 时向 `IGPUDrivenStageRegistry` 注册一个 `EGPUDrivenStageType::Gather` 钩子 `FDefaultGameGatherHook`；
        2. 无论 `GPUDriven` 和 `MeshFeature` 谁先加载、谁先注册、甚至中途热卸载重载 `MeshFeature`：
           - 当 `GPUDriven` 跑 `SetupPassesForFrame` 时，**第一步就回调 `Gather` Hook**；
           - `MeshFeature` 的 `Gather` Hook 从 `ISceneMirror` 拿到**当帧最新 Snapshot**，把真实几何体（通过 `NanoMesh` 构建）、真实贴图（通过 `IGPUDrivenMaterialRegistry` 注册 Bindless 材质）、真实实例（含增量 `UpdateInstances`）和当帧相机（`bClearTargets = false`）立刻发布给 `GPUDriven`；
           - 紧接着 `GPUDriven` 同一帧立刻 `Scatter → Cull → Draw → HZB → Phase2 → Draw2`，**真正做到首帧即出图、零延迟、完全顺序无关**！
        3. 与此同时，`MeshFeature::SetupPasses` 检测到 `GPUDriven` 已接管本帧时直接 `return`（不再重复画传统 Pass），而在 `GPUDriven` 未安装或开关关闭（`r.GPUDriven.Instances = 0`）时无缝回退传统 `MeshFeature.DrawMeshes`！
      - **检查一下 `RHIDemo` 里的 `Gather` 钩子断言**：之前 `GPUDrivenModule.cpp` 在 `HasWork() && ViewCount > 0` 检查之后才调 `Gather`，把它提前到检查之前（或仅当 `bResourcesReady && bPipelinesReady` 时先调 `Gather`，然后再检查 `HasWork() && ViewCount > 0`）：
        - 在 `RHIDemo` 里 `SetupPassesForFrame` 运行时 `bResourcesReady && bPipelinesReady` 始终为 `true`，`Gather` 每帧依然恰好调用 1 次，且在 `Gather` 执行时如果场景为空但 `Gather` 刚刚发布了新实例和 View，紧随其后的 `HasWork()` 立刻变 `true` 并同帧渲染！完全兼容 `RHIDemo` 全部断言！
        - 注意：为避免 `Gather` Hook 里调用 `Driven->Initialize(...)` 的鸡生蛋问题：`MeshFeature` 在自身 `InitializeResources` 或首次 `SetupPasses` 里确保 `Driven->Initialize(...)` 已就绪（并注册 `Gather` Hook），这样 `bResourcesReady && bPipelinesReady` 为 true，每帧 `Gather` Hook 100% 在 `GPUDriven` 录制之前同步当帧数据！

### 2. `RenderKit` 暴露真实 CPU 几何数据与 `NanoMesh` 资产桥接（`Projects/DefaultGame/Plugins/RenderKit/`）
- 当前 `RenderKit` 在 `BuiltinMeshes.cpp` 生成了真实的 `Cube`（24 顶点 6 面硬法线+切线+UV）、`Plane`（2×2 地面+UV）、`Sphere`（16×24 球体+切线+UV），并在 `ResolveMeshAsset` 上传了导入的 `FStaticMeshAsset`（`.obj` / `.gltf`），但之前没有暴露这些 MeshId 对应的 `FNanoMeshAsset` 给下游！
- **最小、极干净的扩展（`Projects/DefaultGame/Plugins/RenderKit/Public/RenderKit/IRenderKit.h` & `RenderKitModule.cpp` & `CMakeLists.txt`）**：
  - `RenderKit/CMakeLists.txt`：`INTERFACE_DEPS` 增加 `NanoMesh.Interfaces`（纯头文件，只含 `Math`，零 `.lib`！）。
  - `IRenderKitService` 新增 1 个查询方法：
    ```cpp
    /// @brief Returns the pure-CPU NanoMesh Cluster-LOD asset built for `MeshId`
    ///        (built-ins 0=Cube / 1=Plane / 2=Sphere and every resolved `FStaticMeshAsset`),
    ///        or `nullptr` when `NanoMesh.dll` is not installed or `MeshId` is unknown.
    [[nodiscard]] virtual std::shared_ptr<const FNanoMeshAsset> GetMeshNanoAsset(
        std::uint32_t MeshId) const noexcept = 0;
    ```
  - 在 `RenderKitModule.cpp`：
    - `UploadBuiltinMeshes()` 生成 `Cube / Plane / Sphere` 时，如果 `INanoMeshService* Nano = GetNanoMesh()` 可用，自动用 `Nano->BuildClusterHierarchy(...)`（带 `Positions / Normals / UV0` + `ExtraAttributes: Tangent`！）为每个内置网格构建 `std::shared_ptr<const FNanoMeshAsset>` 缓存在 `MeshNanoAssets[MeshId]`；
    - `ResolveMeshAsset(Handle)` 上传 `FStaticMeshAsset`（`.obj` / `.gltf`）时，在 `ReleasePayload(Handle)` 之前，同样如果 `GetNanoMesh() != nullptr`，自动为它构建 `FNanoMeshAsset`（含 `Positions / Normals / UV0 / Tangent`）缓存在 `MeshNanoAssets[MeshId]`！
    - `ReleaseAssetMirror` / `ReleaseAssetMirrors` / `Shutdown` 同步清理对应缓存项（热重载/卸载零残留！）。
    - **零回归**：如果进程没装 `NanoMesh.dll`（例如某些极简测试），`GetNanoMesh()` 返回 `nullptr`，`RenderKit` 照常工作，不报错！

### 3. `MeshFeature` 全面改造成 `NanoMesh + GPUDriven` 主管线（`Projects/DefaultGame/Plugins/MeshFeature/`）
- **`Projects/DefaultGame/Plugins/MeshFeature/CMakeLists.txt`**：
  - `PRIVATE_DEPS` 加上 `NanoMesh.Interfaces`（纯头文件接口，零 `.lib`）。
- **核心改造（`Projects/DefaultGame/Plugins/MeshFeature/Private/MeshFeatureModule.cpp`）**：
  1. **开关策略（Default ON，可一键切回旧路径对照）**：
     - 注册 CVar `r.GPUDriven.Instances`：**默认值改为 `true`**（`DefaultGame` 正式以 `NanoMesh + GPUDriven` 为主渲染管线！）。
     - 环境变量覆盖：`MAHO_GPU_DRIVEN=0` 可强制关回传统 `MeshFeature.DrawMeshes`（保留完整 A/B 回退能力）；`MAHO_GPU_DRIVEN=1` 强制开启；未设置时服从 CVar 默认值 `true`。
     - 若 `GetGPUDriven() == nullptr`（例如未安装 `GPUDriven.dll` 的测试），自动平滑回退传统 `MeshFeature.DrawMeshes`，绝不黑屏！
  2. **真实多网格 `NanoMesh` 注册与缓存（告别硬编码立方体！）**：
     - 维护 `std::unordered_map<std::uint32_t, FGPUDrivenNanoMeshHandle> RegisteredNanoMeshes;`（将 `RenderKit` 的每个 `MeshId`——`0=Cube, 1=Plane, 2=Sphere` 以及异步加载的 `.obj` / `.gltf` 资产 MeshId——映射为 `GPUDriven` 中的 `FGPUDrivenNanoMeshHandle`）；
     - 遇到未注册的 `Primitive.MeshId` 时：
       - 从 `Kit->GetMeshNanoAsset(Primitive.MeshId)` 拿该网格真实的 `FNanoMeshAsset`（带 `Tangent` 流的多层 Cluster-LOD DAG！）；
       - 调用 `Driven->RegisterNanoMesh(*NanoAsset)` 注册进 MegaPool；
       - 展开实例时调用 **`Driven->AppendNanoMeshInstances(Handle, Template, Instances)`**（每个物体的所有 Cluster 自动获得精确世界空间包围球与 LOD 切面能力！）。
     - 若某个网格暂无 `NanoAsset`（例如 `NanoMesh.dll` 未装），安全回退到内置 Cube 网格，不丢物体。
  3. **真实纹理材质映射（`IGPUDrivenMaterialRegistry` Bindless Albedo）**：
     - 维护 `std::unordered_map<std::uint64_t, std::uint32_t> TextureMaterialCache;`（将 `FRHITextureHandle` 打包键映射为 `MaterialId`）；
     - 若 `Primitive.AlbedoTexture.IsValid()` 且 `GetGPUDrivenMaterialRegistry() != nullptr`：
       - 首次见到该纹理时注册一个 `FGPUDrivenMaterialDesc{ BaseColor={1,1,1,1}, Albedo=Primitive.AlbedoTexture, Sampler=LinearRepeat }`，缓存其 `MaterialId`；
       - 实例的 `Template.MaterialId = MaterialId`、`Template.Tint = Primitive.BaseColor`（白色材质 × Albedo 贴图 × 物体 BaseColor，棋盘地面与导入 `.png` 贴图全部真实上屏！）；
     - 无贴图物体使用默认材质 `0` + `Template.Tint = Primitive.BaseColor`；
     - 在 `ReleaseResources` / `Shutdown` 时注销全部缓存材质与 `RegisteredNanoMeshes`（零泄漏，热重载后重新注册无残留！）。
  4. **通过 `EGPUDrivenStageType::Gather` Hook 保证同帧零延迟 + 增量 `UpdateInstances`**：
     - `MeshFeature` 实现轻量 `FDefaultGameGatherHook : public IGPUDrivenStageHook`（`GetStageType() == EGPUDrivenStageType::Gather`），在 `Startup` / `InitializeResources` 挂到 `IGPUDrivenStageRegistry`，在 `ReleaseResources` / `Shutdown` 摘除（**特别注意热重载安全：`MeshFeature` 卸载时必须先 `UnregisterHook`、清空 `Driven->SetInstances({})` 避免卸载后 `GPUDriven` 仍画残留物体！**）；
     - `View.bClearTargets = false`（保留 `RenderKit` 的深蓝背景色！）；
     - `View.FrustumPlanes` 正确提取，实例变更走增量 `UpdateInstances`（数量/布局不变时只散射变化行）。
  5. **默认 LOD 阈值**：初始化 `Driven` 时设置合适的 `SetLodErrorThreshold(0.005f)`，确保近处物体清晰、远处自动减面。

### 4. 适配 `DefaultGame` 两大宿主（`MahoScene3DDemo` 与 `MahoAgentHost`）
1. **`Samples/Scene3DDemo/CMakeLists.txt` & `Samples/Scene3DDemo/Private/Main.cpp`**：
   - CMake `add_dependencies` 增加 `NanoMesh GPUDriven`，`target_link_libraries` 增加 `GPUDriven.Interfaces`（纯头文件）。
   - `StartupModules` 增加 `"NanoMesh"`, `"GPUDriven"`（21 → 23 个匿名插件，更新 `InstalledCount() == 23` 与 `GetFeatureCount()` 断言：原 3 → 4，卸载 `MeshFeature` 后 `RenderKit + UIFeature + GPUDriven` = 3 等，精准核对 `--test-hotreload` 的特征计数！）；
   - **重要**：更新 `Scene3DDemo` 的 Trace / Timing 节点检查：当 `GPUDriven` 接管 3D 渲染时，3D Pass 名称是 `GPUDriven.Draw.0`（不再是 `MeshFeature.DrawMeshes`），Trace 顺序断言改为检查 **`GPUDriven.Draw.0`（或传统回退的 `MeshFeature.DrawMeshes`）严格早于 `UIFeature.DrawUI`**！
   - `GetCachedPipelineCount`：因为 `GPUDriven` 创建 1 个 3D 管线（而非传统 Opaque+Blend 2 个），请按实际数量更新对应断言（如 `>= 2`），不要用死数字误报。
2. **`Samples/AgentHost/CMakeLists.txt` & `Samples/AgentHost/Private/Main.cpp`**：
   - CMake `add_dependencies` 增加 `NanoMesh GPUDriven`（原本 `AgentHost/CMakeLists.txt:29` 甚至漏了 `GPUDriven` 构建顺序依赖！一并补齐），`target_link_libraries` 增加 `NanoMesh.Interfaces GPUDriven.Interfaces`（纯头文件）。
   - `StartupModules` 增加 `"NanoMesh"`（26 → 27 个匿名插件，更新 `InstalledCount() == 27`）；
   - `AgentHost` 的 B4 GPU Timing 与 Trace 顺序断言（`Main.cpp:788, 3079, 3550, 3643`）同样识别 **`GPUDriven.Draw.0` 或 `MeshFeature.DrawMeshes`**（因为现在默认就是 `NanoMesh + GPUDriven` 主管线，不再依赖 `MAHO_GPU_DRIVEN` 环境变量才放行！）；
   - 新增 2 条 `AgentHost` 正向验收断言（当默认走 `GPUDriven` 时）：
     - `GetNanoMesh() != nullptr && GetGPUDriven() != nullptr`；
     - 跑帧结束后 `GetGPUDriven()->GetLastFrameStats().Instances > 0` 且 `GetGPUDriven()->GetMeshRangeCount() >= 3`（证明 `Cube / Plane / Sphere` 真实多网格都已注册为 `NanoMesh` Cluster 并由 `GPUDriven` 渲染！）。

---

## 四、本机验收命令（执行器必须全部亲跑）

1. `cmake --preset runtime` 和 `cmake --preset editor`
2. `cmake --build --preset runtime-release --parallel`（0 error / 0 warning）
3. `cmake --build --preset runtime-shipping --target NanoMesh GPUDriven RenderKit MeshFeature MahoSandbox MahoRHIDemo MahoScene3DDemo --parallel`（0 error / 0 warning）
4. `cmake --build --preset editor-release --target NanoMesh GPUDriven RenderKit MeshFeature MahoMCP MahoAgentHost --parallel`（0 error / 0 warning）
5. `build\runtime\bin\Release\MahoSandbox.exe`（`failures=0`，包含新的 `FNanoMeshAsset` 内存+磁盘 `.masset`+Hub 注册单测）
6. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=6 --feature-level=highend`（`failures=0 validationErrors=0 validationWarnings=0`，0 leaked handles）
7. `build\runtime\bin\Release\MahoRHIDemo.exe --headless --frames=4 --feature-level=mobile`（`failures=0 validationErrors=0 validationWarnings=0`，0 leaked handles）
8. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=20 --test-hotreload --dump-trace=build\runtime\bin\Release\Saved\scene3d_trace.json`（**默认开启 `NanoMesh + GPUDriven`！** `failures=0 validationErrors=0 validationWarnings=0`，0 leaked handles，且热重载 + Trace 顺序全过）
9. `build\runtime\bin\Release\MahoScene3DDemo.exe --headless --frames=6 --feature-level=mobile`（Mobile 1.1 档下 `DefaultGame` 的 `NanoMesh + GPUDriven` 也 0 错通过！）
10. `build\editor\bin\Release\MahoAgentHost.exe --headless --frames=12 --test-assets --test-capture`（**不设环境变量，默认走 `NanoMesh + GPUDriven`！** 验证真实渲染出 3D 场景 + 棋盘贴图 + 异步 `.obj`/`.png` 资产 + 截图 `captureNonBlack > 0 && captureOverBackdrop > 0`、`validationErrors=0`、0 leaked handles！）
11. `git diff --stat -- Engine/ Plugins/Render/ Plugins/Asset/` 必须为空；`dumpbin /DEPENDENTS` 核实 `NanoMesh.dll`、`GPUDriven.dll`、`RenderKit.dll`、`MeshFeature.dll` 零跨插件 `.lib`。
