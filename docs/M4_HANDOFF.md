# Maho — M4 交付报告（Step 4.1 → 4.5）

> 本文件按阶段累积：**Step 4.1**（Assimp v5.4.3 + stb_image + `.masset` 原生资产容器）为第 0–10 节，
> **Step 4.2**（脚本 / Lua 行为）在其后，**Step 4.3**（`Plugins/ECS` 纯多实例 Registry 机制 +
> `GameWorld` 项目特化世界）从「Step 4.3 交付报告」一节开始，**Step 4.4**（`Asset.dll` 独立中央资源
> 管理器 Hub + 下游 Spoke 自动同步）从「Step 4.4 交付报告」一节开始，**Step 4.5**（`Engine/Runtime`
> 彻底解耦：只依赖 `MahoCore`）从「Step 4.5 交付报告」一节开始。

## Step 4.1 — Assimp v5.4.3 + stb_image + `.masset` 原生资产容器

> 执行文档：`docs/M4_STEP4_1_ASSIMP_IMAGE_PLAN.md`。
> 本阶段范围：Assimp 模型导入库 + `stb_image` / `stb_image_write` 图像库接入，UE 风格 `.masset`
> 统一引擎原生资产容器（`FAssetGuid` + `AssetRegistry` + `FMaterialAsset` + `FPrefabAsset`），以及
> `TYPE Editor` 的 `AssimpImporter.dll` 插件。**不做**资产详情面板 / Content Browser 拖拽（Step 4.2）。

---

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| 不修改 `Engine/Core/` 与 `Engine/Runtime/` | ✅ 零改动（sha256 快照对比，见 §7） |
| `Public/` 头绝对零三方头 | ✅ 无 `<assimp/...>` / `<stb_image.h>` / `Windows.h` |
| `stb_*` 仅由 `Asset/Private/ImageDecoder.cpp` 私有包含 | ✅ 单 TU 编译 |
| Assimp 仅由 `AssimpImporter`（`TYPE Editor`）静态吸收 | ✅ `runtime` 预设零 Assimp 目标 |
| `build/runtime/bin` 下 0 个 `Assimp*` | ✅ 见 §5 |
| `Asset.dll` PE 导入表 = `MahoCore + CRT + KERNEL32` | ✅ 无 `ole32.dll` / `windowscodecs` |
| `AssimpImporter.dll` PE 导入表 = `MahoCore + CRT + KERNEL32` | ✅ 零三方 DLL / 零跨插件 `.lib` |
| 类别命名用 `Type` 不用 `Kind` | ✅ |
| 全 5 矩阵 0 Error / 0 Warning | ✅ 见 §5 |

---

## 1. 第三方源码

| 库 | 版本 | 位置 | 说明 |
| --- | --- | --- | --- |
| `stb_image` / `stb_image_write` | v2.34（`stb` master，`--depth 1`） | `ThirdParty/stb/` | `stb_image.h` + `stb_image_write.h` + `LICENSE`，无多余文件 |
| `assimp` | `v5.4.3`（tag，`--depth 1`） | `ThirdParty/assimp/` | 已删除 `.git`，仅保留源码树 |

---

## 2. `.masset` 统一引擎原生资产容器

新增 `Plugins/GameEngine/Asset/Public/Asset/AssetContainer.h`（纯 CPU、零三方头、可单独包含）：

- **`FAssetGuid`**：128-bit 值类型（`High` / `Low`），`IsValid` / `==` / `!=` / `<`、`FAssetGuidHasher`；
- **`MakeDeterministicGuid(seed)`**：两路独立 FNV-1a（不同 offset basis）+ SplitMix64 极化 → 同一
  “虚拟路径 + 子资产名”永远得到同一 GUID（重导入不破坏既有引用）；
- **`GuidToString` / `ParseGuid`**：32 位小写 hex；`ParseGuid` 同时接受 UUID 拼写（含 `-`），
  非法输入不改写输出；
- **二进制容器（小端）**：
  ```text
  Magic[4] = "MAST"
  Version(u32) = 1
  Guid.High(u64), Guid.Low(u64)
  TypeNameLen(u32) + UTF-8 bytes
  DepCount(u32) + DepCount × (u64,u64)
  PayloadBytes(u64) + payload
  ```
  `PackMasset` / `UnpackMassetHeader`（**允许只给文件前缀**，这是 `ScanContentRoot` 毫秒级扫描的关键）/
  `UnpackMassetPayload`（整文件校验）/ `IsMassetBytes` / `UnwrapMassetPayload`；
- **`FMaterialAsset`**（PBR：BaseColor / Emissive / Metallic / Roughness / 双面 / AlphaBlend +
  Albedo/Normal/ORM 三个 `FAssetGuid`）与 **`FPrefabAsset`**（`FPrefabNode` 扁平父索引层级：
  LocalPosition / LocalRotationEuler / LocalScale / MeshGuid / MaterialGuid）；
- **`TAssetCodec<FMaterialAsset>` / `TAssetCodec<FPrefabAsset>`**：原生二进制 payload 编解码，
  `Decode` 同时接受“裸 payload”和“整份 `.masset`”（先拆容器）。

### 标准资产类型的 `.masset` 支持

| 类型 | `Decode` | `Encode`（兼容旧外部格式） | `EncodePayload`（`.masset` 原生） |
| --- | --- | --- | --- |
| `FTexture2DAsset` | `.masset` 零解压（`Width/Height/FormatFlags/RGBA8`）或 `stb_image`（PNG/JPG/TGA/BMP/GIF/PSD/HDR） | PNG（`stb_image_write`） | `W/H/Flags + 原始 texel` |
| `FStaticMeshAsset` | `.masset` 零文本解析（计数 + AABB + 默认材质 GUID + 原始顶点/索引）或 `.obj` | Wavefront `.obj` | 原生顶点/索引块 |
| `FMaterialAsset` | `.masset` payload | 原生 payload | 原生 payload |
| `FPrefabAsset` | `.masset` payload | 原生 payload | 原生 payload |

`FStaticMeshAsset` 新增 `FVec3 BoundsMin / BoundsMax` 与 `FAssetGuid DefaultMaterialGuid`，
`UpdateMeshBounds()` 为从任意来源构造的网格补算 AABB（`MakePyramidMeshAsset` 已填充）。

### `IAssetService` 增量

```cpp
struct FAssetRegistryEntry { FAssetGuid Guid; std::string TypeName, PhysicalPath, VirtualPath;
                             std::vector<FAssetGuid> Dependencies; };

virtual std::size_t ScanContentRoot(std::string_view VirtualOrPhysicalDir) = 0;
[[nodiscard]] virtual bool FindRegistryEntry(FAssetGuid, FAssetRegistryEntry&) const = 0;
[[nodiscard]] virtual std::vector<FAssetRegistryEntry> ListRegistryEntries(std::string_view = {}) const = 0;
virtual FAssetExportHandle ExportMassetRawAsync(std::string_view, const FMassetHeader&,
                                                std::vector<std::byte>) = 0;

template <typename T> FAssetHandle       ImportByGuidAsync(FAssetGuid);
template <typename T> FAssetExportHandle ExportMassetAsync(std::string_view, FAssetGuid,
                                                           std::vector<FAssetGuid>, const T&);
```

- `ScanContentRoot` 递归扫描 `*.masset`，**只读前 8 KB 头**（`ReadFilePrefix` + `UnpackMassetHeader`），
  维护 `GUID ↔ 物理路径 / 虚拟路径 / TypeName / Dependencies`；
- `ExportMassetRawAsync` 打包容器后走既有的 `ExportBytesAsync`（父目录创建 / 异步写入不变），
  并在 `GUID` 上**立刻**建立索引，导出图（prefab → mesh → material → texture）不会出现半可见状态；
- 注册表随 `IAssetService::Shutdown` 清空，重载插件不会留下指向旧内容根的路径。

### 路径编码修正（本轮实测发现的真 bug）

`Paths::Resolve` / `IAssetService` 的线上编码是 **UTF-8**，而 `std::filesystem::path::string()` 在
Windows 上返回 **ANSI（本机 GBK）**。原先 `AssetModule::CanonicalKey` 用 `.string()` 生成注册表物理
路径，GUID 加载时再把它交给 `Paths::Resolve` 按 UTF-8 解析 → CJK 路径下抛
`std::filesystem::filesystem_error`（`0xE06D7363`）直接终止进程。

修正：`AssetModule.cpp` 与 `AssimpImporterModule.cpp` 统一用
`PathFromUtf8` / `ToUtf8`（`std::filesystem::path` 的 `char8_t` 区间构造 + `.u8string()`），
槽键、注册表路径、`.masset` 目标路径全部走 UTF-8；Assimp 本身在 Windows 上也是 UTF-8→`_wfopen`，
所以同一个拼写对两侧都正确。

---

## 3. `stb_image` / `stb_image_write` 接入（`Asset.dll`）

`Plugins/GameEngine/Asset/Private/ImageDecoder.{h,cpp}` 全量替换：

- `DecodeImageBytes`：`stbi_load_from_memory(..., req_comp = 4)`，8-bit 统一输出 `RGBA8`
  （HDR 走 stb 自带的 HDR→LDR 路径，保持引擎唯一上传布局 `R8G8B8A8_UNorm`）；
- `EncodePngBytes`：`stbi_write_png_to_func` 直接写 `std::vector<std::byte>`（内存回调），
  彻底移除 WIC 的 BGRA 通道转换与定长流重试；
- 删除 `InitializeImagingApi` / `ShutdownImagingApi`、`CoInitializeEx` / `CoUninitialize`、
  `<Windows.h>` / `<wincodec.h>` / `<wrl/client.h>`；
- `Asset/CMakeLists.txt`：**移除** `windowscodecs` + `ole32`，改为
  `target_include_directories(Asset PRIVATE "${CMAKE_SOURCE_DIR}/ThirdParty/stb")`；
- 三方警告只在两个 `#include` 周围 `#pragma warning(push, 0)`，项目自身 `/W4` 不降级。

---

## 4. `AssimpImporter` 插件（`TYPE Editor`）

```
Plugins/Editor/AssimpImporter/
├── CMakeLists.txt
├── Public/AssimpImporter/IAssimpImporter.h      # 纯接口：FAssimpImportOptions / FAssimpImportResult / IAssimpImporterService
└── Private/AssimpImporterModule.cpp             # 唯一 #include <assimp/...> 的 TU
```

### CMake 裁剪与隔离

- `if(NOT MAHO_TARGET_TYPE STREQUAL "Editor") return()` —— **Runtime 预设连 `add_subdirectory(ThirdParty/assimp)` 都不执行**；
- `BUILD_SHARED_LIBS` 保存 / 恢复；Off + `ASSIMP_BUILD_TESTS/TOOLS/INSTALL` 全关，`ASSIMP_NO_EXPORT=ON`，
  `ASSIMP_BUILD_ZLIB=ON`（静态 zlib），仅开 `OBJ / FBX / GLTF / STL / PLY` 五个 importer；
- `assimp / zlibstatic (+ pugixml / openddlparser / PolyTools / draco 若存在)` 一律 `PRIVATE /W0`；
- `target_link_libraries(AssimpImporter PRIVATE assimp)` —— 静态吸收，零三方 DLL。

> **踩坑记录（已修）**：Assimp 5.4.3 的 CMake 会向 **CACHE** 写入 `CMAKE_DEBUG_POSTFIX=d`
> （`ASSIMP_INJECT_DEBUG_POSTFIX`），使整个工程的 Debug 产物变成 `Assetd.dll` /
> `MahoCored.dll`，而匿名模块加载器解析的是 `<ModuleName>.dll` —— 所有插件安装会失败。
> 现已 `ASSIMP_INJECT_DEBUG_POSTFIX=OFF` + 子目录后 `unset(CMAKE_DEBUG_POSTFIX CACHE)` 双重兜底。

### 导入语义

- **只写文件，绝不碰 World/ECS**：`ImportModelToContent` / `ImportImageToContent` 返回 GUID 清单，
  加实体是调用方的决定（Step 4.2 的拖拽层）。
- 模型：`aiProcess_Triangulate | JoinIdenticalVertices | GenBoundingBoxes | SortByPType`，按 options
  追加 `FlipUVs / GenSmoothNormals / CalcTangentSpace / PreTransformVertices`；
- 贴图：内嵌 `aiTexture`（`mHeight == 0` 的压缩字节 → `DecodeImageBytes`；`mHeight > 0` 的
  `aiTexel` BGRA→RGBA）、外部相对路径贴图（按源文件父目录解析）→ `T_<Model>_<Idx>.masset`；
- 材质：`AI_MATKEY_BASE_COLOR`（回退 `COLOR_DIFFUSE`）、`METALLIC_FACTOR`、`ROUGHNESS_FACTOR`、
  `TWOSIDED`、`OPACITY` + `BASE_COLOR/DIFFUSE / NORMALS / DIFFUSE_ROUGHNESS|METALNESS|AMBIENT_OCCLUSION`
  贴图槽 → `M_<Model>_<Idx>.masset`（依赖表写贴图 GUID）；
- 网格：位置 × `UniformScale`、法线、UV0、索引、`mAABB`、`DefaultMaterialGuid` →
  `SM_<Model>_<Idx>.masset`（依赖表写材质 GUID）；
- 层级：递归 `mRootNode`，`aiMatrix4x4::Decompose(scale, euler, translation)` 取 **局部** TRS，
  父索引扁平化，单节点多 mesh 拆多条记录 → `PF_<Model>.masset`（依赖表写全部 mesh + material GUID）；
- 收尾：`Asset->WaitForAll()` 校验每个导出句柄 `Succeeded`，随后 `Asset->ScanContentRoot(OutputDir)`
  立即刷新注册表。

---

## 5. 全 5 矩阵构建（0 Error / 0 Warning）

> configure 一律 `cmake -Wno-dev --preset <preset>`（`-Wno-dev` 只压掉 Assimp 5.4.3 的 CMake
> `CMP0175` 开发者提示；**编译告警仍然全量开启**）。日志里 `": warning "` / `": error "` 计数如下。

| 矩阵 | 产物 | warnings | errors |
| --- | --- | --- | --- |
| `runtime` Debug | `build/runtime/bin/Debug/*` | 0 | 0 |
| `runtime` Release | `build/runtime/bin/Release/*` | 0 | 0 |
| `runtime` Shipping | `build/runtime/bin/Shipping/*` | 0 | 0 |
| `editor` Debug | `build/editor/bin/Debug/*`（含 `AssimpImporter.dll`） | 0 | 0 |
| `editor` Release | `build/editor/bin/Release/*`（含 `AssimpImporter.dll`） | 0 | 0 |

Shipping 曾出现一处 `C4189`（`ImageDecoder.cpp` 里 `stbi_failure_reason()` 的局部变量在
`MAHO_LOG_ERROR` 被编译掉后未引用），已改为 `[[maybe_unused]]` —— 这正是"Shipping 也要 0 警告"的
价值：只有那条配置会暴露它。

**Runtime 预设零 Assimp**：

```
build/runtime 递归下 "Assimp*" 文件数 = 0        （只有 CMake 生成的一个空目录，无任何源/对象/库）
build/runtime/bin/{Debug,Release,Shipping} 中 Assimp* 条目 = 0 / 0 / 0
```

---

## 6. 可执行文件真机实测

`--test-assets --frames=40`；Desktop / Mobile / Headless 三维度；Vulkan Validation 全开。

| 矩阵 | 可执行文件 | checks | failures | validationErr | validationWarn |
| --- | --- | --- | --- | --- | --- |
| runtime Debug | `MahoSandbox` | 269 | 0 | – | – |
| runtime Release | `MahoSandbox` | 269 | 0 | – | – |
| runtime Shipping | `MahoSandbox` | 268 | 0 | – | – |
| editor Debug | `MahoSandbox` | 269 | 0 | – | – |
| editor Release | `MahoSandbox` | 269 | 0 | – | – |
| editor Debug | `MahoEditorApp --feature-level=desktop` | 182 | 0 | 0 | 0 |
| editor Debug | `MahoEditorApp --feature-level=mobile` | 182 | 0 | 0 | 0 |
| editor Debug | `MahoEditorApp --headless` | 157 | 0 | 0 | 0 |
| editor Release | `MahoEditorApp --feature-level=desktop` | 182 | 0 | 0 | 0 |
| editor Release | `MahoEditorApp --feature-level=mobile` | 182 | 0 | 0 | 0 |
| editor Release | `MahoEditorApp --headless` | 157 | 0 | 0 | 0 |

（`MahoSandbox` 的 Shipping 268 vs 269 是 `MAHO_DO_CHECK` 编译掉的一条检查本身，属预期。）

每个矩阵单元格另外实测 `MahoScene3DDemo`（headless 96~95 / desktop 99~98）、`MahoRHIDemo`
（43 / 42）、`MahoWindowDemo`（26 / 26），**全部 0 FAIL / 0 Validation Error / 0 Validation Warning**。

