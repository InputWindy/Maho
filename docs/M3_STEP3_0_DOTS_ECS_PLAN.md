# Maho — M3 前置重构（Step 3.0：Unity DOTS 风格 Archetype + 16KB Chunk + Fluent Query ECS）执行文档

> **前置基线**：M0 / M1 / M2 全部验收通过（`Engine/` 仅含 `Core/` 与 `Runtime/`，所有功能以匿名插件位于顶层 `Plugins/`）。  
> **重构动机**：M2 的 `World.dll` 硬编码了 4 个内置组件（`Transform`/`Velocity`/`MeshRender`/`Camera`）和 4 个 Sparse-Set 池，外部插件无法注册自定义组件，也不具备 Archetype Chunk 缓存局部性与 Fluent Query 体验。在 M3（Asset / UI / Editor）展开前，一次性把 `World.dll` 升级为 **100% 通用、零业务假设的 Unity DOTS 风格 ECS**。

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**。
2. **`World.dll` 彻底零业务假设**：
   - `World.dll` **不得**依赖或知道 `Math`、`Components`、`SceneMirror`、`Platform`、`RHI`、`Render`；
   - `World/CMakeLists.txt` 只允许 `PRIVATE_DEPS Log.Interfaces`（自动继承 `MahoCore`）；
   - `World.dll` 内部不认识任何具体游戏组件，只处理任意满足 `CComponent`（trivially copyable，含 0 字节空 Tag 结构体）的 `FComponentTypeDesc`（由 `Maho::TypeToken<T>()` 跨 DLL 唯一标识）。
3. **单一扁平 `FTaskSystem`，零嵌套 Graph / 零私有 WorkerPool**：
   - `World::BuildFrame`、`Query().ScheduleParallel(...)`、`Query().ScheduleChunk(...)` 全部直接把 Chunk 并行任务提交到宿主唯一的 `FTaskSystem`；
   - 组件读写依赖**全自动**通过每种组件的地址稳定 1 字节账本令牌挂接宿主 `FMemoryAccessLedger`（不同组件读写自动并行，同组件 RAW/WAW/WAR 自动排序，零手写依赖宏、零互斥锁）。
4. **零跨插件 `.lib` 链接（PE 导入表必查！）**：
   - `World.dll`、`SceneMirror.dll`、`MeshFeature.dll` 仅链接 `MahoCore.dll` + CRT/KERNEL32；
   - `MahoSandbox.exe`、`MahoScene3DDemo.exe` 仅链接 `MahoCore`/`MahoRuntime` + CRT/KERNEL32，绝不静态导入任何插件 DLL。
5. **命名与编译规范**：
   - 类别字段用 **`Type`** 不用 `Kind`；
   - MSVC `/W4 /permissive- /Zc:preprocessor /utf-8` 全 5 矩阵（`runtime` Debug/Release/Shipping + `editor` Debug/Release）**0 Error / 0 Warning**；
   - 严禁重新引入 `Delegate` / `TMulticastEvent`。

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `Plugins/GameEngine/Components/CMakeLists.txt`（纯头文件插件：`maho_add_interface_plugin(NAME Components NO_CORE DEPS Math)`）
2. `Plugins/GameEngine/Components/Public/Components/StandardComponents.h`（承载从旧 `IWorld.h` 拆出的 `EBuiltinMesh`、`FTransformComponent`、`FVelocityComponent`、`FMeshRenderComponent`、`FCameraComponent`）
3. `Plugins/GameEngine/World/Public/World/EntityQuery.h`（C++20 零宏 Fluent Query / LINQ 风格链式查询 + Lambda 参数自动反射）
4. `Plugins/GameEngine/World/Public/World/EntityCommandBuffer.h`（Per-Worker 无锁并行录制结构变更 + 确定性 `Playback`）
5. `Plugins/GameEngine/World/Private/ArchetypeStorage.h`
6. `Plugins/GameEngine/World/Private/ArchetypeStorage.cpp`（16KB 64B 对齐 Chunk 分配、Archetype SoA 布局计算、Entity 迁移 Swap-and-Pop、Query 缓存与 `WithChanged` 版本戳）
7. `Plugins/GameEngine/SceneMirror/Private/SceneMirrorModule.cpp`（独立匿名插件 `SceneMirror.dll`：注册 `ISceneMirror` 服务 + 向 `IWorld` 注册 `FSceneMirrorPublishSystem`）

