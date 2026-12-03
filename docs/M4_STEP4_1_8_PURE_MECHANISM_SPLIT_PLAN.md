# Maho — 架构大纯化执行文档（`Asset` / `Render` 去应用层 + 引擎机制与项目插件彻底物理隔离）

> **核心目标**：一口气完成两件彻底的架构净化：
> 1. **彻底纯化 `Asset.dll` 与 `Render.dll`** —— 二者只保留纯粹的引擎机制，清除所有硬编码的具体资产格式（`stb_image`/OBJ/贴图/网格/材质/Prefab）、具体几何（Cube/Plane/Sphere）、具体顶点工厂（`FLocalVertexFactory`）、硬编码 GPU 镜像（`ResolveTextureAsset`/`ResolveMeshAsset`）、测试用 `TransientProbe` 与写死的编辑器 3-RT 拓扑；
> 2. **引擎机制插件 vs 项目应用插件彻底物理隔离**：
>    - `Plugins/` **仅保留 8 个零业务假设的纯引擎机制插件**：`Common/{Paths,Name,Config,Log}`、`Platform`、`Math`、`World`、`Asset`、`RHI`、`Render`、`UI`；
>    - 所有具体游戏、标准资产类型、3D 渲染套件、ImGui 翻译器与编辑器插件全部物理迁移到 **`Projects/DefaultGame/Plugins/`**（彻底删除 `Plugins/GameEngine/` 和 `Plugins/Editor/`！）。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Plugins/` 绝对纯洁性（静态审计必过！）**：
   - `Plugins/` 下**不存在** `GameEngine/` 或 `Editor/` 目录；
   - `Plugins/Asset/`：**零 `Math`、零 `stb_image`、零 OBJ、零 `RHI`、零 `Render`、零 `FTexture2DAsset`/`FStaticMeshAsset`/`FMaterialAsset`/`FPrefabAsset`**！只依赖 `MahoCore` + `PRIVATE: Paths/Name/Log.Interfaces`；
   - `Plugins/Render/`：**零 `Asset`、零 `BuiltinMeshes`、零 `LocalVertexFactory`、零 `TransientProbe`、零 `ViewportColor`/`GameCompositeColor`/`SetViewportRenderMode`/`SetSceneClearColor` 硬编码**！只提供纯粹的扁平 RDG + **通用具名持久 RT 机制** + 多流几何池 + `IVertexFactory` 注册表 + PSO 缓存 + GLSL→SPIR-V；
3. **零跨插件 `.lib` 导入（PE 导入表必查！）**：
   - `Asset.dll`、`Render.dll`、`StandardAssets.dll`、`RenderKit.dll`、`MeshFeature.dll`、`UIFeature.dll`、`AssimpImporter.dll`、`Editor*.dll`、`MahoSandbox.exe`、`MahoScene3DDemo.exe`、`MahoEditorApp.exe` 全部零跨插件 `.lib` 静态导入；
4. **`runtime` 预设依然零 Editor / 零 Assimp 产物**：`build/runtime/bin` 下 **0 个 `*Editor*` 或 `*Assimp*` 文件**；
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 目标物理目录树

```text