`MahoEditorApp` 的 `--test-assets` 在 `editor` 两配置 × 三模式下都跑通了完整链路，而且
`--dump-trace` 的 Chrome Trace 断言（9 个节点名 + 每帧"3D 先于 UI"的硬顺序）全部通过：
`Saved/m4_trace_editor_Debug_desktop.json` 里 `Motion.Integrate` / `SceneMirror.PublishSnapshot` /
`Render.SceneClearPass` / `Render.ViewportClearPass` / `MeshFeature.DrawMeshes` /
`UIFeature.DrawGameUI` / `UIFeature.DrawUI` / `Render.PresentPass` / `Render.SubmitFrame` 全部命中。

### `MahoSandbox` 新增的 Step 4.1 CLI 测试组（`TestMassetContainerStandalone`）

纯 CLI、无 GPU、无窗口，只装 `Asset + Log + Name + Paths + Config`：

1. `FAssetGuid`：同 seed 稳定、异 seed 不同、`GuidToString`/`ParseGuid` 往返、UUID（含 `-`）解析、
   非法串不改写输出；
2. `stb_image`：`stb_image_write` 生成的 PNG + 手写的 24-bit TGA + 24-bit 底向上 BMP，
   三者解码回来**逐像素等于**源 `RGBA8`；截断图像被拒绝且输出被清空；
3. 容器：`PackMasset` / `UnpackMassetHeader`（**只给前缀也成立**）/ `UnpackMassetPayload` /
   截断 payload 拒绝 / PNG 不被误判为容器；
4. `.masset` 四类资产写出 + `ScanContentRoot` 索引 4 条 + `FindRegistryEntry` 的
   TypeName / VirtualPath / 依赖边 + `ListRegistryEntries` 按 TypeName 过滤；
5. 按 GUID 加载 `FTexture2DAsset` / `FMaterialAsset` / `FStaticMeshAsset` / `FPrefabAsset`，
   逐字段（含材质 PBR、mesh 的 AABB + DefaultMaterialGuid、prefab 的父索引与 TRS）比对；
6. **移动 `.masset` 到子目录 → 重新扫描 → 同一 GUID 从新路径加载成功且像素一致**；
7. `Shutdown` 清空注册表 + `UninstallAll` 干净卸载。

### `MahoEditorApp --test-assets` 的 Step 4.1 链路

1. 写一份**真实** glTF 2.0：`data:application/octet-stream;base64,…` 内嵌 buffer
   （2 个 32B 交错顶点块 + 2 个 32-bit 索引块）、`data:image/png;base64,…` 内嵌 PNG、
   2 个父子节点（`BodyRoot` -> `BodyChild`）、`pbrMetallicRoughness` 材质（metallic 0.65 /
   roughness 0.3 / doubleSided + baseColorTexture），另写一份真实未压缩 `.tga`；
2. 交给 `IAssimpImporterService`：得到 `T_*` / `M_*` / `SM_*` ×2 / `PF_*`，外加 `.tga` 的 `T_*`，
   `WrittenFiles` 逐条落盘校验；
3. `Asset->ScanContentRoot(Content)` 索引全部 `.masset`，注册表按 TypeName 计数，prefab 头里的
   依赖边数 = mesh 数 + material 数；
4. 全部改由 `ImportByGuidAsync<T>`（只给 GUID）加载，先验证**解码内容**（prefab 两节点父子关系、
   mesh 的顶点/索引/AABB/默认材质 GUID、texture 的有效 texel 块、material 的 albedo GUID），
   再在 frame 6 经 `Render->ResolveMeshAsset` / `ResolveTextureAsset` 上传 GPU 并断言
   `bHasPayload == false`（CPU bulk 已释放）；
5. 用 prefab 节点（父索引 + 局部 TRS 组合）生成 2 个 ECS 实体，贴图为该材质引用的 `.masset` 贴图，
   并断言它们进入 SceneMirror 快照、被 `MeshFeature.DrawMeshes` 真实渲染；
6. 退出时删除 `.gltf` / `.tga` / 整个 `Content` 目录。

---

## 7. PE 导入表 / 红线核查

`dumpbin /DEPENDENTS`（完整输出见 §7.1）：

| 模块 | 导入表 |
| --- | --- |
| `runtime/{Debug,Release,Shipping}/Asset.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `editor/{Debug,Release}/Asset.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `editor/Debug/AssimpImporter.dll` | `MahoCore.dll` + `KERNEL32.dll` + CRT |
| `editor/Release/AssimpImporter.dll` | `MahoCore.dll` + `KERNEL32.dll` + CRT |

- **`ole32.dll` / `windowscodecs` 已彻底消失**（WIC 换成了 `stb_image`）；
- **零第三方 DLL**：`assimp` / `zlibstatic` 静态吸收，导入表里没有 `assimp*.dll` / `zlib*.dll`；
- **零跨插件 `.lib`**：`Asset.dll` 不导入 `Paths/Log/Name/RHI/Render`，`AssimpImporter.dll` 也不导入
  `Asset.dll`（服务一律 `GetService<T>()` 解析）。

`Engine/Core` + `Engine/Runtime` 全 38 个源文件 sha256 与 `build/redline_before.sha256` **逐条相同**
（`Compare-Object` 无差异）。

### 7.1 `dumpbin /DEPENDENTS` 原始输出（节选：`Asset.dll` Debug + `AssimpImporter.dll` Release）

```text
=== build/runtime/bin/Debug/Asset.dll ===
    MahoCore.dll
    MSVCP140D.dll
    VCRUNTIME140D.dll
    VCRUNTIME140_1D.dll
    ucrtbased.dll
    KERNEL32.dll

=== build/runtime/bin/Release/Asset.dll ===
    MahoCore.dll
    MSVCP140.dll
    VCRUNTIME140.dll
    VCRUNTIME140_1.dll
    api-ms-win-crt-*.dll   (UCRT 转发层)
    KERNEL32.dll

=== build/editor/bin/Release/AssimpImporter.dll ===
    MahoCore.dll
    KERNEL32.dll
    MSVCP140.dll
    VCRUNTIME140.dll
    VCRUNTIME140_1.dll
    api-ms-win-crt-*.dll   (UCRT 转发层)
```

两条铁证：**没有任何 `ole32.dll` / `windowscodecs`**（Asset），**没有任何 `assimp*.dll` /
`zlib*.dll`**（AssimpImporter 静态吸收）。

---

## 8. 变更文件清单

**新增**

- `ThirdParty/stb/{stb_image.h, stb_image_write.h, LICENSE}`
- `ThirdParty/assimp/`（v5.4.3 源码树，无 `.git`）
- `Plugins/GameEngine/Asset/Public/Asset/AssetContainer.h`
- `Plugins/Editor/AssimpImporter/{CMakeLists.txt, Public/AssimpImporter/IAssimpImporter.h,
  Private/AssimpImporterModule.cpp}`
- `docs/M4_HANDOFF.md`

**修改**

- `Plugins/GameEngine/Asset/CMakeLists.txt`（stb include；移除 `windowscodecs`/`ole32`；新增头）
- `Plugins/GameEngine/Asset/Public/Asset/IAsset.h`（注册表 4 个虚函数 + `FAssetRegistryEntry` +
  `ImportByGuidAsync` / `ExportMassetAsync` 糖）
- `Plugins/GameEngine/Asset/Public/Asset/StandardAssets.h`（masset 零解析 + `EncodePayload` +
  mesh 的 AABB/默认材质 GUID）
- `Plugins/GameEngine/Asset/Private/ImageDecoder.{h,cpp}`（stb 全量替换）
- `Plugins/GameEngine/Asset/Private/AssetModule.cpp`（去 WIC/COM、注册表、UTF-8 路径）
- `Plugins/Editor/CMakeLists.txt`（`add_subdirectory(AssimpImporter)`）
- `Samples/Sandbox/Private/Main.cpp`（`TestMassetContainerStandalone`）
- `Samples/EditorApp/CMakeLists.txt`（19 个插件 + `AssimpImporter.Interfaces`）
- `Samples/EditorApp/Private/Main.cpp`（19 插件、glTF/TGA 生成、导入、GUID 加载、GPU 上传、ECS）

---

## 9. 遗留 / 下一步（Step 4.2）

- Content Browser 拖入 Viewport、双击打开资产细节 / 3D 预览面板（本阶段明确不做）；
- 材质目前被 `FMeshRenderComponent` 用 `BaseColor` + `AlbedoTexture` 近似表达（渲染管线的 PBR
  参数化属于后续步骤）；
- preview 图 / 缩略图缓存（`.masset` 头里预留了 TypeName + 依赖，够用）。

---
---

# Maho — M4 Step 4.1.5 交付报告（多流 `FMeshGeometry` + 可扩展 `IVertexFactory` + SoA `FStaticMeshAsset`）

> 执行文档：`docs/M4_STEP4_1_5_VERTEX_FACTORY_PLAN.md`。
> 本阶段范围：删除 `IRender.h` 里硬编码的单流顶点结构，升级为 **多流几何 + 顶点工厂**；CPU 侧
> `FStaticMeshAsset` 与 `.masset` 同步升级为 **SoA 分流**，让 Assimp 算出的切线（含 handedness `w`）
> 全链路直通 GPU 顶点流。

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| 不修改 `Engine/Core/` 与 `Engine/Runtime/` | ✅ 38 个源文件 sha256 与 `build/redline_before.sha256` **逐条相同**（0 差异） |
| 全仓源码无 `FStaticMeshVertex` / `FStaticMeshBuffers` / `FMeshVertexData` | ✅ 源码 0 处（仅历史 `docs/*.md` 规划文本保留字面量） |
| `Asset.dll` 纯 CPU、零 RHI/Render、零三方头 | ✅ 仍只含 `AssetContainer.h` + `IAsset.h` + `Math/IMath.h` |
| 纯值句柄 / 零跨插件 `.lib` 导入 | ✅ `FMeshGeometry` 只含 8 字节 `FRHIBufferHandle`；`dumpbin /DEPENDENTS` 见 §7 |
| Desktop 1.3 + Mobile 1.1 双档同步通过 | ✅ 两档各 0 Validation Error / 0 Validation Warning |
| 类别命名用 `Type` 不用 `Kind` | ✅ `EVertexAttributeType` / `EVertexFactoryPassType` / `AttributeType` |
| 全 5 矩阵 0 Error / 0 Warning | ✅ 见 §5 |

## 1. 顶点数据流：`FMeshGeometry` + `IVertexFactory`

新增 `Plugins/GameEngine/Render/Public/Render/VertexFactory.h`（纯 RHI 依赖，零三方头）：

- **`EVertexAttributeType`**：`Position / Normal / Tangent / UV0 / UV1 / Color / BoneIndices /
  BoneWeights / Instance0`（后四个为皮肤/实例化预留），配套
  `GetVertexAttributeFormat` / `GetVertexAttributeByteSize` / `GetVertexAttributeLocation`；
- **`FVertexStream`**：`{ FRHIBufferHandle Buffer; Offset; Stride; bPerInstance; }` —— 一根 GPU 顶点流；
- **`FVertexStreamElement`**：`{ AttributeType; StreamIndex; Format; Offset; }` —— 语义 → 流的映射；
  **着色器 `location` 由 `AttributeType` 单点派生**（`Position=0 / Normal=1 / UV0=2 / Tangent=3`），
  所以 `PositionOnly` 与 `Default` 对同一根 Position 流都给出 `location = 0`；
- **`FMeshGeometry`**：`Streams[8] + Elements[12]` + `IndexBuffer / IndexCount / VertexCount / bIndex32`，
  `IsValid()` / `FindElement(Type)` / `FindStream(Type)`；**整份是纯值**（无 vector、无 owning 指针、
  无跨 DLL `delete`）；
- **`FMeshGeometryUploadDesc`**：`Streams` / `Elements` / `Indices` / `VertexCount` / `DebugName` ——
  上传的唯一入口形状，SoA 数组用 `std::as_bytes` 直接包成 `FVertexStreamUploadDesc`，**零重排**；
- **`IVertexFactory`**：`GetTypeId()`（`TypeToken<Tag>()`）/ `GetName()` / `SupportsGeometry()` /
  `BuildInputLayout()` / `BindStreams()`；
- **`FLocalVertexFactoryTag`**：内置工厂的稳定标识（`TypeToken<FLocalVertexFactoryTag>()`）。

新增 `Render/Private/LocalVertexFactory.{h,cpp}`（`Render.dll` 内部，`Private/` 头不外泄）：

| Pass Type | Bindings | Attributes | Stride |
| --- | --- | --- | --- |
| `Default` | 4（Stream 0..3 各自独立） | `location 0/1/2/3` = Position/Normal/UV0/Tangent | 12 / 12 / 8 / 16 B |
| `PositionOnly` | **1**（仅 Position） | **1**（`location 0`） | **12 B** |

**去重规则（唯一的非显然点）**：pass type 给出一张**有序属性表**；按表遍历，某个 `StreamIndex` 第一次
出现时分配下一个紧凑 RHI binding 槽，重复出现则复用同一槽。今天的 SoA 几何是恒等映射
（`stream i -> binding i`），未来交错几何自动塌缩成 1 个 binding 挂多个 attribute —— 只换数据，不换代码。
`BindStreams` 用**同一个解析函数**得到完全相同的紧凑顺序，故 pipeline state 与 draw state 不可能错位。

`IRender.h` 的变化：

```text
-  struct FStaticMeshVertex { Position; Normal; UV; };      ← 删除
-  struct FStaticMeshBuffers { VertexBuffer; IndexBuffer; … } ← 删除
+  std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc&);
+  FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept;
+  bool RegisterVertexFactory(IVertexFactory*);
+  bool UnregisterVertexFactory(IVertexFactory*);
+  const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept;
+  const IVertexFactory* GetDefaultVertexFactory() const noexcept;
+  std::size_t GetVertexFactoryCount() const noexcept;
```

注册表语义：**只存裸指针、绝不 delete**（内置工厂由 `Render.dll` 用 `unique_ptr` 持有，
外部工厂由各自模块持有并在卸载前 `Unregister`）；重复注册 / 重复注销均返回 `false`；
注销内置工厂会把 `GetDefaultVertexFactory()` 归零，而不是留下悬垂指针。

## 2. `FStaticMeshAsset` → SoA + `.masset` v2

`Asset/Public/Asset/StandardAssets.h`：

- `Positions`（必填）/ `Normals` / `Tangents`（`FVec4`，xyz + handedness `w`）/ `UV0` / `Indices`
  （必填）+ `BoundsMin` / `BoundsMax` / `DefaultMaterialGuid`；
- `IsValid()` 强制 **每个可选流要么为空、要么长度 == `Positions.size()`**（上传统一按这个契约校验）；
- `GetVertexCount()` 取代旧的 `Vertices.size()`；
- `UpdateMeshBounds()` 改为扫 `Positions`（**沿用原函数名**：计划里写的 `ComputeMeshBounds` 在本仓
  从未存在，既有 2 处调用点均用 `UpdateMeshBounds`，改名只会无谓 churn）；
- `FMeshVertexData` 已彻底删除（`static_assert(sizeof == 32)` 一并消失）。

`.masset` mesh payload **版本化 SoA 块（`MeshPayloadVersion = 2`）**：

```text
Version(u32)=2
PositionCount(u32) NormalCount(u32) TangentCount(u32) Uv0Count(u32) IndexCount(u32)
BoundsMin(3×f32) BoundsMax(3×f32) DefaultMaterialGuid(16B)
Positions  (PositionCount × 12B)
Normals    (NormalCount   × 12B)
Tangents   (TangentCount  × 16B)
UV0        (Uv0Count      ×  8B)
Indices    (IndexCount    ×  4B)
```

每根流是**自己元素类型的连续块**，装载即逐数组 `memcpy`（不做 stride 解释、不做逐顶点循环）；
解码侧校验计数（可选流只能 0 或 == PositionCount）与总字节数，v1 payload 明确拒绝（仓内无存量内容）。
OBJ 编解码保持 `Pos(3)+Norm(3)+UV(2)` 的 8 float 契约（文本格式没有切线通道），
编码时把 SoA 重新交错、解码时填回三根流并以 `UpdateMeshBounds` 重算 AABB。

## 3. Assimp：切线（含 handedness）全程保留

`Plugins/Editor/AssimpImporter/Private/AssimpImporterModule.cpp` 的 `aiMesh` 导入改为 SoA 直写：

- `Positions`（× `UniformScale`）、`Normals`、`UV0` 仅在源数据存在时**才分配**（不再用假法线占位）；
- `Tangents`：仅当 `mTangents` + `mBitangents` + `mNormals` 同时存在时分配，逐顶点
  1. 对手工切线做 Gram-Schmidt 正交化并归一化（退化时按法线取一条垂直轴兜底）；
  2. `w = ( (N × T) · B < 0 ) ? -1.0f : +1.0f` —— 与 `B = w · cross(N, T)` 的着色器约定一致；