### 修改文件
1. `Plugins/GameEngine/CMakeLists.txt`：接入 `add_subdirectory(Components)`（位于 `SceneMirror` 之前）。
2. `Plugins/GameEngine/World/CMakeLists.txt`：移除 `INTERFACE_DEPS Math SceneMirror`，添加 `Public/World/EntityQuery.h`、`Public/World/EntityCommandBuffer.h`、`Private/ArchetypeStorage.cpp`。
3. `Plugins/GameEngine/World/Public/World/IWorld.h`：升级为纯通用 DOTS Archetype ECS 契约（类型擦除跨 DLL ABI + 模板包装 + 引入 `EntityQuery.h` / `EntityCommandBuffer.h`）。
4. `Plugins/GameEngine/World/Private/WorldModule.cpp`：重写为基于 `FArchetypeStorage` 的 `FWorldModule`（零 `ISceneMirror`、零 `Math`、零硬编码组件）。
5. `Plugins/GameEngine/SceneMirror/CMakeLists.txt`：从 `maho_add_interface_plugin(NAME SceneMirror ...)` 升级为 `maho_add_plugin(NAME SceneMirror ...)`（自动生成纯头文件目标 `SceneMirror.Interfaces`！）。
6. `Plugins/GameEngine/MeshFeature/CMakeLists.txt` & `Private/MeshFeatureModule.cpp`：`SceneMirror` 改为 `SceneMirror.Interfaces`，模块依赖更新为 `{ "Render", "SceneMirror", nullptr }`（不再耦合 `World`）。
7. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：接入 `Components` + `SceneMirror.Interfaces` + `add_dependencies(... SceneMirror)`；新增完整 DOTS ECS 验收测试组（自定义组件、Tag、Archetype 迁移、Fluent Query `WithAll/WithNone/WithAny/WithChanged`、`ForEach`、`ScheduleParallel`、`ScheduleChunk`、多线程 `FEntityCommandBuffer` + `Playback`）并更新 `SceneMirror` 1000 实体集成测试。
8. `Samples/Scene3DDemo/CMakeLists.txt` & `Private/Main.cpp`：接入 `Components` + `SceneMirror.Interfaces` + `SceneMirror` 匿名插件（10 插件乱序 `InstallBatch`），在 Demo 中用 `World->Query().ScheduleParallel(...)` 写一个 15 行的 `FMotionSystem` 驱动 200 个 3D 物体旋转，验证全链路 3D 渲染 + 热插拔 + Trace。
9. `docs/M2_HANDOFF.md`（或新增 `docs/M3_HANDOFF.md`）：记录 Step 3.0 的新 ECS 架构与实测数据。

---

## 2. 详细模块设计规范

### 2.1 `Plugins/GameEngine/Components/Public/Components/StandardComponents.h`
- 从旧 `IWorld.h` 完整迁出：
  - `EBuiltinMesh`（`Cube = 0, Plane = 1, Sphere = 2`）
  - `FTransformComponent`（`Position`, `RotationEuler`, `Scale`）
  - `FVelocityComponent`（`LinearVelocity`, `AngularVelocity`）
  - `FMeshRenderComponent`（`MeshId`, `BaseColor`, `bVisible`）
  - `FCameraComponent`（`Target`, `Up`, `FovYRadians`, `NearZ`, `FarZ`, `bPrimary` —— **严禁包含 `Aspect`**）
- 保留 `static_assert(std::is_trivially_copyable_v<...>)`。
- `Components/CMakeLists.txt`：
  ```cmake
  maho_add_interface_plugin(
      NAME Components
      NO_CORE
      HEADERS
          Public/Components/StandardComponents.h
      DEPS
          Math
  )
  ```

### 2.2 `Plugins/GameEngine/World/Public/World/IWorld.h`（核心 ABI 与数据契约）

1. **基础常量与组件描述**：
   ```cpp
   inline constexpr std::size_t KChunkBytes             = 16384; // 16 KB
   inline constexpr std::size_t KChunkAlignment         = 64;    // cache-line aligned
   inline constexpr std::size_t KMaxArchetypeComponents = 32;

   struct FEntity
   {
       std::uint32_t Index      = 0;
       std::uint32_t Generation = 0; // 0 == invalid
       [[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
       [[nodiscard]] constexpr bool operator==(const FEntity&) const noexcept = default;
       [[nodiscard]] constexpr bool operator!=(const FEntity&) const noexcept = default;
   };
   inline constexpr FEntity KInvalidEntity{};

   template <typename T>
   concept CComponent = std::is_trivially_copyable_v<T>
       && !std::is_reference_v<T>
       && !std::is_const_v<T>
       && !std::is_volatile_v<T>
       && !std::is_same_v<T, FEntity>;

   struct FComponentTypeDesc
   {
       const void*      TypeId    = nullptr; // Maho::TypeToken<T>()
       std::uint32_t    Size      = 0;       // 0 for empty Tag structs
       std::uint32_t    Alignment = 1;       // 1 for empty Tag structs
       std::string_view Name;
   };

   template <CComponent T>
   [[nodiscard]] inline FComponentTypeDesc MakeComponentDesc() noexcept
   {
       constexpr bool bIsTag = std::is_empty_v<T>;
       return FComponentTypeDesc{
           TypeToken<T>(),
           bIsTag ? 0u : static_cast<std::uint32_t>(sizeof(T)),
           bIsTag ? 1u : static_cast<std::uint32_t>(alignof(T)),
           TypeSpelling<T>()
       };
   }
   ```

