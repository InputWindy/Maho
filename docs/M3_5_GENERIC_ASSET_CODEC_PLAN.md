# Maho — M3.5 泛型异步资源系统重构执行文档（`Asset.dll` 纯 CPU 化 + `TAssetCodec<T>` + `Render` 下游 GPU 镜像）

> **重构动机**：
> 1. 原 Step 3.1 的 `Asset.dll` 硬编码了 `Texture2D` / `StaticMesh` 两种类型，无法由外部插件扩展新资产类型且缺少异步导出；
> 2. 原 `Asset.dll` 反向耦合了 `RHI` 与 `Render` 去做 CPU→GPU 上传，倒置了分层——**`Asset` 应是纯 CPU 异步 IO / 泛型编解码 / 资产目录层，`Render` 才是 `Asset` 的下游消费者**。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Asset.dll` 彻底脱离 GPU（零 `RHI`、零 `Render`、零 `Platform`）**：
   - `Asset/CMakeLists.txt`：`INTERFACE_DEPS` 仅 `Math`（加默认 `MahoCore`），`PRIVATE_DEPS` 仅 `Paths.Interfaces Name.Interfaces Log.Interfaces`（Win32 私有链接 `windowscodecs ole32`）；
   - `KAssetDependencies = { "Paths", "Name", "Log", nullptr }`；
   - `Asset.dll` 必须能在 **无窗口、无 Vulkan、无 Render 的 `MahoSandbox` CLI 进程**里单独安装并跑通全部泛型异步导入/导出测试！
3. **无头文件环、零跨插件 `.lib` 导入**：
   - `Asset.Interfaces` 绝不包含 `<RHI/IRHI.h>` 或 `<Render/IRender.h>`；
   - `Render.Interfaces` 可单向引用 `Asset.Interfaces`（`Asset -> Math/Core`，`Render -> RHI/Asset/Math/Core`，严格有向无环）；
   - `Asset.dll`、`Render.dll`、`EditorPlugins.dll`、`MahoSandbox.exe`、`MahoScene3DDemo.exe`、`MahoEditorApp.exe` 全部零跨插件 `.lib` 导入（`dumpbin /DEPENDENTS` 核查）。
4. **零 `Delegate`、零跨 DLL 裸指针 `delete`**：
   - 保持 `FThreadedServer("AssetIO")` + `TMailbox` 完成回传；
   - 资产载荷使用 `std::shared_ptr<const void>`（由调用方模块构造 `std::shared_ptr<TAsset>` 隐式类型擦除，deleter 留在 owner 模块的 control block 中，彻底规避老引擎 `MAHO_RESOURCE_API` + `TResourceCreator` 繁重契约，并在 `IAsset.h` 写明卸载顺序 `@warning`）。
5. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/GameEngine/Asset/Public/Asset/StandardAssets.h`（纯 CPU 标准资产结构体 `FTexture2DAsset`、`FMeshVertexData`、`FStaticMeshAsset` + 它们的 `TAssetCodec<T>` 偏特化 + `MakeCheckerTextureAsset(...)` 纯 CPU 生成器）

