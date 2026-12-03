# Maho — M4 Step 4.1 执行文档（接入 Assimp + stb_image 导入库 + `.masset` 引擎原生资产容器）

> **目标**：把 **Assimp（模型导入库）** 和 **`stb_image` + `stb_image_write`（跨平台全格式图像导入/导出库）** 接入 Maho，并同步把 UE 风格的 **`.masset` 统一引擎原生资产容器（带 `FAssetGuid` + 依赖表）** 落地，使任意 DCC 文件（`.glb`/`.gltf`/`.fbx`/`.obj`/`.png`/`.jpg`/`.tga`/`.bmp`/`.hdr`）都能被一键导入拆解为引擎原生 `.masset` 文件落盘到 `Content/`，再由 Runtime / Editor 无 Assimp 依赖直接异步加载！  
> **本阶段不做**：不做双击打开资产细节/3D 预览面板，不做 Content Browser 拖入 Viewport UI（留作下一步 Step 4.2）。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **第三方库严格隔离**：
   - `stb_image.h` / `stb_image_write.h` 放在 `ThirdParty/stb/`，**仅**由 `Asset/Private/ImageDecoder.cpp` 私有包含（替换掉原 Win32-only 的 WIC，使 `Asset.dll` 彻底跨平台、零 `ole32.dll` / `windowscodecs` 导入，且支持 PNG / JPG / TGA / BMP / PSD / GIF / HDR！）；
   - `assimp`（tag `v5.4.3`）浅克隆到 `ThirdParty/assimp/`，**仅**由新插件 **`Plugins/Editor/AssimpImporter/`（`TYPE Editor`！）** `PRIVATE` 静态链接；
   - **`runtime` 预设产物中绝对不得编译 Assimp、不得存在 `AssimpImporter.dll`！**（Runtime 游戏只需要读取已导入好的 `.masset` 引擎资产，零 Assimp 体积与依赖！）；
   - 所有 `Public/` 头文件保持 **绝对零三方头**（无 `<assimp/...>`、无 `<stb_image.h>`、无 `Windows.h`）；
3. **零跨插件 `.lib` 导入（PE 导入表必查！）**：
   - `Asset.dll`：仅含 `MahoCore.dll + CRT + KERNEL32`（连之前的 `ole32.dll` 也清掉了！）；
   - `AssimpImporter.dll`（仅 `editor` 预设）：仅含 `MahoCore.dll + CRT + KERNEL32`（静态吸收 `assimp` + `zlibstatic`，零外部三方 DLL！）；
4. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**（对三方源码目录 `ThirdParty/assimp` 和 `stb_*.h` 作用域内屏蔽三方告警，绝不全局降级本项目 `/W4`）。

---

## 1. 获取第三方源码（本机网络已确认通畅）

1. **拉取 `stb`（仅 2 个单头文件 + LICENSE）**：
   - 从 `https://github.com/nothings/stb.git`（`--depth 1`）提取 `stb_image.h`、`stb_image_write.h`、`LICENSE` 到 `ThirdParty/stb/`（删除多余文件和 `.git`）；
2. **拉取 `assimp v5.4.3`**：
   - `git clone --depth 1 --branch v5.4.3 https://github.com/assimp/assimp.git ThirdParty/assimp`（克隆完删除 `ThirdParty/assimp/.git` 保持仓库干净）；
   - **CMake 极速裁剪配置**（写在 `Plugins/Editor/AssimpImporter/CMakeLists.txt` 且在 `MAHO_TARGET_TYPE STREQUAL "Editor"` 分支内才 `add_subdirectory`！）：
     ```cmake
     set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_TESTS OFF CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_ASSIMP_TOOLS OFF CACHE BOOL "" FORCE)
     set(ASSIMP_INSTALL OFF CACHE BOOL "" FORCE)
     set(ASSIMP_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
     set(ASSIMP_NO_EXPORT ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_ZLIB ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_ALL_IMPORTERS_BY_DEFAULT OFF CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_OBJ_IMPORTER ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_FBX_IMPORTER ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_GLTF_IMPORTER ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_STL_IMPORTER ON CACHE BOOL "" FORCE)
     set(ASSIMP_BUILD_PLY_IMPORTER ON CACHE BOOL "" FORCE)
     ```
   - **重要**：给 `assimp` / `zlibstatic` 目标在 MSVC 下追加 `target_compile_options(... PRIVATE /W0)`，确保主工程保持零警告！同时注意 `BUILD_SHARED_LIBS` 不要污染上层 `maho_add_plugin`（`maho_add_plugin` 显式写 `add_library(... SHARED ...)`，并在调用前后确保不影响其他目标，推荐在 `AssimpImporter/CMakeLists.txt` 用局部变量或恢复原值）。