2. **Chunk 视图与 Query 描述符（跨 DLL 纯值 ABI）**：
   ```cpp
   struct FEntityChunkView
   {
       const void*    ChunkHandle = nullptr;
       const FEntity* Entities    = nullptr;
       std::uint32_t  EntityCount = 0;
       std::uint32_t  ArchetypeId = 0;
       void* (*GetColumnDataFn)(const void* ChunkHandle, const void* TypeId) noexcept = nullptr;

       [[nodiscard]] std::size_t Count() const noexcept { return EntityCount; }
       [[nodiscard]] std::span<const FEntity> GetEntities() const noexcept { return { Entities, EntityCount }; }

       template <CComponent T>
       [[nodiscard]] TReadSpan<T> ReadColumn() const noexcept
       {
           static_assert(!std::is_empty_v<T>, "Tag components have no column data");
           const auto* Ptr = (GetColumnDataFn != nullptr)
               ? static_cast<const T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
               : nullptr;
           return TReadSpan<T>(std::span<const T>(Ptr, Ptr != nullptr ? EntityCount : 0u));
       }

       template <CComponent T>
       [[nodiscard]] TWriteSpan<T> WriteColumn() const noexcept
       {
           static_assert(!std::is_empty_v<T>, "Tag components have no column data");
           auto* Ptr = (GetColumnDataFn != nullptr)
               ? static_cast<T*>(GetColumnDataFn(ChunkHandle, TypeToken<T>()))
               : nullptr;
           return TWriteSpan<T>(std::span<T>(Ptr, Ptr != nullptr ? EntityCount : 0u));
       }
   };

   struct FChangeFilterDesc
   {
       const void*   TypeId     = nullptr;
       std::uint64_t SinceFrame = 0; // 仅匹配 LastWriteFrame > SinceFrame 的 Chunk
   };

   struct FEntityQueryDesc
   {
       std::span<const void* const>       WithAll;
       std::span<const void* const>       WithNone;
       std::span<const void* const>       WithAny;
       std::span<const FChangeFilterDesc> ChangedFilters;
       std::span<const void* const>       WriteTypes; // 命中 Chunk 时在 Setup 串行阶段对这些列打当前帧戳！
   };
   ```