- 索引 / AABB（`aiProcess_GenBoundingBoxes` 优先，缺失回退顶点扫描）/ `DefaultMaterialGuid` 不变。

## 4. 内置网格：4 流 + 精确切线

`Render/Private/BuiltinMeshes.{h,cpp}` 的 `FBuiltinMeshData` 改为 SoA
（`Positions / Normals / Tangents / UV0 / Indices`，`IsValid()` 要求四流等长）。
切线不再按形状手推：一次 UV 梯度累积（Lengyel 法，与 Assimp `CalcTangentSpace` 同一套数学）
对 Cube / Plane / Sphere 统一生效，逐顶点投影到法线切平面、归一化，并用
`cross(N, T)·dP/dv` 的符号定 `w`。`MAHO_DO_CHECK` 下新增两道自检：
**外向绕序**（原有）与 **切线帧合法**（`|t| == 1`、`n·t == 0`、`|w| == 1`）。

上传为 **4 条独立 SoA 流**（Stream 0 = Position 12 B、Stream 1 = Normal 12 B、
Stream 2 = Tangent 16 B、Stream 3 = UV0 8 B），每条一个 `GpuOnly | Vertex | TransferDst` buffer。

`RenderModule`：

- `Initialize` 最先注册内置 `FLocalVertexFactory`（几何上传与 feature 初始化之前）；
- `UploadMeshGeometry`：校验流数/元素数/`Data.size() == VertexCount * Stride`/元素 StreamIndex，
  逐流建 buffer + 上传，再建 32-bit index buffer；**任一失败把已建 buffer 全部销毁**（零泄漏）；
- `ResolveMeshAsset`：SoA 数组零拷贝包成 `FMeshGeometryUploadDesc`（Position→0, Normal→1,
  Tangent→2, UV0→3）；**缺失的流在上传时补齐**（缺切线 → 逐顶点正交默认切线、
  缺法线 → `{0,1,0}`、缺 UV → 0），所以 4 流契约由**上传器**保证，而不是靠调用方自觉；
- `Shutdown` 逐流销毁所有 mesh buffer + index buffer，再销毁内置工厂。

## 5. MeshFeature：完全走工厂，VS 消费 4 个 location

- `InitializeResources`：删掉手写 `VertexBindings[]` / `VertexAttributes[]` / `offsetof`，
  改由 `Render->GetDefaultVertexFactory()` + `GetMeshGeometry(0)`（内置 Cube）调
  `BuildInputLayout(SampleGeom, Default, Layout)` 生成 PSO 的顶点状态；工厂或几何缺失即报错返回
  （不再静默画一个半绑定的网格）；
- `SetupPasses`：删掉硬编码 `BindVertexBuffer(0, …)`，改 `Factory->BindStreams(Commands, Geometry,
  Default)`（它内部按同一紧凑顺序绑定全部流 + index buffer）；
- VS 新增 `layout(location = 3) in vec4 InTangent`，4 个输入全部被消费：切线变换到世界空间传出，
  FS 用它把着色法线对切线基做 Gram-Schmidt 再正交化（正交输入的网格结果**逐位不变**，
  歪斜的切线基也不会再撬动高光），因此 0 `Shader-OutputNotConsumed` 类告警。

## 6. 全 5 矩阵构建（0 Error / 0 Warning）

configure：`cmake -Wno-dev --preset runtime|editor`（两者 exit 0；日志里的 `NativeCommandError`
只是 PowerShell 把 cmake 的 stderr 当错误流的包装，不是 configure 失败）。

| 矩阵 | 产物 | warnings | errors |
| --- | --- | --- | --- |
| `runtime` Debug | `build/runtime/bin/Debug/*` | 0 | 0 |
| `runtime` Release | `build/runtime/bin/Release/*` | 0 | 0 |
| `runtime` Shipping | `build/runtime/bin/Shipping/*` | 0 | 0 |
| `editor` Debug | `build/editor/bin/Debug/*`（含 `AssimpImporter.dll`） | 0 | 0 |
| `editor` Release | `build/editor/bin/Release/*`（含 `AssimpImporter.dll`） | 0 | 0 |

## 7. 真机实测（全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning）

设备：`NVIDIA GeForce RTX 5070`，`validation=true`（Vulkan Validation 层全开，Shipping 未编入）。

`MahoEditorApp`（`--test-assets --test-panels --test-hotreload --test-resize --test-menu --frames=40`）：

| 矩阵 | 模式 | checks | failures | valErr | valWarn |
| --- | --- | --- | --- | --- | --- |
| editor Debug | Desktop / Win32 | 216 | 0 | 0 | 0 |
| editor Debug | Mobile / Win32 | 216 | 0 | 0 | 0 |
| editor Debug | Desktop / Headless | 204 | 0 | 0 | 0 |
| editor Debug | Mobile / Headless | 204 | 0 | 0 | 0 |
| editor Release | Desktop / Win32 | 216 | 0 | 0 | 0 |
| editor Release | Mobile / Win32 | 216 | 0 | 0 | 0 |
| editor Release | Desktop / Headless | 204 | 0 | 0 | 0 |
| editor Release | Mobile / Headless | 204 | 0 | 0 | 0 |

`MahoScene3DDemo`（`--frames=40`）：`runtime` 三配置 × Desktop 116 / Mobile 116 / Headless 113
（Shipping 因 `MAHO_DO_CHECK` 编掉一条告警断言为 115/115/112），全部 0 failure / 0 valErr / 0 valWarn；
`editor` 两配置同为 116。

`MahoSandbox`：`runtime` Debug/Release 274、Shipping 273、`editor` Debug/Release 274，全部 0 failure。

`MahoRHIDemo`（`--frames=30`）：Desktop 42 / Headless 43（Shipping 41/42）；
`MahoWindowDemo`（`--frames=10`，Win32 与 `--headless`）：26 / 26 —— 全部 0 failure / 0 valErr / 0 valWarn。

### Step 4.1.5 新增断言（`MahoEditorApp` 与 `MahoScene3DDemo` 各一套「工厂/多流」断言，共 15 条，外加各自的链路断言）

1. `GetDefaultVertexFactory() != nullptr`、`GetTypeId() == TypeToken<FLocalVertexFactoryTag>()`、
   `GetName() == "LocalVertexFactory"`；`FindVertexFactory(TypeToken<...>()) == 默认工厂`；计数 == 1；
2. 内置 `GetMeshGeometry(0)`：`IsValid() && StreamCount == 4 && ElementCount == 4`；
3. 流 stride 严格 `12 / 12 / 16 / 8`（SoA，无交错）；
4. 存在 `Tangent` 元素且 format == `Float4`；
5. `Default` → **4 Binding + 4 Attribute**，且 `location` 恰为 `0..3`；
6. `PositionOnly` → **1 Binding + 1 Attribute**（`location 0`、`Binding 0`、`Stride 12`）；
7. 外部 `IVertexFactory`（实现在 exe 自己的 TU 里）：注册成功 → 计数 2 → 按 `TypeToken` 命中 →
   重复注册被拒 → 布局与内置一致（4 流）→ 注销 → 计数 1 → `Find` 归零 → 默认工厂不变 →
   重复注销被拒；
8. `.gltf` 链路：`SM_*.masset` 的 `Tangents` 非空、逐顶点 `|t| == 1`、`n·t ≈ 0`、`w ∈ {+1,-1}`；
   `ResolveMeshAsset` 后该 mesh 的 GPU 几何为 **4 流且含 Tangent 元素**；
9. `.obj` 链路（无切线通道）：位置/法线/UV 三流 + 索引逐值一致，`Tangents` 为空，但上传后的
   GPU 几何仍是 4 流（切线由上传统一补默认值）。

`MahoSandbox` 侧（纯 CPU、无 GPU）新增/改写：
`.masset` v2 payload 头逐字段校验（Version == 2 + 5 个流计数）、payload 总字节精确等于
`6×4 + 6×4 + 16 + Σ(流字节)`、`Positions/Normals/Tangents/UV0/Indices` 往返**逐值相等**
（含 `w == 1.0f`）、OBJ 往返三流 + 索引相等且 `Tangents` 为空。

## 8. PE 导入表 / 红线核查

`dumpbin /DEPENDENTS`（本步新增/改动的二进制）：

| 模块 | 导入表 |
| --- | --- |
| `runtime/{Debug,Release,Shipping}/Render.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `runtime/{Debug,Release}/MeshFeature.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `runtime/Debug/Asset.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `editor/{Debug,Release}/Render.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |
| `editor/{Debug,Release}/AssimpImporter.dll` | `MahoCore.dll` + CRT + `KERNEL32.dll` |

- **零跨插件 `.lib` 导入**：`MeshFeature.dll` 不导入 `Render.dll` / `SceneMirror.dll` / `RHI.dll`
  （服务一律走 `GetService<T>()`），`Render.dll` 的内部工厂类不出现在任何 Public 头里；
- **零三方 DLL**：`shaderc` 仍静态吸收在 `Render.dll` 内，`assimp` / `zlibstatic` 仍静态吸收在
  `AssimpImporter.dll` 内；
- `Engine/Core` + `Engine/Runtime` 38 个源文件 sha256 与基线**逐条相同**（0 差异）。

## 9. 变更文件清单

**新增**

- `Plugins/GameEngine/Render/Public/Render/VertexFactory.h`
- `Plugins/GameEngine/Render/Private/LocalVertexFactory.h`
- `Plugins/GameEngine/Render/Private/LocalVertexFactory.cpp`

**修改**

- `Plugins/GameEngine/Asset/Public/Asset/StandardAssets.h`（SoA `FStaticMeshAsset`、`IsValid` 流契约、
  `.masset` v2 payload、OBJ 适配、`MakePyramidMeshAsset` 补切线，删除 `FMeshVertexData`）
- `Plugins/Editor/AssimpImporter/Private/AssimpImporterModule.cpp`（SoA 直写 + 切线/`w` 提取）
- `Plugins/GameEngine/Render/Public/Render/IRender.h`（删除两个硬编码结构，新增几何 + 工厂 7 个方法）
- `Plugins/GameEngine/Render/Private/BuiltinMeshes.{h,cpp}`（SoA + Lengyel 切线 + 切线帧自检）
- `Plugins/GameEngine/Render/Private/RenderModule.cpp`（`UploadMeshGeometry` / `GetMeshGeometry` /
  工厂注册表 / 内置工厂生命周期 / `ResolveMeshAsset` 零拷贝 + 缺流补齐 / 多流销毁）
- `Plugins/GameEngine/Render/CMakeLists.txt`（新增头 + `LocalVertexFactory.cpp`）
- `Plugins/GameEngine/MeshFeature/Private/MeshFeatureModule.cpp`（布局与绑定全走工厂、VS 消费 4 个 location）
- `Plugins/GameEngine/Asset/Private/ObjLoader.cpp`（注释对齐新入口名，无逻辑变化）
- `Samples/Scene3DDemo/Private/Main.cpp`（SoA 适配 + 顶点工厂/多流专项断言）
- `Samples/EditorApp/Private/Main.cpp`（SoA 适配 + 顶点工厂/多流 + `.gltf` 切线全链路断言）
- `Samples/Sandbox/Private/Main.cpp`（SoA 适配 + `.masset` v2 payload 头与切线往返断言）
- `docs/M4_HANDOFF.md`（本节）

## 10. 已知限制 / 下一步

- `ReleaseAssetMirror` 仍只丢弃 mesh **映射**，不释放其 buffer（mesh 池随渲染器生命周期，与
  `UploadMeshGeometry` 的文档契约一致）；
- `EVertexFactoryPassType` 目前只有 `Default` / `PositionOnly`；`DefaultWithTangent` 被合并进
  `Default`（4 流恒定，缺切线由上传器补），未来加深度 prepass 时直接用 `PositionOnly` 即可；
- `BoneIndices` / `BoneWeights` / `Instance0` 属性类型与 `bPerInstance` 流已预留，但尚无皮肤/实例化工厂；
- 材质仍是 `BaseColor` + `AlbedoTexture` 近似（与 Step 4.1 一致），切线已就绪，法线贴图属后续步骤。

---

# Maho — M4 Step 4.1.8 交付报告（`Asset` / `Render` 彻底纯化 + 引擎机制 / 项目应用物理隔离）

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| `Plugins/GameEngine/` 与 `Plugins/Editor/` | **不存在（False / False）** |
| `Plugins/` 纯机制插件 | 恰好 8 个：`Asset` `Common` `Math` `Platform` `RHI` `Render` `UI` `World` |
| `Asset.vcxproj` include | Core + `Asset` + `Common/{Log,Name,Paths}`；**零 `Math` / `RHI` / `Render` / `stb` / `Projects`** |
| `Render.vcxproj` include | Core + `Common/{Config,Log}` + `Math` + `Platform` + `RHI` + `Render` + Vulkan SDK；**零 `Asset` / `Projects`** |
| `build/runtime/bin` 的 `*Editor*` / `*Assimp*` | **0 个文件** |
| 全 5 矩阵 `cmake -Wno-dev --preset runtime/editor` 重新 configure + 编译 | **0 Error / 0 Warning** |
| `dumpbin /DEPENDENTS` 关键 DLL | 仅 `MahoCore.dll + CRT + KERNEL32.dll`；零跨插件 `.lib`（`RHI.dll` 例外地只有 `vulkan-1.dll`，`Platform.dll` 只有 `USER32/SHELL32`） |
| `Engine/Core/` 与 `Engine/Runtime/` | **38 个文件 sha256 全部零改动** |
| 真机实测 | 全部 exit 0、0 Failures、0 Validation Error、0 Validation Warning |

## 1. 新的四层物理架构

```text

├── Engine/                    Core + Runtime（零业务假设，Step 4.1.8 零改动）
├── Plugins/                   8 个纯引擎机制插件（零应用层内容）
├── Projects/DefaultGame/      全部具体游戏 / 标准资产 / 3D 套件 / 编辑器插件
└── Samples/                   宿主可执行文件（运行时仅通过 GetService<T>() 取插件）
```

`Projects/DefaultGame/Plugins/` 承载：`StandardAssets`、`Components`、`SceneMirror`、`RenderKit`、
`MeshFeature`、`UIFeature`、`Editor/{AssimpImporter,EditorCore,EditorViewport,EditorInspector,EditorConsole,EditorPlugins}`。
`Plugins/` 只保留 `Common/{Paths,Name,Config,Log}`、`Platform`、`Math`、`World`、`Asset`、`RHI`、`Render`、`UI`。

## 2. `Asset.dll`：纯机制（零格式 / 零 Math）

- `Public/Asset/IAsset.h` 删除 `DecodeImageBytes` / `EncodePngBytes` / `DecodeObjBytes` / `EncodeObjBytes`
  四个具体格式虚函数；`TAssetCodec<T>` / 异步入导出 / catalog / `.masset` 注册表等泛型机制完整保留。
- `Public/Asset/AssetContainer.h` 删除 `<Math/IMath.h>` 与 `FMaterialAsset` / `FPrefabAsset`（连同其 codec），
  只保留 `FAssetGuid`、`MakeDeterministicGuid`、`GuidToString`、`ParseGuid`、`FMassetHeader`、pack/unpack、
  `IsMassetBytes` 与 `AssetContainerDetail` 字节工具。
- 删除 `Private/ImageDecoder.*`、`ObjLoader.*`、`Public/Asset/StandardAssets.h`；`Private/AssetModule.cpp`
  不再引用 stb / OBJ。
- CMake：`INTERFACE_DEPS` 为空（零 `Math`），`PRIVATE_DEPS` 仅 `Paths/Name/Log.Interfaces`，
  源码只剩 4 个文件（2 头 + 1 cpp + CMakeLists），零 `ThirdParty/stb` 路径。

## 3. `StandardAssets.dll`：标准资产与字节格式（项目侧）

- `Public/StandardAssets/StandardAssets.h`：`FTexture2DAsset` / `FStaticMeshAsset` / `FMaterialAsset` /
  `FPrefabAsset`、`UpdateMeshBounds`、4 个 `TAssetCodec<T>` 偏特化、`MakeCheckerTextureAsset` /
  `MakeGradientTextureAsset` / `MakePyramidMeshAsset`。
- 新增匿名 `IStandardAssetCodecService`（`DecodeImageBytes` / `EncodePngBytes` / `DecodeObjBytes` /
  `EncodeObjBytes`）+ `GetStandardAssetCodecs()`；`StandardAssetsModule.cpp` 实现并注册它。
- `Private/ImageDecoder.*` / `ObjLoader.*` 原样迁入，`stb_image` / `stb_image_write` 仍只编译进一个 TU。
- 依赖：`Asset.Interfaces + Math`（INTERFACE）、`Log.Interfaces`（PRIVATE）；模块依赖 `Asset, Log`。

## 4. `Render.dll`：纯机制（通用具名持久 RT + 扁平 RDG）

`IRender.h` 只保留：扁平 RDG、feature 注册表、多流几何池、`IVertexFactory` 注册表、PSO 缓存、
GLSL→SPIR-V、以及**具名持久 RT 机制**：

