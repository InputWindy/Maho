# Maho — M4 Step 4.4 执行文档（独立中央资源管理器 Hub + 下游事件驱动镜像 Spoke）

> **架构定位（工业界 Hub-and-Spoke 最佳实践）**：
> - **中央资源管理器 Hub（`Plugins/Asset/Asset.dll`，纯引擎机制，零业务、零 GPU、零 `Delegate`）**：补齐运行期编解码注册表、依赖闭包流式加载包（`FAssetRequestHandle`）、引用计数自动卸载（`AddRef`/`ReleaseRef`）、热重载（`ReloadAssetAsync`）与多消费者游标生命周期事件流（`ReadLifecycleEvents`）；
> - **下游业务/硬件镜像 Spoke（`StandardAssets` / `RenderKit` / `GameWorld`）**：`StandardAssets` 启动时向 Hub 注册 4 种标准类型编解码器；`RenderKit` 每帧消费 Hub 生命周期事件自动销毁/刷新 GPU 显存镜像；`GameWorld` 直接基于 Hub 加载包一键实例化整棵 Prefab 树。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **`Plugins/Asset/` 绝对纯洁性**：依然零 `Math`、零 `RHI`、零 `Render`、零 `stb`、零 `Delegate`、零 `Kind`；`Asset.vcxproj` include 路径保持不变，`dumpbin /DEPENDENTS Asset.dll` 仅 `MahoCore.dll + CRT + KERNEL32.dll`；
3. **跨 DLL 卸载安全**：`StandardAssets.dll` 在 `Shutdown()` 时必须调用 `Asset->UnregisterAssetType(...)` 撤掉自身注册的 4 个编解码器，绝不留悬垂代码指针；
4. **零跨插件 `.lib` 导入**；`build/runtime/bin` 下依然 0 个 `*Editor*` / `*Assimp*` 文件；
5. 全 5 矩阵（`runtime` D/R/S + `editor` D/R）**0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要修改的文件清单

1. `Plugins/Asset/Public/Asset/IAsset.h`（新增 4 项中央资源管理器纯机制 ABI + 模板糖）
2. `Plugins/Asset/Private/AssetModule.cpp`（实现运行期编解码注册表、依赖图 BFS 环路安全递归加载包、引用计数与归零自动卸载、`ReloadAssetAsync`、多消费者游标生命周期事件环）
3. `Projects/DefaultGame/Plugins/StandardAssets/Private/StandardAssetsModule.cpp`（`Startup` 自动注册 `FTexture2DAsset` / `FStaticMeshAsset` / `FMaterialAsset` / `FPrefabAsset` 编解码器，`Shutdown` 反序注销）
4. `Projects/DefaultGame/Plugins/RenderKit/Public/RenderKit/IRenderKit.h` & `Private/RenderKitModule.cpp`（消费 `Asset->ReadLifecycleEvents` 自动在 `Unloading` 时回收 GPU 镜像、在 `Reloaded` 时自动刷新；暴露 `SyncAssetMirrors()` 并在每帧 `SetupPasses` 自动调用）
5. `Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h` & `Private/GameWorldModule.cpp`（新增 `SpawnPrefabByGuid(FAssetGuid, WorldOrigin, OutEntities)`，优先通过 `Asset->ResolveGuidHandle` 直接复用加载包中已就绪的依赖资产）
6. `Samples/Sandbox/Private/Main.cpp`（新增中央资源管理器全功能单测：纯 `Asset.dll` 多层依赖图 + 循环依赖防死循环 + 共享叶子引用计数 + `ReloadAssetAsync` 热重载事件 + `ReleaseLoadRequest` 自动卸载；以及 `StandardAssets` 一键单次 `RequestLoadAsync(PrefabGuid)` 拉齐 4 类资产闭环）
7. `Samples/EditorApp/Private/Main.cpp`（`--test-assets` 升级为：Assimp 导入落盘 → `ScanContentRoot` → **单次 `Asset->RequestLoadAsync({ PrefabGuid })`** 拉完整棵依赖树 → `GameWorld->SpawnPrefabByGuid` 上屏渲染 → 释放加载包并验证 `RenderKit->SyncAssetMirrors()` 自动回收 GPU 纹理镜像！）
8. `docs/M4_HANDOFF.md` & `README.md`（追加 Step 4.4 交付报告并更新说明）。

---

## 2. 精确接口与行为设计

### 2.1 `Plugins/Asset/Public/Asset/IAsset.h` 增量设计