3. **`IWorld` 纯虚 ABI + 模板语法糖**：
   - **纯虚 ABI（供跨 DLL 实现，绝无模板虚函数）**：
     - 组件注册与元数据：
       - `virtual bool RegisterComponentRaw(const FComponentTypeDesc& Desc) = 0;`（幂等：重复注册同一 `TypeId` 返回 `true`，若 `Size/Alignment` 冲突报错返回 `false`）
       - `[[nodiscard]] virtual std::uint8_t* GetOrCreateComponentLedgerTokenRaw(const void* TypeId) = 0;`（返回地址永不移动的 1 字节令牌指针，用于 `FTaskBuilder::Read/Write`！）
       - `[[nodiscard]] virtual std::size_t GetRegisteredComponentCount() const noexcept = 0;`
       - `[[nodiscard]] virtual std::size_t GetArchetypeCount() const noexcept = 0;`
       - `[[nodiscard]] virtual std::size_t GetChunkCount() const noexcept = 0;`
     - 实体与组件结构操作（帧边界 / `Playback` 内调用）：
       - `virtual FEntity CreateEntityRaw(std::span<const FComponentTypeDesc> Types, std::span<const void* const> InitialData) = 0;`（一次按目标 Archetype 创建并写入全部初始组件，**零中间迁移**！`Types` 为空则创建空实体）
       - `virtual bool DestroyEntity(FEntity Entity) = 0;`
       - `[[nodiscard]] virtual bool IsAlive(FEntity Entity) const noexcept = 0;`
       - `[[nodiscard]] virtual std::size_t GetEntityCount() const noexcept = 0;`
       - `virtual void Clear() = 0;`（清空所有实体与 Chunk，保留已注册系统与组件令牌表）
       - `virtual bool AddComponentRaw(FEntity Entity, const FComponentTypeDesc& Desc, const void* Data) = 0;`（已有该组件则原地覆写并更新 `LastWriteFrame`；无则触发 Archetype 迁移；Tag 组件允许 `Data == nullptr`）
       - `virtual bool RemoveComponentRaw(FEntity Entity, const void* TypeId) = 0;`
       - `[[nodiscard]] virtual bool HasComponentRaw(FEntity Entity, const void* TypeId) const noexcept = 0;`
       - `[[nodiscard]] virtual void* GetComponentRaw(FEntity Entity, const void* TypeId, bool bMarkWritten) noexcept = 0;`
       - `[[nodiscard]] virtual const void* GetComponentConstRaw(FEntity Entity, const void* TypeId) const noexcept = 0;`
     - Query 执行与变更版本：
       - `virtual void QueryChunksRaw(const FEntityQueryDesc& Desc, std::vector<FEntityChunkView>& OutChunks) = 0;`（按 `WithAll / WithNone / WithAny / ChangedFilters` 过滤命中 Chunk；若 `Desc.WriteTypes` 非空，在返回前给命中 Chunk 的对应列盖章 `LastWriteFrame = GetWriteVersion()`！）
       - `[[nodiscard]] virtual std::uint64_t GetCurrentFrame() const noexcept = 0;`
       - `[[nodiscard]] virtual std::uint64_t GetWriteVersion() const noexcept = 0;`（至少返回 1，每帧 `BuildFrame` 时推进到 `Adv.Frame`）
     - 系统与每帧调度：
       - `virtual bool RegisterSystem(IWorldSystem* System) = 0;`
       - `virtual bool UnregisterSystem(IWorldSystem* System) = 0;`
       - `[[nodiscard]] virtual std::size_t GetSystemCount() const noexcept = 0;`
       - `virtual void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv, double Dt) = 0;`
     - ECB 回放：
       - `virtual void Playback(FEntityCommandBuffer& Buffer) = 0;`
   - **模板便捷包装（全部 inline 在 `IWorld.h`，零跨 DLL 链接）**：
     - `RegisterComponent<T>()`
     - `CreateEntity()`（空实体）与 `CreateEntity<Ts...>(const Ts&... Values)`（单次按 Archetype 创建，支持混合数据组件与 Tag！）
     - `AddComponent<T>(Entity, Value)`、`AddTag<T>(Entity)`、`RemoveComponent<T>(Entity)`、`HasComponent<T>(Entity)`
     - `GetComponent<T>(Entity)`（返回 `T*`，自动 `bMarkWritten = true`）、`GetComponent<T>(Entity) const`（返回 `const T*`）
     - `GetComponentLedgerToken<T>()`
     - `Query()` → 返回 `FEntityQueryBuilder`（定义在 `EntityQuery.h`）

### 2.3 `Plugins/GameEngine/World/Public/World/EntityQuery.h`（LINQ / DOTS 风格 Fluent Query）

必须支持以下全部链式调用与自动推导（C++20 模板，零宏）：

1. **链式条件构造**：
   ```cpp
   World->Query()
       .WithAll<TagA, TagB>()
       .WithNone<TagC>()
       .WithAny<CompD, CompE>()
       .WithChanged<FTransformComponent>(LastSeenFrame)
   ```
   - 内部把 `WithAll` / `WithNone` / `WithAny` 的 `const void*` 收集在轻量固定容量小数组（或 `std::vector` / `std::array`）里，支持任意链式顺序与重复叠加；
   - `.Count()` / `.ChunkCount()`：只读统计命中实体数 / Chunk 数。
2. **Lambda 签名编译期反射（`TCallableTraits`）**：
   - 自动拆解 `Fn`（支持 `const` / `mutable` Lambda、函数对象、函数指针）的形参列表：
     - `FEntity` / `const FEntity&` → 传入 `Chunk.Entities[I]`；
     - `const T&` → 隐式加入 `WithAll` + `ReadTypes`，在 `FTaskBuilder` 中注册 `B.Read(*Token)`；
     - `T&` → 隐式加入 `WithAll` + `WriteTypes`，在 `FTaskBuilder` 中注册 `B.Write(*Token)`，并在 `QueryChunksRaw` 中给命中 Chunk 盖写版本戳；
     - 空 Tag 结构体作为数据形参时 `static_assert(!std::is_empty_v<T>, ...)` 给出清晰编译期提示（要求放 `.WithAll<T>()`）。