- `CreateOrResizeRenderTarget` / `DestroyRenderTarget` / `HasRenderTarget` / `GetRenderTargetExtent` /
  `GetRenderTargetFormat` / `GetRenderTargetTexture` / `GetRenderTargetCount`；
- `IRDGBuilder::ImportRenderTarget(Name)` / `GetTextureExtent` / `GetTextureFormat` /
  `SetPresentSource` / `GetPresentSource` / `GetSwapchainExtent`；
- `ERenderFeatureStage { Setup, Scene3D, PostProcess, UI }`。

彻底删除：`BuiltinMeshes.*`、`LocalVertexFactory.*`、`FLocalVertexFactoryTag`、`Asset.Interfaces` 依赖、
`ResolveTextureAsset` / `ResolveMeshAsset` / `ReleaseAssetMirror` / `GetMirroredAssetCount`、
`SetViewportRenderMode` / `IsViewportRenderMode` / `GetViewportExtent` / `GetViewportColorTexture` /
`GetScene3DColorTexture` / `GetGameCompositeTexture`、`SetSceneClearColor` / `GetSceneClearColor`、
`GetSceneColorFormat` / `GetSceneDepthFormat` / `GetRenderExtent`、`GetDefaultVertexFactory()`、
`AddTransientProbe` 与硬编码的 `SceneColor` / `ViewportColor` / `GameCompositeColor` 拓扑。

RDG 资源布局：每 Slot 固定 32 槽，前 16 槽按 `ImportRenderTarget(Name)` 绑定具名持久靶、后 16 槽为跨帧
按描述复用的 transient 池；帧内同名 import 幂等（同一 `FRDGTextureHandle`）。`PresentSource` 每帧从空开始，
没有 feature 指定时仍然提交整帧、只是不 Present（headless / 离屏的正确语义）。

## 5. `RenderKit.dll`：项目侧 3D 套件

- `KRTScene3DColor = "Scene3DColor"`、`KRTScene3DDepth = "Scene3DDepth"`、
  `KRTGameComposite = "GameCompositeColor"`、`KRTEditorCanvas = "EditorCanvasColor"`、`FLocalVertexFactoryTag`、
  `KDefaultSceneClearColor`、`IRenderKitService`。
- `FLocalVertexFactory`、`BuiltinMeshes`（Cube/Plane/Sphere，4 流 + 切线）原样迁入。
- GPU 资产镜像 `ResolveTextureAsset` / `ResolveMeshAsset` / `ReleaseAssetMirror` / `GetMirroredAssetCount`
  （上传后立刻 `Asset->ReleasePayload`）。
- 项目 3-RT 管线：`SetViewportRenderMode` / `IsViewportRenderMode` / `GetViewportExtent` /
  `GetRenderExtent` / `GetSceneColorFormat` / `GetSceneDepthFormat` / `GetViewportColorTexture` /
  `GetScene3DColorTexture` / `GetGameCompositeTexture` / `GetEditorCanvasTexture` /
  `SetSceneClearColor` / `GetSceneClearColor`。
- `FRenderKitStageFeature`（`ERenderFeatureStage::Setup`）：每帧按 swapchain / viewport 尺寸
  `CreateOrResizeRenderTarget` 四个具名靶，提交 `Render.SceneClearPass`（游戏路径清 3D Color+Depth）
  或 `Render.ViewportClearPass`（分离视口路径清面板 3D 对）+ 可选 `RenderKit.TransientProbe`，
  默认 `SetPresentSource(ImportRenderTarget("Scene3DColor"))`。
- 模块依赖：`Render, Asset, StandardAssets, RHI, Config, Log`。

## 6. 下游迁移

- `MeshFeature`：工厂来自 `GetRenderKit()->GetLocalVertexFactory()`；3D 靶来自
  `RDG.ImportRenderTarget(KRTScene3DColor / KRTScene3DDepth)`；extent 来自 `RDG.GetTextureExtent`；
  管线格式来自 `RenderKit::GetSceneColorFormat / GetSceneDepthFormat`。
- `UIFeature`：`RDG.ImportRenderTarget(KRTScene3DColor / KRTGameComposite / KRTEditorCanvas)`，
  `SetPresentSource` 由 composite / 编辑 shell 指定；`UIRenderer` 的颜色格式由调用方传入。
- `Editor/*`、`AssimpImporter`：`SetViewportRenderMode` / `SetSceneClearColor` / `Resolve*` 全部改走
  `GetRenderKit()`；`AssimpImporter` 的图像解码改走 `GetStandardAssetCodecs()`，依赖新增 `StandardAssets`。
- 样本：`Scene3DDemo` 15 插件、`EditorApp` 21 插件；两者在 `Render->Initialize()` 之后调用
  `RenderKit->Initialize()`，退出时先 `RenderKit->Shutdown()` 再 `Render->Shutdown()`。
  `Sandbox` 先只装 `Asset`（自定义 `FCustomLevelManifest` 二进制往返，断言 `GetStandardAssetCodecs()==nullptr`），
  再按需安装 `StandardAssets` 跑 PNG / BMP / TGA / OBJ / `.masset` 全套往返。

## 7. 真机实测（本机，Windows / VS2022 / Vulkan 1.4.357）

| 矩阵 | 应用 | checks | Failures | Val Err | Val Warn |
| --- | --- | --- | --- | --- | --- |
| runtime Debug | `MahoSandbox` | 278 | 0 | – | – |
| runtime Release | `MahoSandbox` | 278 | 0 | – | – |
| runtime Shipping | `MahoSandbox` | 277 | 0 | – | – |
| editor Debug | `MahoSandbox` | 278 | 0 | – | – |
| editor Release | `MahoSandbox` | 278 | 0 | – | – |
| runtime Debug | `MahoScene3DDemo` Desktop / Mobile（Trace） | 165 / 165 | 0 | 0 | 0 |
| runtime Release | `MahoScene3DDemo` Desktop / Mobile（Trace） | 165 / 165 | 0 | 0 | 0 |
| runtime Shipping | `MahoScene3DDemo` Desktop / Mobile | 147 / 147 | 0 | 0 | 0 |
| editor Debug | `MahoEditorApp` Desktop / Mobile / Headless | 240 / 240 / 228 | 0 | 0 | 0 |
| editor Release | `MahoEditorApp` Desktop / Mobile / Headless | 240 / 240 / 228 | 0 | 0 | 0 |
| 全部 5 bin | `MahoRHIDemo`（43 / 42） | 43 | 0 | 0 | 0 |
| 全部 5 bin | `MahoWindowDemo` | 26 | 0 | 0 | 0 |

`MahoEditorApp` 全部开关：`--test-assets --test-panels --test-hotreload --test-resize --test-menu
--frames=40 --dump-trace=<file>`；`MahoScene3DDemo --frames=40 --test-hotreload --test-resize
--dump-trace=<file>`（Chrome Trace 430 / 434 个 span）。

拖拽压测 `Scripts/DragResizeStress.ps1 -Exe build/editor/bin/Release/MahoEditorApp.exe`：
**PASS** —— `hung=False`、window/swapchain 1280x720、viewportTarget 1181x632、max inter-frame gap
89.6 ms、189 checks / 0 failures / 0 validation。

## 8. 验收过程中发现并修复的真实架构问题

1. **`RenderKit` 晚于 `Render->Initialize` 初始化**：`MeshFeature` 在 feature-init 阶段拿不到工厂 / 内置网格。
   修复：`MeshFeature` 只在 `InitializeResources` 编译 shader / 建 uniform buffer，管线延迟到首帧
   `SetupPasses` 的 `CreatePipelines()`（`RenderKit` 已就绪），失败不再让 feature 启动失败。
2. **`Setup` 阶段创建的具名 RT 不在 `BeginFrame` 的 eager 快照里**：修复为 RDG 增加 owner 的
   `FRDGNamedTargetResolver` 懒解析；`ImportRenderTarget(Name)` 先询问活注册表，再回退快照。
   只靠快照会把上一帧的纹理绑进新帧（64x64 纹理 + 150x150 renderArea → validation error）。
3. **尺寸变化瞬间旧句柄被立即销毁**：面板在 tick 期捕获的纹理句柄可能在 Setup 换靶后变 stale。
   修复：`Render` 把被替换的每 Slot 纹理放入 `RetiredTextures`，下一帧开头再销毁（RHI 仍保留
   two-cycle deferred destroy 的 GPU 安全），录制期句柄始终可解析。

## 9. 变更文件清单（本轮）

- 移动：`Plugins/GameEngine/{World,RHI,Asset,Render,UI}` → `Plugins/*`；
  `Plugins/GameEngine/{Components,SceneMirror,MeshFeature,UIFeature}` 与 `Plugins/Editor/*` →
  `Projects/DefaultGame/Plugins/*`；`Asset/Private/{ImageDecoder,ObjLoader}.*`、
  `Asset/Public/Asset/StandardAssets.h` → `Projects/DefaultGame/Plugins/StandardAssets/`。
- `Plugins/Asset/{Public/Asset/IAsset.h, Public/Asset/AssetContainer.h, Private/AssetModule.cpp, CMakeLists.txt}`
- `Plugins/Render/{Public/Render/IRender.h, Public/Render/VertexFactory.h, Private/RDGBuilder.*, Private/RenderModule.cpp, CMakeLists.txt}`
- 新增 `Projects/DefaultGame/{CMakeLists.txt, Plugins/CMakeLists.txt, Plugins/StandardAssets/*, Plugins/RenderKit/*}`
- 迁移并适配 `Projects/DefaultGame/Plugins/{MeshFeature,UIFeature,Editor/*}`
- `Samples/{Sandbox,Scene3DDemo,EditorApp}/{CMakeLists.txt, Private/Main.cpp}`
- `CMakeLists.txt`、`Plugins/CMakeLists.txt`、`README.md`、`docs/M4_HANDOFF.md`

---

# Maho — M4 Step 4.2 交付报告（语言无关 `Script` 主机 + Lua 5.4.7 / sol2 后端 `LuaScript`）

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| `Plugins/Script/Public/` 的全部 `#include` | `<Core/Base/UniqueFunction.h>`、`<Core/Module/ServiceRegistry.h>` + 6 个 std 头；**零 lua.h、零 sol2、零 Delegate、零 TMulticastEvent** |
| `Plugins/LuaScript/Public/` | **不存在**（匿名插件，零对外头、零 `.Interfaces` 目标） |
| `Script.dll` / `LuaScript.dll` 的 `dumpbin /DEPENDENTS` | 仅 `MahoCore.dll` + CRT（`MSVCP140` / `VCRUNTIME140` / `api-ms-win-crt-*`）+ `KERNEL32.dll`；**零三方 DLL、零跨插件 `.lib`** |
| 全 build 树里引用 `ThirdParty\{lua,sol2}` 的工程文件 | **只有 `LuaScript.vcxproj` 与 `MahoLua.vcxproj`**（`Script` / `MahoSandbox` / `MahoEditorApp` / 其余 20+ 目标全部 0 引用） |
| Lua 静态库的作用域 | `MahoLua`（STATIC，C99，`/W0` + `_CRT_SECURE_NO_WARNINGS`）只 `PRIVATE` 链进 `LuaScript.dll`，无任何其它目标链接它 |
| `Engine/Core/` 与 `Engine/Runtime/` | **38 个文件 sha256 全等**（对 Step 4.1.8 基线：0 changed / 0 missing） |
| 全 5 矩阵（`runtime` D/R/S + `editor` D/R） | **0 Error / 0 Warning** |
| 全部可执行文件（28 次运行） | **0 Failures / 0 Validation Error / 0 Validation Warning** |

## 1. 第三方源码（本机直拷，零联网）

| 目录 | 内容 | 体积 |
| --- | --- | --- |
| `ThirdParty/lua/` | Lua **5.4.7**：32 个核心 `.c` + 27 个 `.h` + `README.md`（60 个文件）。**未拷** `lua.c`、`onelua.c`、`ltests.*`、`testes/`、`manual/`、`.git` | 0.83 MB |
| `ThirdParty/sol2/include/sol/` | sol2 头文件（113 个文件，含 `LICENSE.txt`）；`sol/version.hpp` 自报 `SOL_VERSION_STRING "3.2.3"` —— 即本机 vendored 快照，执行文档里沿用的「3.3.x」是同一份快照的称呼，**以头文件里的宏为准** | 1.1 MB |

构建侧三处改动，都是「让 C 参与构建」的最小代价：

1. `CMakeLists.txt`：`project(Maho LANGUAGES C CXX)`（只有 Lua 的 `.c` 走 C，引擎没有一个 C TU）；
2. `cmake/MahoBuildConfig.cmake`：新增 `CMAKE_C_FLAGS_SHIPPING`。`Shipping` 是**自定义**配置，CMake 不给它任何默认 flag，缺了它 Lua 会在唯一「绝不允许混两份 CRT」的配置里既不优化也不带 `/MD`；
3. `Plugins/LuaScript/CMakeLists.txt`：给 `MahoLua` 显式 `MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"`（同上原因，C 目标也必须钉死动态 CRT）。

## 2. `Script.dll`：语言无关的纯机制主机

`Public/Script/IScript.h` 只定义三样东西（**没有任何 VM 概念**）：

| 类型 | 作用 |
| --- | --- |
| `FScriptValue` + `EScriptValueType` | 唯一能跨 DLL 的值：`Nil / Bool / Int64 / Double / String`（+ `AsNumber/AsInt/AsBool/AsString` 归一化读取） |
| `FScriptHandle{Index, Generation}` | 8 字节代次值句柄：模块实例由后端槽表持有，释放后代次 +1，**旧句柄被拒绝而不是解引用回收内存** |
| `FScriptNativeFn` (`TUniqueFunction<FScriptValue(span<const FScriptValue>)>`) | C++ 侧唯一注入动词：任意后端把它包成 VM 函数 |

`Private/ScriptModule.cpp` 是**唯一**的 `IScriptService` 实现，相对老 `FScriptSystem` 结构性消除了三笔遗留债：

1. **零 `Delegate`**：老实现靠 `TMulticastEvent OnLanguageReady` 广播，这里后端在自己的 `Startup` 里
   `RegisterLanguage(this)`，宿主把缓存的原生绑定**重放**给它——没有同步回调，也没有未知 Worker 线程；
2. **零跨 DLL `delete`**：`RegisterLanguage` 只存**借用指针**（`IScriptLanguage` 实例归后端插件所有，
   析构发生在 `new` 它的那个 DLL 里）；`UnregisterLanguage` 移走指针并把 `Active` 切到剩余后端或 `nullptr`；
3. **原生函数不随后端丢失**：`RegisterNativeFunction` 把可调用体存进**服务**（`shared_ptr` 持有，因为是
   move-only 的 `TUniqueFunction`），每个已注册后端拿到一个转发包装；任何后注册/重装的后端都会被重放，
   包括「在后端存在之前就注册」的那些。`UnregisterNativeModule` 才是真正移除。

转发一律「锁内取指针、锁外调用」，所以 Lua 里的原生函数回调回服务不会自锁。

## 3. `LuaScript.dll`：唯一含 Lua 5.4.7 + sol2 的 TU

| 要点 | 实现 |
| --- | --- |
| 沙箱库 | 只 `open_libraries(base, package, coroutine, string, table, math, utf8)`；**不开 `os` / `io` / `debug`** |
| `print` | 重定向到 `MAHO_LOG_INFO("Lua", ...)`（逐参 `luaL_tolstring`，所以 `print(1, "x", t)` 与 Lua 自带行为一致） |
| UTF-8 路径 | 文件按字节读入（`std::filesystem::path(u8string)` → 宽字符 `CreateFile`）后 `safe_script(bytes, chunkname)`；**不用 `safe_script_file`** |
| `package.path` | `ScriptsDirectory/?.lua;ScriptsDirectory/?/init.lua`（不主动创建目录：后端不该在每个进程的 CWD 里留一个 `Scripts/`） |
| 模块槽表 | `{sol::object, Generation, bUsed}` + 空闲链；`ReloadModule` **原地**换值（句柄不变），`ReleaseModule` 代次 +1 |
| `CallMethod` | 把表当第一个参数传入 ⇒ 等价 `Table:Method(args...)`，与 `function M:OnUpdate(Dt)` 100% 吻合 |
| 错误 | 全部走 `safe_script(..., sol::script_pass_on_error)` / `sol::protected_function`；失败 = `bSucceeded == false` + `ErrorMessage`，**绝不抛过 Lua 的 C 栈** |
| 生命周期 | `FImpl` 成员顺序是设计：`sol::state` 声明在最前（最后析构），槽表/绑定先释放各自的 registry 引用，VM 最后关闭 |

三个实测踩到的坑（都已修掉，写在这里免得下次重踩）：

1. **`IScriptLanguage::Shutdown()` 不能限定名调用**：`Modules` 的 `Shutdown(FModuleContext&)` 与语言的
   `Shutdown()` 在同一个类里重载，`IScriptLanguage::Shutdown()` 是纯虚的非虚调用 → `LNK2019`。改为私有
   `ShutdownVm()` / `ShutdownAllBackends()`，两个入口都调它。