```cpp
/// @brief 流式依赖加载包句柄（类似 UE FStreamableHandle / Unity Addressables Handle）。
struct FAssetRequestHandle
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetRequestHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FAssetRequestHandle&) const noexcept = default;
};

/// @brief 流式加载包实时进度快照（纯值）。
struct FAssetRequestProgress
{
	std::uint32_t TotalCount  = 0; ///< 依赖闭包内的总资产数（根 + 全部传递依赖）
	std::uint32_t ReadyCount  = 0; ///< 当前已 Ready 的数量
	std::uint32_t FailedCount = 0; ///< 加载失败或未找到/无编解码器的数量
	bool          bComplete   = false; ///< ReadyCount + FailedCount == TotalCount
	bool          bSucceeded  = false; ///< bComplete && FailedCount == 0 && TotalCount > 0
};

/// @brief 资产中心生命周期事件类型（零 Delegate，多消费者游标读取）。
enum class EAssetLifecycleEventType : std::uint8_t
{
	Loaded    = 0, ///< 首次进入 Ready
	Reloaded  = 1, ///< ReloadAssetAsync 完成后新载荷就绪（下游镜像应重新上传）
	Unloading = 2, ///< 槽位即将释放（引用计数归零或强制 ReleaseAsset；下游镜像必须销毁硬件资源）
	Failed    = 3, ///< 异步读盘或解码失败
};

struct FAssetLifecycleEvent
{
	std::uint64_t            Sequence = 0; ///< 全局单调递增序号（> 0）
	EAssetLifecycleEventType Type     = EAssetLifecycleEventType::Loaded;
	FAssetHandle             Handle{};
	FAssetGuid               Guid{};
	const void*              TypeId   = nullptr;
	std::string              TypeName;
};
```

- 在 `FAssetInfo` 增加：
  - `FAssetGuid Guid{};`（若通过 GUID / `.masset` 加载则记录对应稳定 GUID）
  - `std::uint32_t RefCount = 0;`（当前被引用计数钉住的次数）