3. **三种执行终端**：
   - **`.ForEach(Fn)`**：在调用线程同步遍历所有命中 Chunk 与实体（零堆分配或单次局部 vector）；
   - **`.ScheduleParallel(FTaskSystem& System, std::string_view Name, Fn)`**：
     - 收集命中 `Chunks` 到 `std::shared_ptr<std::vector<FEntityChunkView>>`；若为空返回 `KInvalidTaskHandle`；
     - 调用 `System.ParallelFor(Name, Chunks->size(), 1, ...)`：
       - Setup 阶段按参数推导自动向 `FTaskBuilder` 注册所有 `Read`/`Write` 组件账本令牌（支持多个 `.ScheduleParallel` 并发/串行全自动排序！）；
       - Execute 阶段按 `[BeginChunk, EndChunk)` 遍历每个 16KB Chunk，提取原始 SoA 列指针后紧凑内循环调用 `Fn`！
   - **`.ScheduleChunk<TAccesses...>(FTaskSystem& System, std::string_view Name, Fn)`**：
     - 每个 `TAccess` 为 `TRead<T>` 或 `TWrite<T>`；
     - 自动推导 `WithAll` 与账本读写声明；
     - 通过 `System.ParallelFor(Name, Chunks->size(), 1, ...)` 对每个 Chunk 调用 `Fn(FEntityChunkView, TReadSpan<...>/TWriteSpan<...>...)`！

### 2.4 `Plugins/GameEngine/World/Public/World/EntityCommandBuffer.h`（Per-Worker 并发结构变更录制）

- `FEntityCommandBuffer`：
  - 构造：`explicit FEntityCommandBuffer(std::size_t ParallelSlots = 1)` 或 `explicit FEntityCommandBuffer(const FWorkerPool& Pool)`；
  - 内部维护 `std::vector<FCommandStream> Buckets`（每个 Worker 独立桶 + 线性字节存储区 `std::vector<std::byte> PayloadBytes`，零跨核锁！）；
  - `FParallelWriter AsParallelWriter(const FWorkerPool& Pool)`（也可传显式 `SlotIndex`）提供：
    - `DestroyEntity(FEntity Entity)`
    - `AddComponent<T>(FEntity Entity, const T& Value)`
    - `AddTag<T>(FEntity Entity)`
    - `RemoveComponent<T>(FEntity Entity)`
    - `CreateEntity<Ts...>(const Ts&... Values)`（按字节序列化组件描述表 + 初始值，回放时单次 `CreateEntityRaw` 落盘！）
  - `bool Empty() const noexcept` / `std::size_t CommandCount() const noexcept` / `void Clear()`；
  - `World->Playback(FEntityCommandBuffer& Buffer)` 按 `Slot = 0 .. Buckets.size() - 1` 确定性回放所有命令后清空 `Buffer`（已销毁实体上的后续 Add/Remove 自动安全忽略）。

### 2.5 `Plugins/GameEngine/World/Private/ArchetypeStorage.h/.cpp`（16KB Chunk 引擎核心）

- **Archetype 签名与索引**：
  - 每个 Archetype 由排序且去重后的 `std::vector<const void*> SortedTypeIds` 唯一标识；
  - 用哈希表 `Signature -> ArchetypeIndex` O(1) 查找/新建 Archetype；
  - **Archetype 迁移图缓存（Graph Edges）**：缓存 `(ArchetypeId, Add/Remove TypeId) -> TargetArchetypeId`，反复对大量实体做相同组件增删时无需重复排序与哈希！
- **16KB Chunk 物理排布**：
  - 64B 对齐分配 16384B；
  - Chunk 头部固定放置：`std::uint32_t Count`、`std::uint32_t Capacity`、`const FArchetype* Owner`、`std::array<std::uint64_t, KMaxArchetypeComponents> LastWriteFrames`；
  - 紧接 `FEntity[Capacity]`，然后按 16B（或 `max(Alignment, 16)`）对齐依次排布每个 `Size > 0` 的组件列；
  - 精确计算 `Capacity`（先估算上界，再按实际对齐偏移验证 `EndOffset <= KChunkBytes`，必要时递减修正，保证绝对不越界 16KB！）；
  - 满 Chunk 挂在 `Archetype::Chunks`，提供 `FindOrAllocateChunkWithSpace()`；空 Chunk 可保留 1 个或安全释放回收。