---

## 2. 需要新增 / 修改的文件清单

### 新增文件
1. `ThirdParty/stb/stb_image.h`、`stb_image_write.h`、`LICENSE`
2. `ThirdParty/assimp/`（v5.4.3 源码）
3. `Plugins/GameEngine/Asset/Public/Asset/AssetContainer.h`（`.masset` 统一引擎原生资产头 + 128-bit `FAssetGuid` + 读写辅助 + `FMaterialAsset` + `FPrefabAsset` + 它们的 `TAssetCodec`）
4. `Plugins/Editor/AssimpImporter/CMakeLists.txt`（`TYPE Editor`，仅 Editor 预设编译 Assimp！）
5. `Plugins/Editor/AssimpImporter/Public/AssimpImporter/IAssimpImporter.h`（纯接口：`FAssimpImportOptions`、`FAssimpImportResult`、`IAssimpImporterService`）
6. `Plugins/Editor/AssimpImporter/Private/AssimpImporterModule.cpp`（唯一 `#include <assimp/...>` 的 TU：解析 `.glb`/`.gltf`/`.fbx`/`.obj` → 拆解导出 `T_*.masset` + `M_*.masset` + `SM_*.masset` + `PF_*.masset` 到目标目录）

### 修改文件
1. `Plugins/GameEngine/Asset/CMakeLists.txt`：
   - 接入 `PRIVATE "${CMAKE_SOURCE_DIR}/ThirdParty/stb"`；
   - **移除** `target_link_libraries(Asset PRIVATE windowscodecs ole32)`（彻底跨平台零 OS COM 依赖！）；
   - 加入 `Public/Asset/AssetContainer.h`；
2. `Plugins/GameEngine/Asset/Private/ImageDecoder.h` & `.cpp`：
   - 改为 `stb_image` 解码（支持 PNG / JPG / TGA / BMP / GIF / PSD / HDR；8-bit 输出 `RGBA8`，HDR 输出 `RGBA32F` 或可提供 `DecodeImageBytes` + `DecodeHdrImageBytes`）；
   - `stb_image_write` 实现 `EncodePngBytes`（写内存回调直接进 `std::vector<std::byte>`，彻底告别 WIC BGRA 通道坑与定长流重试！）；
   - `AssetModule.cpp` 移除 `CoInitializeEx`/`CoUninitialize`；
3. `Plugins/GameEngine/Asset/Public/Asset/IAsset.h` & `StandardAssets.h` & `Private/AssetModule.cpp`：
   - 在 `FStaticMeshAsset` / `FMeshVertexData` 保持 32B 兼容基础上，给 `FStaticMeshAsset` 补充可选 `FVec3 BoundsMin / BoundsMax`（AABB，默认 `{0,0,0}`）与 `FAssetGuid DefaultMaterialGuid{}`（可选）；
   - 在 `IAssetService` 增加 `FAssetRegistry` 轻量索引接口（扫描指定 `Content/` 目录只读 `.masset` 头，维护 `GUID ↔ 路径 / TypeName / Dependencies`，并支持 `ImportByGuidAsync<T>(FAssetGuid)` 与 `ExportMassetAsync<T>(DestPath, Guid, Deps, Asset)`）；
   - `FTexture2DAsset` / `FStaticMeshAsset` / `FMaterialAsset` / `FPrefabAsset` 全部支持直接从 `.masset` 引擎二进制容器**极速零解析加载**（同时保留从原始 `.png`/`.jpg`/`.tga`/`.obj` 的直接 `ImportAsync<T>` 兼容！）；