- 在 `IAssetService` 新增纯虚方法：
  1. **运行期类型编解码注册表**：
     - `virtual bool RegisterAssetTypeRaw(std::string_view TypeName, const FAssetTypeDesc& TypeDesc, FAssetDecodeFn DecodeFn) = 0;`（若同名已注册则返回 `false`；内部用 `std::shared_ptr<FAssetDecodeFn>` 托管以便多次安全投递给 `AssetIO` 线程）
     - `virtual bool UnregisterAssetType(std::string_view TypeName) = 0;`
     - `[[nodiscard]] virtual std::size_t GetRegisteredAssetTypeCount() const noexcept = 0;`
     - 模板糖：
       ```cpp
       template <typename TAsset>
       bool RegisterAssetType(std::string_view OverrideTypeName = {})
       {
           const std::string_view Name = OverrideTypeName.empty()
               ? TAssetCodec<TAsset>::KTypeName
               : OverrideTypeName;
           FAssetDecodeFn DecodeFn = [](std::span<const std::byte> Bytes) -> std::shared_ptr<const void>
           {
               auto Object = std::make_shared<TAsset>();
               if (!TAssetCodec<TAsset>::Decode(Bytes, *Object))
               {
                   return nullptr;
               }
               return std::shared_ptr<const void>(std::move(Object));
           };
           return RegisterAssetTypeRaw(Name, MakeAssetTypeDesc<TAsset>(), std::move(DecodeFn));
       }
       ```
  2. **引用计数（向后 100% 兼容现有手工调用）**：
     - `virtual std::uint32_t AddRef(FAssetHandle Handle) = 0;`（有效槽位 `++RefCount` 并返回新值；无效句柄返回 `0`）
     - `virtual std::uint32_t ReleaseRef(FAssetHandle Handle) = 0;`（若 `RefCount > 0` 则 `--RefCount`；**当 `RefCount` 从 `1` 降到 `0` 时，自动销毁该槽位、递增 `Generation` 并发出 `EAssetLifecycleEventType::Unloading` 事件！**）
     - `[[nodiscard]] virtual std::uint32_t GetRefCount(FAssetHandle Handle) const noexcept = 0;`
     - （原有 `ReleaseAsset(Handle)` 保持强制立即释放语义，同时也会发出 `Unloading` 事件，彻底兼容现有全部测试！）
  3. **依赖图递归流式加载包**：
     - `virtual FAssetRequestHandle RequestLoadAsync(std::span<const FAssetGuid> RootGuids) = 0;`
       - 基于 `AssetRegistry` 从 `RootGuids` 做 **BFS/DFS 依赖闭包遍历**（用 `visited` 集合防止循环依赖 `A <-> B` 死循环！）；
       - 对闭包中每个 `FAssetGuid`：查 `Registry` 得到 `Entry.PhysicalPath` 与 `Entry.TypeName`，再查运行期编解码注册表取得 `(TypeDesc, SharedDecodeFn)`，发起/复用异步加载，并在槽位上记录 `Slot.Guid = Guid`、调用 `AddRef(Handle)` 把整个依赖闭包钉住；
       - 若某 GUID 不在注册表或 `TypeName` 未注册编解码器，则在请求内记入 `FailedCount`（绝不崩溃）；
     - `[[nodiscard]] virtual FAssetRequestProgress GetRequestProgress(FAssetRequestHandle Request) const noexcept = 0;`
     - `[[nodiscard]] virtual bool GetRequestHandles(FAssetRequestHandle Request, std::vector<FAssetHandle>& OutHandles) const = 0;`
     - `[[nodiscard]] virtual FAssetHandle ResolveGuidHandle(FAssetGuid Guid) const noexcept = 0;`（O(1) 查 `Guid -> FAssetHandle`，若该 GUID 当前存活于槽位表中则立即返回，否则 `{}`）
     - `virtual bool ReleaseLoadRequest(FAssetRequestHandle Request) = 0;`（遍历该请求持有的所有 `FAssetHandle` 逐一调用 `ReleaseRef`：未被引用的资产自动卸载并发出 `Unloading`，被其他请求共享引用的资产保持存活！）
     - `[[nodiscard]] virtual std::size_t GetActiveRequestCount() const noexcept = 0;`
  4. **热重载（Hot-Reload）**：
     - `virtual bool ReloadAssetAsync(FAssetHandle Handle) = 0;`
       - 仅对磁盘路径资产有效（`!HasScheme(Path)`）；使用槽位保存的 `DecodeFn`（或按 `TypeName` 从注册表取）重新投递到 `AssetIO` 线程读盘解码；
       - `PumpCompleted` 收到重载结果后原地替换 `Slot.Payload`、`Slot.State = Ready`，并发出 **`EAssetLifecycleEventType::Reloaded`**（句柄 `Index/Generation` 与 `RefCount` 保持稳定不变！）；
  5. **多消费者游标生命周期事件环（零 `Delegate`）**：
     - `virtual void ReadLifecycleEvents(std::uint64_t& InOutCursor, std::vector<FAssetLifecycleEvent>& OutEvents) const = 0;`
       - 固定容量环形队列（如 `KLifecycleRingCapacity = 1024`），每条事件分配单调递增 `Sequence`；
       - 每个下游模块（`RenderKit` / 未来 `Audio` / `Editor`）各自维护独立的 `uint64_t Cursor = 0`，互不窃取事件，完全线程安全！

### 2.2 `RenderKit` 下游自动同步镜像（Spoke）
- `IRenderKitService` 新增 `virtual std::size_t SyncAssetMirrors() = 0;`（返回本次处理的事件数）；
- `FRenderKitModule` 维护 `std::uint64_t AssetEventCursor = 0;`（`Initialize()` 时重置，`SetupPasses()` 每帧开头自动调用 `SyncAssetMirrors()`）；
- 处理逻辑：
  - `EAssetLifecycleEventType::Unloading`：若该 `Handle` 在纹理或网格镜像缓存中存在，立即调用 `ReleaseAssetMirror(Event.Handle)`（销毁 RHI 纹理并移除缓存映射！）；
  - `EAssetLifecycleEventType::Reloaded`：若该 `Handle` 在纹理镜像缓存中存在，先销毁旧 GPU 纹理并清缓存，若 `Asset->Get<FTexture2DAsset>(Handle)` 有新载荷则立刻重新上传或等待下次 `ResolveTextureAsset` 无缝重建（推荐直接清除旧缓存条目，这样下次 `ResolveTextureAsset` 立即拿到新纹理，若需主动刷新亦可立即调 `ResolveTextureAsset` 重新上传并释出新 CPU payload！）；
- 注意安全保护：卸载 `RenderKit` 或 `Render` 时不悬垂；纹理镜像统计 `GetMirroredAssetCount()` 精准反映存活镜像数。