2. **`sol::object` 的 nil 不要用 `make_object(L, sol::lua_nil)`**：默认构造的 `sol::object{}` 本身就是一个
   state-less nil 引用，`push` 时直接 `lua_pushnil`——这是唯一无条件安全的写法。
3. **Shipping 下 `MAHO_LOG_*` 编译成 `((void)0)`**，于是「只在日志里用到」的参数/局部变量变成 C4100/C4101。
   加 `(void)ChunkName;` / `(void)Error;` 后 5 矩阵回到 0 Warning。

## 4. 验收 1：`MahoSandbox::TestScriptAndLuaPlugin()`（86 条断言，`278 → 364` checks）

五段，每段都是一个独立的机制命题：

1. **乱序批量安装**：`{"LuaScript","Log","Config","Script","Paths"}` —— `LuaScript` 排第一但依赖 `Script`，
   只有拓扑排序才能装起来；断言 5 个模块全在、`GetLanguageCount()==1`、`GetLanguage("Lua")` 已初始化；
2. **值 ABI + 错误**：`(7+5)*2-4 → Int64 20`、`3.5*2.0 → Double 7.0`、`'hello'..'_'..'lua' → String`、
   `5>3 → Bool true`、`nil` / 无返回值 / 返回表（表不是值）；语法错误与 `error('boom')`
   都是 `bSucceeded == false` + 非空 `ErrorMessage`（后者含 `boom` 原文）；
3. **原生函数双向封送**：`MathEx.Add3`（Int64 和）、`Join`（字符串参数→字符串返回）、`Scale`（Double）、
   `Not`（Bool）、`Describe`（一次吃 `Int64/String/Double/Bool` 四种参数并按格式回传
   `i=7;s=x;d=1.25;b=true;`）、`Maho.Log`（Nil 返回 + 自己的全局表，C++ 侧确认收到了脚本字符串）；
4. **中文路径的真实 `.lua`**：`Saved/SandboxTest/<non-ascii>/test_actor.lua` → `LoadModule` →
   `CallMethod(OnInit, 2)` → `CallMethod(OnUpdate, 0.5)` 两次（1→2→3，证明 `self` 状态跨调用保留）→
   覆写文件 `ReloadModule`（**同一句柄**立刻跑新逻辑：`4242.5` / `OnInit→100`）→ 代次被改的句柄被拒绝 →
   `ReleaseModule` 后旧句柄失效、二次释放被拒绝、`CollectGarbage` 后计数为 0；另外覆盖了缺失文件、语法坏模块、
   `LoadModuleFromString` 三个错误路径；
5. **运行期热插拔语言后端**：`Uninstall("LuaScript")` → `GetLanguageCount()==0`、`GetActiveLanguage()==nullptr`、
   `ExecuteString` 优雅失败、**服务的 6 条原生绑定仍在**；`Install("LuaScript")` → 自动重放 6 条绑定
   （`Add3(20,22)==42`、`Join('re','play')=='replay'`）；再验证「只装 `Script` 不装后端」时 10 条 API 全部
   优雅失败，然后按需装后端 → 那条「无后端时注册」的 `Triple(14)==42` 立即生效。

> 中文路径这一段第一次跑出来的是**乱码目录 `<mojibake>`**：`std::filesystem::path("中文目录")` 会把源文件里的 UTF-8
> 字节按 ANSI 代码页解码。修正为 `path(std::u8string(u8"..."))` 后，目录名与 `u8string()` 往返都严格是
> `中文目录`——这也正是「UTF-8 路径」这条红线唯一正确的验证方式。

## 5. 验收 2：`MahoEditorApp`（23 个插件 + 每帧 Lua 驱动 ECS 实体）

- `StartupModules` 变成 **23** 个，仍然乱序，且把 `LuaScript` 排在 `Script` **前面**；
- 通过**纯语言无关**的 `RegisterNativeFunction` 注册三个桥：`Game.GetEntityCount`、`Game.GetPositionY`、
  `Game.SetPositionY`（实体句柄 = `Index<<32|Generation` 打包成 `int64`，因为值 ABI 里没有「实体」这种类型）；
- 生成并加载 **真实脚本文件** `Saved/EditorAppTest/<non-ascii>/behavior_actor.lua`（`OnStart` 读实体数、
  `OnUpdate` 用 `0.6 + 1.2*sin(t*2.5)` 写入 `Position.Y` 并返回该值）；
- 帧循环里每帧 `CallMethod(Actor, "OnUpdate", { dt })`（在 `World->BuildFrame` 之前的帧边界）；
  第 8 帧断言「ECS 组件里的 Y **等于** Lua 返回的 Y」「确实离开了出生高度」「留在振幅内」「句柄仍活着」；
  运行结束再断言 `scriptTicks == frames`、最大偏移 > 0.05、最后一个 Y 在振幅内、模块句柄仍为 1；
- 退出顺序：`ReleaseModule` + `UnregisterNativeModule("Game")` **在 `Runtime.Shutdown()` 之前**——
  任何 `FScriptNativeFn` 都不可能活过 `GameWorld.dll`（Step 4.3 之前是 `World.dll`）。

`MahoEditorApp` 的汇总行新增三项可复核数字（本次 Desktop/Headless/40 帧的真实输出）：

```text
[EditorApp] level=Desktop mode=Headless frames=40 objects=60 panels=4 features=3
validationErrors=0 validationWarnings=0 checks=251 failures=0 reloads=4
viewportSeparateFrames=39 primitives=61 traceEvents=434
scriptTicks=40 scriptY=1.518 scriptMaxDev=0.918 window=150x150 swapchain=0x0 ...
```

`scriptTicks=40`（每帧一次）、`scriptY=1.518`（出生 0.6，振幅 1.2 内）、`scriptMaxDev=0.918`（真的在动）。

## 6. 全 5 矩阵构建（重新 configure + 编译）

| 矩阵 | configure | 结果 |
| --- | --- | --- |
| `runtime` Debug | `cmake --preset runtime` | **0 Error / 0 Warning** |
| `runtime` Release | 同上 | **0 Error / 0 Warning** |
| `runtime` Shipping | 同上 | **0 Error / 0 Warning** |
| `editor` Debug | `cmake --preset editor` | **0 Error / 0 Warning** |
| `editor` Release | 同上 | **0 Error / 0 Warning** |

## 7. 真机实测（28 次运行，全部 exit 0）

| 输出目录 | `MahoSandbox` | `MahoScene3DDemo` | `MahoRHIDemo` | `MahoWindowDemo` | `MahoEditorApp` |
| --- | --- | --- | --- | --- | --- |
| `runtime/bin/Debug` | 364 / 0 | 138 / 0（val 0/0） | 43 / 0（0/0） | 26 / 0 | – |
| `runtime/bin/Release` | 364 / 0 | 138 / 0（0/0） | 43 / 0（0/0） | 26 / 0 | – |
| `runtime/bin/Shipping` | 363 / 0 | 137 / 0（0/0） | 42 / 0（0/0） | 26 / 0 | – |
| `editor/bin/Debug` | 364 / 0 | 138 / 0（0/0） | 43 / 0（0/0） | 26 / 0 | D-Headless 251/0、M-Headless 231/0、D-Window 263/0、NoArgs 134/0（全部 val 0/0） |
| `editor/bin/Release` | 364 / 0 | 138 / 0（0/0） | 43 / 0（0/0） | 26 / 0 | D-Headless 251/0、M-Headless 231/0、D-Window 263/0、NoArgs 134/0（全部 val 0/0） |

- 数字含义：`checks / failures`；`val` 为该次运行自报的 `validationErrors / validationWarnings`。
- `Shipping` 少 1 条是既有的 `#if MAHO_DO_CHECK` 裁剪（不是本次新增）。
- `MahoEditorApp` 的四行分别对应：`--headless --feature-level=desktop --frames=40`
  （全开关 + `--dump-trace`）、`--headless --feature-level=mobile --frames=40`（全开关）、
  `--feature-level=desktop --frames=40`（**真窗口**，全开关 + `--dump-trace`）、`--frames=30`（无参窗口）。

## 8. PE 导入表（`dumpbin /DEPENDENTS`，Release）

```text
runtime\bin\Release\Script.dll
    MahoCore.dll
    MSVCP140.dll
    VCRUNTIME140.dll
    VCRUNTIME140_1.dll
    api-ms-win-crt-runtime-l1-1-0.dll
    api-ms-win-crt-math-l1-1-0.dll
    api-ms-win-crt-heap-l1-1-0.dll
    api-ms-win-crt-locale-l1-1-0.dll
    api-ms-win-crt-string-l1-1-0.dll
    KERNEL32.dll

runtime\bin\Release\LuaScript.dll
    MahoCore.dll
    KERNEL32.dll
    MSVCP140.dll
    VCRUNTIME140.dll
    VCRUNTIME140_1.dll
    api-ms-win-crt-runtime/math/heap/stdio/filesystem/string/locale/time/environment/convert-l1-1-0.dll
```

`Shipping` 与 `editor/Release` 的输出同构（CRT 的 api-set 子集略有差异）。**两行结论**：
`MahoCore.dll + CRT + KERNEL32.dll`，Lua 5.4.7 是静态吸收的，没有任何 `lua54.dll` / `sol2` 之类的外来 DLL。

## 9. 变更文件清单（本轮）

**新增**

- `ThirdParty/lua/`（Lua 5.4.7：60 个文件）
- `ThirdParty/sol2/include/sol/` + `ThirdParty/sol2/LICENSE.txt`（113 个文件）
- `Plugins/Script/{CMakeLists.txt, Public/Script/IScript.h, Private/ScriptModule.cpp}`
- `Plugins/LuaScript/{CMakeLists.txt, Private/LuaScriptModule.cpp}`

**修改**

- `CMakeLists.txt`（`LANGUAGES C CXX`）
- `cmake/MahoBuildConfig.cmake`（`CMAKE_C_FLAGS_SHIPPING`）
- `Plugins/CMakeLists.txt`（`add_subdirectory(Script)` + `(LuaScript)`）
- `Samples/Sandbox/{CMakeLists.txt, Private/Main.cpp}`（`TestScriptAndLuaPlugin()`，86 条断言）
- `Samples/EditorApp/{CMakeLists.txt, Private/Main.cpp}`（23 插件 + 三桥 + 每帧 Lua 驱动）
- `README.md`（目录速查 + 新增第 10 节「用脚本驱动游戏逻辑」）
- `docs/M4_HANDOFF.md`（本节）

**零改动**：`Engine/Core/`、`Engine/Runtime/`（38 个文件 sha256 全等）。

## 10. 已知限制 / 下一步

- **两种值不跨 ABI**：表/函数/协程/userdata 只能以 `FScriptHandle` 引用，不能当值传递；表内部字段的
  读写目前没有 `GetField/SetField`，需要时加两个动词即可（后端已能定位任意字段）。
- **只有一个后端**：`IScriptService` 已按多语言写（注册表 + 活跃语言 + 逐后端重放），但除 `Lua` 外还没有
  第二个实现，切换语义只在单后端下被实测过。
- **`CallMethod` 约定**：固定「表作第一个参数（self）」；若要调用「表里的无 self 函数」需要一个
  `CallTableFunction` 动词，目前没有（脚本侧用 `M:A()` 写法即可）。
- **路径解析**：`ScriptsDirectory` 只在后端 `Initialize` 那一刻被捕获（`package.path` 随之固定）；
  运行期改目录只影响之后启动的后端。当前所有调用点都用**绝对路径**加载，所以不受影响。
- `Tools/docs_scan.py --check` 在**整个仓库**上本来就未通过（`IRHI.h` 114 处缺 `@brief`），
  本次新增的 `IScript.h` 68 个成员里 34 个带 `@brief`（覆盖率高于既有头），不属于本轮回归。

---

# Maho — M4 Step 4.3 交付报告（`Plugins/ECS` 纯多实例 Registry 机制 + `GameWorld` 项目特化世界）

> 执行文档：`docs/M4_STEP4_3_ECS_REGISTRY_SPLIT_PLAN.md`。
> 本阶段范围：把原来的 `Plugins/World/` **彻底拆干净** —— 引擎机制层改成纯数据容器
> `Plugins/ECS`（`ECS.dll`，零 World / 零 System / 零 Phase），项目语义层新增
> `Projects/DefaultGame/Plugins/GameWorld`（`GameWorld.dll`：托管活动 Registry + 项目阶段调度 +
> `SpawnPrefab`），并迁移全部项目侧下游插件与样本。`Plugins/World/` 已物理删除。

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| 不修改 `Engine/Core/` 与 `Engine/Runtime/` | ✅ 38 个文件 sha256 全等（与 `redline_before.sha256` 逐条比对） |
| `Plugins/World/` 彻底删除 | ✅ `Test-Path` == `False`（不留空壳） |
| `Plugins/` 只剩 10 个零业务假设的机制目录 | ✅ `Asset, Common, ECS, LuaScript, Math, Platform, Render, RHI, Script, UI` |
| `ECS.vcxproj` include 路径零业务/项目引用 | ✅ 6 条：`Plugins\ECS\{Public,Private,Generated}` + `Engine\Core\Public` + `MahoCore\Generated` + `Plugins\Common\Log\Public` |
| `Plugins/ECS/Public/` 零 `World` / `System` / `Phase` / `Kind` | ✅ 3 个头逐词正则（`\bWorld\b` 等）全部 clean |
| `build/runtime/bin` 零 `*Editor*` / `*Assimp*` / `World.dll` | ✅ 三个配置（D/R/S）全零 |
| `ECS.dll` / `GameWorld.dll` 仅依赖 `MahoCore + CRT + KERNEL32` | ✅ 见 §7 |
| 零跨插件 `.lib` 导入（SceneMirror / Editor* / 三个 exe） | ✅ 见 §7 |
| 类别命名用 `Type` 不用 `Kind` | ✅ |
| 全 5 矩阵 0 Error / 0 Warning | ✅ 见 §5 |

## 1. 拆分后的两层（为什么这样切）

```text
Plugins/ECS/Public/ECS/IECS.h
  IECSRegistry   纯多实例数据容器：组件账本 / Archetype / 16 KB Chunk / Query / ECB / BeginFrame
                 —— 没有 IWorldSystem，没有 EWorldSystemPhase，没有 BuildFrame，没有任何业务假设
  IECSService    多实例工厂：CreateRegistry(Name) / DestroyRegistry(ptr) / GetRegistryCount()
  GetECSService()

Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h
  EGameWorldSystemPhase { Simulation, PostSimulation }        ← 项目的阶段语义
  IGameWorldSystem::RegisterTasks(FTaskSystem&, IGameWorld&, ...)  ← 项目的系统扩展点
  IGameWorld      GetRegistry / GetDefaultRegistry / SetActiveRegistry
                  RegisterSystem / UnregisterSystem / GetSystemCount / BuildFrame
                  SpawnPrefab(FPrefabAsset, WorldOrigin, OutEntities)
                  + 20 个转发到 GetRegistry() 的薄内联便捷方法
  GetGameWorld()
```

- **`BeginFrame(Frame)` 是纯数据时钟**：推进 `GetCurrentFrame()` 并让 `GetWriteVersion()` 反映该帧，
  这正是 `WithChanged<T>` 的比较基准；它不调度任何东西，也不知道“阶段”是什么。
- **谁驱动容器是调用方的事**：`ECS.dll` 既没有 task graph 也没有 worker pool，只有容器。
  `GameWorld.dll` 才决定「先 Simulation 再 PostSimulation」「哪个容器是活动世界」「prefab 变成什么」。
- **文件搬迁**：`ArchetypeStorage.{h,cpp}` 与 `EntityCommandBuffer.h` 原样迁入 `Plugins/ECS`
  （只换 include 与日志前缀 `World:` → `ECS:`），所以 chunk 布局 / swap-and-pop / 迁移边缓存 /
  query 缓存这些有实测历史的行为**零语义变化**。

## 2. `IECSService` 的关键契约

| 契约 | 实现 |
| --- | --- |
| 同进程任意多个隔离容器 | `std::vector<std::unique_ptr<FECSRegistry>>`，指针地址稳定 |
| `DestroyRegistry` 只销毁自己创建的 | **指针身份比遍历**，外来/已销毁指针返回 `false`（不会 double free） |
| 容器之间零共享 | 每容器独立的 component 账本 / archetype / chunk / free list / query cache / write clock |
| 模块卸载即释放 | `Shutdown` 里 `Registries.clear()`，全部 chunk 随容器析构 |

## 3. `GameWorld.dll`

- **模块依赖**：`{ "ECS", "Asset", "StandardAssets", "Log" }`；`RenderKit` 只在 `PRIVATE_DEPS`（编译期 include），
  运行期 `GetRenderKit()` 可能为 `nullptr` —— 这正是 `MahoSandbox` 纯 CLI（无 Vulkan）也能完整跑世界的原因。
