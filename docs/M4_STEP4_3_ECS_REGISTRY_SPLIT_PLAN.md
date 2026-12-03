# Maho — M4 Step 4.3 执行文档（`Plugins/ECS` 纯多实例 Registry 机制 + `Projects/DefaultGame/Plugins/GameWorld` 项目特化世界）

> **目标**：把原来的 `Plugins/World/` 彻底拆干净：
> 1. 引擎机制层改名为 **`Plugins/ECS/`（`ECS.dll` + `ECS.Interfaces`）**，剥离全部 `World` / `IWorldSystem` / `EWorldSystemPhase` / `BuildFrame` 概念，只保留 EnTT/DOTS 风格的 **纯多实例数据容器 `IECSRegistry`** 与 **工厂 `IECSService`**（同一进程可自由创建任意多个隔离容器：编辑态、PIE、资产预览等）；
> 2. 项目应用层新增 **`Projects/DefaultGame/Plugins/GameWorld/`（`GameWorld.dll` + `GameWorld.Interfaces`）**，基于 `IECSService` 特化为本项目真正的 `World`：托管默认/活跃 `IECSRegistry`（支持一键切换活动世界）、定义项目 `EGameWorldSystemPhase` 与 `IGameWorldSystem` 帧调度、并提供 `SpawnPrefab` 将 `.masset` 预制体层级实例化为 ECS 实体！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **彻底删除 `Plugins/World/`**（不留空壳！）；
3. **`Plugins/ECS/` 绝对纯洁性（静态审计必过！）**：
   - `Plugins/ECS/Public/ECS/` **零 `World`、零 `System`、零 `Phase`、零 `Math`、零 `Components`、零 `Asset`、零 `Render`**；
   - `ECS.vcxproj` 的 `AdditionalIncludeDirectories` 仅含 `Core` / `ECS` / `Log`（`dumpbin /DEPENDENTS ECS.dll` 仅 `MahoCore.dll + CRT + KERNEL32`）；
4. **零跨插件 `.lib` 导入**：`ECS.dll`、`GameWorld.dll`、`SceneMirror.dll`、`Editor*.dll`、`MahoSandbox.exe`、`MahoScene3DDemo.exe`、`MahoEditorApp.exe` 全部零跨插件 `.lib` 导入；
5. **`build/runtime/bin` 下依然 0 个 `*Editor*` / `*Assimp*` 文件**；
6. 类别命名用 **`Type`** 绝不用 `Kind`；全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning / 0 Failures**。

---

## 1. 需要新增 / 删除 / 修改的文件清单

### 删除目录
- `Plugins/World/`（全部迁并升级为 `Plugins/ECS/` 与 `Projects/DefaultGame/Plugins/GameWorld/`）

### 新增文件
1. `Plugins/ECS/CMakeLists.txt`
2. `Plugins/ECS/Public/ECS/IECS.h`
3. `Plugins/ECS/Public/ECS/EntityQuery.h`
4. `Plugins/ECS/Public/ECS/EntityCommandBuffer.h`
5. `Plugins/ECS/Private/ArchetypeStorage.h`
6. `Plugins/ECS/Private/ArchetypeStorage.cpp`
7. `Plugins/ECS/Private/ECSModule.cpp`
8. `Projects/DefaultGame/Plugins/GameWorld/CMakeLists.txt`
9. `Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h`
10. `Projects/DefaultGame/Plugins/GameWorld/Private/GameWorldModule.cpp`

### 修改文件
1. `Plugins/CMakeLists.txt`：`add_subdirectory(World)` → `add_subdirectory(ECS)`
2. `Projects/DefaultGame/Plugins/CMakeLists.txt`：在 `Components` 之后、`SceneMirror` 之前加入 `add_subdirectory(GameWorld)`
3. `Projects/DefaultGame/Plugins/SceneMirror/`（`CMakeLists.txt` & `Private/SceneMirrorModule.cpp`）：迁移到 `GameWorld.Interfaces` + `IGameWorldSystem` + `GetGameWorld()`
4. `Projects/DefaultGame/Plugins/Editor/{EditorCore,EditorViewport,EditorInspector,EditorPlugins}/`：将 `World.Interfaces` / `<World/IWorld.h>` / `"World"` / `GetWorld()` 全部迁移到 `GameWorld.Interfaces` / `<GameWorld/IGameWorld.h>` / `"GameWorld"` / `GetGameWorld()`
5. `Samples/Sandbox/`（`CMakeLists.txt` & `Private/Main.cpp`）：拆出纯 `ECS.dll` 多 Registry 隔离测试 + `GameWorld` + `SceneMirror` + `SpawnPrefab` 测试
6. `Samples/Scene3DDemo/`（`CMakeLists.txt` & `Private/Main.cpp`）& `Samples/EditorApp/`（`CMakeLists.txt` & `Private/Main.cpp`）：迁移到 `"ECS"` + `"GameWorld"`，且 `EditorApp --test-assets` 直接用 `GameWorld->SpawnPrefab(...)` 实例化 Assimp 导入的 `PF_*.masset`！
7. `docs/M4_HANDOFF.md` & `README.md`：更新架构树并追加 Step 4.3 交付报告。