- **Entity 定位表与代次防悬垂**：
  - `FEntityLocation { std::uint32_t Generation = 1; std::uint32_t ArchetypeId = UINT32_MAX; std::uint32_t ChunkIndex = 0; std::uint32_t RowIndex = 0; bool bAlive = false; }`；
  - `DestroyEntity` 或 `Archetype` 迁移时在源 Chunk 做 **Swap-and-Pop**：把源 Chunk 最后一行实体及其所有非零组件列 `memcpy` 到被移走的行，同步更新被移动实体的 `EntityLocation.RowIndex`；
  - 迁移时把源与目标 Archetype 共有组件列逐个 `memcpy` 到目标 Chunk 新行，再填入新增组件并盖 `LastWriteFrame = WriteVersion`。
- **`QueryChunksRaw` 匹配与缓存**：
  - 支持 `WithAll`（全部存在）、`WithNone`（任一存在即排除）、`WithAny`（非空时至少命中一个）、`ChangedFilters`（逐 Chunk 检查该列 `LastWriteFrame > SinceFrame`）；
  - 可缓存无 `ChangedFilters` 的 `(WithAll, WithNone, WithAny)` → 匹配 `ArchetypeId` 列表（每当 `ArchetypeCount` 增长时增量检查新 Archetype 即可），确保稳态 O(1) 命中匹配 Archetype！

### 2.6 `Plugins/GameEngine/SceneMirror/`（升级为独立匿名插件 `SceneMirror.dll`）

- **`Plugins/GameEngine/SceneMirror/CMakeLists.txt`**：
  ```cmake
  maho_add_plugin(
      NAME SceneMirror
      TYPE Runtime
      HEADERS
          Public/SceneMirror/ISceneMirror.h
      SOURCES
          Private/SceneMirrorModule.cpp
      INTERFACE_DEPS
          Math
      PRIVATE_DEPS
          World.Interfaces
          Components
          Log.Interfaces
  )
  ```
- **`Private/SceneMirrorModule.cpp`**：
  - `Dependencies = { "World", "Log", nullptr }`；
  - `Startup`：注册 `ISceneMirror` 服务，并向 `GetWorld()` 注册 `FSceneMirrorPublishSystem`；
  - `Shutdown`：从 `GetWorld()` 注销 `FSceneMirrorPublishSystem`，注销 `ISceneMirror` 服务，重置 `LatestSnapshot`；
  - `FSceneMirrorPublishSystem::RegisterTasks(FTaskSystem& System, IWorld& World, const FFrameAdvance& Adv, double Dt)`：
    - 提交 `"SceneMirror.PublishSnapshot"` 任务到 `System.AddTask`：
      - Setup 阶段：
        - 向 `FTaskBuilder` 声明：`B.Read(*World.GetComponentLedgerToken<FTransformComponent>())`、`B.Read(*World.GetComponentLedgerToken<FMeshRenderComponent>())`、`B.Read(*World.GetComponentLedgerToken<FCameraComponent>())`、`B.Write(LatestSnapshot)`（保证自动排在所有写 `Transform` 的并行任务之后，且跨帧发布严格串行！）；
        - 用 `World.Query().WithAll<FTransformComponent, FMeshRenderComponent>()` 和 `World.Query().WithAll<FTransformComponent, FCameraComponent>()` 采集本帧 Chunk 列表（`std::shared_ptr` 移入 Execute 闭包）；
      - Execute 阶段：
        - 构造不可变 `FRenderSceneSnapshot`（`FrameNumber = Adv.Frame`），先从 Camera Chunks 选主相机算 `LookAt`，再从 Mesh Chunks 跳过 `!bVisible` 算出 `MakeTRS` 填入 `Primitives`，最后原子 `PublishSnapshot`！
        - 即使 0 实体 / 0 相机也正常发布带正确 `FrameNumber` 的空快照。