4. `Plugins/Editor/CMakeLists.txt`：追加 `add_subdirectory(AssimpImporter)`；
5. `Samples/Sandbox/Private/Main.cpp`：扩展纯 CLI 资产测试（`stb_image` 多格式 PNG/TGA/BMP/JPG + `.masset` 容器读写 + `FAssetGuid` 注册表扫描 + 改路径仍按 GUID 加载 + `FMaterialAsset` / `FPrefabAsset` 往返）；
6. `Samples/EditorApp/CMakeLists.txt` & `Private/Main.cpp`：安装列表中加入 `"AssimpImporter"`（19 个匿名插件乱序安装！），在 `--test-assets` 中：
   - 生成一份真实规范的 **`.gltf`（含内嵌 base64 buffer + 2 个带层级节点的 Mesh + PBR 材质 + 内嵌 PNG 贴图！）** 与一份 **`.obj`**；
   - 通过 `IAssimpImporterService::ImportFileToContent(SourcePath, OutputContentDir, Options)` 将其导入拆解成真实的引擎原生 `.masset` 文件群（`T_*.masset`、`M_*.masset`、`SM_*.masset`、`PF_*.masset`）落盘；
   - 调用 `Asset->ScanContentRoot(OutputContentDir)` 索引全部 `.masset`；
   - 按 `GUID` 通过 `Asset->ImportByGuidAsync<FPrefabAsset>` → 递归加载依赖的 `FStaticMeshAsset`、`FMaterialAsset`、`FTexture2DAsset` → 通过 `Render->ResolveMeshAsset` / `ResolveTextureAsset` 上传 GPU 并真正实例化进 `World` ECS 参与 3D 渲染（退出清理临时目录）！
7. `docs/M4_HANDOFF.md`（新建）：记录 Step 4.1（Assimp + `stb_image` + `.masset` 容器）交付报告与全矩阵实测数据。

---

## 3. 详细数据结构与接口设计

### 3.1 `Public/Asset/AssetContainer.h`（统一 `.masset` 引擎原生资产封装）

1. **`FAssetGuid`（128-bit 值类型）**：
   ```cpp
   struct FAssetGuid
   {
       std::uint64_t High = 0;
       std::uint64_t Low  = 0;

       [[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
       [[nodiscard]] constexpr bool operator==(const FAssetGuid&) const noexcept = default;
       [[nodiscard]] constexpr bool operator!=(const FAssetGuid&) const noexcept = default;
       [[nodiscard]] constexpr bool operator<(const FAssetGuid& Rhs) const noexcept
       {
           return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
       }
   };
   ```
   - 提供确定性生成 `MakeDeterministicGuid(std::string_view Seed)`（FNV-1a / SplitMix64 双 64 位哈希，**同一虚拟路径或源文件名+子资产名生成稳定 GUID**，重导入不会破坏已有场景引用！）以及十六进制字符串转换 `GuidToString` / `ParseGuid`。

2. **`.masset` 二进制格式（小端，紧凑高效）**：
   ```text
   Magic[4]          = "MAST"
   Version (u32)     = 1
   Guid.High (u64), Guid.Low (u64)
   TypeNameLen (u32) + TypeName UTF-8 bytes
   DepCount (u32)    + DepCount × (u64 High, u64 Low)
   PayloadBytes (u64) + Payload raw bytes
   ```
   - 提供纯头文件工具函数：
     - `PackMasset(const FMassetHeader& Header, std::span<const std::byte> Payload, std::vector<std::byte>& OutBytes)`
     - `UnpackMassetHeader(std::span<const std::byte> Bytes, FMassetHeader& OutHeader, std::size_t& OutPayloadOffset)`（`ScanContentRoot` 只读文件前几百字节即可解析 Header，毫秒级扫描！）
     - `IsMassetBytes(std::span<const std::byte> Bytes)`（判断前 4 字节是否为 `"MAST"`）。