- **`SetActiveRegistry(nullptr)` == 切回默认容器**；由于所有便捷方法都转发到 `GetRegistry()`，
  `SceneMirror`（只拿 `World.GetRegistry()`）与编辑器面板（只用转发）都**不需要知道切换发生过**。
- **`BuildFrame`**：`ActiveRegistry->BeginFrame(Adv.Frame)` → 按 `Simulation` → `PostSimulation` 顺序
  调每个系统的 `RegisterTasks`（同阶段内保持注册顺序）。
- **`SpawnPrefab`**：每个节点一个实体（纯变换节点也建，层级不丢）；父节点的 scale 拉伸子节点的 local
  偏移、父旋转旋转该偏移、再叠加父世界坐标，Euler 相加、scale Hadamard；`WorldOrigin` 只偏移根节点。
  `MeshGuid` 有效时按 GUID 载入网格并（有 `RenderKit` 时）解析 GPU MeshId / 材质 BaseColor / Albedo
  贴图；CLI 下解析不到就只写 `FTransformComponent`，绝不因“没有渲染器”而失败。

## 4. 下游迁移（全部一次性切完）

| 插件 / 样本 | 变化 |
| --- | --- |
| `SceneMirror` | `IWorldSystem` → `IGameWorldSystem`，`GetPhase()` 返回 `EGameWorldSystemPhase::PostSimulation`，发布时读 `World.GetRegistry()`（因此自动跟随活动世界）；依赖 `{ "GameWorld", "Log" }` |
| `EditorCore` | `IEditor.h` 只含 `<ECS/IECS.h>`（面板契约里的实体句柄），实现里 `GetGameWorld()` |
| `EditorViewport` / `EditorInspector` / `EditorPlugins` | `GetWorld()` → `GetGameWorld()`，`<World/...>` → `<ECS/...>` + `<GameWorld/IGameWorld.h>`，依赖串 `"World"` → `"GameWorld"` |
| `Samples/Sandbox` | **`TestECSPluginStandalone`**（只装 `{ "ECS", "Log", "Config", "Paths" }`，两个容器 A/B 全隔离：组件账本 7 vs 2、实体 2000 vs 100、archetype/chunk 各算各的、`BeginFrame` 时钟互不影响、同一个 `FTaskSystem` 上并行查询各写各的、ECB 只回放自己的、`DestroyRegistry` 递减到 0 且二次销毁被拒）+ **`TestGameWorldAndSceneMirror`**（乱序安装 9 插件、两阶段排序、`SetActiveRegistry` 切世界后镜像跟着换再切回、3 层 prefab 的世界坐标合成断言） |
| `Samples/Scene3DDemo` | 16 插件乱序安装（`ECS` + `GameWorld`），`IGameWorldSystem` 运动系统 |
| `Samples/EditorApp` | 24 插件乱序安装；`--test-assets` 里**手写的 prefab 层级合成 + guid 解析整块删除**，改为一次 `World->SpawnPrefab(PrefabData, origin, &Spawned)`，并断言合成后的世界变换（子节点 Y=1.2、scale=0.5）与解析出的 GPU 网格/贴图句柄 |

> 这一块是本次重构真正的收获：`MahoEditorApp` 里原先那段「遍历 `FPrefabNode` 算世界矩阵 + 查 guid→MeshId/
> Texture 表」的代码是**项目语义**，它必须住在 `GameWorld.dll`，样本只该说“把这个 prefab 放到这里”。

## 5. 全 5 矩阵构建（重新 configure + 编译）

| 矩阵 | configure | 结果 |
| --- | --- | --- |
| `runtime` Debug | `cmake -Wno-dev --preset runtime` | **0 Error / 0 Warning** |
| `runtime` Release | 同上 | **0 Error / 0 Warning** |
| `runtime` Shipping | 同上 | **0 Error / 0 Warning** |
| `editor` Debug | `cmake -Wno-dev --preset editor` | **0 Error / 0 Warning** |
| `editor` Release | 同上 | **0 Error / 0 Warning** |

旧 `build/runtime` 与 `build/editor` 已**整目录删除后重新 configure**（旧 `World.vcxproj` /
`World.vcxproj.filters` / `.sln` 里的 `World` 工程条目不可能残留）。

## 6. 真机实测（全部 exit 0，0 Failures / 0 Validation Error / 0 Validation Warning）

| 输出目录 | `MahoSandbox` | `MahoScene3DDemo`（D/M/H） | `MahoRHIDemo`（D/H） | `MahoWindowDemo`（W/H） | `MahoEditorApp` |
| --- | --- | --- | --- | --- | --- |
| `runtime/bin/Debug` | 403 / 0 | 165 / 0、148 / 0、138 / 0（val 0/0） | 46 / 0、43 / 0（0/0） | 26 / 0、26 / 0 | – |
| `runtime/bin/Release` | 403 / 0 | 165 / 0、148 / 0、138 / 0（0/0） | 46 / 0、43 / 0（0/0） | 26 / 0、26 / 0 | – |
| `runtime/bin/Shipping` | 402 / 0 | 147 / 0、147 / 0、137 / 0（0/0） | 45 / 0、42 / 0（0/0） | 26 / 0、26 / 0 | – |
| `editor/bin/Debug` | 403 / 0 | 165 / 0、148 / 0、138 / 0（0/0） | 46 / 0、43 / 0（0/0） | 26 / 0、26 / 0 | D-Window 266/0、M-Window 246/0、D-Headless 254/0、M-Headless 234/0、NoArgs 134/0、NoArgs-Headless 129/0（全部 val 0/0） |
| `editor/bin/Release` | 403 / 0 | 同上 | 同上 | 同上 | 同上（266/246/254/234/134/129，全部 0/0） |

- 数字含义：`checks / failures`；`val` 为该次运行自报的 `validationErrors / validationWarnings`。
- `Shipping` 少 1 条是既有的 `#if MAHO_DO_CHECK` 裁剪（不是本次新增）。
- 每一次 `MahoEditorApp` 的 `--test-assets` 运行都同时断言了 **`SpawnPrefab` 生成 2 个实体 + 世界变换合成 +
  两个 prefab 图元带 `.masset` 贴图上屏**（`--dump-trace` 那两行还额外导出了 Chrome Trace）。
- `Scripts/DragResizeStress.ps1 -Exe build\editor\bin\Release\MahoEditorApp.exe`：**PASS**
  （1800 帧、window/swapchain 1280×720、独立视口靶 1181×632、最大帧间隔 86.3 ms、
  `validationErrors=0 validationWarnings=0 failures=0`）。

## 7. PE 导入表（`dumpbin /DEPENDENTS`）

```text
build\runtime\bin\Debug\ECS.dll        -> MahoCore, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
build\runtime\bin\Debug\GameWorld.dll  -> MahoCore, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
build\editor\bin\Debug\{ECS,GameWorld}.dll -> 同上（DLL 是同一份源码，Runtime/Editor 两个预设都生成）
```

| 目标 | 导入表 |
| --- | --- |
| `SceneMirror.dll` | `MahoCore, MSVCP140D, MSVCP140D_ATOMIC_WAIT, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32` |
| `EditorConsole / EditorCore / EditorInspector / EditorPlugins / EditorViewport.dll` | `MahoCore + CRT + KERNEL32` |
| `MahoEditorApp.exe` / `MahoScene3DDemo.exe` | `MahoRuntime, MahoCore + CRT + KERNEL32` |
| `MahoSandbox.exe` | `MahoCore + CRT + KERNEL32` |

**结论**：没有任何插件 `.lib` 被任何 DLL / exe 导入；`GameWorld.dll` 与 `RenderKit.dll` 之间只有运行期
`GetService` 关系。

## 8. 变更文件清单（本轮）

**新增**

- `Plugins/ECS/CMakeLists.txt`
- `Plugins/ECS/Public/ECS/{IECS.h, EntityQuery.h, EntityCommandBuffer.h}`
- `Plugins/ECS/Private/{ArchetypeStorage.h, ArchetypeStorage.cpp, ECSModule.cpp}`
- `Projects/DefaultGame/Plugins/GameWorld/CMakeLists.txt`
- `Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h`
- `Projects/DefaultGame/Plugins/GameWorld/Private/GameWorldModule.cpp`

**删除**

- `Plugins/World/`（整个目录：`CMakeLists.txt` + `Public/World/*` + `Private/*`）

**修改**

- `Plugins/CMakeLists.txt`（`add_subdirectory(World)` → `add_subdirectory(ECS)`，目录注释同步）
- `Projects/DefaultGame/Plugins/CMakeLists.txt`（`GameWorld` 放在 `Components` 与 `SceneMirror` 之间）
- `Projects/DefaultGame/Plugins/SceneMirror/{CMakeLists.txt, Private/SceneMirrorModule.cpp}`
- `Projects/DefaultGame/Plugins/Editor/{EditorCore,EditorViewport,EditorInspector,EditorPlugins}/`（CMake + 源码 + `IEditor.h`）
- `Samples/Sandbox/{CMakeLists.txt, Private/Main.cpp}`（两个测试重组）
- `Samples/Scene3DDemo/{CMakeLists.txt, Private/Main.cpp}`
- `Samples/EditorApp/{CMakeLists.txt, Private/Main.cpp}`
- `README.md`（架构树 + 9 节新增「Step 4.3 分层」说明 + 计数更新）
- `docs/M4_HANDOFF.md`（本节）

**零改动**：`Engine/Core/`、`Engine/Runtime/`（38 个文件 sha256 全等）。

## 9. 已知限制 / 下一步

- **`SetActiveRegistry` 接受任意 `IECSRegistry*`**：`IECSService` 没有「枚举」动词，世界无法验证某个指针
  是否由这个工厂创建（它只校验生命周期边界：`DestroyRegistry` 才做指针身份检查）。若未来需要强校验，
  给 `IECSService` 加一个 `bool Owns(IECSRegistry*)` 即可，不改任何调用点。
- **容器之间没有共享缓存**：两个容器各自持有一份 archetype/query 缓存；内容相同的两个世界不会合并存储。
  这是「隔离优先」的刻意选择（一次进入编辑器 PIE 就切换语义，不做跨世界数据迁移）。
- **`SpawnPrefab` 的旋转按 Euler 相加合成**：与 `FTransformComponent`（Position / RotationEuler / Scale）
  的字段语义一致，因此同一层级在「非交换旋转序列」下与矩阵乘法有极小差异；需要严格旋转合成时应当给
  `FTransformComponent` 换四元数（那是组件 ABI 变更，不在本步范围）。
- **`SpawnPrefab` 只在节点有可解析网格时写 `FMeshRenderComponent`**：纯 CLI 进程（无 `Asset` / `RenderKit`）
  里实体只带变换 —— 这是「CLI 必须可跑」的直接结果，不是缺陷。
- `Tools/docs_scan.py --check` 在**整个仓库**上本来就未通过（`IRHI.h` 等既有头缺 `@brief`）；本轮新增的
  `IECS.h` / `IGameWorld.h` 成员全部带 `@brief`，不属于回归。

---

# Step 4.4 — `Asset.dll` 独立中央资源管理器 Hub + 下游 Spoke 自动同步

> 执行文档：`docs/M4_STEP4_4_RESOURCE_MANAGER_PLAN.md`。
> 本阶段范围：把 `Plugins/Asset/` 从「一个可被驱动的异步资产库」升级为**完整的独立中央资源管理器**
> （运行期编解码注册表 + 环路安全的依赖图递归流式加载包 + 引用计数自动卸载 + 热重载 + 多消费者游标
> 生命周期事件环），并让 `StandardAssets` / `RenderKit` / `GameWorld` 三个下游 Spoke 全部改为
> **事件驱动自动同步**。

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| 不修改 `Engine/Core/` 与 `Engine/Runtime/` | ✅ **38 个源文件 sha256 与 `build/redline_before.sha256` 逐条相同**（0 changed / 0 missing / 0 added） |
| `Plugins/Asset/` 依然零 `Math` / `RHI` / `Render` / `stb` / `Delegate` / `Kind` | ✅ `Asset.vcxproj` 的 `AdditionalIncludeDirectories` 仍是 `Asset{Public,Generated,Private}` + `Engine/Core` + `Paths/Name/Log Public` 共 7 条，**零 Math / RHI / Render / Projects / ThirdParty** 路径 |
| `dumpbin /DEPENDENTS Asset.dll` = `MahoCore + CRT + KERNEL32` | ✅ runtime/editor 两个预设的 Release 产物都一样（见 §6） |
| 跨 DLL 卸载安全：`StandardAssets::Shutdown` 反序 `UnregisterAssetType` 4 个编解码器 | ✅ 见 §2.2；注册的 lambda 是 `StandardAssets.dll` 里的代码，注销即销毁其 `shared_ptr` 宿主 |
| 零跨插件 `.lib` 导入 | ✅ `StandardAssets` / `RenderKit` / `GameWorld` / `MahoSandbox` / `MahoEditorApp` 的导入表只有 `MahoCore`（+ `MahoRuntime`）+ CRT + `KERNEL32` |
| `build/runtime/bin` 零 `*Editor*` / `*Assimp*` | ✅ 递归 0 个；整棵 `build/runtime` 树里 `*ssimp*` 也是 0 个文件 |
| 类别命名用 `Type` 不用 `Kind` | ✅ 新增的设备语言只有 `Type`（`EAssetLifecycleEventType` / `FAssetTypeDesc` / `RegisterAssetType` / `TypeName`） |
| 全 5 矩阵 0 Error / 0 Warning | ✅ 见 §5 |

---

## 1. Hub：`IAsset.h` 的 4 组新纯机制 ABI

```cpp
struct FAssetRequestHandle { std::uint64_t Id; };        // UE FStreamableHandle / Addressables handle
struct FAssetRequestProgress { TotalCount / ReadyCount / FailedCount / bComplete / bSucceeded };
enum class EAssetLifecycleEventType : std::uint8_t { Loaded, Reloaded, Unloading, Failed };
struct FAssetLifecycleEvent { Sequence; Type; Handle; Guid; TypeId; std::string TypeName; };
```

`FAssetInfo` 补 `FAssetGuid Guid` 与 `std::uint32_t RefCount`；`IAssetService` 新增：

| 组 | 动词 |
| --- | --- |
| 运行期编解码注册表 | `RegisterAssetTypeRaw` / `UnregisterAssetType` / `GetRegisteredAssetTypeCount` + 模板糖 `RegisterAssetType<T>(OverrideTypeName = {})` |
| 引用计数 | `AddRef` / `ReleaseRef` / `GetRefCount` |
| 依赖闭包流式加载包 | `RequestLoadAsync(span<const FAssetGuid>)`（+ 单 guid 糖）/ `GetRequestProgress` / `GetRequestHandles` / `ResolveGuidHandle` / `ReleaseLoadRequest` / `GetActiveRequestCount` |
| 热重载 + 事件环 | `ReloadAssetAsync` / `ReadLifecycleEvents(uint64_t& Cursor, vector<FAssetLifecycleEvent>&)` |

> 这 4 组全部是**纯虚 + 纯值**：没有模板、没有 GPU 类型、没有第三方类型跨 DLL 边界；C++20 模板糖
> （`RegisterAssetType<T>`）和单 guid 重载是纯 inline、编译进**调用方**的。

## 2. Hub：`AssetModule.cpp` 的五套机制

### 2.1 依赖闭包（**环路安全**）

`RequestLoadAsync` 从 `RootGuids` 做 **BFS**：`std::unordered_set<FAssetGuid, FAssetGuidHasher> Visited`
在做任何入队之前先 `insert(...).second` 判重，因此 `Cycle1 <-> Cycle2` 这样的 `.masset` 图**必然终止**
（不是「一般不死循环」，而是同一条 guid 永不第二次入队）。闭包里每个 guid 走
`FindRegistryEntry -> ResolveAssetType(TypeName) -> ImportRawAsync(physicalPath, desc, decode)`，
随后 `AddRef` 固定；同一请求内对同一槽位去重（两个 guid 指向同一槽位不会双 pin）。
注册表里没有的 guid、或类型没有注册编解码器，一律记入 `PendingFailed`，**绝不崩溃**。

### 2.2 引用计数与「归零自动卸载」

- `AddRef` / `ReleaseRef` 只动 `Slot.RefCount`；
- **`ReleaseRef` 把计数从 1 降到 0 时**：先 `EmitLifecycleEvent(Unloading)`，再 `DestroySlotLocked`
  （释放载荷 → 擦 `SlotByKey` / `GuidToHandle` → `++Generation`）；
- 原有 `ReleaseAsset(Handle)` 保持**强制立即释放**语义，并且同样先发 `Unloading` —— 因此既有全部调用点
  （含 Step 4.1/4.3 的每一个测试）语义零变化，只是多了一条下游可观测的事件。

### 2.3 热重载（`ReloadAssetAsync`）