### 2.7 `World::BuildFrame` 系统执行顺序
- `IWorld::BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv, double Dt)`：
  1. 更新 `CurrentFrame = Adv.Frame`（`WriteVersion = Adv.Frame`）；
  2. 依次遍历已注册的 `IWorldSystem`，调用 `Sys->RegisterTasks(System, *this, Adv, Dt)`；
  - **注意**：因为 `SceneMirror.dll` 会在 `Startup` 时注册 `FSceneMirrorPublishSystem`，而业务侧可能在后续才注册 `FMotionSystem`（导致 `SceneMirror` 在 `Systems` 向量里排在 `Motion` 前面！）——如果系统顺序只按注册顺序，`SceneMirror` 先提交 `Read(Transform)`、`Motion` 后提交 `Write(Transform)`，则同帧里 `SceneMirror` 会读到上一帧的 Transform（虽然不会竞态，但会晚 1 帧！）。
  - **优雅解法（加一个 `EWorldSystemPhase` 枚举，3 行代码彻底解决！）**：
    ```cpp
    enum class EWorldSystemPhase : std::uint8_t
    {
        Simulation = 0, // 物理/运动/AI/游戏逻辑（默认）
        PostSimulation = 1, // 变换汇总/镜像快照发布（如 SceneMirror）
    };
    ```
    - `IWorldSystem` 增加 `[[nodiscard]] virtual EWorldSystemPhase GetPhase() const noexcept { return EWorldSystemPhase::Simulation; }`（带默认值，用户系统可完全不写！）；
    - `FSceneMirrorPublishSystem` 返回 `EWorldSystemPhase::PostSimulation`；
    - `World::BuildFrame` 先调所有 `Simulation` 系统，再调所有 `PostSimulation` 系统——这样无论插件安装和系统注册顺序怎么乱，**`SceneMirror` 永远在所有模拟写完 `Transform` 之后同帧精准发布**，且依然 100% 走宿主 `FMemoryAccessLedger` 自动推导精确依赖！

---

## 3. 验收测试设计

### 3.1 `MahoSandbox` 新增 DOTS ECS 专项测试（`TestDotsArchetypeEcsStandalone()` + 更新 `TestWorldPluginEndToEnd()`）
1. **纯独立 `World.dll` 测试（不装 `SceneMirror`、不装 `Platform`、不用标准组件）**：
   - 自定义组件：`FCustomPos`、`FCustomVel`、`FCustomHealth`、零字节 Tag `FEnemyTag` / `FDisabledTag` / `FBossTag`；
   - 验证 `CreateEntity<FCustomPos, FCustomVel, FEnemyTag>(...)` 单次按 Archetype 创建（断言 `GetArchetypeCount()` / `GetChunkCount()` 正确、零字节 Tag 占 0 字节）；
   - 验证 `AddComponent` / `RemoveComponent` 触发真实 Archetype 迁移，且原有组件数据完整保留；
   - 验证实体销毁 Swap-and-Pop + 代次复用防悬垂；
   - 验证 Fluent Query：
     - `.WithAll<FEnemyTag>().WithNone<FDisabledTag>().ForEach(...)` 过滤精确；
     - `.WithAny<FEnemyTag, FBossTag>().Count()` 精确；
     - `.ScheduleParallel(System, ...)` 在 2000 实体（跨多个 16KB Chunk）上多核并行积分，数值解析解误差 `< 1e-3f`；
     - `.ScheduleChunk<TWrite<FCustomPos>, TRead<FCustomVel>>(System, ...)` 原始 Chunk SoA 视图验证；
     - **依赖自动并行/串行验证**：同一帧同时调度写 `FCustomPos`+读 `FCustomVel` 和写 `FCustomHealth`+读 `FCustomVel` 再加读 `FCustomPos`+读 `FCustomHealth` 汇总任务，结果 100% 确定无竞态；
     - **`WithChanged<T>` 版本过滤验证**：
       - 第 1 帧写 `FCustomPos`（记 `V1 = World->GetWriteVersion()`），同帧/下帧 `.WithChanged<FCustomPos>(0)` 命中全部实体；
       - 第 2 帧不改 `FCustomPos`，`.WithChanged<FCustomPos>(V1)` 命中 **0 个实体**（整 Chunk 跳过！）；
       - 第 3 帧只修改 1 个实体的 `FCustomPos`，`.WithChanged<FCustomPos>(V1)` 只命中该实体所在的那个 16KB Chunk（不命中其它未改 Chunk！）；
     - **多核并发 `FEntityCommandBuffer` + `Playback` 验证**：在 `.ScheduleParallel` 中由多线程同时通过 `Ecb.AsParallelWriter(Pool)` 录制 `AddTag<FDisabledTag>` / `DestroyEntity` / `CreateEntity<FCustomPos>`，帧尾 `World->Playback(Ecb)` 后断言实体总数、Archetype 归属与新增实体数据 100% 准确！
2. **`World.dll` + `SceneMirror.dll` + `Components` 端到端测试**：
   - 乱序安装 `{ "SceneMirror", "World", "Log", "Config", "Paths" }`（零 `Platform`）；
   - 注册基于 `World->Query().ScheduleParallel(...)` 的自定义运动系统 + 脉冲系统，跑 1000 实体 × 20 帧，断言 `ISceneMirror` 精准输出 990 可见图元与精确变换矩阵，以及空世界快照发布和全部服务安全卸载。