### 修改文件
1. `Plugins/GameEngine/Asset/CMakeLists.txt`（移除 `RHI.Interfaces` / `Render.Interfaces`，`INTERFACE_DEPS Math`）
2. `Plugins/GameEngine/Asset/Public/Asset/IAsset.h`（升级为泛型 `TAssetCodec<T>` + 非模板类型擦除 ABI + `ImportAsync<T>` / `ExportAsync<T>` / `RegisterAsset<T>` / `Get<T>` / `ReleasePayload`）
3. `Plugins/GameEngine/Asset/Private/ImageDecoder.h` & `.cpp`（在原有 WIC 解码基础上增加 WIC PNG 编码 `EncodePngRgba8`，支撑真实 PNG `ExportAsync<FTexture2DAsset>`！）
4. `Plugins/GameEngine/Asset/Private/ObjLoader.h` & `.cpp`（脱离 `Render/IRender.h` 依赖，直接输出 `FStaticMeshAsset`，并增加 `EncodeObjMesh` 支撑真实 `.obj` `ExportAsync<FStaticMeshAsset>`！）
5. `Plugins/GameEngine/Asset/Private/AssetModule.cpp`（彻底移除 `RHI`/`Render` 调用，实现纯 CPU 泛型异步导入/导出/目录 + 幂等 `(NormalizedPath, TypeId)` 复用 + `ReleasePayload` CPU bulk 释放）
6. `Plugins/GameEngine/Render/CMakeLists.txt`、`Public/Render/IRender.h`、`Private/RenderModule.cpp`（作为 `Asset` 的下游，新增 `ResolveTextureAsset(FAssetHandle)` / `ResolveMeshAsset(FAssetHandle)` / `ReleaseAssetMirror(FAssetHandle)` + 自动上传 GPU 镜像并在上传后调 `Asset->ReleasePayload(H)` 释放 CPU 大块内存！）
7. `Plugins/Editor/EditorPlugins/CMakeLists.txt` & `Private/EditorPluginsModule.cpp`（使用 `Asset->ImportAsync<FTexture2DAsset>` / `ImportAsync<FStaticMeshAsset>` + `Render->ResolveTextureAsset` 展示缩略图与 `ApplyToSelected`）
8. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`（新增 CLI 独立 `Asset.dll` 泛型编解码验收测试组：自定义插件外资产类型 + 异步导出 + 异步导入往返 + 真实 PNG/OBJ 往返 + `ReleasePayload` + 并发/卸载）
9. `Samples/Scene3DDemo/Private/Main.cpp` & `Samples/EditorApp/Private/Main.cpp`（迁移到新泛型 `Asset->ImportAsync<T>` / `ExportAsync<T>` + `Render->ResolveTextureAsset` / `ResolveMeshAsset` 链路）
10. `docs/M3_HANDOFF.md`（追加第 17 节 M3.5 泛型资产系统交付报告）

---

## 2. 精确接口与模块设计规范

### 2.1 `Plugins/GameEngine/Asset/Public/Asset/IAsset.h`（纯 CPU、零 RHI/Render）

```cpp
enum class EAssetLoadState : std::uint8_t
{
	Invalid = 0,
	Loading = 1,
	Ready   = 2,
	Failed  = 3,
};

enum class EAssetExportState : std::uint8_t
{
	Invalid = 0,
	Pending = 1,
	Succeeded = 2,
	Failed  = 3,
};

struct FAssetHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FAssetHandle&) const noexcept = default;
};

struct FAssetExportHandle
{
	std::uint64_t Id = 0;
	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetExportHandle&) const noexcept = default;
};

struct FAssetTypeDesc
{
	const void*      TypeId = nullptr; ///< Maho::TypeToken<TAsset>()
	std::string_view TypeName;         ///< Maho::TypeSpelling<TAsset>()
};

template <typename TAsset>
[[nodiscard]] inline FAssetTypeDesc MakeAssetTypeDesc() noexcept
{
	return FAssetTypeDesc{ TypeToken<TAsset>(), TypeSpelling<TAsset>() };
}

/// @brief 泛型编解码器主模板：任意业务/第三方插件按资产类型偏特化即可接入异步导入与导出，
///        无需修改 Asset.dll 一行代码。
///        最小契约：
///          - static bool Decode(std::span<const std::byte> Bytes, TAsset& Out);
///        可选导出契约：
///          - static bool Encode(const TAsset& Asset, std::vector<std::byte>& Out);
template <typename TAsset>
struct TAssetCodec;