槽位保存 `std::shared_ptr<FAssetDecodeFn>`（**不是** move-only 的 `FAssetDecodeFn`，所以槽位仍可拷贝、
同一闭包可反复投递）；`ReloadAssetAsync` 重新投递到 `AssetIO`，`PumpCompleted` 认出 `bIsReload` 后
**原地替换 `Slot.Payload`**：`Index / Generation / RefCount` 全部不动，注释掉的旧载荷在新载荷发布前一直
可读（热重载不会造成「空窗帧」），成功后发 `Reloaded`，失败则保留旧载荷并发 `Failed`。
`procedural://` 这类无文件槽位直接返回 `false`（诚实拒绝，而不是假装成功）。

### 2.4 多消费者游标生命周期事件环（零 `Delegate`）

固定容量 `KLifecycleRingCapacity = 1024` 的环形数组 + 单调递增 `Sequence`（从 1 开始）+ 独立
`EventMutex`；`ReadLifecycleEvents(uint64_t& Cursor, …)` **只推进调用方给的那个 cursor**，因此
`RenderKit` / 未来的 `Audio` / 编辑器可以同时读同一份事件，谁也不会偷走别人的。
游标落后超过容量时从**仍保留的最旧事件**恢复（不重放已消费的）。锁序恒为 `Mutex -> EventMutex`，
读者只取 `EventMutex`，二者不可能死锁。

### 2.5 GUID 索引与 `FAssetInfo.Guid`

注册表新增反向索引 `canonical path -> FAssetGuid`（`ScanContentRoot` / `ExportMassetAsync` / 搬移
`.masset` 后重扫都会维护它），所以**按路径**导入的 `.masset` 也会记录稳定 GUID，
`ResolveGuidHandle` 对「路径导入」和「请求导入」两种来源都成立；`ListAssets` 同时给出 `Guid` 与 `RefCount`。

## 3. Spoke：三个下游的自动同步

### 3.1 `StandardAssets`（编解码器发布者）

`Startup`：注册 `IStandardAssetCodecService` 之后，立刻把 4 个标准类型发布进 Hub
（`RegisterAssetType<FTexture2DAsset>/<FStaticMeshAsset>/<FMaterialAsset>/<FPrefabAsset>`）；
`Shutdown`：**反序**注销（`FPrefabAsset -> FMaterialAsset -> FStaticMeshAsset -> FTexture2DAsset`），
且**在注销 `IStandardAssetCodecService` 之前**完成 —— 注册进去的闭包会调到
`GetStandardAssetCodecs()`，必须先撤干净再让 service 消失。

### 3.2 `RenderKit`（GPU 镜像 Spoke）

`IRenderKitService::SyncAssetMirrors()` 新增，`FRenderKitModule` 持有自己的
`std::uint64_t AssetEventCursor`（`Initialize` 归零、`Shutdown` 归零），**`SetupPasses` 每帧开头自动调用**：

| 事件 | 动作 |
| --- | --- |
| `Unloading` | `ReleaseAssetMirror(Handle)` —— `RHI::DestroyTexture` + 删除纹理/网格两条缓存映射 |
| `Reloaded` | 先销毁旧 GPU 对象并清缓存，若新载荷已就绪**立刻重新上传**（`ResolveTextureAsset` / `ResolveMeshAsset`），是「重建」而不是「静默丢条目」 |
| `Loaded` / `Failed` | 不影响镜像（`Loaded` 由首次 `Resolve*` 惰性建镜像） |

### 3.3 `GameWorld`（实例化 Spoke）

- 新增 `SpawnPrefabByGuid(FAssetGuid, WorldOrigin, OutEntities)`：`ResolveGuidHandle` 取根（**O(1)，零导入**）
  → 校验类型 token → `Get<FPrefabAsset>` → 复用 `SpawnPrefab` 的层级合成；
- `ResolveSurface` 的网格 / 材质 / 贴图三处解析全部改为
  `ResolveGuidAsset<T>`：**先 `Asset->ResolveGuidHandle`（流式包内已就绪，零重复查表）**，
  类型不匹配或未驻留才回退 `ImportByGuidAsync<T>` —— 旧行为 100% 保留。

## 4. 测试

### 4.1 `MahoSandbox`（+80 条断言，纯 CLI）

| 测试 | 覆盖 |
| --- | --- |
| `TestAssetManagerHub`（只装 `{Asset, Log, Name, Paths, Config}`） | 运行期注册 2 个自定义类型（`FHubLeafAsset` / `FHubGroupAsset`，**只存在于测试 TU**）→ 写 6 个 `.masset`（`GroupA -> {LeafShared, LeafOnlyA}`、`GroupB -> {LeafShared}`、`Cycle1 <-> Cycle2`）→ `ScanContentRoot == 6` → 3 个 `RequestLoadAsync` 并发 → **环路请求 `TotalCount == 2 / bSucceeded`（不死循环）** → `GetRefCount(LeafShared) == 2`、`GetRefCount(LeafOnlyA) == 1` → 覆写 `LeafOnlyA.masset` 后 `ReloadAssetAsync`（新内容生效 / 句柄不变 / RefCount 不变 / **双游标读到同一份 `Reloaded`，且重读不重放**）→ `ReleaseLoadRequest(A)`（A 与独占叶子归零卸载、共享叶子存活且计数 1、第三个游标收到 `Unloading`）→ `AddRef/ReleaseRef` 手工 pin → `ReleaseLoadRequest(B)`（共享叶子归零）→ 环路包释放 → 未索引 guid 的失败路径 → `Shutdown` 清空槽位/请求/编解码器/事件环 |
| `TestStandardAssetsHubStreaming`（装 `{Asset, StandardAssets, …}`） | 断言 `GetRegisteredAssetTypeCount() == 4` → 写 `PF -> SM -> M -> T` 4 层 `.masset` → **单次 `RequestLoadAsync(PrefabGuid)`** → `TotalCount == 4 / ReadyCount == 4 / bSucceeded` → 4 个 guid 全部 `ResolveGuidHandle` 命中且载荷可解码 → `ReleaseLoadRequest` 后 4 个槽位全部 `Invalid` |

> 载荷 `shared_ptr` 一律在**内层作用域**读取，原因写在 `Asset/IAsset.h` 的卸载顺序 `@warning` 里：
> 函数级局部变量会在 `Modules.UninstallAll()` 之后析构，而它的 deleter 位于 `StandardAssets.dll`
> —— 本轮实测到一次这样的 `0xC0000005`（`~shared_ptr<const FTexture2DAsset>`），并据此把断言块改成
> `{ … }` 作用域，这也正是既有测试一直使用的写法。

### 4.2 `MahoEditorApp --test-assets`（改为 Hub 驱动）

`Assimp 导入 .gltf/.tga → ScanContentRoot →` **单次 `Asset->RequestLoadAsync(PrefabGuid)`** `→ WaitForAll
→ GameWorld->SpawnPrefabByGuid 上屏 → ReleaseLoadRequest + SyncAssetMirrors`：

- 闭包断言：`TotalCount >= 4`、`ReadyCount == TotalCount`、`FailedCount == 0`、`bSucceeded`；
- 所有句柄改为 `ResolveGuidHandle(guid)`（编辑器不再 `ImportByGuidAsync<T>` 逐资产点名）；
- `SpawnPrefabByGuid` 生成 2 个实体（父/子世界变换 + 网格 + 贴图句柄断言不变）；
- **每帧自动同步的证明**：第 7 帧开头显式 `Kit->SyncAssetMirrors() == 0` —— 说明上一帧的 `SetupPasses`
  已经把事件环读空了；
- **因果断言**：`ReleaseLoadRequest` 之后、`SyncAssetMirrors` 之前镜像数**不变**；调用之后
  `Handled >= 3` 且 `GetMirroredAssetCount()` **下降**（硬断言）。

## 5. 全 5 矩阵构建（重新 configure + 全量编译）

| 矩阵 | 配置 | 结果 |
| --- | --- | --- |
| `runtime` Debug | `cmake --preset runtime` + `--build --config Debug` | **0 Error / 0 Warning** |
| `runtime` Release | 同上 | **0 Error / 0 Warning** |
| `runtime` Shipping | 同上（`MAHO_WITH_LOGGING=0` 也零警告） | **0 Error / 0 Warning** |
| `editor` Debug | `cmake --preset editor` + `--build --config Debug` | **0 Error / 0 Warning** |
| `editor` Release | 同上 | **0 Error / 0 Warning** |

> `Shipping` 这一格是本轮唯一「编译器会替你看红线」的地方：`MAHO_LOG_*` 在 Shipping 里编译成
> `((void)0)`，任何**只被日志引用**的局部变量都会变成 C4189。`RequestLoadAsync` 的 `TotalCount` 就是
> 这样被抓到的，现已显式 `(void)TotalCount;`。

## 6. 真机实测（全部 exit 0，0 Failures / 0 Validation Error / 0 Validation Warning）

`MahoSandbox`（5 矩阵，含本轮新增 2 组）：**Debug 483/0、Release 483/0、Shipping 482/0（editor 两个预设同）**。

`runtime/bin/{Debug,Release,Shipping}`：

| 程序 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoScene3DDemo --frames=40 --headless` | 118 / 0（0/0） | 118 / 0（0/0） | 117 / 0（0/0） |
| `MahoScene3DDemo --frames=40`（Win32） | 121 / 0（0/0） | 121 / 0（0/0） | 120 / 0（0/0） |
| `MahoScene3DDemo --frames=30 --headless --feature-level=mobile` | 118 / 0（0/0） | 118 / 0（0/0） | 117 / 0（0/0） |
| `MahoRHIDemo --frames=30 --headless` | 43 / 0（0/0） | 43 / 0（0/0） | 42 / 0（0/0） |
| `MahoRHIDemo --frames=30`（Win32） | 43 / 0（0/0） | 43 / 0（0/0） | 42 / 0（0/0） |
| `MahoWindowDemo --frames=30`（Win32 / Headless） | 26 / 0 | 26 / 0 | 26 / 0 |

`editor/bin/{Debug,Release}`（`checks / failures`，全部 `validationErrors=0 validationWarnings=0`）：

| 运行 | Debug | Release |
| --- | --- | --- |
| `--headless --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 267 / 0（traceEvents 434） | 267 / 0（434） |
| 同上 + `--feature-level=mobile` | 267 / 0 | 267 / 0 |
| Win32 + `--feature-level=desktop` + 同一组开关 + trace | 279 / 0（434） | 279 / 0（434） |
| Win32 + `--feature-level=mobile` + 同一组开关 + trace | 279 / 0（434） | 279 / 0（434） |
| `--frames=30`（无开关，Win32） | 134 / 0 | 134 / 0 |
| `--headless --frames=30`（无开关） | 129 / 0 | 129 / 0 |

`Scripts/DragResizeStress.ps1 -Exe build\editor\bin\Release\MahoEditorApp.exe`：**PASS**
（1800 帧；window/swapchain 1280×720；独立视口靶 1181×632；dockspace updates 34；viewport resizes 34；
`validationErrors=0 validationWarnings=0 failures=0`；逐帧检查数 204~218，随拖动时序浮动但始终 0 失败）。

## 7. PE 导入表（`dumpbin /DEPENDENTS`，Release）

```text
Asset.dll (runtime + editor) -> MahoCore, MSVCP140, VCRUNTIME140, VCRUNTIME140_1,
                                api-ms-win-crt-{runtime,stdio,filesystem,heap,math,locale,string},
                                KERNEL32
StandardAssets.dll           -> MahoCore + 同一组 CRT + KERNEL32
RenderKit.dll                -> MahoCore + CRT + KERNEL32
GameWorld.dll                -> MahoCore + CRT + KERNEL32
MahoSandbox.exe              -> MahoCore + CRT + KERNEL32
MahoEditorApp.exe            -> MahoRuntime, MahoCore + CRT + KERNEL32
```

`Asset.dll` 里**没有** `Math` / `RHI.dll` / `Render.dll` / `vulkan-1.dll` / `Paths.dll` / `Name.dll` /
`Log.dll`，也没有任何插件 `.lib`：`Paths` / `Name` / `Log` 全部经 `GetService<T>()` 在运行期解析，装不上
也照跑（纯 CPU CLI 可完整使用本步全部机制）。

## 8. 变更文件清单（本轮）

**修改**

- `Plugins/Asset/Public/Asset/IAsset.h`（4 组新 ABI + `FAssetInfo::Guid/RefCount` + 模板糖）
- `Plugins/Asset/Private/AssetModule.cpp`（运行期编解码注册表 / 环路安全闭包 / 引用计数 / 热重载 / 事件环）
- `Projects/DefaultGame/Plugins/StandardAssets/Private/StandardAssetsModule.cpp`（启动注册 4 类型，关闭反序注销）
- `Projects/DefaultGame/Plugins/RenderKit/{Public/RenderKit/IRenderKit.h, Private/RenderKitModule.cpp}`
  （`SyncAssetMirrors` + 每帧 `SetupPasses` 消费 + `Unloading`/`Reloaded` 处理）
- `Projects/DefaultGame/Plugins/GameWorld/{Public/GameWorld/IGameWorld.h, Private/GameWorldModule.cpp}`
  （`SpawnPrefabByGuid` + `ResolveGuidAsset` 优先复用流式包）
- `Samples/Sandbox/Private/Main.cpp`（`FHubLeafAsset`/`FHubGroupAsset` + 2 个新测试 + 80 条断言）
- `Samples/EditorApp/Private/Main.cpp`（`--test-assets` 改为单请求 Hub 驱动 + 镜像回收硬断言）
- `docs/M4_HANDOFF.md`（本节）、`README.md`（架构树 + 命令 + Hub/Spoke 说明）

**零改动**：`Engine/Core/`、`Engine/Runtime/`（38 个文件 sha256 全等）。

## 9. 已知限制 / 下一步

- **`ReleaseLoadRequest` 的 pin 是「每请求一份」**：同一资产被同一请求内的两条不同 guid 命中时只 pin
  一次（去重），因此「引用计数 == 请求数」而不是「引用边数」。这是刻意的：否则一条环边就会让计数虚高、
  释放后资产永远不卸载。
- **热重载不重解码依赖**：`ReloadAssetAsync` 只重读**该槽位自己的文件**。若一次重导入改变了它的依赖边，
  需要重新 `ScanContentRoot` 并重开 `RequestLoadAsync`（依赖闭包是「请求时快照」，不是持续订阅）。
- **`RenderKit` 的网格镜像只能丢映射**：`IRenderService::UploadMeshGeometry` 没有 free 动词，网格缓冲属于
  渲染器生命周期池；`Unloading` 会移除 `AssetMeshes` 映射，但那段 GPU 显存要等渲染器关闭才回收。
  纹理镜像（`RHI::DestroyTexture`）是真正按事件即时回收的。
- **事件环会丢弃最旧事件**：容量 1024，订阅者若整整 1024 条事件没有读就会从最旧保留处恢复（跳过中间）。
  对每帧读取的下游这是不可能发生的；对「离线回放」类消费者需要考虑这个上界。
- `SpawnPrefabByGuid` 在 prefab 载荷已被 `ReleasePayload` 掉时返回 `false`（诚实失败）：prefab 载荷是
  层级数据，不像贴图像素那样可以在 GPU 上找回。

# Maho — M4 Step 4.5 交付报告（`Engine/Runtime` 彻底解耦：只依赖 `MahoCore`）

> 执行文档：`docs/M4_STEP4_5_RUNTIME_DECOUPLE_PLAN.md`。
> 本阶段范围：把 `Engine/Runtime`（`MahoRuntime.dll`）里残留的**插件概念**——`Platform` 的建窗/轮询/销毁、
> `Config` 的 CVar 查找、`Log` 的日志宏——一次性剥离，使这一层**只依赖 `MahoCore`**；同时把根
> `CMakeLists.txt` 恢复为严格单向层次 `Engine/Core → Engine/Runtime → Plugins → Projects/DefaultGame → Samples`。

## 0. 红线核查（先给结论）