---

## 2. 精确接口设计

### 2.1 `Plugins/ECS/Public/ECS/IECS.h`（纯多实例数据容器，零 System / Phase）

- 保留原有全部纯 DOTS 数据结构：`KChunkBytes = 16384`、`KChunkAlignment = 64`、`KMaxArchetypeComponents = 32`、`FEntity`、`KInvalidEntity`、`CComponent`、`FComponentTypeDesc`、`MakeComponentDesc<T>()`、`FEntityChunkView`、`FChangeFilterDesc`、`FEntityQueryDesc`；
- **`class IECSRegistry`**（纯数据容器，不含任何 System 或 Phase）：
  - `[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;`
  - 组件注册与账本 Token：`RegisterComponentRaw`、`GetOrCreateComponentLedgerTokenRaw`、`GetRegisteredComponentCount`、`GetArchetypeCount`、`GetChunkCount`
  - 实体与组件增删改查：`CreateEntityRaw`、`DestroyEntity`、`IsAlive`、`GetEntityCount`、`Clear`、`AddComponentRaw`、`RemoveComponentRaw`、`HasComponentRaw`、`GetComponentRaw`、`GetComponentConstRaw`
  - 查询与版本时钟：`QueryChunksRaw`、`virtual void BeginFrame(std::uint64_t FrameNumber) = 0;`（推进 `CurrentFrame` 与 `WriteVersion` 供 `WithChanged<T>` 变更追踪）、`GetCurrentFrame`、`GetWriteVersion`
  - 命令缓冲回放：`virtual void Playback(FEntityCommandBuffer& Buffer) = 0;`
  - 全部 C++20 模板语法糖：`RegisterComponent<T>`、`GetComponentLedgerToken<T>`、`CreateEntity(...)`、`AddComponent<T>`、`AddTag<T>`、`RemoveComponent<T>`、`HasComponent<T>`、`GetComponent<T>`、`Query()`
- **`class IECSService`**（`GetECSService()`）：
  ```cpp
  class IECSService
  {
  public:
      virtual ~IECSService() = default;

      /// @brief 创建一个独立的 ECS Registry 容器（支持同进程多世界并行：Editor / PIE / Preview / Test）。
      [[nodiscard]] virtual IECSRegistry* CreateRegistry(std::string_view Name = {}) = 0;

      /// @brief 销毁通过 CreateRegistry 创建的容器并释放其全部 Chunk 内存。
      virtual bool DestroyRegistry(IECSRegistry* Registry) = 0;

      /// @brief 当前存活的 Registry 数量。
      [[nodiscard]] virtual std::size_t GetRegistryCount() const noexcept = 0;
  };

  [[nodiscard]] inline IECSService* GetECSService() noexcept
  {
      return GetService<IECSService>();
  }
  ```
- `EntityQuery.h` 与 `EntityCommandBuffer.h` 改为只绑定 `IECSRegistry&`（零 `IWorld` 提及）。

### 2.2 `Projects/DefaultGame/Plugins/GameWorld/Public/GameWorld/IGameWorld.h`（项目特化世界）

- 模块依赖：`{ "ECS", "Asset", "StandardAssets", "Log", nullptr }`（**不强依赖 `RenderKit`**，确保 CLI 模式 `MahoSandbox` 无 Vulkan 也能完整跑 `GameWorld`！若运行时 `GetRenderKit() != nullptr` 则自动解析 GPU 网格/贴图）；
- **项目级阶段与系统接口**：
  ```cpp
  enum class EGameWorldSystemPhase : std::uint8_t
  {
      Simulation     = 0, ///< 物理 / 运动 / AI / 玩法逻辑
      PostSimulation = 1, ///< 变换聚合 / 渲染快照发布（如 SceneMirror）
  };

  class IGameWorld;

  class IGameWorldSystem
  {
  public:
      virtual ~IGameWorldSystem() = default;

      [[nodiscard]] virtual std::string_view      GetName() const noexcept = 0;
      [[nodiscard]] virtual EGameWorldSystemPhase GetPhase() const noexcept { return EGameWorldSystemPhase::Simulation; }
      virtual void RegisterTasks(FTaskSystem& System, IGameWorld& World, const FFrameAdvance& Adv, double Dt) = 0;
  };
  ```