### 3.2 `MahoScene3DDemo` 迁移验证
- 乱序安装 10 个匿名插件：`{ "MeshFeature", "Render", "RHI", "SceneMirror", "World", "Platform", "Log", "Config", "Name", "Paths" }`；
- 用 `World->CreateEntity<FTransformComponent, FVelocityComponent, FMeshRenderComponent>(...)` 生成 200 个 3D 物体 + 地面 + 主相机；
- 注册 15 行的 `FMotionSystem`（调用 `World.Query().ScheduleParallel(System, "Motion.Integrate", ...)`）；
- Trace JSON 校验节点名同步覆盖：`Motion.Integrate`、`SceneMirror.PublishSnapshot`、`Render.SceneClearPass`、`MeshFeature.DrawMeshes`、`Render.PresentPass`、`Render.SubmitFrame`；
- Desktop（Vulkan 1.3）与 Mobile（Vulkan 1.1）双档 + `--test-hotreload` + `--test-resize` + `--headless` + `--dump-trace` 全 0 Error / 0 Validation Error / 0 Warning。

---

## 4. 本机编译与全矩阵验收命令

```powershell
cd Maho

# 1. 重新配置并编译全部 5 组合矩阵（0 Error / 0 C++ Warning）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 2. 运行 Sandbox（含纯独立 DOTS ECS + SceneMirror 全套测试）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\editor\bin\Debug\MahoSandbox.exe
.\build\editor\bin\Release\MahoSandbox.exe

# 3. 运行 Scene3DDemo（10 插件乱序安装 + Desktop/Mobile 双档 + 热插拔 + Resize + Trace）
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=build\ecs_trace_desktop.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize --dump-trace=build\ecs_trace_mobile.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=25 --test-hotreload
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=mobile  --frames=25 --test-hotreload
.\build\runtime\bin\Release\MahoScene3DDemo.exe  --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\editor\bin\Debug\MahoScene3DDemo.exe     --feature-level=desktop --frames=20 --test-hotreload

# 4. 回归既有 WindowDemo / RHIDemo
.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=desktop --frames=20 --test-resize
.\build\runtime\bin\Debug\MahoRHIDemo.exe --feature-level=mobile  --frames=20 --test-resize

# 5. PE 导入表核查（dumpbin /DEPENDENTS）：
#    - World.dll          仅含 MahoCore.dll + CRT/KERNEL32（零 Log/SceneMirror/Math）
#    - SceneMirror.dll    仅含 MahoCore.dll + CRT/KERNEL32（零 World/Log）
#    - MeshFeature.dll    仅含 MahoCore.dll + CRT/KERNEL32（零 Render/SceneMirror/World/RHI）
#    - MahoSandbox.exe    仅含 MahoCore.dll + CRT/KERNEL32
#    - MahoScene3DDemo.exe 仅含 MahoRuntime.dll + MahoCore.dll + CRT/KERNEL32
```

---

## 5. 完成定义（DoD）

- [ ] `World.dll` 彻底零业务组件、零 `Math`/`SceneMirror` 依赖，完整实现 Archetype + 16KB 64B 对齐 Chunk SoA + Swap-and-Pop 迁移 + 迁移边缓存 + 变更版本过滤；
- [ ] `EntityQuery.h` 实现 Unity DOTS / LINQ 风格零宏 Fluent Query（`.WithAll/.WithNone/.WithAny/.WithChanged/.ForEach/.ScheduleParallel/.ScheduleChunk`），自动推导 `FMemoryAccessLedger` 读写依赖；
- [ ] `EntityCommandBuffer.h` 实现 Per-Worker 并发录制 + `World->Playback` 确定性回放；
- [ ] 标准组件独立于 `Plugins/GameEngine/Components/`，`SceneMirror.dll` 成为独立匿名插件（含 `FSceneMirrorPublishSystem` 在 `PostSimulation` 阶段同帧发布快照）；
- [ ] `MahoSandbox` 新增 DOTS ECS 专项测试（含 `WithChanged` 跳过验证与多线程 ECB 回放）与 `SceneMirror` 集成测试全绿；
- [ ] `MahoScene3DDemo`（10 插件乱序）在 Desktop / Mobile 双档 + 热插拔 + Resize + Headless + Chrome Trace 全绿；
- [ ] 全 5 构建矩阵 0 Error / 0 C++ Warning / 0 Validation Error / PE 导入表清白；
- [ ] 创建/更新 `docs/M3_HANDOFF.md`（并标注 Step 3.0 实测数据）。