3. **标准引擎原生资产类型（全部纯 CPU、零 RHI/Render）**：
   - **`FTexture2DAsset` 升级二进制编码**：在 `TAssetCodec<FTexture2DAsset>` 中：
     - `Decode`：若 `IsMassetBytes(Bytes)` 则直接解包 `.masset` 内的 `Width(u32) + Height(u32) + FormatFlags(u32) + Rgba8`（**零 PNG 解压开销！**）；否则走 `stb_image` 解码 PNG/JPG/TGA/BMP/HDR；
     - `EncodeBinary` / `Encode`：支持原生二进制与 PNG 两种编码。
   - **`FStaticMeshAsset`**：
     - 增补 `FVec3 BoundsMin{}`、`FVec3 BoundsMax{}`、`FAssetGuid DefaultMaterialGuid{}`；
     - `Decode`：若 `IsMassetBytes(Bytes)` 则直接 `memcpy` 顶点数组 + 索引数组 + AABB + `DefaultMaterialGuid`（**零文本解析开销！**）；否则走原 `.obj` 解码。
   - **`FMaterialAsset`**：
     ```cpp
     struct FMaterialAsset
     {
         std::string Name;
         FVec4       BaseColor        = { 1.0f, 1.0f, 1.0f, 1.0f };
         FVec3       EmissiveColor    = { 0.0f, 0.0f, 0.0f };
         float       Metallic         = 0.0f;
         float       Roughness        = 0.5f;
         bool        bDoubleSided     = false;
         bool        bAlphaBlend      = false;
         FAssetGuid  AlbedoTextureGuid{};
         FAssetGuid  NormalTextureGuid{};
         FAssetGuid  OrmTextureGuid{}; // Occlusion-Roughness-Metallic
     };
     ```
     - 特化 `TAssetCodec<FMaterialAsset>`（读写 `.masset` 二进制格式）。
   - **`FPrefabAsset`**：
     ```cpp
     struct FPrefabNode
     {
         std::string  Name;
         std::int32_t ParentIndex = -1; // -1 == root
         FVec3        LocalPosition{ 0.0f, 0.0f, 0.0f };
         FVec3        LocalRotationEuler{ 0.0f, 0.0f, 0.0f };
         FVec3        LocalScale{ 1.0f, 1.0f, 1.0f };
         FAssetGuid   MeshGuid{};       // 可为空（纯空变换节点）
         FAssetGuid   MaterialGuid{};   // 覆盖网格默认材质，为空则用网格的 DefaultMaterialGuid
     };

     struct FPrefabAsset
     {
         std::string              Name;
         std::vector<FPrefabNode> Nodes;
     };
     ```
     - 特化 `TAssetCodec<FPrefabAsset>`（读写 `.masset` 二进制格式）。

### 3.2 `IAssetService` 增量（`AssetRegistry` + GUID 加载 + `.masset` 导出）
- `struct FAssetRegistryEntry { FAssetGuid Guid; std::string TypeName; std::string PhysicalPath; std::string VirtualPath; std::vector<FAssetGuid> Dependencies; };`
- 新增纯虚方法：
  - `virtual std::size_t ScanContentRoot(std::string_view VirtualOrPhysicalDir) = 0;`（递归扫描 `*.masset`，只读 Header 填充/更新注册表，返回扫描到的资产数）
  - `[[nodiscard]] virtual bool FindRegistryEntry(FAssetGuid Guid, FAssetRegistryEntry& OutEntry) const = 0;`
  - `[[nodiscard]] virtual std::vector<FAssetRegistryEntry> ListRegistryEntries(std::string_view FilterTypeName = {}) const = 0;`
  - `virtual FAssetExportHandle ExportMassetRawAsync(std::string_view DestinationPath, const FMassetHeader& Header, std::vector<std::byte> PayloadBytes) = 0;`
  - 模板糖：`ImportByGuidAsync<TAsset>(FAssetGuid Guid)`（查注册表拿路径 → 调 `ImportAsync<TAsset>`）与 `ExportMassetAsync<TAsset>(DestPath, Guid, Deps, const TAsset&)`。