- **`class IGameWorld`**（`GetGameWorld()`）：
  - **多 Registry 托管与活动世界切换**：
    - `[[nodiscard]] virtual IECSRegistry* GetRegistry() noexcept = 0;` / `const` 重载（返回当前活动 `IECSRegistry*`）
    - `[[nodiscard]] virtual IECSRegistry* GetDefaultRegistry() noexcept = 0;`（模块 `Startup` 时创建的 `"DefaultGameWorld"` 容器）
    - `virtual bool SetActiveRegistry(IECSRegistry* Registry) = 0;`（传 `nullptr` 切回默认容器；支持未来 EditorWorld ↔ PIEWorld 一键切换！）
  - **系统注册与帧调度**：
    - `virtual bool RegisterSystem(IGameWorldSystem* System) = 0;`
    - `virtual bool UnregisterSystem(IGameWorldSystem* System) = 0;`
    - `[[nodiscard]] virtual std::size_t GetSystemCount() const noexcept = 0;`
    - `virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv, double Dt) = 0;`（先调 `ActiveRegistry->BeginFrame(Adv.Frame)`，再按 `Simulation` → `PostSimulation` 顺序驱动已注册系统）
  - **项目级 Prefab 实例化**：
    - `virtual bool SpawnPrefab(const FPrefabAsset& Prefab, const FVec3& WorldOrigin = FVec3{ 0.0f, 0.0f, 0.0f }, std::vector<FEntity>* OutEntities = nullptr) = 0;`
      - 按 `FPrefabNode::ParentIndex` 组合父子层级世界坐标（含 `WorldOrigin` 偏移）、旋转与缩放；
      - 为每个带有效 `MeshGuid` 的节点（或所有节点）在当前活动 `IECSRegistry` 上创建实体，写入 `FTransformComponent`；若有 `MeshGuid` 则进一步写入 `FMeshRenderComponent`（当 `Asset` + `RenderKit` 就绪时同步/按已加载资产解析 `MeshId`、`BaseColor` 与 `AlbedoTexture`！）；
  - **面向调用方的薄内联便捷转发**（全部转发到 `GetRegistry()`）：`RegisterComponent<T>`、`GetComponentLedgerToken<T>`、`CreateEntity(...)`、`DestroyEntity`、`IsAlive`、`GetEntityCount`、`GetArchetypeCount`、`GetChunkCount`、`GetRegisteredComponentCount`、`Clear`、`AddComponent`、`AddTag`、`RemoveComponent`、`HasComponent`、`GetComponent`、`Query()`、`Playback(...)`、`GetCurrentFrame()`、`GetWriteVersion()`。

---

## 3. 验收清单（全部本机实测）

1. **物理隔离与纯洁性检查**：
   - `Test-Path Plugins/World` == **`False`**；
   - `Plugins/` 仅存在 9 个纯机制目录：`Asset, Common, ECS, LuaScript, Math, Platform, Render, RHI, Script, UI`（共 10 个，均零业务假设）；
   - `ECS.vcxproj` 的 `AdditionalIncludeDirectories` 零 `Math / Components / GameWorld / Asset / Render / Projects`；
   - `Plugins/ECS/Public/` 零 `World` / `System` / `Phase` / `Kind`；
   - `build/runtime/bin` 下 **0 个 `*Editor*` 或 `*Assimp*` 文件**；
2. **`MahoSandbox`（5 矩阵全绿）**：
   - **`TestECSPluginStandalone()`**（只装 `{ "ECS", "Log", "Config", "Paths" }`，不装 `GameWorld`/`Components`！）：
     - 验证 `GetECSService()->CreateRegistry("WorldA")` 与 `CreateRegistry("WorldB")` 彻底隔离（各自独立实体、Archetype、Chunk、版本时钟、`FEntityCommandBuffer`、`ParallelFor` 并行查询互不干扰），`DestroyRegistry` 递减 `GetRegistryCount()` 到 0；
   - **`TestGameWorldAndSceneMirror()`**：
     - 验证 `GameWorld` + `SceneMirror` 乱序安装、`IGameWorldSystem` 两阶段排序、`SetActiveRegistry(SecondRegistry)` 切世界后 `SceneMirror` 自动镜像新世界的实体再切回默认世界、以及 `GameWorld->SpawnPrefab(...)` 在纯 CLI 环境下把 2 层级 `FPrefabAsset` 正确实例化为带合成世界坐标的 ECS 实体；
3. **`MahoEditorApp`（`editor/Debug` Desktop & Mobile + `editor/Release` Desktop + Headless 全开关 + Trace）**：
   - 24 匿名插件乱序安装（含 `ECS` + `GameWorld` + `Script` + `LuaScript` + `AssimpImporter`）；
   - `--test-assets` 用 `GameWorld->SpawnPrefab(...)` 直接将 Assimp 导入并按 GUID 加载回来的 `PF_*.masset` 生成真实 3D 渲染实体并渲染上屏；
4. **全 5 构建矩阵**（`runtime` D/R/S + `editor` D/R）重新 configure + 编译：**0 Error / 0 Warning**；
5. **全量既有回归**：`MahoScene3DDemo`（Desktop/Mobile/Shipping）、`MahoRHIDemo`、`MahoWindowDemo`、`Scripts/DragResizeStress.ps1`（Release `MahoEditorApp`）全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；
6. **PE 导入表与红线**：`ECS.dll` 与 `GameWorld.dll` 仅依赖 `MahoCore.dll + CRT + KERNEL32`（零跨插件 `.lib`）；`Engine/Core/` 与 `Engine/Runtime/` 零改动；更新 `docs/M4_HANDOFF.md` 与 `README.md`。