| 红线 | 结果 |
| --- | --- |
| 不修改 `Engine/Core/` | ✅ **31 个文件 SHA256 与改动前基线逐条相同**（0 changed / 0 missing / 0 added） |
| `Engine/Runtime/` 零插件 include | ✅ 3 个 `.cpp` + 3 个 `.h` 里 `#include <Platform|Config|Log|…>` **0 处** |
| `Engine/Runtime/` 零窗口概念 | ✅ `CreateWindow` / `WindowDesc` / `bCreateWindow` / `bWindowCreated` / `IPlatform` / `ICVarRegistry` **0 处** |
| `MahoRuntime.vcxproj` include | ✅ 五个 `AdditionalIncludeDirectories` 只有 `Engine/Runtime{Public,Generated,Private}` + `Engine/Core{Public,Generated}`，**零 `Plugins\`、零 `Projects\`** |
| `dumpbin /DEPENDENTS MahoRuntime.dll` | ✅ `Debug` / `Release` / `Shipping` 三格都只有 `MahoCore + CRT + KERNEL32` |
| 根 `CMakeLists.txt` 单向顺序 | ✅ `Engine/Core → Engine/Runtime → Plugins → Projects/DefaultGame → Samples` |
| 全 5 矩阵 0 Error / 0 Warning | ✅ §4 |
| 真机实测 | ✅ **45 次运行 + 2 次拖拽压测，全部 exit 0 / 0 Failures / 0 Validation Error / 0 Validation Warning**（§5） |

---

## 1. 这一层现在只剩什么

`Engine/Runtime` 的语义现在可以一句话说完：**把一批匿名插件装起来，给宿主一个单调帧循环、一个
`FTaskSystem`、一个 CLI 解析器。** 它不知道窗口、不知道 CVar、不知道日志。

| 之前 | 现在 |
| --- | --- |
| `#include <Platform/IPlatform.h>` / `<Config/IConfig.h>` / `<Log/ILog.h>` | 只有 `<Core/MahoCore.h>` + 自己的 `Runtime/*.h` |
| `FEngineConfig::bCreateWindow` + `WindowDesc` | 一并删除（连字段都不存在，误用是编译错误） |
| `FEngineRuntime::CreateWindow(const FWindowDesc&)` + `bWindowCreated` | 删除；建窗是宿主的事（`Platform->CreateWindow`） |
| `Initialize()` 里 `bCreateWindow && GetPlatform()` 建窗 + `MAHO_LOG_INFO` | 删除；`Initialize()` 只装模块、解析 `K`、建池 |
| `Run()` 里 `GetPlatform()->PollEvents/ShouldClose` | 删除；循环恒为 `Clock.Tick() → TaskSystem->Advance(Frame) → OnFrame(...)` |
| `Shutdown()` 里 `GetPlatform()->DestroyWindow()` | 删除；`Modules.UninstallAll()` 反序卸载时 `Platform::Shutdown` 自己销毁窗口 |
| `ResolveFramesInFlight()` 直接 `GetCVarRegistry()` | `FEngineConfig::ResolveFramesInFlight` 宿主回调（type-erased，零 `Config` 耦合） |

`Engine/Runtime/CMakeLists.txt` 因此只剩 `NAME/TYPE/HEADERS/SOURCES`：`DEPS Platform.Interfaces` 与
`PRIVATE_DEPS Config.Interfaces Log.Interfaces` 全部删除（`MahoCore` 由 `maho_add_plugin` 自动 PUBLIC 链接）。

> **顺序即证明**：根 `CMakeLists.txt` 现在先 `add_subdirectory(Engine/Runtime)` 再
> `add_subdirectory(Plugins)`。`MahoRuntime` 的 include 路径只由它自己的链接闭包决定，任何人再在这层写
> 一句 `#include <Platform/...>` 都会在编译期直接失败 —— 层次不是靠 review 守住的，是靠构建系统守住的。

## 2. `K` 的解析：`FEngineConfig::ResolveFramesInFlight`

```cpp
std::function<std::size_t(FEngineRuntime&)> ResolveFramesInFlight;
```

它被**恰好调用一次**，时机是 `Modules.InstallBatch(...)` 之后、`FTaskSystem` 构造之前 —— 也就是
`Config` 已经读完 INI、注册完 `r.FramesInFlight` 之后。优先级：

| 顺序 | 来源 | 说明 |
| --- | --- | --- |
| 1 | `FEngineConfig::FramesInFlight > 0` | 宿主的硬编码值，最高优先 |
| 2 | `--frames-in-flight=K` | 本轮新增的可选 CLI 覆写（`K > 0` 才生效） |
| 3 | `Config.ResolveFramesInFlight(*this)` | 宿主从任意插件读 `K`；返回 `0` 视为「没意见」 |
| 4 | 内置默认 `2` | 只有前三条全部缺席时才用 |

四个样本注入的都是同一段回调（各自 TU 里一个 `ResolveFramesInFlightFromCVars()`）：`GetCVarRegistry()`
为 `nullptr` 返回 2；`Find("r.FramesInFlight")` 为空则注册只读 + Shipping 默认值 2；否则取 `GetInt()`。
因此 **`r.FramesInFlight` 仍是唯一真源**，`DefaultEngine.ini` / `Scene3DDemo.ini` / `EditorApp.ini` 里的
`r.FramesInFlight=3` 一行没改：Debug / Release 的每一次 `WindowDemo` 运行都打印
`Service self-check passed (K=3)`（Shipping 里日志被编译掉，但同一条
「FTaskSystem honored r.FramesInFlight == 3 as single source of truth」断言仍在 45 次运行中全部通过）。

CLI 覆写路径的实测证据（Debug）：

```text
MahoWindowDemo.exe --cli-only --frames-in-flight=3   -> K=3  checks=20 failures=0  exit=0
MahoWindowDemo.exe --cli-only --frames-in-flight=4   -> K=4  checks=20 failures=1  exit=1
                                                       唯一失败项：FTaskSystem honored r.FramesInFlight == 3
```

> 第二条是**故意的反证**：`K` 真的变成了 4，只有那条「应当等于 INI 的 3」的断言失败 —— 说明 CLI 覆写
> 不是空分支，而第 3 条（宿主回调）在无 CLI 时照旧生效。

## 3. 四个样本的迁移（一次性全部切完）

| 样本 | 改动 |
| --- | --- |
| `WindowDemo` | 删 `Config.bCreateWindow`；注入 `ResolveFramesInFlight`；`Runtime.CreateWindow(WinDesc)` → `Plat->CreateWindow(WinDesc)`；`Runtime.Run` 回调**开头**自己 `Plat->PollEvents(Adv.Frame)`，`ShouldClose()` 时 `Host.RequestExit()` + `return`（`--cli-only` 分支不装 `Platform`，故整段带空指针守卫） |
| `RHIDemo` | 删 `Config.bCreateWindow`；注入回调；`Runtime.CreateWindow(WindowDesc)` → `Platform->CreateWindow(WindowDesc)`（自有帧循环里的 `PollEvents` 原本就在，未动） |
| `Scene3DDemo` | 同上；teardown 仍是 `Kit->Shutdown() → Render->Shutdown() → RHI->WaitIdle() → RHI->ShutdownDevice() → Runtime.Shutdown()`，窗口由 `Platform::Shutdown` 在反序卸载时销毁 |
| `EditorApp` | 同上；`EditorApp.ini`（150×150 / `r.FramesInFlight=3`）与 6 个自动化开关全部不变 |

每个样本都在**自己的 TU 里**声明 `ResolveFramesInFlightFromCVars()`：`Engine/Runtime` 不认识 `Config`，
所以「`K` 存在哪里」这句话只可能由宿主说 —— 这正是这一步要的分层。

## 4. 全 5 矩阵构建（重新 configure + 编译）

| 矩阵 | 命令 | 结果 |
| --- | --- | --- |
| `runtime` Debug | `cmake --preset runtime` + `cmake --build --preset runtime-debug` | **0 Error / 0 Warning** |
| `runtime` Release | 同上 | **0 Error / 0 Warning** |
| `runtime` Shipping | 同上 | **0 Error / 0 Warning** |
| `editor` Debug | `cmake --preset editor` + `cmake --build --preset editor-debug` | **0 Error / 0 Warning** |
| `editor` Release | 同上 | **0 Error / 0 Warning** |

五个矩阵里 `MahoRuntime.vcxproj` / `MahoWindowDemo.vcxproj` / `MahoRHIDemo.vcxproj` /
`MahoScene3DDemo.vcxproj` / `MahoEditorApp.vcxproj` 全部重新编译过（`EngineRuntime.cpp` 与四个
`Main.cpp` 都出现在每一格的日志里）。

## 5. 真机实测（45 次运行，全部 exit 0）

`runtime/bin/{Debug,Release,Shipping}`（`checks / failures`，RHI 相关列括号里是 `validationErrors/validationWarnings`）：

| 运行 | Debug | Release | Shipping |
| --- | --- | --- | --- |
| `MahoWindowDemo --cli-only`（**不装 Platform**，K=3） | 20 / 0 | 20 / 0 | 20 / 0 |
| `MahoWindowDemo --headless --frames=10` | 26 / 0 | 26 / 0 | 26 / 0 |
| `MahoWindowDemo --frames=10`（Win32） | 26 / 0 | 26 / 0 | 26 / 0 |
| `MahoRHIDemo --frames=30 --test-resize`（Win32） | 46 / 0（0/0） | 46 / 0（0/0） | 45 / 0（0/0） |
| `MahoRHIDemo --headless --frames=30 --test-resize` | 43 / 0（0/0） | 43 / 0（0/0） | 42 / 0（0/0） |
| `MahoScene3DDemo --feature-level=desktop --frames=30 --test-hotreload --test-resize` | 148 / 0（0/0） | 148 / 0（0/0） | 147 / 0（0/0） |
| `MahoScene3DDemo --feature-level=mobile …`（同上开关） | 148 / 0（0/0） | 148 / 0（0/0） | 147 / 0（0/0） |
| `MahoScene3DDemo --headless --feature-level=desktop …` | 138 / 0（0/0） | 138 / 0（0/0） | 137 / 0（0/0） |
| `MahoSandbox` | 483 / 0 | 483 / 0 | 482 / 0 |

`editor/bin/{Debug,Release}`（全部 `validationErrors=0 validationWarnings=0`）：

| 运行 | Debug | Release |
| --- | --- | --- |
| Win32 + `--feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=…` | 279 / 0 | 279 / 0 |
| Win32 + `--feature-level=mobile` + 同一组开关 | 259 / 0 | 259 / 0 |
| `--headless --feature-level=desktop --frames=40` + 同一组开关 + trace | 267 / 0 | 267 / 0 |
| `--headless --feature-level=mobile --frames=40` + 同一组开关 | 247 / 0 | 247 / 0 |
| `--frames=30`（无开关，Win32） | 134 / 0 | 134 / 0 |
| `--headless --frames=30`（无开关） | 129 / 0 | 129 / 0 |
| `MahoWindowDemo --cli-only` / `--frames=10` | 20 / 0、26 / 0 | 20 / 0、26 / 0 |
| `MahoSandbox` | 483 / 0 | 483 / 0 |

`Scripts/DragResizeStress.ps1`（真窗口拖拽 + Win32 模态 size loop，1800 帧）：

| 目标 | checks / failures | validation E/W | window / swapchain | 独立视口靶 | 最大帧间隔 |
| --- | --- | --- | --- | --- | --- |
| `editor/bin/Release/MahoEditorApp.exe` | 206 / 0 | 0 / 0 | 1280×720 / 1280×720 | 1181×632 | 184.7 ms |
| `editor/bin/Debug/MahoEditorApp.exe` | 206 / 0 | 0 / 0 | 1280×720 / 1280×720 | 1181×632 | 102.8 ms |

两者 `RESULT : PASS`：phase A 30×`MoveWindow` 1262 / 1203 ms，phase B 模态循环 1046 / 1007 ms
（`hung=False`），dockspace / viewport resize 33 / 36 次，`trace frames = 1800 / 1600`。
（同一台机器上跑过 3 轮，逐轮 `checks` 在 202–210 之间、最大帧间隔在 92–185 ms 之间浮动 —— 拖拽时序
本身就不是定值，判定条件始终是 `failures=0 / validation 0/0 / gap < 400 ms`，三轮全 PASS。）

> 这一格是窗口所有权迁回宿主后最该跑的一次：`PollEvents` 不再由 `FEngineRuntime` 调用，而由样本帧循环
> 每帧显式调用；拖拽期间泵线程被模态循环占住、帧循环却必须继续跑 —— 结果与 Step 4.4 持平（最大帧间隔
> 185 ms / 103 ms，远低于 400 ms 的「卡死」阈值）。

### 5.1 验收中发现并修复的一处「测试自身」的时间假设

第一次全量矩阵里 `editor_Release_noargs_headless` 出现过**一次** `failures=1`，失败项是
「the scripted entity actually MOVED off its spawn height (the Lua sine drove it)」。
根因不在本轮改动，而在那条断言把**帧号**当成了**时间**：行为脚本的位移是
`BaseY + 1.2 * sin(2.5 * Time)`，`Time` 是每帧 `dt` 的累加，而断言在第 8 帧就要求
`|Y - BaseY| > 0.05` —— 这等价于要求前 8 帧累计 **≥ 16.7 ms**。无头的 Release 编辑器跑 8 帧只要
约 12 ms，于是 `1.2 * sin(2.5 × 0.012) ≈ 0.036`，断言在快机器上**必然概率性失败**（慢的 Debug 反而稳过，
所以之前一直没暴露）。

修法是让断言对着**同一个 dt 流**：宿主自己累加 `ScriptElapsed += Clock->GetDeltaTime()`，把
`BaseY + 1.2 * sin(2.5 * ScriptElapsed)` 算出来，再断言组件的 `Y` 与它相差 `< 2e-3` —— 这条在任何机器
速度、任何帧率下都精确成立，而且比原来的 `> 0.05` 更强（它验证的是「Lua 的正弦由这个 dt 流驱动」，
而不是「碰巧挪了一点」）。运行级断言 `ScriptMaxDeviation > 0.05` 保留。修完连续 6 次
`--headless --frames=30` 全过（`scriptMaxDev=0.129..0.149`，checks 恒为 129），全量矩阵 45/45 通过。

## 6. PE 导入表（`dumpbin /DEPENDENTS build\runtime\bin\<Config>\MahoRuntime.dll`）

```text
Debug    -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
Release  -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1,
            api-ms-win-crt-{runtime,string,heap,stdio}-l1-1-0, KERNEL32
Shipping -> 与 Release 完全相同
```

三格里**没有** `Platform.dll` / `Config.dll` / `Log.dll` / `Paths.dll` / `Name.dll` / `Math` / `RHI.dll` /
`Render.dll` / `vulkan-1.dll`，也没有任何一个插件 `.lib`。四个 `FEngineRuntime` 消费方的导入表同样干净：

```text
MahoWindowDemo.exe / MahoRHIDemo.exe / MahoScene3DDemo.exe / MahoEditorApp.exe
    -> MahoRuntime.dll, MahoCore.dll + 同一组 CRT + KERNEL32      （零插件 DLL）
MahoSandbox.exe（不用 FEngineRuntime，直连 FModuleManager）
    -> MahoCore.dll + 同一组 CRT + KERNEL32
```

## 7. 变更文件清单（本轮）

**修改**

- `CMakeLists.txt`（`Engine/Runtime` 移到 `Plugins` 之前；层次注释改为五层单向）
- `Engine/Runtime/CMakeLists.txt`（删除 `DEPS Platform.Interfaces` / `PRIVATE_DEPS Config.Interfaces Log.Interfaces`）
- `Engine/Runtime/Public/Runtime/EngineRuntime.h`（删 include / `bCreateWindow` / `WindowDesc` / `CreateWindow` / `bWindowCreated`；新增 `ResolveFramesInFlight`；重写文档注释）
- `Engine/Runtime/Private/EngineRuntime.cpp`（删三处插件 include / 日志宏 / 建窗 / `PollEvents` / `DestroyWindow`；`K` 改为四级解析）
- `Samples/WindowDemo/Private/Main.cpp`
- `Samples/RHIDemo/Private/Main.cpp`
- `Samples/Scene3DDemo/Private/Main.cpp`
- `Samples/EditorApp/Private/Main.cpp`
- `docs/M4_HANDOFF.md`（本节）、`README.md`（目录树 + `Engine/Runtime` 说明 + Step 4.5 分层注记）

**零改动**：`Engine/Core/`（31 个文件 SHA256 全等，基线快照见 §0）。

## 8. 已知限制 / 下一步

- **`ResolveFramesInFlight` 每进程只调用一次**：它是「启动时解析 `K`」的钩子，不是运行期订阅。
  想改 `K` 必须重启进程（`r.FramesInFlight` 本身也是 `ReadOnly`，这条约束没有变）。
- **没有 `Platform` 的宿主必须自己收尾窗口**：`FEngineRuntime::Shutdown()` 不再兜底
  `DestroyWindow`。只要窗口是通过 `Platform` 插件创建的，反序卸载就会销毁它；若宿主绕开插件直接持有
  一个 OS 窗口，那是宿主自己的资源，得自己关。这正是「引擎不了解窗口」的代价，也是它的定义。
- **`K` 的来源现在是宿主的责任**：任何一个新宿主忘记注入 `ResolveFramesInFlight`，就会静默退回默认 2
  （与 `MAHO_FRAMES_IN_FLIGHT` 的语义一致），不会崩、也不会读错别人的值。写新宿主时把
  `WindowDemo` 的那 20 行 `ResolveFramesInFlightFromCVars()` 照抄即可。
- **`Engine/Runtime` 仍然是「宿主壳」而不是「框架」**：它只做装插件 + 帧循环。窗口、输入、CVar、日志
  的存在感从此只在 `Plugins/` 与 `Samples/` 里 —— 下一步若要让多个宿主共享窗口策略，应该是
  `Plugins/` 下的一个新插件，而不是把窗口概念请回这一层。