### 3.3 `Plugins/Editor/AssimpImporter/`（`TYPE Editor`，零泄露）
- **模块依赖**：`{ "Asset", "Paths", "Log", nullptr }`；
- **`Public/AssimpImporter/IAssimpImporter.h`**：
  ```cpp
  struct FAssimpImportOptions
  {
      bool  bFlipUVs             = true;  // Vulkan Y-down UV
      bool  bGenerateNormals     = true;
      bool  bCalcTangentSpace    = true;
      bool  bMergeMeshes         = false; // false = 按 aiMesh 拆分多个 SM_*.masset + 生成 PF_*.masset
      float UniformScale         = 1.0f;
  };

  struct FAssimpImportResult
  {
      bool                    bSucceeded = false;
      std::string             ErrorMessage;
      FAssetGuid              PrefabGuid{};
      std::vector<FAssetGuid> TextureGuids;
      std::vector<FAssetGuid> MaterialGuids;
      std::vector<FAssetGuid> MeshGuids;
      std::vector<std::string> WrittenFiles;
  };

  class IAssimpImporterService
  {
  public:
      virtual ~IAssimpImporterService() = default;

      /// @brief 读取外部 DCC 模型文件（.fbx/.glb/.gltf/.obj/.stl/.ply），将其拆解为引擎原生 .masset 文件
      ///        （T_*.masset, M_*.masset, SM_*.masset, PF_*.masset）写入 OutputDir，并自动刷新 AssetRegistry。
      ///        绝不直接修改任何 World/ECS 实体！
      virtual FAssimpImportResult ImportModelToContent(
          std::string_view SourceDccPath,
          std::string_view OutputContentDir,
          const FAssimpImportOptions& Options = {}) = 0;

      /// @brief 读取外部图像文件（.png/.jpg/.tga/.bmp/.hdr），经 stb_image 解码并导出为 T_*.masset 引擎原生资产。
      virtual FAssimpImportResult ImportImageToContent(
          std::string_view SourceImagePath,
          std::string_view OutputContentDir) = 0;

      [[nodiscard]] virtual std::vector<std::string> GetSupportedModelExtensions() const = 0;
      [[nodiscard]] virtual std::vector<std::string> GetSupportedImageExtensions() const = 0;
  };

  [[nodiscard]] inline IAssimpImporterService* GetAssimpImporter() noexcept
  {
      return GetService<IAssimpImporterService>();
  }
  ```
- **`Private/AssimpImporterModule.cpp` 实现要点**：
  1. `Assimp::Importer` 配置：`aiProcess_Triangulate | aiProcess_JoinIdenticalVertices | aiProcess_GenBoundingBoxes | aiProcess_SortByPType | aiProcess_PreTransformVertices(仅 bMergeMeshes)` + 按 Options 加 `aiProcess_FlipUVs` / `aiProcess_GenSmoothNormals` / `aiProcess_CalcTangentSpace`；
  2. **贴图提取**：
     - 处理 `Scene->mTextures[]` 内嵌贴图（支持 `*0` 索引引用及路径匹配：`mHeight == 0` 压缩字节流交给 `Asset->DecodeImageBytes`（`stb_image`），`mHeight > 0` 原始 `aiTexel` BGRA→RGBA 转存）；
     - 处理外部相对路径贴图（基于 `SourceDccPath` 父目录解析，读文件字节交给 `Asset->DecodeImageBytes`）；
     - 每张贴图写出 `T_<ModelName>_<Idx>.masset` 并记录 `FAssetGuid`；
  3. **材质提取**：
     - 遍历 `Scene->mMaterials[]`，提取 `AI_MATKEY_BASE_COLOR` / `AI_MATKEY_COLOR_DIFFUSE`、`AI_MATKEY_METALLIC_FACTOR`、`AI_MATKEY_ROUGHNESS_FACTOR`、`AI_MATKEY_TWOSIDED`、`AI_MATKEY_OPACITY` 与贴图槽 `aiTextureType_BASE_COLOR` / `aiTextureType_DIFFUSE` / `aiTextureType_NORMALS`，记录依赖的贴图 `FAssetGuid`，写出 `M_<ModelName>_<Idx>.masset`；
  4. **网格提取**：
     - 遍历 `Scene->mMeshes[]`，提取 `Position * UniformScale`、`Normal`、`UV0`、`Indices`、`mAABB` 和 `DefaultMaterialGuid = MaterialGuids[Mesh->mMaterialIndex]`，写出 `SM_<ModelName>_<Idx>.masset`（依赖表写入 `DefaultMaterialGuid`）；
  5. **节点层级提取（`PF_<ModelName>.masset`）**：
     - 递归遍历 `Scene->mRootNode`，将 `aiNode::mTransformation` 分解为 `LocalPosition`、`LocalRotationEuler`（从 Assimp `aiMatrix4x4::Decompose` 的 `aiQuaternion` 转 XYZ 欧拉角）、`LocalScale`；
     - 若某节点挂了多个 `mMeshes[k]`，为每个 Mesh 生成一条子节点/节点记录，写出 `PF_<ModelName>.masset`（依赖表写入全部引用的 `MeshGuid` 与 `MaterialGuid`）；
  6. 最后调用 `Asset->ScanContentRoot(OutputContentDir)` 立即刷新资产注册表！