├── CMakeLists.txt                       # Engine/Core -> Plugins -> Engine/Runtime -> Projects/DefaultGame -> Samples
├── Engine/                              # [不动] Core + Runtime
├── Plugins/                             # [纯引擎机制插件：零应用层概念！]
│   ├── CMakeLists.txt                   #   Common / Platform / Math / World / Asset / RHI / Render / UI
│   ├── Common/                          #   Paths, Name, Config, Log
│   ├── Platform/                        #   Platform.dll
│   ├── Math/                            #   Math (INTERFACE)
│   ├── World/                           #   World.dll（从 Plugins/GameEngine/World 迁上）
│   ├── Asset/                           #   Asset.dll [纯化]（只含 IAsset.h + AssetContainer.h + AssetModule.cpp）
│   ├── RHI/                             #   RHI.dll（从 Plugins/GameEngine/RHI 迁上）
│   ├── Render/                          #   Render.dll [纯化]（只含 IRender.h + VertexFactory.h + RDGBuilder + ShaderCompiler + RenderModule.cpp）
│   └── UI/                              #   UI.dll（从 Plugins/GameEngine/UI 迁上）
├── Projects/                            # [物理隔离的具体项目侧代码]
│   └── DefaultGame/
│       ├── CMakeLists.txt
│       └── Plugins/
│           ├── StandardAssets/          #   [新 DLL] StandardAssets.dll + StandardAssets.Interfaces
│           │                            #     Public/StandardAssets/StandardAssets.h (FTexture2DAsset, FStaticMeshAsset, FMaterialAsset, FPrefabAsset + TAssetCodec + 程序化生成器 + IStandardAssetCodecService)
│           │                            #     Private/ (ImageDecoder[stb_image/stb_image_write], ObjLoader, StandardAssetsModule.cpp)
│           ├── Components/              #   [迁自 Plugins/GameEngine/Components]
│           ├── SceneMirror/             #   [迁自 Plugins/GameEngine/SceneMirror]
│           ├── RenderKit/               #   [新 DLL] RenderKit.dll + RenderKit.Interfaces
│           │                            #     Public/RenderKit/IRenderKit.h (具名RT名常量 + IRenderKitService + FLocalVertexFactoryTag)
│           │                            #     Private/ (LocalVertexFactory, BuiltinMeshes, RenderKitModule.cpp: GPU资产镜像 + 内置网格 + 具名RT管理 + Clear/TransientProbe Feature)
│           ├── MeshFeature/             #   [迁自 Plugins/GameEngine/MeshFeature]
│           ├── UIFeature/               #   [迁自 Plugins/GameEngine/UIFeature]
│           └── Editor/                  #   [迁自 Plugins/Editor，全部 TYPE Editor]
│               ├── CMakeLists.txt
│               ├── AssimpImporter/
│               ├── EditorCore/
│               ├── EditorViewport/
│               ├── EditorInspector/
│               ├── EditorConsole/
│               └── EditorPlugins/
└── Samples/                             # Sandbox / WindowDemo / RHIDemo / Scene3DDemo / EditorApp
```

> **重要**：迁移完成后，必须**彻底删除**旧的 `Plugins/GameEngine/` 和 `Plugins/Editor/` 目录，绝不留空壳！

---

## 2. 纯化后的两大引擎机制接口规范

### 2.1 纯化 `Plugins/Asset/`（只留纯通用机制！）
- **目录文件（仅 4 个源码/构建文件）**：
  - `CMakeLists.txt`：`HEADERS Public/Asset/IAsset.h Public/Asset/AssetContainer.h`，`SOURCES Private/AssetModule.cpp`，**无 `INTERFACE_DEPS`（零 `Math`！）**，`PRIVATE_DEPS Paths.Interfaces Name.Interfaces Log.Interfaces`；
  - `Public/Asset/AssetContainer.h`：**只保留** `FAssetGuid`、`MakeDeterministicGuid`、`GuidToString`、`ParseGuid`、`FMassetHeader`、`PackMasset`、`UnpackMassetHeader`、`UnwrapMassetPayload`、`IsMassetBytes` 以及通用字节读写小工具 `AssetContainerDetail::{FByteReader, AppendU32/U64/F32/String/Guid}`；**移除** `FMaterialAsset` 和 `FPrefabAsset`（迁到 `StandardAssets`！）；
  - `Public/Asset/IAsset.h`：**移除** `DecodeImageBytes`、`EncodePngBytes`、`DecodeObjBytes`、`EncodeObjBytes` 四个具体格式虚函数！其余全部泛型纯机制（`TAssetCodec<T>`、`ImportRawAsync`/`ImportAsync`/`ImportByGuidAsync`、`ExportBytesAsync`/`ExportAsync`/`ExportMassetRawAsync`/`ExportMassetAsync`、`RegisterAssetRaw`/`RegisterAsset`、`PumpCompleted`/`WaitForAll`、`ReleasePayload`/`ReleaseAsset`、`GetPayloadRaw`/`Get`、`FindByPath`/`Find`、`ScanContentRoot`/`FindRegistryEntry`/`ListRegistryEntries`、`ListAssets`/`GetAssetCount`）完整保留；
  - `Private/AssetModule.cpp`：删除所有 Image/OBJ 调用，保持纯 CPU 泛型异步线程 `FThreadedServer("AssetIO")` + `TMailbox` + GUID 注册表；
  - **删除** `Plugins/Asset/Private/ImageDecoder.*`、`ObjLoader.*`、`Public/Asset/StandardAssets.h`（全部迁到 `Projects/DefaultGame/Plugins/StandardAssets/`）。

### 2.2 纯化 `Plugins/Render/`（通用具名持久 RT + 扁平 RDG + 工厂注册表 + 多流池 + PSO 缓存）
- **目录文件（仅 6 个源码/构建文件）**：
  - `CMakeLists.txt`：`HEADERS Public/Render/IRender.h Public/Render/VertexFactory.h`，`SOURCES Private/ShaderCompiler.cpp Private/RDGBuilder.cpp Private/RenderModule.cpp`，`INTERFACE_DEPS Math RHI.Interfaces`（**移除 `Asset.Interfaces`！**），`PRIVATE_DEPS Platform.Interfaces Config.Interfaces Log.Interfaces` + 静态 `shaderc_combined(d).lib`；
  - `Public/Render/VertexFactory.h`：保留 `EVertexAttributeType`、`FVertexStream`、`FVertexStreamElement`、`FMeshGeometry`、`FVertexStreamUploadDesc`、`FMeshGeometryUploadDesc`、`EVertexFactoryPassType`、`FVertexInputLayout`、`IVertexFactory`；**移除** `FLocalVertexFactoryTag`（迁到 `RenderKit`！）；
  - `Public/Render/IRender.h`：
    - `ERenderFeatureStage` 增加 4 个通用阶段：
      ```cpp
      enum class ERenderFeatureStage : std::uint8_t
      {
          Setup       = 0, ///< 项目侧 RT 尺寸同步、清屏与基础帧准备（如 RenderKit）
          Scene3D     = 1, ///< 3D 几何与光照绘制
          PostProcess = 2, ///< 后处理
          UI          = 3, ///< UI 合成与覆盖层
      };
      ```
    - **`IRDGBuilder`（彻底删除硬编码的 `GetSceneColor/Depth` / `GetViewportColor/Depth/Extent` / `IsViewportSeparate` / `GetGameCompositeColor`！）**：
      ```cpp
      class IRDGBuilder
      {
      public:
          virtual ~IRDGBuilder() = default;

          virtual FTaskHandle AddPass(std::string_view Name,
              TUniqueFunction<FRDGExecuteFn(IRDGPassBuilder&)> SetupFn) = 0;

          virtual FRDGTextureHandle CreateTransientTexture(const FRHITextureDesc& Desc) = 0;

          /// @brief 将通过 IRenderService::CreateOrResizeRenderTarget 注册的具名持久 RT 导入本帧 RDG。
          ///        同帧内对同一 Name 多次调用幂等，返回完全相同的 FRDGTextureHandle（共享账本令牌与 TrackedState）。
          [[nodiscard]] virtual FRDGTextureHandle ImportRenderTarget(std::string_view Name) = 0;

          /// @brief 查询某个已导入/创建的 RDG 纹理本帧的尺寸与格式。
          [[nodiscard]] virtual FRHIExtent2D GetTextureExtent(FRDGTextureHandle Handle) const noexcept = 0;
          [[nodiscard]] virtual ERHIFormat   GetTextureFormat(FRDGTextureHandle Handle) const noexcept = 0;

          /// @brief 设置本帧 Render.PresentPass 最终 Blit 到 Swapchain 的 RDG 纹理句柄。
          virtual void SetPresentSource(FRDGTextureHandle Handle) = 0;
          [[nodiscard]] virtual FRDGTextureHandle GetPresentSource() const noexcept = 0;

          /// @brief 当前窗口/Swapchain 的实时尺寸（Headless 下为回退尺寸）。
          [[nodiscard]] virtual FRHIExtent2D GetSwapchainExtent() const noexcept = 0;
      };
      ```
    - **`IRenderService`（纯机制，零具体业务！）**：
      - 生命周期：`Initialize(FWorkerPool&, std::size_t FramesInFlight)` / `Shutdown()` / `IsInitialized()` / `GetFramesInFlight()`
      - Feature 注册：`RegisterFeature` / `UnregisterFeature` / `GetFeatureCount()`
      - 帧调度：`BuildFrame(FTaskSystem&, const FFrameAdvance&)` / `GetLastSubmitTaskHandle()` / `GetSwapchainExtent()`
      - **具名持久 RT 机制（取代所有硬编码的 SceneColor/ViewportColor/GameCompositeColor）**：
        - `virtual bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc) = 0;`（每 Slot 分配 1 张 RHI 纹理；若已存在且描述完全相同则为 O(1) no-op；若尺寸/格式变化则用 RHI 两轮延迟销毁重建）
        - `virtual bool DestroyRenderTarget(std::string_view Name) = 0;`
        - `[[nodiscard]] virtual bool HasRenderTarget(std::string_view Name) const noexcept = 0;`
        - `[[nodiscard]] virtual FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept = 0;`
        - `[[nodiscard]] virtual ERHIFormat GetRenderTargetFormat(std::string_view Name) const noexcept = 0;`
        - `[[nodiscard]] virtual FRHITextureHandle GetRenderTargetTexture(std::string_view Name, std::size_t Slot) const noexcept = 0;`
        - `[[nodiscard]] virtual std::size_t GetRenderTargetCount() const noexcept = 0;`
      - 多流几何池：`UploadMeshGeometry(const FMeshGeometryUploadDesc&)` / `GetMeshGeometry(std::uint32_t MeshId)`
      - 顶点工厂注册表：`RegisterVertexFactory` / `UnregisterVertexFactory` / `FindVertexFactory(const void* TypeId)` / `GetVertexFactoryCount()`（**移除** `GetDefaultVertexFactory()`——通用渲染器不预设默认工厂！）
      - 着色器与 PSO 缓存：`CompileGlslToSpirv` / `GetOrCreateGraphicsPipeline` / `GetCachedPipelineCount()`
      - **彻底删除**：`ResolveTextureAsset`、`ResolveMeshAsset`、`ReleaseAssetMirror`、`GetMirroredAssetCount`、`SetViewportRenderMode`、`IsViewportRenderMode`、`GetViewportExtent`、`GetViewportColorTexture`、`GetScene3DColorTexture`、`GetGameCompositeTexture`、`SetSceneClearColor`、`GetSceneColorFormat/DepthFormat`、`GetRenderExtent`！
  - `Private/RDGBuilder.h/.cpp`：
    - 每 Slot 维护固定 `std::array<FRDGSlotResource, 32>`：前 `KMaxNamedSlots = 16` 个槽动态按需给本帧 `ImportRenderTarget(Name)` 绑定，后 `16` 个槽给 `CreateTransientTexture(Desc)` 跨帧复用；
    - 帧开头 `PresentSource = {}`（由 `Setup` / `UI` 阶段 Feature 调用 `SetPresentSource` 指定）；`AddPresentPass` 若 `PresentSource.IsValid()` 则转 `TransferSrc` 并提交 Present，否则无 Present 提交！
  - **删除** `Plugins/Render/Private/BuiltinMeshes.*`、`LocalVertexFactory.*`（迁到 `Projects/DefaultGame/Plugins/RenderKit/`）。

---

## 3. 项目侧插件规范（`Projects/DefaultGame/Plugins/`）

### 3.1 `StandardAssets`（`StandardAssets.dll` + `StandardAssets.Interfaces`）
- **CMake**：`HEADERS Public/StandardAssets/StandardAssets.h`，`SOURCES Private/ImageDecoder.cpp Private/ObjLoader.cpp Private/StandardAssetsModule.cpp`，`INTERFACE_DEPS Asset.Interfaces Math`，`PRIVATE_DEPS Log.Interfaces`，`PRIVATE` include `${CMAKE_SOURCE_DIR}/ThirdParty/stb`；
- **模块依赖**：`{ "Asset", "Log", nullptr }`；
- **`Public/StandardAssets/StandardAssets.h`**：
  - 定义匿名服务 `IStandardAssetCodecService`（`DecodeImageBytes` / `EncodePngBytes` / `DecodeObjBytes` / `EncodeObjBytes` + `GetStandardAssetCodecs()`）；
  - 完整包含 `FTexture2DAsset`、`FStaticMeshAsset`、`FMaterialAsset`、`FPrefabAsset`、`UpdateMeshBounds`、4 个 `TAssetCodec<T>` 偏特化、`MakeCheckerTextureAsset` / `MakeGradientTextureAsset` / `MakePyramidMeshAsset`。

### 3.2 `RenderKit`（`RenderKit.dll` + `RenderKit.Interfaces`）
- **CMake**：`HEADERS Public/RenderKit/IRenderKit.h`，`SOURCES Private/LocalVertexFactory.cpp Private/BuiltinMeshes.cpp Private/RenderKitModule.cpp`，`INTERFACE_DEPS Render.Interfaces Asset.Interfaces StandardAssets.Interfaces RHI.Interfaces Math`，`PRIVATE_DEPS Config.Interfaces Log.Interfaces`；
- **模块依赖**：`{ "Render", "Asset", "StandardAssets", "RHI", "Config", "Log", nullptr }`；
- **`Public/RenderKit/IRenderKit.h`**：
  - 具名 RT 名称常量（所有项目侧 Feature 共享同一份名字，彻底消除硬编码）：
    - `KRTScene3DColor = "Scene3DColor"`
    - `KRTScene3DDepth = "Scene3DDepth"`
    - `KRTGameComposite = "GameCompositeColor"`
    - `KRTEditorCanvas = "EditorCanvasColor"`
  - `FLocalVertexFactoryTag`（从 `VertexFactory.h` 迁来）；
  - `IRenderKitService`（`GetRenderKit()`）：
    - `Initialize()` / `Shutdown()` / `IsInitialized()`（向 `Render` 注册 `FLocalVertexFactory`、上传内置 `Cube(0)/Plane(1)/Sphere(2)`、注册 `FRenderKitStageFeature`）；
    - `GetLocalVertexFactory()`；
    - `GetBuiltinMeshId(EBuiltinMesh)`（或固定占前 3 槽 `0/1/2` 兼容 `EBuiltinMesh`）；
    - **GPU 资产镜像（从 `Render` 迁来）**：`ResolveTextureAsset(FAssetHandle)`、`ResolveMeshAsset(FAssetHandle)`、`ReleaseAssetMirror(FAssetHandle)`、`GetMirroredAssetCount()`；
    - **项目 3-RT 管线控制（从 `Render` 迁来）**：
      - `SetViewportRenderMode(bool bEnabled, FRHIExtent2D ViewportExtent = {})` / `IsViewportRenderMode()` / `GetViewportExtent()`；
      - `GetRenderExtent()` / `GetSceneColorFormat()` / `GetSceneDepthFormat()`；
      - `GetViewportColorTexture(Slot)` / `GetScene3DColorTexture(Slot)` / `GetGameCompositeTexture(Slot)`；
      - `SetSceneClearColor(FRHIClearColor)` / `GetSceneClearColor()`；
      - `GetActive3DColorTargetName()` / `GetActive3DDepthTargetName()` / `GetCanvasColorTargetName()`；
  - **`FRenderKitStageFeature`（`ERenderFeatureStage::Setup`）**：
    - 每帧开始同步具名 RT 尺寸：
      - `"EditorCanvasColor"`（或窗口主画布 `SceneColor`）跟随 `RDG.GetSwapchainExtent()`；
      - `"Scene3DColor"` / `"Scene3DDepth"` 在独立 Viewport 模式下跟随 `ViewportExtent`，在 Game 模式下跟随 `SwapchainExtent`；
      - `"GameCompositeColor"` 跟随 `"Scene3DColor"` 尺寸；
    - 提交 `"Render.SceneClearPass"`（或 `"Render.ViewportClearPass"`，保留既有 Trace 名兼容测试！清 3D Color+Depth）+ 可选 `"Render.TransientProbe"`（验证 `RDG.CreateTransientTexture` 跨帧复用）+ 默认 `RDG.SetPresentSource(RDG.ImportRenderTarget("Scene3DColor"))`（保证热卸载 `UIFeature` 后仍直接呈现 3D 画面！）。

### 3.3 其余项目侧插件平滑迁移（`Projects/DefaultGame/Plugins/`）
- `Components`、`SceneMirror`、`MeshFeature`、`UIFeature`、`Editor/{AssimpImporter,EditorCore,EditorViewport,EditorInspector,EditorConsole,EditorPlugins}` 整体迁入 `Projects/DefaultGame/Plugins/`；
- `MeshFeature`：向 `Render->FindVertexFactory(TypeToken<FLocalVertexFactoryTag>())`（或 `GetRenderKit()->GetLocalVertexFactory()`）获取工厂；从 `RDG.ImportRenderTarget(KRTScene3DColor)` & `KRTScene3DDepth` 取 3D 靶；
- `UIFeature`：从 `RDG.ImportRenderTarget(KRTScene3DColor)`、`KRTGameComposite`、`KRTEditorCanvas` 组装三层独立 RT 合成链并调 `RDG.SetPresentSource(...)`；
- `EditorCore` / `EditorViewport` / `EditorPlugins`：通过 `GetRenderKit()` 调用 `SetViewportRenderMode`、`SetSceneClearColor`、`ResolveTextureAsset`、`GetGameCompositeTexture`；
- 样本 `Samples/Sandbox`、`Samples/Scene3DDemo`、`Samples/EditorApp`：
  - `Sandbox`：`TestGenericAssetPluginStandalone` 先单独测**纯 `Asset.dll`**（只装 `Paths/Name/Config/Log/Asset`，不装 `StandardAssets`，自定义二进制 `FCustomLevelManifest` 证明 `Asset.dll` 100% 独立）；再装上 `StandardAssets.dll` 测 PNG/BMP/TGA/OBJ/`.masset` 往返！
  - `Scene3DDemo` 与 `EditorApp`：在 `StartupModules` 中加入 `"StandardAssets"` 和 `"RenderKit"`，在 `Render->Initialize()` 后调 `RenderKit->Initialize()`，退出时先 `RenderKit->Shutdown()` 再 `Render->Shutdown()`！

---

## 4. 验收清单（全部本机实测）

1. **物理隔离硬核检查**：
   - `Test-Path Plugins/GameEngine` == `False`；
   - `Test-Path Plugins/Editor` == `False`；
   - `Plugins/` 仅存在 `Common, Platform, Math, World, Asset, RHI, Render, UI` 8 个纯机制目录；
   - `Asset.vcxproj` 的 `AdditionalIncludeDirectories` **不含** `Math` / `RHI` / `Render` / `stb` / `Projects`；
   - `Render.vcxproj` 的 `AdditionalIncludeDirectories` **不含** `Asset` / `Projects`；
   - `build/runtime/bin` 下 **0 个 `*Editor*` 或 `*Assimp*` 文件**；
2. **全 5 矩阵重新 configure + 编译**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **PE 导入表核查**（`dumpbin /DEPENDENTS`）：
   - `Asset.dll` / `Render.dll` / `StandardAssets.dll` / `RenderKit.dll` / `MeshFeature.dll` / `UIFeature.dll` / `AssimpImporter.dll` / `Editor*.dll` 全部仅依赖 `MahoCore.dll + CRT + KERNEL32`（零跨插件 `.lib`、零外部三方 DLL）；
4. **全量真机实测（0 Failures / 0 Validation Error / 0 Validation Warning）**：
   - `MahoSandbox`（5 矩阵全跑，含纯 `Asset.dll` 独立测试 + `StandardAssets.dll` 测试）；
   - `MahoEditorApp`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless，全开 `--test-assets --test-panels --test-hotreload --test-resize --test-menu --dump-trace`）；
   - `MahoScene3DDemo`（`runtime/Debug` Desktop & Mobile + `runtime/Shipping` Mobile + `--test-hotreload --test-resize --dump-trace`）；
   - `MahoRHIDemo` & `MahoWindowDemo`；
   - 拖拽压测 `Scripts/DragResizeStress.ps1` 验证 Release `MahoEditorApp` 依然 `hung=False`、0 failures、0 validation；
5. `Engine/Core/` 与 `Engine/Runtime/` 零改动；更新 `docs/M4_HANDOFF.md` 与 `README.md` 反映全新的 `Engine / Plugins / Projects/DefaultGame / Samples` 四层物理架构。