### 2.3 `GameWorld::SpawnPrefabByGuid`
- 在 `IGameWorld` 新增：
  - `virtual bool SpawnPrefabByGuid(FAssetGuid PrefabGuid, const FVec3& WorldOrigin = FVec3{ 0.0f, 0.0f, 0.0f }, std::vector<FEntity>* OutEntities = nullptr) = 0;`
  - 优先用 `Asset->ResolveGuidHandle(PrefabGuid)` 取已就绪的 `FPrefabAsset` 句柄（零重复查表），若未就绪返回 `false`；
  - `ResolveSurface(Node)` 同样优先用 `Asset->ResolveGuidHandle(Node.MeshGuid)` / `ResolveGuidHandle(Node.MaterialGuid)` / `ResolveGuidHandle(Material->AlbedoTextureGuid)`，如果还没加载再回退 `ImportByGuidAsync`（保留既有行为兼容）。

---

## 3. 验收清单（全部本机实测）

1. **`MahoSandbox`（5 矩阵全绿）**：
   - **纯 `Asset.dll` 独立 Hub 验收**（不装 `StandardAssets` / `Render`）：
     - 注册 2 个自定义类型 `FHubLeafAsset` + `FHubGroupAsset`；写出 4 个 `.masset`：`GroupA -> { LeafShared, LeafOnlyA }`、`GroupB -> { LeafShared }`、以及循环依赖 `Cycle1 <-> Cycle2`；
     - `ScanContentRoot` → `RequestLoadAsync({ GroupA })` + `RequestLoadAsync({ GroupB })` + `RequestLoadAsync({ Cycle1 })` → `WaitForAll()`；
     - 断言 `Cycle1` 请求**不死循环**且 `TotalCount == 2, ReadyCount == 2, bSucceeded == true`；
     - 断言 `GetRefCount(LeafShared) == 2`、`GetRefCount(LeafOnlyA) == 1`；
     - 覆盖磁盘上的 `LeafOnlyA.masset` 为新内容 → `ReloadAssetAsync(LeafOnlyAHandle)` → `WaitForAll()` → 断言新内容生效、句柄未变、收到 `EAssetLifecycleEventType::Reloaded` 事件（双独立游标都能读到同一份事件，互不窃取！）；
     - `ReleaseLoadRequest(ReqA)` → 断言 `GroupA` 与 `LeafOnlyA` 自动卸载（`GetState == Invalid`、收到 `Unloading` 事件），而 **`LeafShared` 依然存活且 `GetRefCount == 1`**；
     - `ReleaseLoadRequest(ReqB)` → 断言 `GroupB` 与 `LeafShared` 全部归零自动卸载！
   - **`StandardAssets` 联动验收**：
     - 断言 `StandardAssets` 启动后自动向 Hub 注册 4 种标准类型（`GetRegisteredAssetTypeCount() == 4`）；
     - 写出 1 套 `Prefab -> Mesh -> Material -> Texture` `.masset` 树，**仅调 1 次 `RequestLoadAsync({ PrefabGuid })`** → `WaitForAll()` → 断言 4 个资产全自动按依赖加载就绪！
2. **`MahoEditorApp`（Desktop / Mobile / Release / Headless 全开关 + Trace）**：
   - `--test-assets` 改为：Assimp 导入 `.gltf` → `ScanContentRoot` → **单次 `Asset->RequestLoadAsync({ ImportResult.PrefabGuid })`** → `WaitForAll()` → 断言整个依赖闭包（Prefab + 2 Meshes + Material + Texture）全 `Ready` → `GameWorld->SpawnPrefabByGuid(...)` 生成真实 3D 实体上屏渲染；
   - 在退出前测试 `Asset->ReleaseLoadRequest(PrefabReq)` + `RenderKit->SyncAssetMirrors()`，硬断言 **`RenderKit->GetMirroredAssetCount()` 因消费 `Unloading` 事件而自动下降**！
3. **全 5 矩阵编译（`runtime` D/R/S + `editor` D/R）**：**0 Error / 0 Warning**；
4. **PE 导入表与红线核查**：`Asset.dll` 仅 `MahoCore.dll + CRT + KERNEL32.dll`（零 `Math/RHI/Render/Delegate`）；`Engine/Core/` 与 `Engine/Runtime/` 零改动；`build/runtime/bin` 零 `*Editor*` / `*Assimp*`；
5. **全量回归**：`MahoSandbox` ×5、`MahoEditorApp` ×全开关、`MahoScene3DDemo`、`MahoRHIDemo`、`MahoWindowDemo`、`Scripts/DragResizeStress.ps1` 全绿（**0 Failures / 0 Validation Error / 0 Validation Warning**）；更新 `docs/M4_HANDOFF.md` 与 `README.md`。