---

## 4. 验收要求（全部本机实测）

1. **全 5 构建矩阵重新 configure + 编译**：
   - `runtime` Debug / Release / Shipping：**0 Error / 0 Warning**，且 **`build/runtime/bin` 下绝对不含 `AssimpImporter.dll`（确认 Assimp 未在 runtime 预设中编译！）**；
   - `editor` Debug / Release：**0 Error / 0 Warning**，成功生成 `AssimpImporter.dll`；
2. **`MahoSandbox`（5 矩阵全绿）**：
   - 纯 CLI（无 GPU/无窗口）测试 `stb_image` 多格式解码（PNG / BMP / TGA）+ `.masset` 容器打包解包 + `FAssetGuid` 注册表扫描 + 移动 `.masset` 路径后仍按 GUID 精准加载 + `FMaterialAsset`/`FPrefabAsset` 编解码往返；
3. **`MahoEditorApp`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless 全绿）**：
   - 安装全部 19 个匿名插件（含 `AssimpImporter`）；
   - `--test-assets` 实测完整 UE 导入管线：
     - 写出真 `.gltf`（含 2 个带父子层级的节点、内嵌 base64 二进制顶点缓冲、PBR 材质、内嵌 data-URI PNG 贴图！）+ 真 `.tga` 图像；
     - 调 `AssimpImporter->ImportModelToContent` & `ImportImageToContent` 生成一整套 `.masset` 文件落盘；
     - 断言 `Asset->ScanContentRoot` 扫出所有 `T_*` / `M_*` / `SM_*` / `PF_*` 条目；
     - 通过 **`FAssetGuid`** 异步加载 `PF_*.masset` → 加载其依赖的 `SM_*` / `M_*` / `T_*` → `Render->ResolveMeshAsset` & `ResolveTextureAsset` 上传 GPU（并断言 `bHasPayload` 自动释放为 `false`）→ 在 `World` ECS 中生成对应 3D 实体并真实渲染，**0 Validation Error / 0 Validation Warning / 0 Failures**！
4. **既有回归全部通过**：`MahoScene3DDemo`、`MahoRHIDemo`、`MahoWindowDemo` 全绿；
5. **PE 导入表与边界核查**：
   - `Asset.dll`：仅 `MahoCore.dll + CRT + KERNEL32`（**连 `ole32.dll` 都清掉了！**）；
   - `AssimpImporter.dll`：仅 `MahoCore.dll + CRT + KERNEL32`（静态吸收 Assimp，零外部三方 DLL、零跨插件 `.lib`）；
   - `Engine/Core/` 与 `Engine/Runtime/` 零改动；
   - 新建 `docs/M4_HANDOFF.md` 记录 Step 4.1 交付明细。