struct FAssetInfo
{
	FAssetHandle    Handle{};
	const void*     TypeId       = nullptr;
	std::string     TypeName;
	EAssetLoadState State        = EAssetLoadState::Invalid;
	std::string     Path;
	bool            bHasPayload  = false; ///< true = CPU 载荷仍在内存；ReleasePayload 后变 false
	std::uint64_t   SourceBytes  = 0;
};
```

- **`IAssetService` 纯虚 ABI（零模板虚函数、零 GPU 类型）**：
  - `virtual bool Initialize() = 0;` / `virtual void Shutdown() = 0;`
  - `using FAssetDecodeFn = TUniqueFunction<std::shared_ptr<const void>(std::span<const std::byte>)>;`
  - `virtual FAssetHandle ImportRawAsync(std::string_view VirtualOrPhysicalPath, const FAssetTypeDesc& TypeDesc, FAssetDecodeFn DecodeFn) = 0;`（幂等：同一 `(NormalizedPath, TypeId)` 直接返回现有句柄；在 `AssetIO` 线程读取文件字节后调用 `DecodeFn`，结果投递进 `TMailbox`）
  - `virtual FAssetExportHandle ExportBytesAsync(std::string_view DestinationPath, std::vector<std::byte> EncodedBytes) = 0;`（在 `AssetIO` 线程自动建父目录并写入物理文件，结果经 `TMailbox` 回传）
  - `virtual FAssetHandle RegisterAssetRaw(std::string_view VirtualName, const FAssetTypeDesc& TypeDesc, std::shared_ptr<const void> Payload) = 0;`（同步注册程序化/内存资产，立即可用 `Ready`）
  - `virtual void PumpCompleted(std::vector<FAssetHandle>* OutNewlyReady = nullptr) = 0;`（帧安全点排干导入与导出完成邮箱，更新状态）
  - `virtual void WaitForAll() = 0;`（`AssetIO.Flush()` + `PumpCompleted()`）
  - `virtual bool ReleasePayload(FAssetHandle Handle) = 0;`（丢弃 CPU 载荷释放内存，保持句柄与目录元数据有效、`bHasPayload = false`，供下游 `Render` 上传 GPU 后调用！）
  - `virtual bool ReleaseAsset(FAssetHandle Handle) = 0;`（销毁槽位并递增代次）
  - `[[nodiscard]] virtual EAssetLoadState GetState(FAssetHandle Handle) const noexcept = 0;`
  - `[[nodiscard]] virtual EAssetExportState GetExportState(FAssetExportHandle Handle) const noexcept = 0;`
  - `[[nodiscard]] virtual const void* GetTypeId(FAssetHandle Handle) const noexcept = 0;`
  - `[[nodiscard]] virtual std::shared_ptr<const void> GetPayloadRaw(FAssetHandle Handle, const void* ExpectedTypeId) const noexcept = 0;`（仅 `State == Ready && TypeId == ExpectedTypeId` 时返回非空）
  - `[[nodiscard]] virtual FAssetHandle FindByPath(std::string_view VirtualOrPhysicalPath, const void* TypeId) const = 0;`
  - `[[nodiscard]] virtual std::vector<FAssetInfo> ListAssets() const = 0;`
  - `[[nodiscard]] virtual std::size_t GetAssetCount() const noexcept = 0;`
  - **纯 CPU 字节编解码辅助（隔离 WIC 与 OBJ 实现，避免三方/OS 符号泄露，保持零跨插件 `.lib` 链接）**：
    - `virtual bool DecodeImageBytes(std::span<const std::byte> Bytes, std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) const = 0;`
    - `virtual bool EncodePngBytes(std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8, std::vector<std::byte>& OutPng) const = 0;`
    - `virtual bool DecodeObjBytes(std::span<const std::byte> Bytes, std::vector<float>& OutInterleavedPosNormUv, std::vector<std::uint32_t>& OutIndices) const = 0;`（每顶点 8 float：`Pos(3)+Norm(3)+UV(2)`，让 `IAsset.h` 连顶点结构体都无需耦合！）
    - `virtual bool EncodeObjBytes(std::span<const float> InterleavedPosNormUv, std::span<const std::uint32_t> Indices, std::vector<std::byte>& OutObj) const = 0;`
  - **头文件 C++20 模板语法糖（全部 inline 在 `IAssetService` 内）**：
    - `template <typename TAsset> FAssetHandle ImportAsync(std::string_view Path)`：构造 lambda `DecodeFn`（内部 `auto Obj = std::make_shared<TAsset>(); return TAssetCodec<TAsset>::Decode(Bytes, *Obj) ? std::shared_ptr<const void>(std::move(Obj)) : nullptr;`）并调 `ImportRawAsync`；
    - `template <typename TAsset> FAssetExportHandle ExportAsync(std::string_view DestinationPath, const TAsset& Asset)`：调用 `TAssetCodec<TAsset>::Encode(Asset, Bytes)`，成功则 `ExportBytesAsync`；
    - `template <typename TAsset> FAssetExportHandle ExportAsync(std::string_view DestinationPath, FAssetHandle Handle)`：从 `Get<TAsset>(Handle)` 取载荷并导出；
    - `template <typename TAsset> FAssetHandle RegisterAsset(std::string_view Name, TAsset Value)`；
    - `template <typename TAsset> std::shared_ptr<const TAsset> Get(FAssetHandle Handle) const noexcept`；
    - `template <typename TAsset> FAssetHandle Find(std::string_view Path) const`。
  - **卸载顺序 `@warning`**：清楚注明任何持有 `std::shared_ptr<const TAsset>` 或向 `Asset` 注册自定义 `TAsset` 的子模块，必须在卸载该子模块前先 `ReleaseAsset` / `ReleasePayload`（并清空局部 `shared_ptr`），否则 control block deleter 指向已卸载镜像。

### 2.2 `Plugins/GameEngine/Asset/Public/Asset/StandardAssets.h`
- 定义纯 CPU 标准资产类型（仅依赖 `Asset/IAsset.h` 与 `Math/IMath.h`）：
  - `FTexture2DAsset { std::uint32_t Width = 0; std::uint32_t Height = 0; std::vector<std::byte> Rgba8; }`
  - `FMeshVertexData { FVec3 Position; FVec3 Normal; FVec2 UV; }`（`static_assert(sizeof(FMeshVertexData) == 32)`，与 `FStaticMeshVertex` 逐字节同构）
  - `FStaticMeshAsset { std::vector<FMeshVertexData> Vertices; std::vector<std::uint32_t> Indices; }`
- 提供两个开箱即用的 `TAssetCodec` 特化：
  - `template <> struct TAssetCodec<FTexture2DAsset>`：`Decode` 调 `GetAssetService()->DecodeImageBytes`，`Encode` 调 `EncodePngBytes`；
  - `template <> struct TAssetCodec<FStaticMeshAsset>`：`Decode` 调 `DecodeObjBytes`，`Encode` 调 `EncodeObjBytes`；
- 提供纯 CPU 辅助函数 `MakeCheckerTextureAsset(std::uint32_t Width, std::uint32_t Height, std::uint32_t TileSize = 16)`，返回 `FTexture2DAsset`（用户 `Asset->RegisterAsset("procedural://Checker", MakeCheckerTextureAsset(...))` 即可！）。

### 2.3 下游 `Render` 的 GPU 镜像（`Plugins/GameEngine/Render/`）
- `Render/CMakeLists.txt`：`INTERFACE_DEPS` 加上 `Asset.Interfaces`（纯头文件，零 `.lib`）。
- `Public/Render/IRender.h` 在 `IRenderService` 新增（纯值句柄）：
  - `[[nodiscard]] virtual FRHITextureHandle ResolveTextureAsset(FAssetHandle Handle) = 0;`
    - 若缓存已存在该 `FAssetHandle`（匹配 `(Index, Generation)`）的 GPU 纹理 → O(1) 直接返回；
    - 否则向 `GetAssetService()` 查询 `Asset->Get<FTexture2DAsset>(Handle)`：若尚未 `Ready` 或无载荷返回 `{}`；若已 `Ready` 则通过 `RHI->CreateTexture + UploadTexture` 创建 GPU 镜像、存入缓存、**并立即调用 `Asset->ReleasePayload(Handle)` 丢弃 CPU 像素大块内存**，返回 `FRHITextureHandle`！
  - `[[nodiscard]] virtual std::uint32_t ResolveMeshAsset(FAssetHandle Handle) = 0;`
    - 若缓存已存在该 `FAssetHandle` 的 `MeshId` → 直接返回；
    - 否则从 `Asset->Get<FStaticMeshAsset>(Handle)` 上传到 `UploadStaticMesh`、缓存 `MeshId`、**调 `Asset->ReleasePayload(Handle)` 丢弃 CPU 顶点缓冲**，返回 `MeshId`！
  - `virtual void ReleaseAssetMirror(FAssetHandle Handle) = 0;`（销毁对应 GPU 纹理并从缓存移除；`Render::Shutdown()` 自动清理所有镜像纹理）。
  - `[[nodiscard]] virtual std::size_t GetMirroredAssetCount() const noexcept = 0;`（供回归断言验证）。

### 2.4 调用方迁移（极其清爽）
- `EditorPluginsModule.cpp`：
  - 拖入 `.png/.jpg/.bmp` → `Asset->ImportAsync<FTexture2DAsset>(Path)`；
  - 拖入 `.obj` → `Asset->ImportAsync<FStaticMeshAsset>(Path)`；
  - 展示列表与缩略图：对 `Info.TypeId == TypeToken<FTexture2DAsset>()` 且 `State == Ready` 的资产调用 `Render->ResolveTextureAsset(Info.Handle)` 拿到 `FRHITextureHandle` 画 48×48 `UI::Image` 并用于 `ApplyToSelected`！
- `Samples/Scene3DDemo/Private/Main.cpp` & `Samples/EditorApp/Private/Main.cpp`：
  - 棋盘格：`Asset->RegisterAsset("procedural://Checker", MakeCheckerTextureAsset(...))` → `Render->ResolveTextureAsset(CheckerAsset)`；
  - 异步导入导出测试：直接用 **`Asset->ExportAsync<FTexture2DAsset>(TempPng, ...)`** 与 **`Asset->ExportAsync<FStaticMeshAsset>(TempObj, ...)`** 写出真 PNG/OBJ → 再 `ImportAsync<FTexture2DAsset>` / `ImportAsync<FStaticMeshAsset>` 异步读回 → `Render->ResolveTextureAsset` / `ResolveMeshAsset` 上传 GPU 并验证 **`bHasPayload` 在上传后自动变为 `false`（CPU bulk 已释放！）** → 参与真实 3D 绘制！

---

## 3. 验收要求（全部本机实测）

1. **`MahoSandbox` 新增纯 CLI 泛型资产测试组 `TestGenericAssetPluginStandalone()`**（**不装 `Platform` / `RHI` / `Render`**！）：
   - 乱序 `InstallBatch({ "Asset", "Log", "Name", "Paths" })`；
   - 定义一个 `Asset.dll` 完全不知道的**全新自定义资产类型** `struct FCustomLevelManifest { std::string Title; int Seed; std::vector<float> Weights; }` 及其 `TAssetCodec<FCustomLevelManifest>` 特化；
   - 测试完整闭环：`ExportAsync<FCustomLevelManifest>` 异步写盘 → `WaitForAll()` 断言 `ExportState == Succeeded` → `ImportAsync<FCustomLevelManifest>` 异步读回 → 断言 `State == Ready`、字段逐项精确还原、幂等重复导入返回相同句柄、错误类型 `Get<FTexture2DAsset>(CustomHandle)` 安全返回 `nullptr`；
   - 测试真实 PNG (`FTexture2DAsset`) 和真实 OBJ (`FStaticMeshAsset`) 在纯 CLI 无 GPU 环境下异步 Export + Import 往返像素/顶点精确一致；
   - 测试 `ReleasePayload`（`bHasPayload` 变 `false` 而句柄仍存活）与 `ReleaseAsset`（代次递增、旧句柄失效）以及安全卸载 `UninstallAll()`！
2. **全 5 构建矩阵**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
3. **PE 导入表与 Include 隔离硬核核查**：
   - `dumpbin /DEPENDENTS Asset.dll`：仅含 `ole32.dll` / `MahoCore.dll` / `KERNEL32.dll` / CRT（**零 `RHI.dll` / `Render.dll` / `vulkan-1.dll` / `Paths.dll` / `Log.dll` / `Name.dll`**）；
   - `Asset.vcxproj` 的 `AdditionalIncludeDirectories` 绝不包含 `RHI/Public` 或 `Render/Public`！
   - `Render.dll` / `EditorPlugins.dll` / `MahoSandbox.exe` / `MahoScene3DDemo.exe` / `MahoEditorApp.exe` 零跨插件 `.lib` 导入；
4. **全量真机回归（全部 0 Failures / 0 Validation Error / 0 Validation Warning）**：
   - `MahoSandbox`（5 矩阵全跑）；
   - `MahoEditorApp`（Desktop & Mobile Win32 + Headless，全开 `--test-assets --test-panels --test-hotreload --test-resize --test-menu --dump-trace`）；
   - `MahoScene3DDemo`（Desktop & Mobile Win32 + Shipping）；
   - `MahoRHIDemo` & `MahoWindowDemo`；
5. 更新 `docs/M3_HANDOFF.md` 追加第 17 节并清理临时测试文件。
