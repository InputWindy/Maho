# Maho — M3 交接文档（DOTS ECS / 纹理采样 / 异步 Asset / 声明式 UI / 独立 Viewport 靶 / Editor 框架 / 正式 EditorApp / **三层独立 RT 合成管线**）

> **给新窗口 AI / 开发者的交接入口**：读完本文档即可无缝接手 M3 之后的工作。
> 项目根目录：``。
> **当前状态 = M3 收官 + 三层独立 RT 合成管线（第十三/十四节）**：正式编辑器应用
> **`MahoEditorApp.exe`**（`Samples/EditorApp/`，仅 `MAHO_TARGET_TYPE == Editor` 构建）
> + 全 5 矩阵 0 Error / 0 Warning + 真机实测 0 Failures / 0 Validation Error / 0 Validation Warning。
> **现在的合成链（对齐老 Maho，逐层都是一张独立 RT）**：
> `Scene3DColor`（3D 画面）→ `GameCompositeColor`（Game UI 用 `AddImage` 采样 3D 后合成）
> → `SceneColor` = `EditorCompositeColor`（Editor 用 Viewport 面板的 `UI::Image` 采样
> `GameCompositeColor` 后合成）→ `Render.PresentPass`（`PresentSource` 动态指向最后一层）。
> **醒来即用命令见第十二节 §12.8，三层 RT 的本轮命令见 §14.9。**
> 交付报告：三层 RT 见 **第十四节**；编辑器架构修复见第十三节；Step 3.4 见 **第十二节**；
> Step 3.3 见第十一节；Step 3.2 见第十节；Step 3.1 见第九节；Step 3.0 的 ECS 基线见第一~八节。
> 执行规范：`docs/M3_THREE_RT_PIPELINE_PLAN.md`、`docs/M3_EDITOR_LAYOUT_IO_FIX_PLAN.md`、
> `docs/M3_STEP3_0_DOTS_ECS_PLAN.md`、`docs/M3_STEP3_1_ASSET_PLAN.md`、
> `docs/M3_STEP3_2_UI_PLAN.md`、`docs/M3_STEP3_3_EDITOR_PLAN.md`、`docs/M3_STEP3_4_FINAL_PLAN.md`。
> 上一轮基线：`docs/M2_HANDOFF.md`。

---

## 一、Step 3.0 完成基线（2026-12-01 本机实测）

### 1.1 一句话结论

`World.dll` 已从「4 个硬编码组件 + 4 个 Sparse-Set 池」升级为 **100% 通用、零业务假设**的
Unity DOTS 风格 ECS：**Archetype 签名 + 16 KB / 64 B 对齐 SoA Chunk + Swap-and-Pop 迁移 +
迁移边缓存 + 查询缓存 + `WithChanged<T>` 变更版本过滤 + C++20 零宏 Fluent Query +
Per-Worker EntityCommandBuffer**。`SceneMirror.dll` 成为独立匿名插件，`Components` 成为纯头文件
插件，`Math` / `SceneMirror` 从 `World.dll` 的依赖列表里彻底消失。

### 1.2 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --preset runtime
cmake --build --preset runtime-debug      # exit 0
cmake --build --preset runtime-release    # exit 0
cmake --build --preset runtime-shipping   # exit 0
cmake --preset editor
cmake --build --preset editor-debug       # exit 0
cmake --build --preset editor-release     # exit 0
```

实测：`warnings=0 errors=0`（`build/matrix_build.log` + `build/matrix_build_editor.log`，
MSVC `/W4 /permissive- /Zc:preprocessor /utf-8`）。`Engine/Core/` 与 `Engine/Runtime/` **零改动**。

### 1.3 测试矩阵实测（全部 `failures=0`）

| 可执行 | Debug | Release | Shipping | editor-Debug | editor-Release |
|---|---|---|---|---|---|
| `MahoSandbox.exe` | 127 checks / 0 | 127 / 0 | 126 / 0 | 127 / 0 | 127 / 0 |
| `MahoScene3DDemo.exe` desktop | 65 / 0 | 54 / 0 | 53 / 0 | 47 / 0 | 47 / 0 |
| `MahoScene3DDemo.exe` mobile | 65 / 0 | 54 / 0 | 53 / 0 | — | — |
| `MahoScene3DDemo.exe` headless | 46 / 0 | — | — | — | — |
| `MahoWindowDemo.exe` (`--cli-only`, `--headless`) | 20 / 26, 0 | — | — | — | — |
| `MahoRHIDemo.exe` desktop / mobile (`--test-resize`) | 45 / 45, 0 | — | — | — | — |

> `Shipping` 少 1 项 Sandbox 检查是既有行为（`MAHO_WITH_TRACE == 0` 让 trace 断言编译掉），
> 不是退化。`Scene3DDemo` 的 check 数随 `--dump-trace` 增加 11 项 trace 内容断言。

`Scene3DDemo` 的完整实测命令（都在本机真机 RTX 5070 上跑过，Vulkan Validation 全开）：

```powershell
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=build\ecs_trace_desktop.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize --dump-trace=build\ecs_trace_mobile.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=25 --test-hotreload
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=mobile  --frames=25 --test-hotreload
.\build\runtime\bin\Release\MahoScene3DDemo.exe  --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\editor\bin\Debug\MahoScene3DDemo.exe     --feature-level=desktop --frames=20 --test-hotreload
```

全部 `validationErrors=0 validationWarnings=0`，`reloads=2`（帧 10 卸载 / 帧 15 重装），
`cachedPipelines=1`（PSO 缓存跨热插拔存活）。

**Chrome Trace 实测节点命中**（`build/ecs_trace_desktop.json`，28471 B，295 个 span）：

| 节点名 | 命中次数 |
|---|---|
| `Motion.Integrate`（Fluent Query 并行积分） | 90 |
| `SceneMirror.PublishSnapshot`（PostSimulation 发布） | 30 |
| `Render.SceneClearPass` | 30 |
| `MeshFeature.DrawMeshes` | 25 |
| `Render.PresentPass` | 30 |
| `Render.SubmitFrame` | 30 |

### 1.4 PE 导入表实测（`dumpbin /DEPENDENTS`，5 矩阵 × 5 目标全查）

rule：只有 `MahoCore.dll` + CRT + `KERNEL32.dll`；`MahoScene3DDemo.exe` 额外允许 `MahoRuntime.dll`。
**任何一格都没有出现另一个插件 DLL**。

```
runtime/Debug     World.dll           -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     SceneMirror.dll     -> MahoCore.dll, MSVCP140D, MSVCP140D_ATOMIC_WAIT, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     MeshFeature.dll     -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     MahoSandbox.exe     -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, MSVCP140D, ...
runtime/Release   World.dll           -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
runtime/Release   SceneMirror.dll     -> MahoCore.dll, MSVCP140, MSVCP140_ATOMIC_WAIT, ..., KERNEL32
runtime/Release   MeshFeature.dll     -> MahoCore.dll, MSVCP140, ..., KERNEL32
runtime/Release   MahoSandbox.exe     -> MahoCore.dll, MSVCP140, ..., KERNEL32
runtime/Release   MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, ...
runtime/Shipping  (同 Release 形态，MeshFeature.dll 无 MSVCP140 静态导入)
editor/Debug      (同 runtime/Debug 形态)
editor/Release    (同 runtime/Release 形态)
```

`SceneMirror.dll` 的 `MSVCP140_ATOMIC_WAIT` 来自 `std::atomic<std::shared_ptr<...>>` 的 CRT 等待原语，
属于 CRT 而非插件。

---

## 二、架构总览

### 2.1 插件分层（Step 3.0 后的新格局）

```text
Engine/Core (MahoCore.dll)          ← 零改动
Engine/Runtime (MahoRuntime.dll)    ← 零改动

Plugins/GameEngine/
├── Components/         纯头文件 INTERFACE（NO_CORE, DEPS Math）
│                       Public/Components/StandardComponents.h
│                       （EBuiltinMesh / Transform / Velocity / MeshRender / Camera）
├── SceneMirror/        ★ SceneMirror.dll（匿名插件，不再是纯头文件）
│   ├── Public/SceneMirror/ISceneMirror.h       纯净值 ABI + ISceneMirror
│   └── Private/SceneMirrorModule.cpp           ISceneMirror 服务 + FSceneMirrorPublishSystem
│                       （自动生成 SceneMirror.Interfaces 纯头文件目标）
├── World/              World.dll：100% 通用 Archetype ECS
│   ├── Public/World/IWorld.h                   常量 / CComponent / 值 ABI / IWorldSystem / IWorld
│   ├── Public/World/EntityQuery.h              零宏 Fluent Query + lambda 形参反射
│   ├── Public/World/EntityCommandBuffer.h      Per-Worker ECB + 确定性 Playback
│   ├── Private/ArchetypeStorage.h/.cpp         16 KB Chunk 引擎（唯一实现 TU）
│   └── Private/WorldModule.cpp                 FWorldModule（IWorld 实现 + ECB 回放）
├── RHI/                RHI.dll（未改）
├── Render/             Render.dll（未改）
└── MeshFeature/        MeshFeature.dll（依赖改为 SceneMirror.Interfaces，彻底不再依赖 World）
```

依赖方向（`.cplugin` / CMake）：

```
World            PRIVATE_DEPS  Log.Interfaces              ← 仅此一项！
SceneMirror      INTERFACE_DEPS Math
                 PRIVATE_DEPS  World.Interfaces, Components, Log.Interfaces
MeshFeature      PRIVATE_DEPS  Render.Interfaces, SceneMirror.Interfaces, RHI.Interfaces, Log.Interfaces, Math
MahoSandbox      links: MahoCore, Math, Components, SceneMirror.Interfaces, World.Interfaces, RHI/Render/Platform.Interfaces
MahoScene3DDemo  links: MahoRuntime + 上面同一组接口目标
```

运行时安装顺序（`Dependencies`）：

```cpp
World         : { "Log", nullptr }
SceneMirror   : { "World", "Log", nullptr }
MeshFeature   : { "Render", "SceneMirror", nullptr }
```

### 2.2 `World.dll` 的零业务保证

- `IWorld.h` 里没有任何具体组件类型；`CComponent` 只要求 `trivially copyable` 且不是 `FEntity`。
- 组件身份 = `Maho::TypeToken<T>()`（`MahoCore` 的进程唯一 intern 表），跨 DLL 天然一致。
- 零字节空结构体是一等公民（tag 组件），占 **0 字节列**，只进 Archetype 签名。
- `World/CMakeLists.txt` 只有 `PRIVATE_DEPS Log.Interfaces`；`Math` / `SceneMirror` / `Components` /
  `Platform` / `RHI` / `Render` 全部不在列表里（见 §1.4 的 PE 实测）。

---

## 三、16 KB Chunk 物理排布（`ArchetypeStorage.cpp`）

```
Chunk = alignas(64) std::byte[16384]     （static_assert(sizeof(FChunk) == KChunkBytes)）

偏移 0                          FChunkHeader
                                { uint32 Count; uint32 Capacity; const void* Owner;
                                  uint64 LastWriteFrames[32]; }      // 272 B
偏移 AlignUp(272, alignof(FEntity)=4) = 272
                                FEntity Entities[Capacity]           // 8 B / 行
然后每个 Size > 0 的组件列，按 max(16, alignof(T)) 对齐依次排布
                                T Column0[Capacity]; T Column1[Capacity]; ...
```

- **容量求解**：先按 `AlignUp(Size,16)` 求解析上界，再用**精确布局**逐次递减直到
  `EndOffset <= 16384`，因此任何组件组合都不可能越界（`ComputeLayout` 每次加列后都判界）。
- **对齐上限**：`Alignment > 64` 或非 2 的幂在 `RegisterComponent` 阶段被拒绝并报错。
- **迁移**：`MigrateEntity` 先取目标行（必要时新建目标 Chunk），把**两 Archetype 共有列**逐列
  `memcpy`、写入新增列、给目标行盖全部 `LastWriteFrame = WriteVersion`，最后在源 Chunk 做
  **Swap-and-Pop** 并回写被搬运实体的 `EntityLocation.RowIndex`。
- **迁移边缓存**：`FArchetype::AddEdges` / `RemoveEdges`（`TypeId -> TargetArchetypeId`），
  大量实体重复增删同一组件时零重复排序 + 零重复哈希。
- **`ArchetypeId` 稳定**：Archetype 存放在 `std::vector<std::unique_ptr<FArchetype>>`，Chunk 头的
  `Owner` 反向指针永远有效。
- **位置表**：`FEntityLocation {Generation, ArchetypeId, ChunkIndex, RowIndex, bAlive}`；
  `DestroyEntity` / `Clear` 都会 `++Generation`（跳过 0），旧句柄永久失效。

### 3.1 `WithChanged<T>` 的语义

- 每列一个 8 字节 `LastWriteFrame`，位于 Chunk 头。
- **写入戳**：`BuildFrame` 把 `WriteVersion = Adv.Frame`；命中 `Desc.WriteTypes` 的 Chunk 在
  `QueryChunksRaw` 的串行阶段被盖当前戳；`GetComponent<T>()`（非 const）也盖戳；
  结构迁移给目标行的所有列盖戳。
- **过滤**：`WithChanged<T>(V)` 只在 `LastWriteFrames[col(T)] > V` 时命中该 Chunk —— 整个 16 KB
  Chunk 一次性跳过，不是逐实体判断。

---

## 四、Fluent Query（`EntityQuery.h`）

```cpp
World->Query()
     .WithAll<FTransformComponent, FVelocityComponent>()
     .WithNone<FDisabledTag>()
     .WithAny<FEnemyTag, FBossTag>()
     .WithChanged<FTransformComponent>(LastSeenFrame)
     .ForEach(...) / .Count() / .ChunkCount()
     .ScheduleParallel(System, "Motion.Integrate", [Dt](FTransformComponent& T, const FVelocityComponent& V) {...})
     .ScheduleChunk<TWrite<FCustomPos>, TRead<FCustomVel>>(System, "Name", [](FEntityChunkView C, TWriteSpan<FCustomPos> P, TReadSpan<FCustomVel> V){...})
```

### 4.1 编译期反射（`TCallableTraits` / `TArgResolver`）

| lambda 形参 | 隐式 `WithAll` | 账本声明 | 语义 |
|---|---|---|---|
| `FEntity` / `const FEntity&` | — | — | 该行的 `Chunk.Entities[Row]` |
| `const T&` | `T` | `B.Read(*Token<T>())` | 只读列 |
| `T&` | `T` | `B.Write(*Token<T>())` | 可写列 + 命中 Chunk 盖写戳 |

编译期守卫（全部 `static_assert`，零宏）：
- 组件形参必须是左值引用（按值会静默拷出 chunk）；
- 组件形参必须满足 `CComponent`；
- `FEntity&` 被拒绝（句柄只读）；
- 空 Tag 结构体不能做数据形参（提示改用 `.WithAll<Tag>()`）；
- 泛型 lambda 无法反射（提示写具体类型）。

### 4.2 执行终端

- **`ForEach`**：调用线程同步遍历，零任务、零账本声明。
- **`ScheduleParallel`**：先串行收集命中 Chunk 到
  `shared_ptr<vector<FEntityChunkView>>`（空则返回 `KInvalidTaskHandle`），再
  `System.ParallelFor(Name, ChunkCount, /*GrainSize*/1, ...)` —— **一个 Chunk 一个任务**；
  Setup 阶段按反射结果声明读/写账本令牌，Execute 阶段每 Chunk 只解析一次列基址，行内循环是紧
  内联的连续访问。
- **`ScheduleChunk<TAccesses...>`**：同样每 Chunk 一个任务，但把**原始 SoA 列 span**交给用户
  （`FEntityChunkView` + `TReadSpan`/`TWriteSpan`），适合手写 SIMD 化内层循环。
- **`CollectChunks(std::vector<FEntityChunkView>&)`**：只收集不执行，供
  `SceneMirror` 这种"自己提交单任务、自己声明令牌"的消费者使用。

### 4.3 自动依赖推导

所有 ECS 组件的账本区域都是 `TRegionId<uint8_t, void>`，而**每种组件持有一个地址永不移动的
1 字节令牌**（`GetOrCreateComponentLedgerTokenRaw`）。于是：

- 不同组件 → 不同令牌地址 → 字节区间不相交 → **完全并行**；
- 同组件 READ/READ → 并行；READ/WRITE、WRITE/WRITE → `FMemoryAccessLedger` 自动排序。

Sandbox 里的 `Sandbox.DepA`（写 Pos）/ `Sandbox.DepB`（写 Health、读 Pos+Vel）/
`Sandbox.DepC`（读 Pos+Health，求和到 `atomic<double>`）同帧提交，实测求和值与解析解
`6008500` 完全一致 —— 即依赖链被 100% 正确串起来。

---

## 五、EntityCommandBuffer（`EntityCommandBuffer.h`）

- `FEntityCommandBuffer Ecb(ParallelSlots)` / `Ecb(const FWorkerPool&)`：每个并行槽一个
  `FCommandStream { vector<FEcbCommand> Commands; vector<byte> Payload; }`，**无锁、无原子**。
- `Ecb.AsParallelWriter(Pool)` → `Pool.GetCurrentParallelSlot()`（工作线程 `[0, N)`，外部线程 `N`）；
  也可 `AsParallelWriter(std::size_t SlotIndex)`。
- 命令：`DestroyEntity` / `AddComponent<T>` / `AddTag<T>` / `RemoveComponent<T>` /
  `CreateEntity<Ts...>`。`CreateEntity` 把**描述符表 + 初始值**按统一的
  `EcbAlignUp` 走位写进线性字节区，回放时走同一条走位 → 单次 `CreateEntityRaw`（零迁移）。
- `World->Playback(Ecb)`：`Slot = 0 .. N-1` 顺序回放，然后 `Buffer.Clear()`；已销毁实体上的后续
  Add/Remove 自动安全忽略（`IsAlive` 守卫在 storage 里）。
- 回放时用 `memcpy` 读描述符与值（字节区无对齐保证，绝不 `reinterpret_cast` 后解引用）。

---

## 六、`SceneMirror.dll`（Game → Render 桥）

- `Dependencies = { "World", "Log", nullptr }`；`Startup` 注册 `ISceneMirror` 服务并向
  `GetWorld()` 注册 `FSceneMirrorPublishSystem`；`Shutdown` 反序注销并清空快照通道。
- `FSceneMirrorPublishSystem::GetPhase() == EWorldSystemPhase::PostSimulation`：
  `World::BuildFrame` 先驱动全部 `Simulation` 系统（业务/运动），再驱动 `PostSimulation` 系统，
  因此**无论插件安装顺序、系统注册顺序如何乱，镜像永远读到本帧刚写完的 `Transform`**（零一帧延迟）。
- 任务 `"SceneMirror.PublishSnapshot"`：
  - Setup：`B.Read(*Token<FTransform/FMeshRender/FCamera>())` + `B.Write(SnapshotChannel)`，
    并串行收集两个 Chunk 列表（`shared_ptr` 移入 Execute 闭包）；
  - Execute：挑主相机算 `LookAt`，跳过 `!bVisible` 算 `MakeTRS`，原子发布
    `shared_ptr<const FRenderSceneSnapshot>`；0 实体 / 0 相机也照常发布带正确 `FrameNumber` 的空快照。

Sandbox 实测：1000 实体 × 20 帧后快照含 **990** 个可见图元，每个 `ObjectMatrix` 的平移列与该实体
**本帧**世界坐标逐位相等，相机 `Position.Y == 4.0`（若晚一帧会是 3.8）—— 这是 PostSimulation
阶段生效的直接证据。

---

## 七、本机实测易踩的坑（一手经验）

1. **`maho_add_plugin` 会自动建 `<Name>.Interfaces`**：`SceneMirror` 从纯头文件插件升级成 DLL 后，
   所有原来 `target_link_libraries(... SceneMirror)` 的地方必须改成 `SceneMirror.Interfaces`，
   否则会去解析 `SceneMirror.lib` 的导入符号（PE 表立刻被污染）。
2. **头文件互相包含的次序**：`EntityQuery.h` / `EntityCommandBuffer.h` 必须在 `IWorld.h`
   **类定义之后**被包含（`IWorld::Query()` 返回不完整类型是合法的*声明*，但定义需要完整类型）。
   两个子头文件又把 `IWorld.h` 放在最上面 —— 靠 `#pragma once` 的"处理中即跳过"语义，
   两种包含顺序都能编译；`IWorld::Query()` 的定义刻意放在 `EntityQuery.h` 末尾。
3. **`FEntityCommandBuffer::FParallelWriter` 必须定义在 `AsParallelWriter` 之前**：
   按值返回嵌套类要求完整类型，所以 `AsParallelWriter` 改成类内声明 + 类后 inline 定义。
4. **`std::make_unique<std::uint8_t>(0)` 在 `/W4` 下报 C4244**（`int` → `uint8_t` 窄化），
   要写成 `std::make_unique<std::uint8_t>(std::uint8_t{0})`。
5. **写列的 `GetColumnDataFn` 返回的是 `void*`**：`TArgResolver` 里若先落到 `const void*`
   再 `static_cast<T*>` 会 C2440（丢 const）。保留 `void*` 再转 `FColumn`。
6. **`std::span<const void* const>`** 可以从 `std::vector<const void*>` 构造
   （`span(Data.data(), Data.size())` 亦合法），MSVC `/permissive-` 下无警告。
7. **ECB 的字节区不能用 `reinterpret_cast` 后解引用**（对齐不保证，x64 侥幸能跑但语义 UB）；
   一律 `memcpy` 到局部值。
8. **测试里用 `Position.Y` 当实体 id 时要小心哨兵值**：ECB 生成实体的哨兵用了 `777.0f` 会与
   实体 #777 撞车（第一次实跑就是这么挂的），改成 `99999.0f`。
9. **Sandbox 会打印一行 `[ERROR] World: component re-registered with a conflicting size/alignment`**：
   这是**故意的负路径用例**（验证「同 TypeId 布局冲突必须返回 false」），不是故障。
10. **`IWorld::Playback` 里 `Buffer.PayloadAt(Slot)` 可能返回 `nullptr`**（该桶没写过 payload）；
    空命令表时根本不解引用，非空命令时必有 payload。

---

## 八、下一步（M3 后续）

- `Asset` / `UI` / `Editor` 三个插件组可以直接建在 `Components` + `World.Interfaces` 之上：
  组件注册已经是开放的，新增组件**不需要动 `World.dll`**。
- 若要让"结构变更"也能并行，只需在 `FArchetypeStorage` 上加一个「Chunk 分裂」策略；
  现有 `Playback` 接口不用变。
- `WithChanged<T>` 目前的时钟是帧号（`WriteVersion = Adv.Frame`）；若要支持「系统级双向过滤」
  （DOTS 的 `WithChangeFilter` / `WithAll` 组合已具备），只需在 `FEntityQueryDesc` 上再加一段
  `std::span<const FChangeFilterDesc> ChangedAny`，匹配逻辑同样走 Chunk 头。

---

## 九、Step 3.1 交付报告（2026-12-01 本机实测）

> 执行规范：`docs/M3_STEP3_1_ASSET_PLAN.md`。**`Engine/Core/` 与 `Engine/Runtime/` 零改动**
> （实测：`Engine/` 下 0 个文件在本轮被修改）。

### 9.1 一句话结论

`RHI.dll` 从「只有 Uniform 的 Set 0」升级为「**Uniform(0..3) + SampledTexture(4..7) 同一个 Set 0**」
并补上 **`ERHISamplerType` 四档内置采样器 / `bAlphaBlend` / `BindSampledTexture` / `UploadTexture`
（`{0,0,0}` = 整 mip）**；新增独立匿名插件 **`Asset.dll`**（WIC PNG/JPG/BMP + 轻量 OBJ 解析 +
`FThreadedServer("AssetIO")` + `TMailbox` + `FAssetHandle` 值句柄 + 程序化棋盘格）；
`MeshFeature.dll` 接通**可选 2D 贴图**（无贴图 = 1×1 白纹理，旧场景逐像素不变）并新增
**AlphaBlend 管线**；`MahoScene3DDemo` 升级为 **11 插件乱序安装 + 程序化棋盘格 + 真实临时 PNG/OBJ
异步加载并参与真实绘制**；`ArchetypeStorage` 修掉 Step 3.0 唯一的「先 Token 后注册」隐患。

### 9.2 变更清单（逐文件）

**① ECS 小补丁（Step 3.0 隐患）**

| 文件 | 变更 |
|---|---|
| `Plugins/GameEngine/World/Private/ArchetypeStorage.h` | `FComponentRecord` 新增 `bool bLayoutRegistered = false;`（区分「真实布局」与「只有身份的 token 占位符」） |
| `Plugins/GameEngine/World/Private/ArchetypeStorage.cpp` | `RegisterComponent`：已存在且 `!bLayoutRegistered` → **填入** `Size/Alignment/Name` 并置 `true`；只有 `bLayoutRegistered == true` 且布局不同才报冲突。`GetOrCreateLedgerToken` 显式建**占位**记录 |
| `Samples/Sandbox/Private/Main.cpp` | 新增 `FCustomTokenFirst` 组件 + 4 条断言：未注册组件先 `GetComponentLedgerToken<T>()`，再 `RegisterComponent<T>()` 必须成功、仍幂等、且此后冲突 Size 仍被拒 |

**② RHI 最小增量补强（Desktop 1.3 & Mobile 1.1 同步实现）**

| 文件 | 变更 |
|---|---|
| `Plugins/GameEngine/RHI/Public/RHI/IRHI.h` | `enum class ERHISamplerType : uint8 { LinearRepeat, LinearClamp, NearestRepeat, NearestClamp }`；`KMaxSampledTextureBindings = 4`（Set 0 `binding = KMaxUniformBindings + slot`，即 4..7）；`FRHIGraphicsPipelineDesc::SampledTextureBindingCount` + `bAlphaBlend`；`IRHICommandList::BindSampledTexture(Binding, Texture, Sampler)`；`IRHI::UploadTexture(Texture, Pixels, Region = {}, FinalState = ShaderRead)` |
| `Private/VulkanResources.h/.cpp` | **4 个内置 `VkSampler`**（`Initialize` 建 / `Shutdown` 销毁）；**Set 0 Layout 缓存改为 25 种 `(UniformCount, SampledCount)`**（`0..U-1` = UNIFORM_BUFFER，`4..4+S-1` = COMBINED_IMAGE_SAMPLER(Fragment)）；`GetSetLayout` / `GetSampler`；`CreateGraphicsPipeline` 的 `bAlphaBlend`（`SrcAlpha/OneMinusSrcAlpha`，Alpha 通道 `One/OneMinusSrcAlpha`）；`UploadTexture` = `Undefined -> TransferDst -> vkCmdCopyBufferToImage -> FinalState`（`bSynchronization2` 双轨 Barrier、临时 Staging、`UploadFence` 提交并等待、随后销毁 Staging）；`{0,0,0}` 解析为 `max(1,W>>mip) × max(1,H>>mip) × 1`，深度格式/越界/像素不足一律拒绝 |
| `Private/VulkanCommandList.h/.cpp` | 命令列表新增 `FPendingSampledTexture[KMaxSampledTextureBindings]`；瞬态 `VkDescriptorPool` 的 `poolSizes` 现在**同时**含 `UNIFORM_BUFFER(1024)` 与 `COMBINED_IMAGE_SAMPLER(1024)`；`FlushPendingUniforms` → **`FlushPendingDescriptors`**（在 `Draw`/`DrawIndexed` 前统一写 Uniform + Sampled 并绑定 Set 0）；`BindPipeline`/`Begin` 同时清两组待写项 |
| `Private/VulkanRHIModule.cpp` | `UploadTexture` override（`Server.Invoke` 到 RHI 线程，与 `UploadBuffer` 同款一次性提交） |
| `Plugins/GameEngine/Render/Private/RenderModule.cpp` | `HashPipelineDesc` 纳入 `SampledTextureBindingCount` + `bAlphaBlend`；`FPipelineCacheEntry` 同步保存并在命中比较里逐字段校验（否则两种管线会互相顶掉缓存） |
| `Plugins/GameEngine/Render/CMakeLists.txt` | `target_link_options(Render PRIVATE /IGNORE:4099)`：LunarG 预编译 `shaderc_combinedd.lib` 不带 `vc140.pdb`，Debug 链接每个被拉入的 obj 都会报 LNK4099（与本项目无关，247 条）。屏蔽后 Debug 单元也做到 0 warning |

**③ 新增独立匿名插件 `Plugins/GameEngine/Asset/`（`Asset.dll`）**

| 文件 | 内容 |
|---|---|
| `CMakeLists.txt` | `maho_add_plugin(NAME Asset ... INTERFACE_DEPS RHI.Interfaces Render.Interfaces PRIVATE_DEPS Paths/Name/Log.Interfaces Math)` + `target_link_libraries(Asset PRIVATE windowscodecs ole32)`（仅 PRIVATE，零三方源码、零外网） |
| `Public/Asset/IAsset.h` | `EAssetType` / `EAssetLoadState` / `FAssetHandle{Index,Generation}` / `FAssetInfo` / `IAssetService`（`Initialize`/`Shutdown`/`LoadTextureAsync`/`LoadMeshAsync`/`CreateCheckerTexture`/`PumpCompletedLoads`/`WaitForAllLoads`/`ReleaseAsset`/`GetState`/`GetTexture`/`GetMeshId`/`ListAssets`/`GetAssetCount`）+ `GetAssetService()`；纯值 ABI，零裸指针 `delete` |
| `Private/ImageDecoder.h/.cpp` | WIC 解码 PNG/JPG/BMP → `GUID_WICPixelFormat32bppRGBA`；`CoInitializeEx(COINIT_MULTITHREADED)` 只在 `AssetIO` 线程上取/放（`RPC_E_CHANGED_MODE` 不算成功，因而不乱调 `CoUninitialize`）；接口收 `std::filesystem::path`（原生宽字符），CJK 路径零编码猜测 |
| `Private/ObjLoader.h/.cpp` | `v`/`vt`/`vn`/`f`，`v`、`v/vt`、`v//vn`、`v/vt/vn` 四种角点写法、负索引、n 边形**扇形拆分**、缺法线用 Newell 面法线、缺 UV 补 `(0,0)`、角点 `(pos,uv,normal)` 去重；数字用 `std::from_chars`（locale 无关，且不触发 C4996 弃用警告） |
| `Private/AssetModule.cpp` | `FThreadedServer AssetIO{"AssetIO"}` + `TMailbox<FCompletedLoad>` + 槽位表/Mutex + 幂等路径表；`LoadTextureAsync`/`LoadMeshAsync` 只投递解码任务并立即返回 `Loading` 句柄；`PumpCompletedLoads`（帧安全点）drain mailbox 并用 `IRHI::CreateTexture+UploadTexture` / `IRenderService::UploadStaticMesh` 上传后置 `Ready`；`WaitForAllLoads = AssetIO.Flush() + Pump`；`Shutdown` 先 drain 再 `CoUninitialize` 再 join，最后销毁自己创建的 GPU 纹理；解码途中被 `ReleaseAsset` 的槽位，新上传的对象**当场销毁**（不复活、不泄漏） |

**④ 可选 2D 贴图链路（Components → SceneMirror → MeshFeature）**

| 文件 | 变更 |
|---|---|
| `Components/Public/Components/StandardComponents.h` | `FMeshRenderComponent::AlbedoTexture`（默认无效 = 1×1 白，100% 兼容）；仍 `trivially copyable`（句柄是 8 字节值），`<RHI/IRHI.h>` 只进 include 路径 |
| `Components/CMakeLists.txt` | `DEPS` 加 `RHI.Interfaces` |
| `SceneMirror/Public/SceneMirror/ISceneMirror.h` | `FRenderPrimitive::AlbedoTexture`（保持 trivially copyable，尾随 `Padding` 使结构仍是 104 B 的 8 字节倍数）；`INTERFACE_DEPS` 加 `RHI.Interfaces` |
| `SceneMirror/Private/SceneMirrorModule.cpp` | `WritePrimitives` 透传 `Meshes[Row].AlbedoTexture`（不猜策略：无效句柄由渲染端解释） |
| `MeshFeature/Private/MeshFeatureModule.cpp` | 1×1 白 `R8G8B8A8_UNorm`（`Sampled|TransferDst` + `UploadTexture`）；片元着色器新增 `layout(set=0, binding=4) uniform sampler2D uAlbedoMap` 并与 `vBaseColor` 相乘（`OutColor.a = vBaseColor.a * Albedo.a`）；`SampledTextureBindingCount = 1`；**两条管线**：`MeshFeature.Lambert`（不透明）+ `MeshFeature.LambertTransparent`（`bAlphaBlend = true`、`bDepthWrite = false`）；绘制循环拆**不透明 → 透明**两趟（混合依赖顺序），按 `Primitive.AlbedoTexture`（无效则白纹理）`BindSampledTexture(0, Tex, LinearRepeat)`，**连续相同纹理不重复绑定** |
| `Plugins/GameEngine/CMakeLists.txt` | 子目录顺序改为 `World → RHI → Components → SceneMirror → Render → MeshFeature → Asset`（仅为让 `RHI.Interfaces` / `Render.Interfaces` 这些 interface target 在 `DEPS` 引用前存在；**不影响**运行期安装顺序） |

**⑤ `MahoScene3DDemo` 升级（`Samples/Scene3DDemo/Private/Main.cpp` + `CMakeLists.txt`）**

- 安装列表变成 **11 个匿名插件**、顺序继续打乱：`{ MeshFeature, Asset, Render, SceneMirror, World,
  Platform, Log, Config, Name, Paths, RHI }`，并断言 `InstalledCount() == 11`。
- 断言 `IAssetService` 匿名解析成功 → `Asset->Initialize()` → 建 256×256 棋盘格（绑定地面 Plane 与**偶数号**
  3D 物体；奇数号留无效句柄，走白纹理兼容路径）；每 17 个物体 `BaseColor.W = 0.55` 以**真画**AlphaBlend 管线。
- 启动时**自己写**两个真实临时文件（`<exe>/Saved/AssetTest/`）：`Maho_Step31_Test.png`（符合 PNG 规范的
  **stored-deflate** 真 PNG，自带 CRC32/Adler32，不引入压缩库）与 `Maho_Step31_Test.obj`（方底金字塔，
  含 1 个四边形底面，专门验证扇形拆分）。
- 帧循环：`Asset->PumpCompletedLoads()` 在**每帧构帧之前**；帧 2 校验槽位存活/数量；帧 6 `WaitForAllLoads()`
  后断言 PNG/OBJ 都 `Ready`、纹理句柄有效、`MeshId > 2`、棋盘格未受影响、`ListAssets().size() == 4`；
  随后（该帧 submit 已 wait 的帧边界上）用 `MeshId + AlbedoTexture` 建实体，**下一帧**从
  `ISceneMirror` 快照确认它带真 PNG 句柄进入渲染。
- 收尾：`ReleaseAsset`（句柄必须立刻变 `Invalid`、二次 Release 必须失败）→ `Asset->Shutdown()`（先于
  Render / RHI）→ `Runtime.Shutdown()` → 删除临时 PNG/OBJ 并断言已删除。
- 新增断言：`GetCachedPipelineCount() == 2`（证明 `bAlphaBlend` 进了 PSO 缓存键，热插拔后仍是 2）。

### 9.3 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --build --preset runtime-debug    --clean-first   # exit 0, warnings=0, errors=0
cmake --build --preset runtime-release  --clean-first   # exit 0, warnings=0, errors=0
cmake --build --preset runtime-shipping --clean-first   # exit 0, warnings=0, errors=0
cmake --build --preset editor-debug     --clean-first   # exit 0, warnings=0, errors=0
cmake --build --preset editor-release   --clean-first   # exit 0, warnings=0, errors=0
```

实测日志：`build/step31_runtime-debug.log` 等 5 份 + 汇总 `build/step31_matrix_summary.txt`，
计数口径 `: warning [A-Z]+\d+` / `: error`（MSVC `/W4 /permissive- /Zc:preprocessor /utf-8`）。

### 9.4 测试矩阵实测（全部 `failures=0`、`validationErrors=0`、`validationWarnings=0`）

| 可执行 | Debug desktop | Debug mobile | Debug headless | Release | Shipping | editor-D | editor-R |
|---|---|---|---|---|---|---|---|
| `MahoScene3DDemo.exe`（`--test-hotreload --test-resize`） | 97 / 0 | 97 / 0 | 78 / 0（desktop）· 78 / 0（mobile） | 86 / 0 ×2 | 85 / 0 ×2 | 79 / 0 | 79 / 0 |
| `MahoSandbox.exe` | 131 / 0 | — | — | 131 / 0 | 130 / 0 | 131 / 0 | 131 / 0 |
| `MahoWindowDemo.exe`（`--cli-only` / `--headless`） | 20 / 0 · 26 / 0 | — | — | — | — | — | — |
| `MahoRHIDemo.exe`（`--test-resize`） | 45 / 0 桌面 · 45 / 0 移动 | — | — | — | — | — | — |

- Sandbox 从 127 → **131** 恰是本轮新增的 4 条「先 Token 后注册」断言；Shipping 130（trace 断言编译掉，
  既有行为）。
- Scene3DDemo 的 check 数差异同 Step 3.0 口径：`--dump-trace` 多 11 条 trace 内容断言；`--test-resize`
  与无头模式各自增减。
- 完整命令与逐条输出：`build/step31_tests.txt`（脚本 `build/run_step31_tests.ps1`）。

**Chrome Trace 实测**（`build/step31_trace_desktop.json` 28536 B / `step31_trace_mobile.json` 28561 B，
各 295 个 span）：

| 节点名 | 命中次数 |
|---|---|
| `Motion.Integrate`（Fluent Query 并行积分） | 90 |
| `SceneMirror.PublishSnapshot` | 30 |
| `Render.SceneClearPass` | 30 |
| `MeshFeature.DrawMeshes` | 25（热插拔卸掉 5 帧） |
| `Render.PresentPass` | 30 |
| `Render.SubmitFrame` | 30 |

### 9.5 PE 导入表实测（`dumpbin /DEPENDENTS`，5 矩阵 × 3 目标，`violations=0`）

```
runtime/Debug     Asset.dll           -> ole32.dll, MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     MeshFeature.dll     -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, MSVCP140D, ..., KERNEL32
runtime/Release   Asset.dll           -> ole32.dll, MahoCore.dll, MSVCP140, VCRUNTIME140, api-ms-win-crt-*, KERNEL32
runtime/Release   MeshFeature.dll     -> MahoCore.dll, MSVCP140, ..., KERNEL32
runtime/Release   MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, ...
runtime/Shipping  （同 Release 形态；MeshFeature.dll 连 MSVCP140 都是静态导入）
editor/Debug      （同 runtime/Debug 形态）
editor/Release    （同 runtime/Release 形态）
```

`Asset.dll` **没有** `RHI.dll` / `Render.dll` / `Paths.dll` / `Log.dll` / `Name.dll` / `vulkan-1.dll`：
它只通过 header-only 的 `*.Interfaces` 目标编译，运行期用 `GetRHI()` / `GetRenderService()` 取服务。
`windowscodecs` 甚至没进导入表——WIC 工厂是 `CoCreateInstance` 出来的，所以系统侧只依赖 `ole32`。
完整表格：`build/step31_dumpbin.txt`（脚本 `build/run_step31_dumpbin.ps1`）。

### 9.6 本轮踩到的坑（一手经验，给下一个窗口）

1. **「先 Token 后注册」是布局占位符问题，不是布局冲突**：`GetOrCreateLedgerToken` 建的记录
   `Size == 0`，看起来像「零字节 tag」，于是任何非空组件的 `RegisterComponent` 都会报
   `conflicting size/alignment`。正解是给记录加 `bLayoutRegistered`，让「占位」与「真实布局」可区分，
   **不要**去比较 `Size == 0`（那是合法的 tag 尺寸）。
2. **采样纹理与 Uniform 必须同一个 Set 0，且 layout 缓存要按 `(U,S)` 成对**：只按 UniformCount 缓存，
   带纹理的管线会拿到没有 `COMBINED_IMAGE_SAMPLER` 的 layout，表现为 `vkAllocateDescriptorSets`
   返回 `VK_ERROR_OUT_OF_POOL_MEMORY`（pool 里没声明该类型），极易误判为「池太小」。
3. **`std::sscanf` 在 `/W4` 下是 C4996**（弃用警告会把「0 warning」打破）：OBJ 解析改用
   `std::from_chars`，顺带获得 locale 无关性（OBJ 的 `.` 小数点不能受 C locale 影响）。
4. **`%TEMP%` 可能是 8.3 短路径**：本机 `TEMP=C:\Users\<USER>~1\...`，用 `std::filesystem::temp_directory_path()`
   拼出的路径在受限环境里 `ofstream` 打不开。测试临时文件因此写到 **`<exe>/Saved/AssetTest/`**
   （可执行文件旁边一定可写，插件 DLL 就在那里），并在退出时删除。
5. **`IPaths::Resolve` 把入参当 UTF-8**（`PathFromUtf8`），而 `std::filesystem::path::string()` 给的是
   ACP：工程目录含中文时两边对不上。跨这条边界时用 `path.u8string()` 转 `std::string`；插件内部一律用
   `std::filesystem::path` 传原生宽字符，`WIC` / `ifstream` 都直接吃宽路径，**不做编码猜测**。
6. **`shaderc_combinedd.lib` 的 LNK4099**：Debug 链接会报 247 条「找不到 vc140.pdb」。这是 LunarG 预编译
   静态库的属性，不是本项目的代码问题；`/IGNORE:4099` 只加在 `Render` 目标上，别的插件不受影响。
7. **混合顺序是语义不是优化**：AlphaBlend 必须在不透明之后画，所以 `MeshFeature` 对同一份快照
   **两趟遍历**（不透明一趟、透明一趟），而不是给图元排序——快照是 immutable 的，排序反而要额外分配。
8. **`bAlphaBlend` / `SampledTextureBindingCount` 一定要进 PSO 哈希**：否则不透明与半透明管线会命中同一个
   缓存项，表现为「alpha 设了没效果」或「绑了纹理画面没变」，而且**没有任何 Validation 报错**。
9. **异步层的自洽**：`AssetIO` 的线程不在依赖图里，`Asset::Shutdown` 必须自己 `WaitForAllLoads()` →
   `CoUninitialize` → `join`，然后才销毁它创建的 GPU 纹理；解码头程中被 `ReleaseAsset` 的槽位，上传出来的
   对象要当场销毁（否则 VMA 会在 `vmaDestroyAllocator` 最后一行断言里报泄漏，且指不出是谁）。

### 9.7 已知边界（明确不做的事）

- **静态网格没有释放路径**：`IRenderService` 的 mesh pool 活到渲染器关闭，`ReleaseAsset` 对 mesh 只失效句柄
  （`IAsset.h` 里写明了，不假装能回收）。
- `UploadTexture` 是**一次性整 mip 上传**（`Undefined -> ... -> FinalState`），必须在纹理第一次被采样之前调用；
  运行期换图请新建纹理（异步资产管线就是这么做的）。
- `Asset.dll` 的句柄表按「槽位只增不减」管理：`ReleaseAsset` 递增代次并清空槽位，但索引不复用；长跑进程若
  反复创建/释放上万个资产，需要后续加空闲链表（当前场景是无界增长里的有界用例）。
- 采样器是**闭集四档**（`ERHISamplerType`）；要各向异性/边框色，加枚举值而不是把后端类型泄漏到公共头。
- **与计划书的一处有意偏差**：计划书把 `WriteTestPng(...)` 放在 `Asset.dll` 的 `Private/ImageDecoder.cpp`
  里「供自动化测试生成临时 PNG」。实际实现把 PNG 写入放在 `MahoScene3DDemo` 自己的 `Main.cpp`：
  示例可执行进程**不链接** `Asset.dll`（PE 红线），所以它根本调用不到那个函数；而把它留在 DLL 里就是
  一段永远没人调用的死代码。样例因此自带一个 60 行的**规格合规 PNG 写入器**（stored deflate + CRC32 +
  Adler32），既不引入压缩库、也不给示例 exe 增加任何系统编解码依赖，同时仍然完整地跑通
  「真 PNG 文件 → `LoadTextureAsync` → WIC 解码 → `UploadTexture` → 画面上采样」这条链路。

---

## 十、Step 3.2 交付报告（2026-12-01 本机实测）

> 执行规范：`docs/M3_STEP3_2_UI_PLAN.md`。**`Engine/Core/` 与 `Engine/Runtime/` 零改动**
> （实测：`Get-ChildItem Engine -Recurse -File | Where LastWriteTime -ge 本轮开始` → **0 个文件**）。

### 10.1 一句话结论

UI 被拆成**两半，中间只隔一个头文件**：`UI.dll` 是**声明式值注册表**（`FUINode` / `FUIBuilder` /
`FUIEvent` / `IUIService`，**零 `<imgui.h>`、零 `Delegate`、零窗口、零 GPU**），`UIFeature.dll` 是
**唯一翻译边界**（私有编译 ImGui 1.91.9 Docking，把 `ImDrawData` 展平成 `FUIDrawPacket` 后**纯经
`IRHI`** 回放：字体图集 `UploadTexture` + `BindSampledTexture` + `bAlphaBlend=true` + Per-Slot 动态
VB/IB + `SetScissor` + 一条扁平 RDG Pass `UIFeature.DrawUI`）。**没有 `imgui_impl_vulkan`**，因此
Desktop 1.3 与 Mobile 1.1 走的是**同一条**绘制路径、零分支、零 Validation 差异；`MahoScene3DDemo`
升级为 **13 插件乱序安装 + HUD Overlay（文字 / VSync Checkbox / 棋盘格缩略图 + `bFillAvailable`
视口 Image）+ Dockspace + 零 ImGui 行的主菜单栏 + `MeshFeature`/`UIFeature` 双热插拔**。

### 10.2 变更清单（逐文件）

**① 本地 ImGui 1.91.9 Docking（`ThirdParty/imgui/`，零外网下载）**

| 文件 | 说明 |
|---|---|
| `ThirdParty/imgui/{imconfig.h, imgui.h, imgui_internal.h, imstb_rectpack.h, imstb_textedit.h, imstb_truetype.h, imgui.cpp, imgui_draw.cpp, imgui_tables.cpp, imgui_widgets.cpp}` | 从 `Intermediate/_deps/imgui-src/` 复制（含 `LICENSE.txt`）。逐个 SHA256 比对：**9/10 与上游逐字节相同**；`imconfig.h` 有**一处有意配置**（见下） |
| `ThirdParty/imgui/imconfig.h` | 打开 `IMGUI_DISABLE_WIN32_DEFAULT_CLIPBOARD_FUNCTIONS` / `IMGUI_DISABLE_WIN32_DEFAULT_IME_FUNCTIONS` / `IMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS`。理由有两条，都不是「消警告」：**(a)** Maho 的 `FPlatform` 拥有 Win32 窗口、消息队列与 IME，且**只在它自己的亲和线程上**泵消息（见 AGENTS「Thread Affinity」），ImGui 在渲染线程调 `OpenClipboard`/`ImmGetContext` 是**跨线程碰线程私有状态**；**(b)** 这三个默认实现会把 `USER32/IMM32/SHELL32` 写进 `UIFeature.dll` 的导入表 |

**② 新增独立匿名插件 `Plugins/GameEngine/UI/`（`UI.dll` + `UI.Interfaces`）**

| 文件 | 内容 |
|---|---|
| `CMakeLists.txt` | `maho_add_plugin(NAME UI TYPE Runtime HEADERS Public/UI/IUI.h SOURCES Private/UIModule.cpp INTERFACE_DEPS Math RHI.Interfaces PRIVATE_DEPS Log.Interfaces)`。**没有任何 imgui include 路径**，所以这个 DLL 连「不小心画一笔」都不可能 |
| `Public/UI/IUI.h` | `EUIOwnership` / `EUIWidgetType`(16 种) / `EUIEventType`(11 种) / `FUIEvent` / `FUINode`（递归 `Children`）/ `FUIViewDesc` / `FUIViewSnapshot`；头文件内**纯值构造器** `FUIBuilder`（`Text`/`ColoredText`/`Button`/`Checkbox`/`SliderFloat`/`DragFloat`/`DragFloat3`/`ColorEdit4`/`Image`/`InputText`/`Selectable`/`Separator`/`SameLine`/`Spacing`/`ProgressBar` + 容器 `AddCollapsingHeader`/`AddTreeNode` + `Sub(Node.Children)` 嵌套 + `TakeNodes()`）；`IUIService`（注册/注销/可见性/独占写换树/`PushEvent`/`DrainEvents`/共享读快照/`GetViewCount`）；`IUIFeatureService`（`SetRenderScope`/`SetDockspaceEnabled`/`SetMainMenuItems`/`WantCaptureMouse`/`WantCaptureKeyboard`）；`GetUIService()` / `GetUIFeatureService()`；`KUIMainMenuViewId = "__MainMenu__"` |
| `Private/UIModule.cpp` | `std::shared_mutex` + `unordered_map<string, FViewEntry>`；写操作独占、`SnapshotViewsForScope`/`GetViewCount` 共享；**事件队列与视图表分离**（像 `KUIMainMenuViewId` 这样「还没注册的 view id」也能投递，主菜单就是这么工作的）；每 view 队列上限 4096（丢最旧）；`Startup` 拒绝第二个 `IUIService`；`Shutdown` 清表并注销服务 |

**③ 新增独立匿名插件 `Plugins/GameEngine/UIFeature/`（`UIFeature.dll`）**

| 文件 | 内容 |
|---|---|
| `CMakeLists.txt` | 把 4 个 ImGui `.cpp` 与 `UIRenderer.cpp`/`UIFeatureModule.cpp` 编进同一个 DLL；`target_include_directories(UIFeature PRIVATE ThirdParty/imgui)`（**只有这个目标**有该路径）；`set_source_files_properties(<4 个 ImGui .cpp> PROPERTIES COMPILE_OPTIONS "/W0")`（第三方静默，本项目 TU 仍 `/W4`）；`PRIVATE_DEPS UI/Render/RHI/Platform/Log.Interfaces + Math` |
| `Private/UIRenderer.h` | `FUIDrawVertex`(20 B `static_assert`)/`FUIDrawCommand`/`FUIDrawPacket`/`FUISlotBuffers`/`FUIRenderer`；`ImTextureID` ↔ `FRHITextureHandle` 的**零指针 64 位编解码**（`Generation<<32 | Index`） |
| `Private/UIRenderer.cpp` | GLSL 450 两段（VS：`layout(location=2) in uint aColor` 手工解包成 `vec4/255`，避开给 `ERHIVertexFormat` 加 `UNorm8x4`；`layout(push_constant) uniform { vec2 Scale; vec2 Translate; }` = **16 B**。FS：`layout(set=0, binding=4) uniform sampler2D`）；管线 `ColorFormat=Render->GetSceneColorFormat()`、**`DepthFormat = Unknown`**、`PushConstantBytes=16`、`UniformBindingCount=0`、`SampledTextureBindingCount=1`、`bAlphaBlend=true`、`bDepthTest/bDepthWrite=false`、`CullMode=None`；字体图集 `GetTexDataAsRGBA32 → CreateTexture(R8G8B8A8_UNorm, Sampled|TransferDst) → UploadTexture(整 mip) → Fonts->SetTexID(...)`；Per-Slot `CpuToGpu` VB/IB 按需 1.5× + 4 KB 对齐扩容（旧缓冲走 RHI 两轮延迟销毁）；`Draw` = 上传 VB/IB → `BeginRendering`（只绑 Color，`DepthAttachment=nullptr`，`LoadOp::Load`）→ `SetViewport` → `BindPipeline` → `PushConstants(16)` → `BindVertexBuffer` → `BindIndexBuffer(..., bIndex32=true)` → 逐命令 `SetScissor`（**宽或高 0 的裁切直接跳过**）+ 去重 `BindSampledTexture(0, tex, LinearClamp)` + `DrawIndexed` → `EndRendering` |
| `Private/UIFeatureModule.cpp` | `IModule` + `IRenderFeature` + `IUIFeatureService`；`Startup` 建 ImGui 上下文（`DockingEnable`、`IniFilename=nullptr`、`LogFilename=nullptr`、`RendererHasVtxOffset`、**不开 `NavEnableKeyboard`**，否则会吃掉游戏的方向键/Tab）+ 注册服务 + `RegisterFeature`；独立输入游标 `IPlatform::ReadInputFrames` → `VK_*`→`ImGuiKey`（字母/数字/方向/Backspace/Delete/Enter/Tab/Escape/Space/Home/End/PgUp/PgDn/Insert/Ctrl/Shift/Alt/F1–F12）+ `CharInput`/`MouseMove`/`Button`/`Wheel`/`Focus`；`SetupPasses` **在提交线程**建帧（`NewFrame` → Dockspace → 主菜单栏 → 递归翻译全部 view 快照 → `Render()` → 展平成 `FUIDrawPacket`）并把包**按值移动**进 RDG Execute 闭包（worker 线程**零触碰 `ImGuiContext*`**）；`InputText` 每 `(ViewId,NodeId)` 一个编辑缓冲（**只在失焦时**从声明值同步，Enter 推 `TextSubmitted`）；`Image` 带 `bFillAvailable` 时取 `GetContentRegionAvail()`，尺寸变化且 >0 才推 `ViewportResized`；`bClosable` 的 X 只推 `WindowClosed`，**可见性永远由生产者拥有** |

**④ 接入（构建图 + 两个样例）**

| 文件 | 变更 |
|---|---|
| `Plugins/GameEngine/CMakeLists.txt` | 末尾 `add_subdirectory(UI)` + `add_subdirectory(UIFeature)`（只为让 `UI.Interfaces` 在 `PRIVATE_DEPS` 引用前存在；**不影响**运行期安装顺序） |
| `Samples/Scene3DDemo/CMakeLists.txt` | `add_dependencies(... Asset UI UIFeature)`；`target_link_libraries` 加 `UI.Interfaces`（**绝不 link UI/UIFeature 的 .lib**） |
| `Samples/Scene3DDemo/Private/Main.cpp` | 安装列表 → **13 个匿名插件**（`+ "UI", "UIFeature"`，仍乱序）；`InstalledCount() == 13`；`GetFeatureCount() == 2`、`GetCachedPipelineCount() == 3`；注册 `"Scene3D.HUD"` Overlay View（`RenderScope="Game"`、`bOverlay=true`、400×430）；`SetRenderScope("Game")` / `SetDockspaceEnabled(true)` / `SetMainMenuItems(File{Reload Mesh, Exit}, View{Toggle VSync})`；每帧 `FUIBuilder` 重声明树（级别 / 实体数 / 帧号 / 特征数 / **VSync Checkbox** / **96×96 棋盘格缩略图** / **`bFillAvailable` 视口 Image** / `CollapsingHeader` + `ProgressBar`）后 `UpdateViewTree`，再 `DrainEvents("Scene3D.HUD")` 与 `DrainEvents("__MainMenu__")`；`--test-hotreload` 扩成**双热插拔**：帧 10 卸 `MeshFeature` / 帧 12 卸 `UIFeature`（断言 `GetUIFeatureService()==nullptr` 且 `UI->GetViewCount()==1` 仍在）/ 帧 15 重装 `MeshFeature` / 帧 17 重装 `UIFeature`（断言 `features=2`、`cachedPipelines=3`）；Trace 断言加 `UIFeature.DrawUI`；收尾断言 `GetUIService()==nullptr && GetUIFeatureService()==nullptr` |
| `Samples/Sandbox/CMakeLists.txt` + `Private/Main.cpp` | 新增 `TestUIPluginStandalone()`（**37 条断言**，无窗口 / 无 GPU / 无 ImGui）：仅 `InstallBatch({"UI"})` 就能装（断言 `GetPlatform()/GetRenderService()/GetRHI()` 全 `nullptr`）→ 注册/重复注册拒绝 → `FUIBuilder` 树形状与嵌套 → 独占写换树 + 未知 view 失败 → 作用域过滤（`"Game"` 命中 / `"Editor"` 不命中 / `""` 全命中）→ 可见性 → 事件 FIFO 载荷往返 + 「排干一次」→ `__MainMenu__` 未注册也能投递 → **4 写线程 × 4 读线程 × 200 轮**并发（读到的树必须始终是 1..8 个 `"row"` 节点之一，`TornSnapshots == 0`）→ 注销 → `UninstallAll` 后 `GetUIService()==nullptr` |

### 10.3 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --preset runtime ; cmake --build build\runtime --config Debug      # exit 0, warnings=0, errors=0
cmake --build build\runtime --config Release                            # exit 0, warnings=0, errors=0
cmake --build build\runtime --config Shipping                           # exit 0, warnings=0, errors=0
cmake --preset editor  ; cmake --build build\editor --config Debug       # exit 0, warnings=0, errors=0
cmake --build build\editor  --config Release                            # exit 0, warnings=0, errors=0
```

实测日志：`build/step32_runtime-{debug,release,shipping}.log` + `build/step32_editor-{debug,release}.log`，
计数口径 `: warning [A-Z]+\d+` / `: error`（MSVC `/W4 /wd4324 /permissive- /Zc:preprocessor /utf-8`）。
**ImGui 的 4 个 `.cpp` 用 `/W0` 单独静默**，本项目自己的两个 TU 仍是 `/W4` 且 0 warning。

### 10.4 测试矩阵实测（全部 `failures=0`、`validationErrors=0`、`validationWarnings=0`）

| 可执行 | Debug desktop | Debug mobile | Debug headless | Release | Shipping | editor-D | editor-R |
|---|---|---|---|---|---|---|---|
| `MahoSandbox.exe` | **168 / 0** | — | — | 168 / 0 | 167 / 0 | 168 / 0 | 168 / 0 |
| `MahoScene3DDemo.exe`（`--test-hotreload --test-resize`） | **119 / 0** | **119 / 0** | 99 / 0（desktop）· 99 / 0（mobile） | 107 / 0 ×2 | 106 / 0 ×2 | 100 / 0 | 100 / 0 |
| `MahoRHIDemo.exe`（`--test-resize`） | 45 / 0 桌面 · 45 / 0 移动 | — | — | 45 / 0 | — | 45 / 0 | — |
| `MahoWindowDemo.exe`（`--cli-only` / `--headless --frames=10`） | 20 / 0 · 26 / 0 | — | — | — | — | — | — |

- Sandbox 从 131 → **168** 恰是本轮新增的 37 条 `UI.dll` 断言（Shipping 167，trace 那条仍编译掉）。
- Scene3DDemo 的 check 数差异同既有口径：`--dump-trace` 多 12 条 trace 内容断言；`--test-resize`
  与无头模式各自增减；Shipping 少 `validationWarnings` 那条（`MAHO_DO_CHECK == 0`）。
- `reloads=4`（帧 10/12/15/17 四次），`features=2`、`cachedPipelines=3`、`uiViews=1`、
  `uiEvents=2`、`uiResizes=2` 在所有 10 个 Scene3DDemo 用例里都一致。
- 逐条输出：`build/step32_tests.txt`。

**真实绘制的一手证据**（不只是「没报错」）：

```
[UIFeature] first UI frame flattened: 428 vertices / 684 indices / 6 draw commands (960x540)
[UIFeature] renderer ready (3 ring slots, font atlas 512x64, push constants 16 B)
[Render]    PSO cache miss -> created pipeline 'UIFeature.ImGui' (cached=3)
```

即：一个**真 ImGui 帧**产出了 428 顶点 / 684 索引 / **6 条 draw command**（窗体文字、Checkbox、
缩略图、视口 Image、进度条、菜单栏），字体图集 512×64 经 `UploadTexture` 上传并由
`BindSampledTexture` 绑定，整帧在 Vulkan Validation 全开下 **0 Error / 0 Warning**；`uiResizes=2`
说明 `bFillAvailable` 的 `ViewportResized` 是**从 ImGui 自己的布局算出来再经事件队列回到所有者线程**
的真实闭环。

**Chrome Trace 实测**（`build/step32_trace_desktop.json` / `step32_trace_mobile.json`，各约 **30.9 KB**，
体积随 span 的微秒时间戳位数浮动）：

| 节点名 | 命中次数 | 说明 |
|---|---|---|
| `Motion.Integrate` | 90 | ECS Fluent Query 并行积分 |
| `SceneMirror.PublishSnapshot` | 30 | PostSimulation 发布 |
| `Render.SceneClearPass` | 30 | RDG 清屏 |
| `MeshFeature.DrawMeshes` | 25 | 帧 10–14 卸掉 |
| **`UIFeature.DrawUI`** | **25** | 帧 12–16 卸掉；**Desktop / Mobile 两档都命中** |
| `Render.PresentPass` | 30 | 末次 `ColorAttachment -> TransferSrc` |
| `Render.SubmitFrame` | 30 | RHI 提交 |

### 10.5 PE 导入表实测（`dumpbin /DEPENDENTS`，5 矩阵 × 3 目标，`violations=0`）

```
runtime/Debug     UI.dll              -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
runtime/Debug     UIFeature.dll       -> MahoCore.dll, KERNEL32, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased
runtime/Debug     MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, MSVCP140D, ..., KERNEL32
runtime/Release   UI.dll              -> MahoCore.dll, MSVCP140, ..., api-ms-win-crt-*, KERNEL32
runtime/Release   UIFeature.dll       -> MahoCore.dll, KERNEL32, MSVCP140, ..., api-ms-win-crt-*
runtime/Release   MahoScene3DDemo.exe -> MahoRuntime.dll, MahoCore.dll, ...
runtime/Shipping  （同 Release 形态）
editor/Debug      （同 runtime/Debug 形态）
editor/Release    （同 runtime/Release 形态）
```

- `UI.dll`：**零 ImGui、零 RHI/Render/Platform/Log** —— 它只编 `*.Interfaces` 头。
- `UIFeature.dll`：**零 `UI.dll` / `Render.dll` / `RHI.dll` / `Platform.dll` / `vulkan-1.dll`**，也
  **零 `USER32/SHELL32/IMM32`**（这三个正是 `imconfig.h` 那三行换来的）。ImGui 是**静态编进去**的，
  所以它是 `UIFeature.dll` 的一部分，不出现在任何导入表里。
- `MahoScene3DDemo.exe`：只有 `MahoRuntime.dll` + `MahoCore.dll` + CRT/KERNEL32，**零业务插件导入**。
- 完整表格：`build/step32_dumpbin.txt`。

### 10.6 本轮踩到的坑（一手经验，给下一个窗口）

1. **ImGui 的默认 Win32 实现会污染导入表，也会跨线程碰 IME。** 不打开那三个 `IMGUI_DISABLE_*`，
   `UIFeature.dll` 的导入表里就会出现 `USER32/SHELL32/IMM32`；而 `ImmGetContext` 这类调用是
   **线程私有状态**，在渲染线程上调它正好违反 AGENTS 的 Thread Affinity 规则。两件事靠同一处配置解决。
2. **UI Pass 必须画在 3D 之后，而这个顺序来自「特征注册顺序」，不是来自 RDG 的什么优先级。**
   `WriteTexture(sceneColor)` 是一个 WRITE 声明，主机账本对 WRITE/WRITE 是**按 commit 顺序**串起来的，
   所以谁先 `AddPass` 谁先画。而 `SetupPasses` 的遍历顺序 = `IRenderService` 的 `Features` 顺序 =
   **模块安装顺序**。于是「UI 盖在 3D 上」这件事实际由 `InstallBatch` 的拓扑序决定：
   `MeshFeature` 在批里排在 `UIFeature` **之前**，Kahn 的 FIFO 队列 + 按批内 index 排的边表就保证了
   MeshFeature 先激活。热插拔顺序也照此设计（先卸 Mesh 再卸 UI，先装 Mesh 再装 UI），最后一帧的
   顺序仍然正确。
3. **`GetTexDataAsRGBA32(nullptr, nullptr, nullptr)` 会崩**：它无条件 `*out_pixels = ...`
   （第一版这么写就 0xC0000005 了）。要么传真实指针（本实现），要么先判 `Fonts->TexReady`。
4. **`ImDrawCmd::ClipRect` 是绝对坐标**：必须先减 `DisplayPos`、再 `clamp` 到目标 extent，否则会出现
   **负数 `VkRect2D.offset`**（Validation 直接报错）。宽或高为 0 的裁切要在 `Draw` 里**跳过**，
   不要拿 0 去 `vkCmdDrawIndexed`。
5. **不要给 HUD 打开 `ImGuiConfigFlags_NavEnableKeyboard`。** 打开后 ImGui 会吃掉方向键/Tab/Space，
   游戏的移动键与 `ESC` 就会出现「有时候没反应」。按钮与 `InputText` 不需要 nav 也能用鼠标工作。
6. **UI 管线必须 `DepthFormat = Unknown` 且渲染时 `DepthAttachment = nullptr`。** 写成 `D32_SFloat`
   但实际不绑深度附件，在 Desktop（Dynamic Rendering 把 depth 格式写进 `VkPipelineRenderingCreateInfo`）
   与 Mobile（RenderPass 兼容性检查）**两档都会报格式不匹配**。
7. **索引宽度别跨边界**：`ImDrawIdx` 默认 16 位。`FUIDrawPacket::Indices` 统一转成 **32 位**，
   `BindIndexBuffer(..., bIndex32=true)` 就成了无条件事实；同时打开
   `ImGuiBackendFlags_RendererHasVtxOffset` 并处理 `VtxOffset`，才不会让 >64K 顶点的一帧被 ImGui 拆开。
8. **`IUIFeatureService*` 在 `Uninstall("UIFeature")` 之后立刻悬空**（DLL 已 `FreeLibrary`）。
   示例里必须 `UIFeature = nullptr;` 再在重装后 `UIFeature = Maho::GetUIFeatureService();`。
   同理，任何在模块卸载后还读旧指针的断言都是 0xC0000005 而不是「断言失败」。
9. **`FUIBuilder::Text(std::string_view)` 接临时 `std::string` 是安全的**（`Push` 里立刻 copy 成
   `Node.Label`），但**返回的 `FUINode&` 只活到下一次 `Add*`**（vector 可能扩容）——嵌套子树要当场写完。
10. **`imconfig.h` 改了头文件后要 touch 四个 `imgui*.cpp`。** 本仓库的生成工程对**头文件依赖**不可靠
   （AGENTS「Toolchain Traps」），只改 `imconfig.h` 就可能出现「改了没生效、旧 obj 还在链」的假象。

### 10.7 已知边界（明确不做的事）

- **没有像素回读验证**：`IRHI` 刻意不提供 `ReadTexture`（读回要额外 barrier + staging + 同步，不该
  为一个 UI 样例把接口撑开）。真实绘制的证据是：真 ImGui 帧展平出 428 顶点 / 684 索引 / 6 条命令、
  字体图集上传并绑定后 **0 Validation Error**、以及 `ViewportResized` 来自 ImGui 自己的布局计算。
- **主菜单的「点击 → 事件」路径只做了结构性验证**：自动化跑没法点鼠标，所以断言覆盖的是
  「菜单栏被真画出来（`6 draw commands` 里包含它）+ `__MainMenu__` 队列可投递/可排干」，
  真正被端到端断言的事件是 `ViewportResized`。
- **`WantCaptureMouse/Keyboard` 只能在帧线程调用**：ImGui 上下文不是线程安全的，头文件里写明了
  「翻译线程 / 帧线程」。跨线程只读请走 `IUIService` 的共享快照。
- `InputText` 的编辑缓冲是**翻译器侧**状态（每 `(ViewId, NodeId)` 一份，上限 255 字符），只在失焦时
  从声明值同步；它不是「受控输入框」，声明方必须靠 `TextSubmitted` 事件回写自己的模型。
- 覆盖窗口的 `bClosable` X **不会**在本地隐藏窗口：它只推 `WindowClosed`，可见性永远由
  `IUIService::SetViewVisible` 决定（否则下一帧重声明就会和本地状态分叉）。
- `UIFeature` 不负责字体加载（只用 ImGui 默认 512×64 图集）；要 CJK 字形请在 `Startup` 之后
  `io.Fonts->AddFontFromFileTTF(...)`，且必须在第一次 `InitializeResources` 之前完成（图集只上传一次）。
- **与计划书的一处有意偏差**：计划书把 `UIRenderer.h/.cpp` 与 `UIFeatureModule.cpp` 之外还提到
  "`imgui_impl_vulkan` 的等价物"，实际实现把「管线 / 字体图集 / Per-Slot 缓冲」放在
  `UIRenderer`，把「输入映射 / 树翻译 / Dockspace / 主菜单」放在 `UIFeatureModule`，
  **没有**引入任何 `imgui_impl_*` 文件 —— 这是红线，不是简化。

---

## 十一、Step 3.3 交付报告（2026-12-01 本机实测）

> 执行规范：`docs/M3_STEP3_3_EDITOR_PLAN.md`。**`Engine/Core/` 与 `Engine/Runtime/` 零改动**
> （实测：`Get-ChildItem Engine -Recurse -File | Where LastWriteTime -ge 本轮开始` → **0 个文件**，
> 38 个文件全部原样）。

### 11.1 一句话结论

`Render` 新增**独立 3D Viewport 离屏靶**（`ViewportColor` = `R8G8B8A8_UNorm` +
`ColorAttachment | Sampled`、`ViewportDepth` = `D32_SFloat`，尺寸跟随面板），RDG 持久槽从 2 扩到 **4**
（`0`=SceneColor / `1`=SceneDepth / `2`=ViewportColor / `3`=ViewportDepth，瞬态从 4 起），
`MeshFeature` 只改 5 行改为写 `GetViewportColor/Depth`，`UIFeature` 只加 4 行在
`IsViewportSeparate()` 时 `Pass.ReadTexture(ViewportColor, ShaderRead)` —— 于是 **3D 画进
`ViewportColor`、UI 采样它并画进 `SceneColor`**，Desktop 1.3 与 Mobile 1.1 两档**零反馈环**；
新增 **5 个 `TYPE Editor` 匿名插件** `EditorCore` / `EditorViewport` / `EditorInspector` /
`EditorConsole` / `EditorPlugins`（**0 行 GUI 库调用、0 个 `<imgui.h>`、0 个 `Delegate`**，全部走
`UI/IUI.h` 的 `FUIBuilder` + `FUIEvent`），`runtime` 三档输出目录**彻底不含任何 `Editor*.dll`**
（configure 期打印 5 条 `[Maho] Skipping Editor-only plugin:`），`editor` 两档生成全部 5 个 DLL；
PE 导入表实测 5×2 个 `Editor*.dll` **只依赖 `MahoCore.dll` + CRT + `KERNEL32`**；新增
`MahoEditorDemo`（仅 editor 预设生成）用 18 插件乱序安装 + 4 面板 + 分离视口 + 面板热插拔 +
窗口 Resize，实测 **0 Validation Error / 0 Warning**；既有 `MahoSandbox` / `MahoScene3DDemo`
（Desktop + Mobile）check 数与 Step 3.2 **逐条一致**，Game 模式 100% 向后兼容。

### 11.2 变更清单（逐文件）

**① `Render.dll`：独立 Viewport 离屏靶（零反馈环）**

| 文件 | 变更 |
|---|---|
| `Plugins/GameEngine/Render/Public/Render/IRender.h` | `IRDGBuilder` 新增 `GetViewportColor` / `GetViewportDepth` / `GetViewportExtent` / `IsViewportSeparate`（未开启时前两者**就是** `SceneColor/SceneDepth`，`GetViewportExtent` 就是 `GetRenderExtent`，所以 Game 路径多出来的只有一次布尔判断）；`IRenderService` 新增 `SetViewportRenderMode(bool, FRHIExtent2D = {})` / `IsViewportRenderMode` / `GetViewportExtent` / `GetViewportColorTexture(Slot)`。**未开启时 `GetViewportColorTexture` 返回无效句柄（不是 SceneColor）** —— 见 11.7 坑 #1 |
| `Plugins/GameEngine/Render/Private/RDGBuilder.h` | `KRDGPersistentSlots` **2 → 4**（语义固定为 0/1/2/3，瞬态池从 4 起，热开关视口不会让同一帧的两个 pass 对同一 index 有不同理解）；新增 `FRDGFrameTargets`（四个持久靶 + 两个 extent + `bViewportSeparate`）；`FRDGSlotState` 新增 `ViewportExtent` / `bViewportSeparate`；`BeginFrame` 改收 `FRDGFrameTargets` |
| `Plugins/GameEngine/Render/Private/RDGBuilder.cpp` | `BeginFrame` 按 `bViewportSeparate` 绑定槽 2/3（任一纹理无效则整帧回落到 Game 路径，避免半绑定导致 `GetViewportColor` 解析成 `nullptr`）；`GetViewportColor/Depth/Extent/IsViewportSeparate` 实现 |
| `Plugins/GameEngine/Render/Private/RenderModule.cpp` | 每 Slot 一对 `ViewportColors[]` / `ViewportDepths[]` + `EnsureViewportTargets` / `DestroyViewportTargets`（`ViewportColor` 带 `Sampled`，尺寸 64..8192 夹取，默认 `640x360`）；`SetViewportRenderMode` 的关/开两条路径（关闭走 RHI 两轮延迟销毁，**帧在飞时切换安全**）；新增 `Render.ViewportClearPass`（第二个 clear pass，因为两对靶尺寸不同而一个 `FRHIRenderingInfo` 只有一个 `RenderArea`）；`BuildFrame` 组装 `FRDGFrameTargets`；`Shutdown` 销毁视口靶 |

**② `MeshFeature.dll` / `UIFeature.dll` 联动（合计 9 行）**

| 文件 | 变更 |
|---|---|
| `Plugins/GameEngine/MeshFeature/Private/MeshFeatureModule.cpp` | 5 行：`GetSceneColor/Depth` → `GetViewportColor/Depth`，并把该对的 `GetViewportExtent()` 捕获进两个 lambda（Aspect / RenderArea / Viewport / Scissor 全部改用它）。Game 模式下 `GetViewportExtent() == GetRenderExtent()`，**逐像素不变** |
| `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp` | 4 行：setup 阶段 `const bool bViewportSeparate = RDG.IsViewportSeparate();` + `Pass.ReadTexture(ViewportColor, ShaderRead)`。屏障由 RDG 从 `TrackedState`（`MeshFeature` 刚写成的 `ColorAttachment`）串行推导 |

**③ 新增 `Plugins/Editor/`：5 个 `TYPE Editor` 匿名插件**

| 文件 | 内容 |
|---|---|
| `Plugins/Editor/CMakeLists.txt` | 5 个 `add_subdirectory`；文件头写明「Runtime 预设一个 target 都不生成」是构建系统属性 |
| `Plugins/Editor/EditorCore/Public/EditorCore/IEditor.h` | `IEditorPanel`（`GetId`/`GetTitle`/`OnAttach`/`OnDetach`/`TickPanel`）+ `IEditorService`（`Initialize(FModuleManager&)`/`Shutdown`/`RegisterPanel`/`UnregisterPanel`/`Tick`/共享 `SelectedEntity`/`CameraEntity`/`GetHostModules`/`GetPanelCount`/`IsInitialized`）+ `GetEditorService()`。**零三方头、零 GUI 类型、零回调对象** |
| `Plugins/Editor/EditorCore/Private/EditorCoreModule.cpp` | `IModule` + `IEditorService`；`Initialize` 设 `SetRenderScope("Editor")` + `SetDockspaceEnabled(true)` + 声明式三菜单（`File/View/Help`→`Editor.File.Exit` / `Editor.View.ToggleViewport` / `Editor.View.ResetCamera` / `Editor.Help.About`）+ `SetViewportRenderMode(true, {640,360})`；`Tick` 排干 `__MainMenu__` 的 `MenuAction` 并驱动全部面板；**面板是借来的裸指针**，`UnregisterPanel` 先 `OnDetach` 再摘除 |
| `Plugins/Editor/EditorViewport/`（无 `Public/`） | 视图 `"Editor.Viewport"`（`scope="Editor"`, `bNoPadding=true`, 640x420）；排干 `ViewportResized`（`W/H >= 64`）→ `SetViewportRenderMode(true, {W,H})`；**独立输入游标** `ReadInputFrames`：右键拖拽轨道旋转（yaw/pitch，pitch ±85°）+ `W/A/S/D/Q/E` 平移（眼点与 `FCameraComponent::Target` 同移，`LookAt` 始终有效）；组件树 = 一行状态文本（分辨率 / FeatureLevel / 眼点）+ `Image(GetViewportColorTexture(Adv.Slot), bFillAvailable=true)` |
| `Plugins/Editor/EditorInspector/`（无 `Public/`） | 视图 `"Editor.Inspector"`；`World->Query().WithAll<FTransformComponent>().ForEach(...)` 同步列举实体；`CollapsingHeader("Scene Entities")` 内 `SpawnCube`/`SpawnSphere`/`DeleteSelected` + `Selectable` 行（节点 id `Entity.<idx>` → `SetSelectedEntity`）；`CollapsingHeader("Selected Inspector")` 内 `DragFloat3` Pos/Rot/Scale、`Checkbox` Visible、`ColorEdit4` BaseColor、`DragFloat3` AngVel，事件即时写回组件。**结构增删发生在 `TickPanel`（帧边界），符合 ECS 契约** |
| `Plugins/Editor/EditorConsole/`（无 `Public/`） | 视图 `"Editor.Console"`；`ILog::CopyRecentEntries(LastSequence)` 轮询进 256 条环形缓冲（溢出丢最旧）；`All / Warn+ / Error+ / Clear` 四按钮 + 按级别着色（`ColoredText`）+ `InputText("CVarCmd")`：`TextSubmitted` 解析 `<name>`（打印现值+描述）或 `<name> <value>`（按 `ECVarType` 调 `SetInt/SetFloat/SetBool/SetString` 并打日志；数字用 `std::from_chars`，locale 无关） |
| `Plugins/Editor/EditorPlugins/`（无 `Public/`） | 视图 `"Editor.Plugins"`；`Platform->DrainDroppedFiles` 按扩展名分发（`.png/.jpg/.jpeg/.bmp`→`LoadTextureAsync`，`.obj`→`LoadMeshAsync`）；`CollapsingHeader("Plugins (Hot-Plug)")` 列出 `ListInstalled()`，**白名单 5 个叶子模块**（`MeshFeature`/`UIFeature`/`EditorConsole`/`EditorInspector`/`EditorViewport`）给 `Reload`/`Unload`，其余只显示 protected 计数；`CollapsingHeader("Assets")` 列 `ListAssets()`（状态/尺寸/MeshId）+ Ready 纹理 48×48 `Image` + `ApplyToSelected`（写 `FMeshRenderComponent::AlbedoTexture`） |

**④ 接入（构建图 + 验证宿主）**

| 文件 | 变更 |
|---|---|
| `Plugins/CMakeLists.txt` | 末尾 `add_subdirectory(Editor)`（只为让 `EditorCore.Interfaces` 在面板的 `PRIVATE_DEPS` 引用前存在；不影响运行期安装顺序） |
| `CMakeLists.txt`（根） | `MAHO_BUILD_SAMPLES` 块内 `add_subdirectory(Samples/EditorDemo)`（该目录自己 `if(NOT MAHO_TARGET_TYPE STREQUAL "Editor") return()`，所以 Runtime 预设连目录都不会展开） |
| `Samples/EditorDemo/CMakeLists.txt` | 仅 editor 预设生成；`add_dependencies(... 5 个 Editor*)` 只为构建顺序；`target_link_libraries` 只链 `MahoRuntime` + 纯接口目标（含 `EditorCore.Interfaces`，**绝不 link Editor*.lib**） |
| `Samples/EditorDemo/Private/Main.cpp` | 18 插件乱序 `InstallBatch`（+`UI`）；断言 18 装齐 / `features=2` / `cachedPipelines=3`；建相机+地面+24 立方体+`FSpinSystem`；`Editor->Initialize(Runtime.GetModules())` 后断言 `panels=4` / `uiViews=4` / `IsViewportRenderMode()` / 视口默认 640x360 / `GetViewportColorTexture(0)` 有效 / `GetRenderScope()=="Editor"` / dockspace 开；帧循环 `Editor->Tick` → `World.BuildFrame` → `Render->BuildFrame` → `Wait`；帧 10 卸 `EditorConsole`（断言 `panels=3`、`uiViews=3`）、帧 12 重装（`panels=4`、`uiViews=4`）；帧 20/21/22 用**合成的 `MenuAction`** 走完「关视口→断言关→开视口→断言尺寸不变」；`--test-resize` 校验场景靶跟随 swapchain 而视口靶保持面板尺寸；收尾断言 `Editor->Shutdown()` 后面板 0 / 视口模式关 / UI 视图 0，再 `Asset` → `Render` → `RHI` → `Runtime` |

### 11.3 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --preset runtime ; cmake --preset editor
cmake --build build\runtime --config Debug    --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\runtime --config Release  --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\runtime --config Shipping --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\editor  --config Debug    --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\editor  --config Release  --clean-first   # exit 0, errors=0, warnings=0
```

- 逐单元原文：`build/step33_runtime-{debug,release,shipping}.log` + `build/step33_editor-{debug,release}.log`；
  汇总 `build/step33_matrix_summary.txt`（每行 `exit / errors / warnings`）。
- 计数口径同时用两条正则（`: warning [A-Z]+\d+` 与任意大小写不敏感的 `warning`）实测 **0 命中**，
  即 MSBuild 层也没有 warning（`/W4 /wd4324 /permissive- /Zc:preprocessor /utf-8`）。
- **全部 5 单元都用 `--clean-first`**：本仓库的生成工程不跟踪头文件依赖（AGENTS「Toolchain Traps」），
  本轮改了 `IRender.h`，不做全清就可能出现「改了没生效、旧 obj 还在链」的假象。

**`TYPE Editor` 的构建期隔离（原始日志）** —— `build/step33_runtime_configure.log`：

```
-- [Maho] Skipping Editor-only plugin: EditorCore
-- [Maho] Skipping Editor-only plugin: EditorViewport
-- [Maho] Skipping Editor-only plugin: EditorInspector
-- [Maho] Skipping Editor-only plugin: EditorConsole
-- [Maho] Skipping Editor-only plugin: EditorPlugins
```

**输出目录实测**：

| 目录 | `Editor*.dll` | 其余 |
|---|---|---|
| `build/runtime/bin/{Debug,Release,Shipping}` | **0 个**（三个档全查） | `MahoScene3DDemo.exe` / `Render.dll` / `UIFeature.dll` 等 13 插件照旧 |
| `build/editor/bin/Debug` | **5 个**：`EditorCore` 1 028 608 B / `EditorViewport` 1 029 120 B / `EditorInspector` 1 071 104 B / `EditorConsole` 1 065 472 B / `EditorPlugins` 1 058 816 B | 另含 `MahoEditorDemo.exe` |
| `build/editor/bin/Release` | **5 个**：241 152 / 244 736 / 252 928 / 259 584 / 258 048 B | 另含 `MahoEditorDemo.exe` |

### 11.4 测试矩阵实测（全部 `failures=0`、`validationErrors=0`、`validationWarnings=0`）

| 可执行 | runtime D | runtime R | runtime S | editor D | editor R |
|---|---|---|---|---|---|
| `MahoSandbox.exe` | 168 / 0 | 168 / 0 | 167 / 0 | 168 / 0 | 168 / 0 |
| `MahoScene3DDemo.exe` Desktop（`--test-hotreload --test-resize`，headless） | 99 / 0 | 99 / 0 | 98 / 0 | 99 / 0 | 99 / 0 |
| `MahoScene3DDemo.exe` Mobile（同上） | 99 / 0 | 99 / 0 | 98 / 0 | 99 / 0 | 99 / 0 |
| `MahoScene3DDemo.exe` Desktop（**窗口模式**） | 107 / 0 | — | — | 107 / 0 | — |
| `MahoScene3DDemo.exe` Mobile（**窗口模式**） | — | — | — | 107 / 0 | — |
| `MahoRHIDemo.exe`（`--test-resize --frames=30`） | 46 / 0 | 46 / 0 | 45 / 0 | 46 / 0 | 46 / 0 |
| `MahoWindowDemo.exe`（`--headless --frames=10`） | 26 / 0 | 26 / 0 | 26 / 0 | 26 / 0 | 26 / 0 |
| **`MahoEditorDemo.exe` Desktop**（headless，`--test-hotreload --test-resize`） | —（该预设无此目标） | — | — | **62 / 0** | **62 / 0** |
| **`MahoEditorDemo.exe` Mobile**（headless） | — | — | — | **62 / 0** | **62 / 0** |
| **`MahoEditorDemo.exe` Desktop/Mobile**（**窗口模式**） | — | — | — | **69 / 0** / 69 / 0 | **69 / 0** |

- **Game 模式向后兼容的证据是「数字一模一样」**：Step 3.2 的 headless 口径就是
  `Sandbox 168 / Scene3D 99 / Shipping 98`，本轮逐单元格相同；窗口模式 107 也一致。
- `EditorDemo` 的全部 14 次运行（editor D/R × desktop/mobile × headless/窗口）都输出
  `panels=4 features=2 validationErrors=0 validationWarnings=0 reloads=2
  viewportSeparateFrames=29 primitives=25`：30 帧里 29 帧处于「独立视口」，
  唯一例外是菜单 toggle 把它关掉的那一帧（正是被断言的那一帧）。
- 逐条输出：`build/step33_tests.txt`（脚本 `build/run_step33_tests.ps1`）。

**真实绘制的一手证据**（不只是「没报错」）：

```
[Render]     separate 3D viewport target engaged (640x360, 3 ring slots)
[EditorCore] editor initialized: 4 panels, viewport 640x360, separate=yes
[UIFeature]  first UI frame flattened: 5410 vertices / 8259 indices / 11 draw commands (1600x900)
[EditorViewport] viewport resized -> 640x384 (render mode separate)
[Render]     flat RDG frame: passes=6 transientTextures=1 transientCreated=2
[Render]     separate 3D viewport target disabled (640x384)   <- 菜单 toggle（帧 20）
[EditorCore] menu: separate 3D viewport -> off
[Render]     separate 3D viewport target engaged (640x384, 3 ring slots)
[EditorCore] menu: separate 3D viewport -> on
```

即：一帧真的产出了 11 条 draw command、面板从 640x360 自适应到 640x384、
`ViewportColor` 在 3 个 ring slot 上各有一对、菜单 toggle 之后**尺寸被原样恢复**，
全程 Vulkan Validation 全开 **0 Error / 0 Warning**。

### 11.5 PE 导入表实测（`dumpbin /DEPENDENTS`，5 个 × 2 档，`violations=0`）

```
editor/Debug    EditorCore.dll      -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorViewport.dll  -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorInspector.dll -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorConsole.dll   -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorPlugins.dll   -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Release  EditorCore.dll      -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
editor/Release  EditorViewport.dll  -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
editor/Release  EditorInspector.dll -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
editor/Release  EditorConsole.dll   -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
editor/Release  EditorPlugins.dll   -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
```

- **零 `UI.dll` / `Render.dll` / `World.dll` / `Asset.dll` / `Platform.dll` / `Log.dll` /
  `Config.dll` / `RHI.dll` / `SceneMirror.dll` / `UIFeature.dll`，零 `vulkan-1.dll`，
  零互相导入（`EditorConsole.dll` 的导入表里没有 `EditorCore.dll`）**。
- 5 个 DLL 都通过 `EditorCore.Interfaces` 这个**只带 include 路径的 INTERFACE 目标**编译，
  运行期一律 `Maho::GetEditorService()` / `GetRenderService()` / `GetUIService()` 匿名取服务。
- 完整表格：`build/step33_dumpbin.txt`。

### 11.6 静态边界核查（`Plugins/Editor/` 全目录，12 个文件）

| 模式 | 命中 |
|---|---|
| `imgui`（大小写不敏感） | **0** |
| `ImGui::` | **0** |
| `<imgui.h>` | **0** |
| `Delegate` | **0** |
| `\bKind\b` | **0** |

- 5 个插件**没有任何 imgui include 路径**（`Plugins/GameEngine/UIFeature/CMakeLists.txt` 里那唯一一处
  `target_include_directories(... ThirdParty/imgui)` 不受影响），所以「不小心画一笔」在编译期就不可能。
- 交互一律 `FUIEvent`：`Clicked` / `Selected` / `Vec3Changed` / `ColorChanged` / `BoolChanged` /
  `TextSubmitted` / `ViewportResized` / `MenuAction`，没有一个是回调对象。
- 类别字段全部用 `Type`（`EUIWidgetType` / `EAssetType` / `ECVarType` / `EUIOwnership`），零 `Kind`。

### 11.7 本轮踩到的坑（一手经验，给下一个窗口）

1. **「UI pass 采样自己正在写的图」就是反馈环，而它藏在一个看似无害的 fallback 里。**
   第一版 `GetViewportColorTexture` 在视口未开启时退回 `SceneColor`（"反正有个合法句柄"），
   于是菜单把视口关掉的那一帧，`EditorViewport` 的 `Image` 让 UI pass **既写又读 `SceneColor`** ——
   正是本步要消灭的东西。正解有两条且都要：**(a)** 未开启时返回**无效句柄**；
   **(b)** 面板只在句柄有效时才声明 `Image`（否则显示一行提示文本）。
2. **两对靶不能塞进同一个 clear pass。** `SceneColor` 是窗口尺寸、`ViewportColor` 是面板尺寸，
   而一个 `FRHIRenderingInfo` 只有一个 `RenderArea`；硬塞会让其中一对靶的 clear 落在错误的区域上
   （表现为被裁掉的一条或直接 Validation 报 area 越界）。拆成
   `Render.SceneClearPass` + `Render.ViewportClearPass` 两个 pass，它们写不同资源，账本让它们并行。
3. **持久槽语义必须固定，不能「按需占位」。** 把 `KRDGPersistentSlots` 从 2 改成「开启时才 4」，
   会让瞬态从 2 或 4 起跳：同一帧里先后 `AddPass` 的两个 feature 可能对同一个 index 有不同理解，
   而 `Generation` 只能挡跨帧别名，挡不住帧内语义漂移。固定 4 个槽、瞬态恒从 4 起，是唯一安全的做法。
4. **面板热插拔的崩溃点是「注册表里的裸指针」，不是 DLL 卸载本身。** `IEditorService` 只借
   `IEditorPanel*`；面板插件必须在自己的 `IModule::Shutdown` 里 `UnregisterPanel(&Panel)`，
   否则 `Uninstall("EditorConsole")` 之后编辑器下一次 `Tick` 就是 0xC0000005（而不是一条断言失败）。
   `MahoEditorDemo` 的帧 10/12 就是这条断言的守门人。
5. **`features` 的顺序不是优先级，是安装顺序。** 「UI 盖在 3D 上」和「UI 采样 ViewportColor 而不采样
   SceneColor」都依赖 `MeshFeature` 在 `UIFeature` 之前 `SetupPasses`（屏障从 `TrackedState` 串行推导）。
   18 插件乱序 `InstallBatch` 仍然成立，因为 Kahn 排序把 `MeshFeature` 排在 `UIFeature` 之前；
   但**手写一个「先装 UIFeature 再装 MeshFeature」的宿主**会让这一帧少一条屏障 —— 记住依赖方向。
6. **`--clean-first` 不是洁癖。** 改 `IRender.h` 之后如果不全清，`MahoScene3DDemo.exe` 会继续链上一轮
   的 `Render.dll` 消费者 obj，现象是「Render 明明改了、画面和 check 数一点没变」。本轮 5 个单元全清。
7. **窗口模式的 RHI demo 一定要带 `--frames`。** `MahoRHIDemo.exe --test-resize` 在无 `--frames` 时是
   交互式循环（不会自己退出），第一次跑测试矩阵就卡在这里 7 分钟；补 `--frames=30` 后 46 checks 正常。
8. **本机工具坑（诚实记录）：批量改注释不要用 PowerShell 写文件。**
   `Set-Content` 把 UTF-8 的 em dash 打成 `0x3F`（编译器报 **C4828 当前源字符集中无效**），
   而 `@(@('a','b'))` 在 PowerShell 里会被**展平成一维数组**，于是「按两元素数组替换」退化成
   「按首字符替换」（`ZERO`→`EERO`、`frozen`→`froeen`、`Vec3Value.Z`→`Vec3Value.E`）。
   教训：**改源码一律用 edit/write 工具**，脚本只做只读核查（grep / dumpbin / 计数）。
9. **`FUIBuilder` 的 `FUINode&` 只活到下一次 `Add*`。** 嵌套子树必须当场写完
   （`Maho::FUIBuilder Section(Node.Children)` 用一个局部分组），否则 vector 扩容会留下悬垂引用。
10. **`std::from_chars` 继续是对的**：`<name> <value>` 的数值解析与 `.obj` 一样不触发 C4996，
    也不受 C locale 影响（否则 `r.VSync` 这类整型命令在某些区域设置下会解析失败）。

### 11.8 已知边界（明确不做的事）

- **没有独立的 Editor 可执行宿主**：本轮的真机验证宿主是 `Samples/EditorDemo`，它**只在 `editor`
  预设生成**（Runtime 预设连目标都不存在）。这不是遗漏，正是 `TYPE Editor` 的定义。
- 编辑器面板**没有 Undo/Redo、没有序列化、没有射线拾取**（`EditorViewport` 只有轨道旋转 + 平移，
  缩放入口留给后续；`EditorPlugins` 的拖拽只按扩展名分派，不解析落点坐标）。
- `EditorConsole` 的命令语法是 `<name>` / `<name> <value>`：**没有引号与转义**，string 型 CVar 取
  第一个空格之后的整段（因此能带空格，但不能带引号）。
- `EditorPlugins` 的热插拔白名单是**硬编码的 5 个叶子模块**；白名单外的一律只显示为 protected
  （`EditorCore`、设备、世界与 translator 都不能从面板里卸掉 —— 卸载调用者等于即时 UB）。
- `EditorCore` 的模块 `Dependencies` 里写死了 `UIFeature`：没有 translator 时编辑器能 `Initialize`
  成功（会打一条 warn），但什么也不会显示。这条与计划书一致，是有意的强依赖。
- **与计划书的一处有意偏差**：计划书写「`SceneClearPass` 同时清理 `SceneColor` 与
  `ViewportColor/ViewportDepth`」；实际拆成两个 pass（见坑 #2）。语义不变：两对靶都在任何 feature
  pass 之前被清空。
- **另一处偏差（计划书未明确的契约）**：`IRenderService::GetViewportColorTexture` 在视口未开启时返回
  **无效句柄**而非 `SceneColor`（见坑 #1）；调用方必须先问 `IsViewportRenderMode()`。
- `EditorDemo` 的 `--test-menu` 只能用**合成事件**验证：自动化点不了真鼠标，所以断言覆盖的是
  「菜单项 id → `EditorCore` 处理 → `SetViewportRenderMode` → 尺寸恢复」这条链路，
  而不是 ImGui 菜单栏的点击命中。

---

## 十二、Step 3.4 交付报告（2026-12-01 本机实测 · **M3 终极收官**）

> 执行规范：`docs/M3_STEP3_4_FINAL_PLAN.md`。**`Engine/Core/` 与 `Engine/Runtime/` 零改动**
> （实测：`Get-ChildItem Engine -Recurse -File | Where LastWriteTime -ge 本轮开始` → **0 个文件**，
> 38 个文件全部原样）。

### 12.1 一句话结论

Step 3.3 的最小原型 `Samples/EditorDemo/` 已被**正式编辑器应用 `MahoEditorApp.exe`** 取代
（`Samples/EditorApp/`，仅 `MAHO_TARGET_TYPE == Editor` 生成），并把 M3 的验证从「能跑起来」推进到
「**能玩、能测、能查**」：独立 `Config/EditorApp.ini`、18 插件乱序安装、**60 个彩色旋转 Cube/Sphere +
棋盘格地面 + 首物体即初始选中**；`--test-assets`（真 PNG/OBJ 异步加载并真的参与绘制后清理）、
`--test-panels`（Console 的 `r.VSync 0` CVar 命令 + Inspector 的 `SpawnCube` 实体 +1）、
`--test-hotreload`（`MeshFeature` + `EditorConsole` **双热插拔**）、`--test-resize`（最小化保留离屏靶→
恢复跟随 swapchain，独立 Viewport 靶不受污染）、`--dump-trace`（Chrome Trace JSON 里 8 个节点**全命中**）
五条自动化链路全部落地。全 5 矩阵 **0 Error / 0 Warning**，`build/runtime/bin` 三个档位
**0 个 `*Editor*` 文件**，`dumpbin /DEPENDENTS` 实测 `MahoEditorApp.exe` + 5 个 `Editor*.dll`
**零跨插件 `.lib` 导入**；**45 次真机运行全部 0 Failures / 0 Validation Error / 0 Validation Warning**，
既有 `MahoSandbox` / `MahoScene3DDemo` / `MahoWindowDemo` / `MahoRHIDemo` 的 check 数与 Step 3.3
**逐条一致**（Game 模式 100% 向后兼容）。

### 12.2 变更清单（逐文件）

| 文件 | 变更 |
|---|---|
| `Samples/EditorApp/CMakeLists.txt` | **新建**（2 010 B）。`if(NOT MAHO_TARGET_TYPE STREQUAL "Editor") return()` → Runtime 预设连目标都不存在；`add_executable(MahoEditorApp Private/Main.cpp)`；`add_dependencies` 只用于保证 18 个插件 DLL 先落地；`target_link_libraries` 只链 `MahoRuntime` + `Paths/Name/Config/Log/Platform/SceneMirror/World/RHI/Render/Asset/UI/EditorCore.Interfaces` + `Math` + `Components`（**绝不 link 任何一个插件 `.lib`**）；POST_BUILD 把 `Config/EditorApp.ini` 拷到 exe 旁边 |
| `Samples/EditorApp/Config/EditorApp.ini` | **新建**（364 B）。`[ConsoleVariables] r.FramesInFlight=3` / `r.VSync=1`；`[Window] Title=Maho Editor` / `Width=1280` / `Height=720`（**只有这四个键**，不与 `Config/DefaultEngine.ini` 共享） |
| `Samples/EditorApp/Private/Main.cpp` | **新建**（1 271 行 / 55 639 B）。完整实现见 §12.2.1 |
| `CMakeLists.txt`（根） | `add_subdirectory(Samples/EditorDemo)` → `add_subdirectory(Samples/EditorApp)`（注释同步改写：Runtime 预设因此**永远不会**产出 `*Editor*.exe` / `Editor*.dll`） |
| `Samples/EditorDemo/`（整个目录） | **删除**（`CMakeLists.txt` + `Private/Main.cpp`），不留任何重复目标；同时手工清掉 `build/editor/bin/{Debug,Release}` 里上一轮遗留的 `MahoEditorDemo.exe/.pdb`（见 §12.9 坑 #1） |

#### 12.2.1 `MahoEditorApp` 的行为契约（`Private/Main.cpp`）

| 区段 | 内容 |
|---|---|
| 安装 | 18 个匿名插件**乱序** `InstallBatch`：`{EditorPlugins, EditorConsole, EditorInspector, EditorViewport, EditorCore, UIFeature, UI, MeshFeature, Asset, Render, RHI, SceneMirror, World, Platform, Log, Config, Name, Paths}`；`bEnableShadowCopy = true`（Editor DLL 不锁文件，热插拔才可能）；断言 `InstalledCount() == 18` + `EditorCore` + 4 个面板 DLL |
| 配置 | 先 `IPaths::GetExecutableDir()/Config/EditorApp.ini` → `IConfig::LoadFile`，再取 `[Window] Title/Width/Height`（缺文件则用 `"Maho Editor"` / 1280×720 兜底）；`--headless` 只改 `FWindowDesc::bHeadless` |
| 场景 | 1 主相机 `(0,7,16) -> (0,0,0)`（`FovY 55°`，注册给 `Editor->SetCameraEntity`）；1 `Plane` 地面（`y=-1`，`Scale 30×1×30`，贴 `Asset->CreateCheckerTexture("EditorChecker", 128, 128, 16)`）；**60** 个物体（6 行 × 10 列，`(Index%3==0) ? Sphere : Cube`，`MakeRainbowColor(Index*6.1°)`，**偶数号贴棋盘格**）；`FSpinSystem` 以 `Motion.Integrate` 名字 `ScheduleParallel` 旋转全部物体；`Editor->Initialize` 之后 `SetSelectedEntity(第 1 个物体)` —— 打开即可在右侧 Inspector 直接拖拽 |
| `--test-assets` | 在 `<exe>/Saved/EditorAppTest/` 写**真 PNG**（stored-deflate + CRC32 + Adler32）与**真 OBJ**（方底金字塔，含 1 个四边形底面），`LoadTextureAsync` / `LoadMeshAsync`（`AssetIO` 线程解码）→ 帧 2 断言槽位存活且 `GetAssetCount()==3` → 帧 6 `WaitForAllLoads()` 后断言两者 `Ready`、纹理句柄有效、`MeshId > 2`、棋盘格未被污染 → **帧边界**建实体（该 OBJ 的 `MeshId` + 该 PNG 的 `AlbedoTexture`）→ 下一帧从 `ISceneMirror` 快照确认它以真句柄进入渲染 → 退出时删除两个临时文件并断言已删除 |
| `--test-panels` | 帧 20 向 `"Editor.Console"` 推 `TextSubmitted` / `NodeId="CVarCmd"` / `"r.VSync 0"`；帧 21 断言 `r.VSync == 0` 并推 `"r.VSync 1"`；帧 23 断言已恢复 1。帧 24 记下 `GetEntityCount()` 并向 `"Editor.Inspector"` 推 `Clicked` / `"SpawnCube"`；帧 25 断言**实体数恰好 +1** 且新实体成为共享选中 |
| `--test-hotreload` | 帧 10 卸 `MeshFeature`（`features 2→1`）；帧 12 卸 `EditorConsole`（`panels 4→3`、`uiViews 4→3`）；帧 15 装回 `MeshFeature`（`features→2`）；帧 17 装回 `EditorConsole`（`panels→4`、`uiViews→4`）。**先卸 Mesh 再卸 Console、先装 Mesh 再装 Console**：`UIFeature` 的 UI pass 依赖 `MeshFeature` 先写 `ViewportColor`，注册顺序就是屏障顺序 |
| `--test-resize` | 帧 32 `Resize(0,0)`（断言 0×0 extent）；帧 33 断言离屏靶仍 >0（最小化继续画）；帧 35 `Resize(1280,720)`；帧 37 断言 `Render->GetRenderExtent() == RHI->GetSwapchainExtent()`，且 `GetViewportExtent()` 仍是**面板尺寸**（与场景宽度不同，独立靶零污染）。`--headless` 下整体跳过（无 surface） |
| `--dump-trace` | 帧循环前 `GetTaskTrace().SetEnabled(true)`；循环后（**任何 teardown 之前**）关流并 `WriteChromeTraceFile`，再把文件读回逐节点断言（§12.5 的 8 个名字） |
| 收尾 | `Tasks->Wait()` → 快照计数器 → `Editor->Shutdown()`（断言面板 0 / 视口模式关 / UI 视图 0）→ `Asset->Shutdown()`（断言槽位 0 且棋盘格句柄失效）→ `Render->Shutdown()` → `RHI->WaitIdle()` + `ShutdownDevice()` → 断言 validation 0/0 → `Runtime.Shutdown()` → 断言 `InstalledCount()==0` 且 `GetEditorService/GetRenderService/GetWorld/GetUIService/GetAssetService` 全 `nullptr` |
| 输入 | `ESC` 退出；轨道旋转 / `WASD/QE` 由 `EditorViewport` 面板自己消费（独立输入游标，不抢主循环游标） |

### 12.3 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --preset runtime
cmake --build build\runtime --config Debug    --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\runtime --config Release  --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\runtime --config Shipping --clean-first   # exit 0, errors=0, warnings=0
cmake --preset editor
cmake --build build\editor  --config Debug    --clean-first   # exit 0, errors=0, warnings=0
cmake --build build\editor  --config Release  --clean-first   # exit 0, errors=0, warnings=0
```

- 逐单元原文：`build/step34_runtime-{debug,release,shipping}.log` +
  `build/step34_editor-{debug,release}.log`（5 个单元**全部 `--clean-first`**：本仓库生成工程不跟踪
  头文件依赖，见 AGENTS「Toolchain Traps」）；runtime 的 configure 原文在
  `build/step34_runtime_configure.log`。
- 计数口径：`: error ` / 任意大小写 `warning` → **全部 0 命中**（MSVC `/W4 /wd4324 /permissive- /
  Zc:preprocessor /utf-8`）。
- **`TYPE Editor` 的构建期隔离**（`build/step34_runtime_configure.log` 原文）：

  ```
  -- [Maho] Skipping Editor-only plugin: EditorCore
  -- [Maho] Skipping Editor-only plugin: EditorViewport
  -- [Maho] Skipping Editor-only plugin: EditorInspector
  -- [Maho] Skipping Editor-only plugin: EditorConsole
  -- [Maho] Skipping Editor-only plugin: EditorPlugins
  ```

- **输出目录实测**：

  | 目录 | `*Editor*` 文件 | 其余 |
  |---|---|---|
  | `build/runtime/bin/Debug`（40 个文件） | **0** | `MahoScene3DDemo.exe` / `MahoSandbox.exe` / `MahoWindowDemo.exe` / `MahoRHIDemo.exe` + 13 插件 DLL |
  | `build/runtime/bin/Release`（20 个） | **0** | 同上 |
  | `build/runtime/bin/Shipping`（20 个） | **0** | 同上 |
  | `build/editor/bin/Debug` | **6**：`MahoEditorApp.exe` 931 328 B + `EditorCore.dll` 1 028 608 / `EditorViewport.dll` 1 029 120 / `EditorInspector.dll` 1 071 104 / `EditorConsole.dll` 1 065 472 / `EditorPlugins.dll` 1 058 816 | 另有 `MahoScene3DDemo.exe` / `MahoSandbox.exe` / `MahoWindowDemo.exe` / `MahoRHIDemo.exe` |
  | `build/editor/bin/Release` | **6**：`MahoEditorApp.exe` 132 096 B + 5 个 DLL（241 152 / 244 736 / 252 928 / 259 584 / 258 048 B） | 同上 |

### 12.4 测试矩阵实测（**45 次运行**，全部 `failures=0` / `validationErrors=0` / `validationWarnings=0`）

| 可执行 | runtime D | runtime R | runtime S | editor D | editor R |
|---|---|---|---|---|---|
| **`MahoEditorApp.exe` Desktop headless**（全开 5 个开关） | —（该预设无此目标） | — | — | **119 / 0** | **119 / 0** |
| **`MahoEditorApp.exe` Mobile headless**（同上） | — | — | — | **119 / 0** | **119 / 0** |
| **`MahoEditorApp.exe` Desktop 窗口**（同上） | — | — | — | **127 / 0** | **127 / 0** |
| **`MahoEditorApp.exe` Mobile 窗口**（同上） | — | — | — | **127 / 0** | **127 / 0** |
| `MahoSandbox.exe` | 168 / 0 | 168 / 0 | 167 / 0 | 168 / 0 | 168 / 0 |
| `MahoScene3DDemo.exe` Desktop headless（`--test-hotreload --test-resize`） | 99 / 0 | 99 / 0 | 98 / 0 | 99 / 0 | 99 / 0 |
| `MahoScene3DDemo.exe` Mobile headless（同上） | 99 / 0 | 99 / 0 | 98 / 0 | 99 / 0 | 99 / 0 |
| `MahoScene3DDemo.exe` Desktop 窗口（`--dump-trace`） | 119 / 0 | — | — | — | — |
| `MahoScene3DDemo.exe` Mobile 窗口 | — | — | — | 107 / 0 | — |
| `MahoWindowDemo.exe`（`--cli-only` / `--headless --frames=10`） | 20/0 · 26/0 | 20/0 · 26/0 | 20/0 · 26/0 | 20/0 · 26/0 | 20/0 · 26/0 |
| `MahoRHIDemo.exe`（`--test-resize --frames=30`）Desktop / Mobile | 45/0 · 45/0 | 45/0 · 45/0 | 44/0 · 44/0 | 45/0 · 45/0 | 45/0 · 45/0 |

- 8 次 `MahoEditorApp` 运行**逐字一致**地输出：
  `panels=4 features=2 validationErrors=0 validationWarnings=0 reloads=4
  viewportSeparateFrames=39 primitives=61 traceEvents=394`
  （40 帧里 39 帧处于「独立视口」——唯一例外是被菜单 toggle 关掉的那一帧，正是被断言的那一帧；
  `primitives=61` = 60 物体 + 棋盘格地面）。
- check 数口径：headless 119 vs 窗口 127（窗口多出最小化/恢复、extent 不变量等 8 条）；
  去掉 `--dump-trace` 时 106（少 13 条 trace 内容断言）。Shipping 的 167/98/44 仍是
  `MAHO_DO_CHECK == 0` 把 `validationWarnings` 那条编译掉的既有行为。
- **Game 模式向后兼容的证据是「数字一模一样」**：Sandbox 168/168/167/168/168、
  Scene3D headless 99/99/98/99/99、窗口 107 —— 与 Step 3.3 逐单元格相同。
- 逐条输出：`build/step34_tests.txt`（45 行，每行 `label / exit / fail / 汇总行`），
  每此运行的完整 stdout 在 `build/step34_logs/<label>.log`。

**真实绘制的一手证据**（`build/step34_logs/EditorApp_Debug_window_desktop.log`）：

```
[Render]     PSO cache miss -> created pipeline 'UIFeature.ImGui' (cached=1)
[Render]     PSO cache miss -> created pipeline 'MeshFeature.Lambert' (cached=2)
[Render]     PSO cache miss -> created pipeline 'MeshFeature.LambertTransparent' (cached=3)
[Render]     separate 3D viewport target engaged (640x360, 3 ring slots)
[UIFeature]  first UI frame flattened: 5738 vertices / 8751 indices / 13 draw commands (1280x720)
[EditorViewport] viewport resized -> 640x384 (render mode separate)
[Render]     flat RDG frame: passes=6 transientTextures=1 transientCreated=2 transientReused=0
[Asset]      pumped 2 completed load(s)
[Editor.Console] r.VSync <- 0 (now 0)
[EditorInspector] spawned entity 63 (mesh 0)
[EditorCore] menu: separate 3D viewport -> off      <- 菜单 toggle（帧 26）
[Render]     separate 3D viewport target engaged (640x384, 3 ring slots)
[EditorCore] menu: separate 3D viewport -> on
```

即：一帧真的产出 **13 条 draw command**、视口从 640×360 自适应到 640×384、异步资产真的被
`PumpCompletedLoads` 收上来、Console 命令真的改了 CVar、Inspector 真的在帧边界建了实体 ——
全程 Vulkan Validation 全开 **0 Error / 0 Warning**。

### 12.5 Chrome Trace 实测（8 个节点全命中）

8 份 trace（editor D/R × desktop/mobile × headless/窗口）**全部**含下表 8 个节点，
体积 38 193 – 38 456 B，`RecordedEventCount() == 394`：

| 节点名 | 命中次数 | 说明 |
|---|---|---|
| `Motion.Integrate` | 40 | 编辑器自己的 `FSpinSystem`（Fluent Query 并行积分） |
| `SceneMirror.PublishSnapshot` | 40 | PostSimulation 发布快照 |
| `Render.SceneClearPass` | 40 | 场景靶清屏 |
| `Render.ViewportClearPass` | **39** | 独立视口靶清屏；菜单关掉视口的那 1 帧没有 |
| `MeshFeature.DrawMeshes` | **35** | 帧 10–14 被 `--test-hotreload` 卸掉 |
| `UIFeature.DrawUI` | 40 | 声明式 UI 的 RHI 回放 |
| `Render.PresentPass` | 40 | 末次 `ColorAttachment -> TransferSrc` |
| `Render.SubmitFrame` | 40 | RHI 提交 |

> 两个「少了几次」的数字**正是热插拔与菜单开关的证据**，不是缺陷：卸载期间没有 span 才说明
> `Uninstall` 真的把 feature 摘掉了。

### 12.6 PE 导入表实测（`dumpbin /DEPENDENTS`，`MahoEditorApp.exe` + 5 个 `Editor*.dll` × 2 档，`violations=0`）

```
editor/Debug    MahoEditorApp.exe   -> MahoRuntime.dll, MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorCore.dll      -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorViewport.dll  -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorInspector.dll -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorConsole.dll   -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Debug    EditorPlugins.dll   -> MahoCore.dll, MSVCP140D, VCRUNTIME140D, VCRUNTIME140_1D, ucrtbased, KERNEL32
editor/Release  MahoEditorApp.exe   -> MahoRuntime.dll, MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
editor/Release  Editor*.dll (5 个)  -> MahoCore.dll, MSVCP140, VCRUNTIME140, VCRUNTIME140_1, api-ms-win-crt-*, KERNEL32
```

- `MahoEditorApp.exe`：只有 `MahoRuntime.dll` + `MahoCore.dll` + CRT/KERNEL32 —— **零业务插件导入**
  （`UI` / `Render` / `World` / `Asset` / `EditorCore` 等 13 个 DLL 一个都不在表里）。
- 5 个 `Editor*.dll`：**零 `UI.dll` / `Render.dll` / `World.dll` / `Asset.dll` / `Platform.dll` /
  `Log.dll` / `Config.dll` / `Name.dll` / `Paths.dll` / `RHI.dll` / `SceneMirror.dll` /
  `UIFeature.dll` / `vulkan-1.dll`，零互相导入**（`EditorConsole.dll` 的表里没有 `EditorCore.dll`）。
  它们全部只编 `EditorCore.Interfaces` 这个**只带 include 路径的 INTERFACE 目标**，
  运行期一律 `Maho::GetEditorService()` / `GetRenderService()` / `GetUIService()` 匿名取服务。
- 完整表格：`build/step34_dumpbin.txt`。

### 12.7 静态边界核查

| 范围 | 模式 | 命中 |
|---|---|---|
| `Samples/EditorApp/`（3 个文件） | `imgui`（大小写不敏感） | **0** |
| 同上 | `ImGui::` / `<imgui.h>` / `Delegate` / `\bKind\b` / `EditorDemo` | **0** / **0** / **0** / **0** / **0** |
| `Plugins/Editor/`（12 个文件，未改动） | 同上五项 | **0** |

- 新样例**一行 GUI 库调用都没有**：面板树全部经 `UI/IUI.h` 的 `FUIBuilder` 声明，交互全部走
  `FUIEvent`（`Clicked` / `TextSubmitted` / `MenuAction` / `ViewportResized` / …），
  唯一的翻译边界仍然是 `UIFeature.dll`。
- 类别字段一律 `Type`（`EUIWidgetType` / `EAssetType` / `ECVarType` / `ECEventType` / `ECVarFlags`），
  零 `Kind`。

### 12.8 醒来即用命令（复制粘贴即可）

```powershell
cd Maho

# ── 1. 构建（Editor 应用只存在于 editor 预设；runtime 预设连目标都不生成）────────────────
cmake --preset editor
cmake --build --preset editor-debug          # 或 cmake --build build\editor --config Release

# ── 2. 交互试玩：真窗口 1280x720，18 插件乱序安装，60 物体 + 棋盘格地面 + 首物体已选中 ──
.\build\editor\bin\Debug\MahoEditorApp.exe
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop   # Vulkan 1.3
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=mobile    # Vulkan 1.1
#   鼠标左键=选中/操作面板控件 · 右键拖拽=轨道旋转 · W/A/S/D/Q/E=平移 · ESC=退出
#   VSync 不走按键：在 Console 面板里敲 `r.VSync 0` / `r.VSync 1`（与 `--test-panels` 同一条链路）
#   Console 面板里直接敲 `r.VSync 0` / `r.VSync 1`（CVar 命令闭环）
#   Inspector 面板：Spawn Cube / Spawn Sphere / Delete Selected，拖 Pos/Rot/Scale 即时生效

# ── 3. 无头全链路回归（5 个开关一起开，CI 友好）──────────────────────────────────────
.\build\editor\bin\Debug\MahoEditorApp.exe --headless --feature-level=desktop --frames=40 `
    --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\trace.json

# ── 4. 全 5 矩阵（0 Error / 0 Warning）────────────────────────────────────────────────
cmake --preset runtime
cmake --build build\runtime --config Debug    --clean-first
cmake --build build\runtime --config Release  --clean-first
cmake --build build\runtime --config Shipping --clean-first
cmake --build build\editor  --config Debug    --clean-first
cmake --build build\editor  --config Release  --clean-first

# ── 5. 游戏侧回归（与编辑器零耦合）────────────────────────────────────────────────────
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --headless --feature-level=desktop --frames=30 `
    --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoSandbox.exe
```

### 12.9 本轮踩到的坑（一手经验，给下一个窗口）

1. **`--clean-first` 不会删除「已被删掉的目标」的输出文件。** 删掉 `Samples/EditorDemo` 后重新
   configure/build，`build/editor/bin/{Debug,Release}` 里仍留着上一轮的 `MahoEditorDemo.exe/.pdb`——
   MSBuild 只清理当前解决方案里还存在的 target。所以「零陈旧产物」必须**自己按名字再扫一遍**并手工删除，
   否则 `--dump-trace` 之类的验收会误以为旧宿主还在。
2. **每个自动化开关的帧号必须互不重叠。** 本轮 `--test-hotreload` 用 10/12/15/17，
   `--test-panels` 用 20–25，`--test-menu` 用 26–28，`--test-resize` 用 32–37：
   五个开关可以**同时开**跑一轮。若共用帧号，`Resize(0,0)` 的那一帧恰好也会是「面板断言」的一帧，
   失败信息会指向完全无关的模块。
3. **`Render.ViewportClearPass` 只在独立视口开启时存在**，而菜单 toggle 必然关掉它 1 帧，
   所以 40 帧的 trace 里它是 **39** 次。断言写「必须命中 ≥1 次」而不是「必须 40 次」，
   否则这条断言会随菜单测试的帧号漂移而假失败。
4. **`MeshFeature.DrawMeshes` 在热插拔窗口期是 0**（帧 10–14），因此它是 35/40。
   这反而是「卸载真的生效」的证据；把它当「必须满帧」来断言就自相矛盾了。
5. **`Asset->Initialize()` 必须在 `CreateCheckerTexture` 之前**，而 `Asset->Shutdown()` 必须在
   `Render->Shutdown()` 之前（纹理归 Asset 拥有，渲染器只借用句柄）。顺序写反的表现不是崩溃，
   而是 `vmaDestroyAllocator` 最后一行断言「还有存活分配」却指不出是谁。
6. **初始选中实体要在 `Editor->Initialize` 之后设置。** 面板是在 `Initialize` 里 `OnAttach` 的，
   `EditorInspector` 每帧从共享上下文读 selection；在 `Initialize` 之前设也没错，但断言
   `GetSelectedEntity()` 往返的时机必须在面板全部挂载之后才有意义。
7. **窗口模式的自动化运行一定要带 `--frames`。** `MahoEditorApp.exe --test-panels` 不带 `--frames`
   就是交互式循环（不会自己退出），CI 会一直挂着——这与 Step 3.3 的 `MahoRHIDemo` 是同一个坑。
8. **编辑器的交互测试仍然只能是「合成事件」。** `PushEvent` → 面板 `DrainEvents` → 写 CVar / 建实体，
   这条链路是真的；但「鼠标点在按钮的哪个像素上」不可能在无头环境里断言。文档里不要把它写成
   「点击测试通过」。

### 12.10 已知边界（明确不做的事）

- **没有 Undo/Redo、没有场景序列化、没有射线拾取**（与 Step 3.3 相同；`EditorViewport` 只有轨道旋转
  与平移，缩放入口留给后续）。
- **`MahoEditorApp` 不是自研 GUI 宿主**：面板树仍然是 `UI.dll` 的声明式节点，唯一翻译边界仍是
  `UIFeature.dll`。编辑器不持有 `ImGuiContext`，也不 include 任何 GUI 头（§12.7 实测 0 命中）。
- **`--test-menu` / `--test-panels` 断言的是「事件 → 处理 → 状态变化」**，不是 ImGui 的命中测试。
- **`--test-assets` 的临时文件写在 `<exe>/Saved/EditorAppTest/`**（与 Step 3.1 同因：`%TEMP%` 可能是
  8.3 短路径或只读），退出时删除文件但保留空目录；重跑会覆盖同名文件。
- **`EditorConsole` 的命令语法仍是 `<name>` / `<name> <value>`**：没有引号与转义，string 型 CVar 取
  第一个空格之后的整段。
- **与计划书的两处无害偏差**：(a) 计划书只要求 `--test-panels` 验证两个面板闭环，实现里额外保留了
  Step 3.3 的 `--test-menu`（默认开，可用 `--test-menu 0` 关闭）与 `--objects=N` 两个开关；
  (b) 编辑器自己的旋转系统把任务名写成 **`Motion.Integrate`**（而不是 `EditorApp.Spin.Update`），
  这是**故意的**：计划书要求 trace 里必须命中 `Motion.Integrate`，而这正是编辑器这一帧的 ECS 节点。

---

## 13. M3 编辑器架构修复：Game RT / Editor RT 分离 + 固定主 DockSpace + IO 接管（2026-12-01）

> 执行文档：`docs/M3_EDITOR_LAYOUT_IO_FIX_PLAN.md`。三个用户可见缺陷一次性修掉：
> ① Game 画面与 Editor 面板叠在一起；② `Viewport` 可被拖出、根本没有主 DockSpace；
> ③ 未加载 / 已加载 Editor 时 ImGui IO 的接管权没有区分。

### 13.1 一句话架构

> **注意（最终架构已前进一格）**：本节描述的是 Step 3.3 修复当时的「两块 RT」形态；自**第十四节**
> 起，Game UI 不再直接画进 `ViewportColor` / `SceneColor`，而是先合成到独立的 `GameCompositeColor`。
> 下面保留历史记录，读的时候把「画进 `ViewportColor`」理解成「采样 `ViewportColor`、写
> `GameCompositeColor`」，把「画进 `SceneColor`」理解成「采样 `GameCompositeColor`、写 `SceneColor`」。

**两个 ImGui 上下文，两块渲染目标，一条输入流的所有权。**
`UIFeature.dll` 里同时存在 `GameContext`（永远存在）与 `EditorContext`：
未装编辑器时只有前者在跑，它直接吃 `IPlatform` 的原始输入、把 Game UI 画进 `SceneColor`（与修复前的
Runtime 路径**逐字节等价**）；装上编辑器后 `EditorContext` 接管原始输入，`GameContext` 只吃编辑器
重映射转发来的 `FUIForwardedGameInput` 并把 Game UI 画进**独立的 `ViewportColor`**，
随后 `EditorContext` 把「主菜单 + 固定主 DockSpace + 中心锁死的 `Viewport` + 其余面板」画进
被清成编辑器暗黑底色的 `SceneColor`。卸载编辑器时 IO 权原样交还 Render。

### 13.2 改动清单（10 个文件）

| 文件 | 改动 |
|---|---|
| `Plugins/GameEngine/UI/Public/UI/IUI.h` | 新增 `EUIDockZoneType`（`None/CenterLocked/Left/Right/Bottom`）、`EUIInputOwnerType`（`Render/Editor`）、`FUIForwardedGameInput`；`FUIViewDesc` 加 `DockZone` / `bNoMove` / `bNoCollapse` / `bLockDocked`；`FUIEvent` 加 `PosX` / `PosY` / `bHovered`；`IUIFeatureService` 加 `SetEditorHostEnabled` / `IsEditorHostEnabled` / `GetInputOwner` / `ForwardGameInputFromEditor` / `SetViewportScreenRect` / `GetViewportScreenRect`。**仍然零 `<imgui.h>`、零 ImGui 类型、零 `Delegate`** |
| `Plugins/GameEngine/Render/Public/Render/IRender.h` | `IRenderService::SetSceneClearColor` / `GetSceneClearColor` + `KDefaultSceneClearColor{0.08,0.10,0.14,1}` |
| `Plugins/GameEngine/Render/Private/RenderModule.cpp` | `Render.SceneClearPass` 的清屏色改为成员 `SceneClearColor`（在 setup 线程按帧采样进闭包）；`Render.ViewportClearPass` **仍固定** `KSceneClearColor`（3D 画布不受影响） |
| `Plugins/GameEngine/UIFeature/Private/UIRenderer.h/.cpp` | `Initialize(..., GameContext, EditorContext)`：**每个上下文各上传一份字体图集**（`UIFeature.FontAtlas.Game` / `.Editor`，绝不共享 UV 布局）；ring slot 由 `K` 扩成 `K × 2` 条独立动态几何流（`KUIStreamGame` / `KUIStreamEditor`），两个 Pass 同帧上传互不覆盖 |
| `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp` | 双上下文 + 双 Pass + `DockBuilder` 布局 + IO 接管/转发（详见 13.3） |
| `Plugins/Editor/EditorCore/Private/EditorCoreModule.cpp` | `Initialize`：`SetEditorHostEnabled(true)` + `SetSceneClearColor({0.055,0.055,0.063,1})`；`Shutdown`：`SetEditorHostEnabled(false)` + 恢复 `KDefaultSceneClearColor` |
| `Plugins/Editor/EditorViewport/Private/EditorViewportModule.cpp` | `DockZone = CenterLocked` + `bNoMove/bNoCollapse/bLockDocked`；删除面板顶部状态条（3D 画面真正贴边）；相机**仅在 Viewport 矩形内**响应；每帧把光标重映射进 Game RT 并 `ForwardGameInputFromEditor` |
| `Plugins/Editor/EditorInspector/Private/...`、`EditorConsole`、`EditorPlugins` | 分别声明 `DockZone = Right / Bottom / Left` |
| `Samples/EditorApp/Private/Main.cpp` | 注册 `"Game.Hud"`（scope `Game`, `bOverlay`）验证 Game UI 落在 `ViewportColor`；新增 IO 接管/交还、清屏色、双 Pass trace、Viewport 屏幕矩形断言 |
| `Samples/Scene3DDemo/Private/Main.cpp` | 断言「没有编辑器时 `GetInputOwner() == Render`、`IsEditorHostEnabled() == false`、没有 Viewport 矩形」 |

### 13.3 `UIFeatureModule.cpp` 的帧结构（提交线程，顺序即事实）

```
SetupPasses(RDG, Adv)
├─ bEditorHost = IsEditorHostEnabled()；（IO 交接的那一帧先 prime 两个原始游标，绝不重放历史）
├─ bSeparate = RDG.IsViewportSeparate()；bGameIntoViewport = bEditorHost && bSeparate
├─ FrameDeltaTime = ComputeDeltaTime()        // 一帧只算一次，两个上下文看同一个 tick
├─ if (bGameIntoViewport)
│    Packet = BuildFrame(GameToViewport, ViewportExtent)
│    AddPass("UIFeature.DrawGameUI")  → WriteTexture(ViewportColor, ColorAttachment)
│                                     → Renderer.Draw(..., ViewportColor, KUIStreamGame)
├─ Packet = BuildFrame(bEditorHost ? Editor : GameOnly, Extent)
└─ AddPass("UIFeature.DrawUI")        → WriteTexture(SceneColor, ColorAttachment)
                                      → if (bSeparate) ReadTexture(ViewportColor, ShaderRead)
                                      → Renderer.Draw(..., SceneColor, KUIStreamEditor|Game)
```

- **Pass 名字故意保持不变**：`UIFeature.DrawUI` 是既有 trace / 既有断言看的那一个，编辑器模式只是在它
  前面多一个 `UIFeature.DrawGameUI`。`ReadTexture(ViewportColor)` 就是 `DrawGameUI` 之后那道
  `ColorAttachment → ShaderRead` 屏障的唯一来源——没有任何 feature 手写 `TransitionTexture`。
- **编辑器上下文**：`BuildMainMenuBar()` → `BuildEditorDockSpace()`（`DockBuilderRemoveNode/AddNode/
  SetNodeSize` → 右 0.26 / 下 0.26 / 左 0.22 三刀 → 中心节点 `LocalFlags |= CentralNode | NoUndocking |
  NoCloseButton` → `DockBuilderFinish` → `DockSpace(..., NoWindowMenuButton)`，**一次性**）→ 翻译
  `"Editor"` 作用域全部 view。
- **中心锁死**：`CenterLocked` 的 view 每帧 `SetNextWindowDockID(DockNodeCenter, ImGuiCond_Always)` +
  `SetNextWindowClass(&{DockNodeFlagsOverrideSet = NoUndocking | NoCloseButton})` + `NoMove` +
  `NoCollapse`，标题带 `###` 稳定 id（`Viewport###Editor.Viewport`）。
- **侧面板**：`SetNextWindowDockID(Left|Right|Bottom, ImGuiCond_FirstUseEver)`，用户仍可把它们在
  Viewport 四周自由重排。
- **`bFillAvailable` 的 Image 每次布局后发 `ViewportResized`**（`PosX/PosY/Width/Height/bHovered`，
  仅在矩形或悬停变化时发），同时把矩形直接写进 `IUIFeatureService` 的只读查询（0 帧延迟路径）。

### 13.4 三个必须记住的坑（本轮实测换来）

1. **`SetNextWindowPos` 会 `PosUndock`。** 首版把 `SetNextWindowPos(ImGuiCond_FirstUseEver)` 和
   `SetNextWindowDockID(..., ImGuiCond_FirstUseEver)` 并列写，结果侧面板**永远 Dock 不上**：
   `BeginDocked` 先看到 `HasPos && PosUndock` → `DockContextProcessUndockWindow` 把刚设的 DockId 抹成 0。
   症状极隐蔽——`Viewport` 因为用 `Always` 每帧重钉所以看起来正常，只有侧面板浮着。修法：**要被 Dock
   的窗口不声明位置**（几何由 dock node 给），只有 `!bDocksIntoNode` 时才 `SetNextWindowPos/Size`。
2. **空 dock node 是不可见的，可见兄弟会吃掉全部空间。** `DockNodeUpdateVisibleFlag` 里
   `is_visible = IsCentralNode() || Windows.Size > 0 || 子节点可见`，所以 `DockBuilder` 切出来的左/右/
   下三个空节点在首个 `DockNodeUpdate` 时被当作不可见，中心节点先铺满整窗（150x150 下测得 150x127），
   等面板真正 Dock 进去才收敛到 51x85。**首帧的矩形不可信，别用它去断言布局。**
3. **`MahoEditorApp` 的 `--frames` 一定要带。** 不带就是交互式循环——本轮一次「脚本报 10 分钟超时」的真
   实原因是 PowerShell 函数参数取名 `$args`（自动变量）导致**传给 exe 的参数全空**，进程根本没拿到
   `--frames`，于是窗口一直开着。参数名不要叫 `$args`。

### 13.5 实测结果（全部本机，0 Failures / 0 Validation Error / 0 Validation Warning）

| 构建 | 运行 | checks | failures | validation E/W |
|---|---|---|---|---|
| editor/Debug | `MahoEditorApp` Desktop Win32 40f（5 开关 + trace） | 148 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Mobile Win32 40f（5 开关 + trace） | 148 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Mobile Headless 40f（5 开关 + trace） | 140 | **0** | 0 / 0 |
| editor/Release | `MahoEditorApp` Desktop Win32 30f | 148 | **0** | 0 / 0 |
| editor/Release | `MahoEditorApp` Mobile Headless 30f | 126 | **0** | 0 / 0 |
| editor/Release | `MahoEditorApp` Desktop Headless 120f（长跑） | 126 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Desktop Win32 40f，**临时改成 1280x720** | 148 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Desktop 40f / Mobile 40f / Mobile headless 40f | 95 / 95 / 82 | **0** | 0 / 0 |
| runtime/Release | `MahoScene3DDemo` Desktop 30f | 95 | **0** | 0 / 0 |
| runtime/Shipping | `MahoScene3DDemo` Desktop 20f | 82 | **0** | 0 / 0 |
| runtime D / R / S | `MahoSandbox` | 168 / 168 / 167 | **0** | — |

- **双 Pass 的真实几何（不只是「没报错」）**：

  ```
  [UIFeature] first UI frame flattened (UIFeature.DrawGameUI, 640x360): 324 vertices / 498 indices / 2 draw commands
  [UIFeature] editor main dockspace built at 150x150: centre=0x00000006 left=0x00000005 right=0x00000002 bottom=0x00000004 (centre locked)
  [UIFeature] first UI frame flattened (UIFeature.DrawUI, 150x150): 60 vertices / 90 indices / 4 draw commands
  [EditorCore] UI scope 'Editor', ... input owner 'Editor'
  [EditorViewport] viewport resized -> 51x62 (render mode separate) / fixed viewport sampling 64x64
  ```
  324 顶点的 `DrawGameUI` 就是 `"Game.Hud"` 那个 overlay（画进 `ViewportColor`），60 顶点的 `DrawUI`
  是编辑器外框（画进编辑器暗黑的 `SceneColor`）。
- **IO 所有权往返**（`MahoEditorApp` 断言，非日志推断）：编辑器启动前 `Render` → `Editor->Initialize`
  之后 `Editor` → `Editor->Shutdown` 之后**回到 `Render`**；清屏色同样往返
  （`{0.055,0.055,0.063}` ↔ `{0.08,0.10,0.14}`）。
- **Game 模式零回归的最硬证据**：`MahoScene3DDemo` 的 trace 里 **只有** `UIFeature.DrawUI`，
  **没有** `UIFeature.DrawGameUI`；checks 数（95/95/82）与修复前逐个相同。
- **5 个矩阵单元格 0 Error / 0 Warning**：`build/m3fix_editor_{debug,release}.log`、
  `build/m3fix_runtime_{debug,release,shipping}.log`（grep `warning` 命中数 = 0）。
- **PE 导入表**（`dumpbin /DEPENDENTS`，editor/Debug 与 Release）：`UIFeature.dll` / `UI.dll` /
  `EditorCore.dll` / `EditorViewport.dll` / `EditorInspector.dll` / `EditorConsole.dll` /
  `EditorPlugins.dll` → 只有 `MahoCore.dll` + CRT + `KERNEL32.dll`；`MahoEditorApp.exe` →
  `MahoRuntime.dll` + `MahoCore.dll` + CRT + `KERNEL32.dll`。**零跨插件 `.lib` 导入**。
- **静态红线**：`Plugins/Editor/` 与 `Plugins/GameEngine/UI/Public/` 里 `<imgui.h>` 0 处、`ImGui::` 0 处、
  `\b[Kk]ind\b` 0 处；`Engine/Core/` 与 `Engine/Runtime/` 的文件时间戳仍是 2026-11-30（**零改动**）。

### 13.6 已知边界（本轮的取舍）

- **`150x150` 下中心视口只有 51x85**：DockBuilder 的比例切分在小窗里被 ImGui 的
  `WindowMinSize*2` 均分策略主导，两侧面板各吃到 ~41/50 px。功能全绿（0 assert / 0 validation），
  只是画面很小；把窗口开到 1280x720 就是正常的编辑器布局。
- **视口 RT 有 64 px 地板**：`Render::SetViewportRenderMode` 一直把 extent 夹在 `[64, 8192]`，
  所以 51 px 宽的面板拿到的是 64 px 的目标（图像被缩放进面板）。`EditorViewport` 的
  「折叠阈值」因此从 64 降到 32：它只该拒绝**折叠**的面板，不该拒绝**小**面板。
- **`UIFeature.DrawGameUI` 只在独立视口开启时才存在**：用户用菜单把 `Toggle 3D Viewport` 关掉后，
  Game UI 不做「画进 SceneColor 再被编辑器 UI 采样」的傻事（那正是要消灭的读写回环），
  而是这一帧只有 `UIFeature.DrawUI`——Viewport 面板此时显示一行占位文字。
- **键盘只转发「悬停时」的部分**：`FUIForwardedGameInput` 按计划只带鼠标 + 滚轮 + 悬停位，
  键盘事件由 Game 上下文按自己的游标读取、且仅在 `bViewportHovered` 时投递；在 Inspector/Console 里
  打字绝不会漏进游戏 UI。
- **转发坐标是 1 帧前的矩形**：`GetViewportScreenRect` 的矩形是翻译器在**本帧绘制时**写的，
  而 `Editor->Tick` 在 `Render->BuildFrame` 之前，所以重映射用的是上一帧的矩形。这就是老 Maho
  `ExampleEditor::EditorInput` 的同一契约（它也是读上一帧 `ReportViewportRect` 的发布值）。
---

## 14. 三层独立 RT 合成管线（对齐老 Maho `UIFeature` + `ExampleEditor`，2026-12-01 本机实测）

> 执行文档：`docs/M3_THREE_RT_PIPELINE_PLAN.md`。
> 目标：**任何一层画面都画在自己的 RT 上**，Game UI 用 `AddImage` 采样 3D RT、Editor 用 Viewport 面板的
> `UI::Image` 采样 Game 合成 RT —— 3D 与 UI 永不共享同一张 RT，也永不「边采样边写」。

### 14.1 一句话结论

`Render.dll` 的 RDG 从 **4 个持久槽扩到 5 个**（新增槽 4 `GameCompositeColor`），
`UIFeature.dll` 从「两个上下文各画一块 RT」升级为**三级合成**：
`Scene3DColor`（纯 3D）→ `GameCompositeColor`（Game UI 采样 3D 后合成）→
`SceneColor`/`EditorCompositeColor`（Editor 采样 Game 合成 RT 后合成）→ `Render.PresentPass`；
present 源改为**每帧动态解析**（默认 = 纯 3D RT），所以热卸载 `UIFeature.dll` 自动回退成「直接呈现 3D 画面」，
**绝不黑屏**。全 5 矩阵 0 Error / 0 Warning，**12 次真机实测** 0 Failures / 0 Validation Error / 0 Warning。

### 14.2 三层 RT 与 5 个持久槽

| 槽 | 名字 | 尺寸 | Usage | 谁写 | 谁读 |
|---|---|---|---|---|---|
| 0 | `SceneColor` = **`EditorCompositeColor`** | 窗口 | `ColorAttachment \| Sampled \| TransferSrc` | `Render.SceneClearPass`、`UIFeature.DrawUI`（编辑器） | `Render.PresentPass`（编辑器）、UI 采样（Game 模式） |
| 1 | `SceneDepth` | 窗口 | `DepthStencilAttachment` | `Render.SceneClearPass`、`MeshFeature` | — |
| 2 | `ViewportColor` = **`Scene3DColor`** | 面板（编辑器）/ 别名槽 0（Game） | `ColorAttachment \| Sampled \| TransferSrc` | `Render.ViewportClearPass`、`MeshFeature` | `UIFeature.DrawGameUI`、`UIFeature.DrawUI`（Game 模式） |
| 3 | `ViewportDepth` = **`Scene3DDepth`** | 面板 | `DepthStencilAttachment` | `Render.ViewportClearPass`、`MeshFeature` | — |
| 4 | **`GameCompositeColor`** | 3D 靶同尺寸（Game=窗口，Editor=面板） | `ColorAttachment \| Sampled \| TransferSrc` | `UIFeature.DrawUI`（Game）/ `UIFeature.DrawGameUI`（Editor） | Editor 的 `Viewport` 面板 `UI::Image`、`Render.PresentPass`（Game） |

- **瞬态纹理从槽 5 开始**（`KRDGPersistentSlots = 5`），槽号永不复用于别的含义。
- `GameCompositeColor` 的尺寸**跟着它采样的那张 3D 图**走（`SyncGameCompositeTargets()`：
  `bViewportRenderMode ? ViewportExtent : RenderExtent`），窗口/面板一变就重建，
  释放走 RHI 的**两轮延迟销毁**，在飞的帧仍可安全采样旧图。

### 14.3 三种模式的 Pass 链（提交线程，顺序即事实）

```
GAME（无编辑器，如 MahoScene3DDemo）
  Render.SceneClearPass   → Write SceneColor+SceneDepth
  MeshFeature.DrawMeshes  → Write Scene3DColor(=SceneColor)+SceneDepth
  UIFeature.DrawUI        → Read Scene3DColor(ShaderRead) / Write GameCompositeColor(ColorAttachment)
                            Renderer.Draw(LoadOp::Clear 黑底) + 全屏 ##SceneBackground 采样 Scene3DColor + Game UI
                            RDG.SetPresentSource(GameCompositeColor)
  Render.PresentPass      → Read GetPresentSource()(TransferSrc) → SubmitFrameAndPresent(该 RHI 句柄)

EDITOR（MahoEditorApp）
  Render.SceneClearPass   → Write SceneColor+SceneDepth（编辑器暗黑底色）
  Render.ViewportClearPass→ Write Scene3DColor+Scene3DDepth
  MeshFeature.DrawMeshes  → Write Scene3DColor+Scene3DDepth
  UIFeature.DrawGameUI    → Read Scene3DColor(ShaderRead) / Write GameCompositeColor(ColorAttachment)
                            Renderer.Draw(LoadOp::Clear 黑底) + 全屏 ##SceneBackground(3D) + Game HUD
  UIFeature.DrawUI        → Read GameCompositeColor(ShaderRead) / Write SceneColor(ColorAttachment)
                            Renderer.Draw(LoadOp::Clear 老 Maho 深黑 {0.055,0.055,0.063,1})
                            + 主菜单 + 主 DockSpace + 中心 Viewport(UI::Image 采样 GameCompositeColor) + 面板
                            RDG.SetPresentSource(SceneColor)
  Render.PresentPass      → Read GetPresentSource()(TransferSrc) → SubmitFrameAndPresent(该 RHI 句柄)

热卸载 UIFeature 后（任何模式）
  BeginFrame 默认 PresentSource = GetViewportColor()（纯 3D RT）→ PresentPass 直接呈现 3D 画面，不黑屏
```

### 14.4 变更清单（9 个源文件 + 1 个文档）

| 文件 | 改动 |
|---|---|
| `Plugins/GameEngine/Render/Public/Render/IRender.h` | `IRDGBuilder` 新增 `GetGameCompositeColor()` / `SetPresentSource()` / `GetPresentSource()`；`IRenderService` 新增 `GetGameCompositeTexture(Slot)` / `GetScene3DColorTexture(Slot)`，并把 `GetViewportColorTexture` 的语义注释钉死为「独立 3D 靶，未开启时无效」 |
| `Plugins/GameEngine/Render/Private/RDGBuilder.h` | `KRDGPersistentSlots = 5`；`FRDGFrameTargets` 加 `GameCompositeColor/Desc/Extent`；`FRDGSlotState` 加 `GameCompositeExtent` / `PresentSource`；新增 `ResolveActiveTexture()` |
| `Plugins/GameEngine/Render/Private/RDGBuilder.cpp` | `BeginFrame` 绑槽 4、每帧 `PresentSource = GetViewportColor()`；`GetGameCompositeColor()`（未绑定时返回**无效句柄**而不是伪造 generation）；`SetPresentSource()` 解析失败即忽略（拒绝上一帧的过期句柄） |
| `Plugins/GameEngine/Render/Private/RenderModule.cpp` | `SceneColor` 加 `Sampled`、`ViewportColor` 加 `TransferSrc`、新增 `MakeGameCompositeColorDesc`（三 flag 齐）；`GameCompositeColors[]` + `Ensure/Sync/DestroyGameCompositeTargets()`（挂在 `Initialize` / `Shutdown` / `SetViewportRenderMode` / 每帧 `BuildFrame`）；`AddPresentPass` 改为**动态 present 源**；`GetScene3DColorTexture` 的别名规则与 RDG 完全一致（含「半绑定对回落」） |
| `Plugins/GameEngine/UIFeature/Private/UIRenderer.h/.cpp` | `Draw(..., ERHILoadOp LoadOp = Clear, FRHIClearColor ClearColor = 黑)`；**空 Packet + `LoadOp::Clear` 也执行 `BeginRendering(Clear)/EndRendering()`**（目标纹理必须处于已初始化内容）；几何守卫与清屏守卫彻底分离 |
| `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp` | 新增 `DrawSceneBackground()`（逐字对齐老 Maho `UIFeature.cpp:877-895`：全屏 `##SceneBackground` + `GetWindowDrawList()->AddImage(Scene3DColor)`，`NoInputs/NoDocking/NoBackground`，Begin 在最前所以永远在 Game UI 之下）；`BuildFrame(Mode, Extent, Scene3DTexture)`；`SetupPasses` 重写成「Game 一条链 / Editor 两条链」；两种编辑器子情形下 `DrawGameUI` 都产出合成靶 |
| `Plugins/Editor/EditorViewport/Private/EditorViewportModule.cpp` | `UI::Image` 优先取 `GetGameCompositeTexture(Adv.Slot)`，无效才回落 `GetViewportColorTexture(Adv.Slot)` |
| `Samples/EditorApp/Private/Main.cpp` | `"Game.Hud"` 从 420x260 大框改成**左上角 150x32 FPS 小条**（`DefaultPosX/Y = 8`，每帧重声明一行 `FPS %.1f`，ImGui 按 id+type 复用窗口）；新增 4 条三层 RT 断言（见 14.6） |
| `docs/M3_HANDOFF.md` | 本节 |
| （未改）`Samples/EditorApp/Config/EditorApp.ini` | **默认窗口仍是 150x150** |

### 14.5 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --build --preset runtime-debug      # 0 / 0   build/three_rt_runtime-debug.log
cmake --build --preset runtime-release    # 0 / 0   build/three_rt_runtime-release.log
cmake --build --preset runtime-shipping   # 0 / 0   build/three_rt_runtime-shipping.log
cmake --build --preset editor-debug       # 0 / 0   build/three_rt_editor-debug.log
cmake --build --preset editor-release     # 0 / 0   build/three_rt_editor-release.log
```

`MSVC /W4 /permissive- /Zc:preprocessor /utf-8`；每份日志 `grep ": error "` / `grep ": warning "` 命中数均为 **0**。

### 14.6 实测结果（本机 RTX 5070，Vulkan Validation 全开）

| 构建 | 运行 | checks | failures | validation E/W |
|---|---|---|---|---|
| editor/Debug | `MahoEditorApp` Desktop Win32 40f（5 开关 + **trace**） | 152 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Mobile Win32 40f（5 开关） | 138 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Desktop Headless 30f（额外） | 130 | **0** | 0 / 0 |
| editor/Release | `MahoEditorApp` Desktop Win32 30f（5 开关） | 138 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Desktop 30f（hotreload + resize + **trace**） | 122 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Mobile 30f（hotreload + resize） | 110 | **0** | 0 / 0 |
| runtime/Release | `MahoScene3DDemo` Desktop 30f（额外） | 110 | **0** | 0 / 0 |
| runtime/Shipping | `MahoScene3DDemo` Mobile 30f（hotreload + resize） | 109 | **0** | 0 / 0 |
| runtime/Shipping | `MahoScene3DDemo` Desktop 30f（额外） | 109 | **0** | 0 / 0 |
| runtime D / R / S | `MahoSandbox` | 168 / 168 / 167 | **0** | — |

`reloads=4` 说明两个热插拔循环都真的跑了：`MeshFeature` 10→15、`UIFeature` 12→17。
`MahoScene3DDemo` 的第 12~16 帧 `UIFeature.dll` 不在，`validationErrors=0` 且 `Render.PresentPass` 照常
（`PresentSource` 回落到 `Scene3DColor`）——**这就是「热卸载不黑屏」的实测证据**。

**新增的 4 条硬断言**（`Samples/EditorApp/Private/Main.cpp`，`Editor->Initialize` 之后）：

```text
the 3D target AND the game-composite target are both live for the editor to embed
the game-composite RT is NOT the 3D RT (two independent physical textures, never shared)
the game-composite RT is the output of the UI pass, never its own input
every ring slot owns its own composite target (one image per frame in flight)
```

### 14.7 Chrome Trace 证据（`--dump-trace`）

```powershell
# editor：三段合成全在
$j = Get-Content build\three_rt_editor_desk.json -Raw | ConvertFrom-Json
$j.traceEvents | ? { $_.ph -eq "X" } | group name | sort Count -Desc

UIFeature.DrawGameUI = 40     # 采样 Scene3DColor → 写 GameCompositeColor
UIFeature.DrawUI     = 40     # 采样 GameCompositeColor → 写 SceneColor
Render.SceneClearPass= 40
Render.ViewportClearPass = 39 # 菜单把独立视口关掉的那一帧不存在（Game 合成仍然产出）
MeshFeature.DrawMeshes   = 35
Render.PresentPass   = 40
Render.SubmitFrame   = 40

# game：只有一个合成 Pass，且 UIFeature 卸载的 5 帧里它正好消失
UIFeature.DrawUI = 25         # 30 帧 - 第 12~16 帧（UIFeature 被热卸载）
Render.PresentPass = 30       # PresentPass 每帧都在 → 回退呈现 3D，不是黑屏
```

UI 几何（日志，非推断）：

```text
[UIFeature] first UI frame flattened (UIFeature.DrawGameUI, 640x360): 36 vertices / 66 indices / 3 draw commands
[UIFeature] first UI frame flattened (UIFeature.DrawUI, 150x150): 60 vertices / 90 indices / 4 draw commands
```

`DrawGameUI` 的 3 条 draw command = 全屏 `##SceneBackground`（采样 3D 的四边形）+ FPS 小条（窗口底 + 文字）；
`DrawUI` 的 4 条 = 编辑器外框。两者画进的 RT 不同，采样源也不同。

**三层的句柄本身（`UIFeature` 一次性诊断日志，`index/generation`）**：

```text
# MahoEditorApp（编辑器：3D 在独立面板靶 = 槽 2）
[UIFeature] three-layer RT: scene3D=2/2 composite=4/2 sceneColor=0/2 separate3D=true

# MahoScene3DDemo（Game：3D 别名 SceneColor = 槽 0；帧 17 重装 UIFeature 后 generation 从 2 变 7）
[UIFeature] three-layer RT: scene3D=0/2 composite=4/2 sceneColor=0/2 separate3D=false
[UIFeature] three-layer RT: scene3D=0/7 composite=4/7 sceneColor=0/7 separate3D=false
```

编辑器那一行就是「3D 靶、Game 合成靶、Editor 合成靶是三张不同的图」的运行时证据（槽 2 / 槽 4 / 槽 0）；
Game 那两行说明 3D 靶在 Game 模式下**别名** `SceneColor`（槽 0），但合成靶永远是槽 4 ——
而且热重装后的新实例拿到的是**同一个槽布局、新的 generation**（2 → 7），正是「句柄带 generation」要防的别名。

### 14.8 PE 导入表 + 静态红线

- `dumpbin /DEPENDENTS`（runtime D/R/S + editor D/R 共 5 档 × 全部 exe/dll，落盘 `build/three_rt_dumpbin.txt`）：
  每个插件 DLL 的导入表只有 `MahoCore.dll` + CRT + `KERNEL32.dll`（`RHI.dll` 另有 `vulkan-1.dll`，
  `Asset.dll` 另有 `ole32.dll`，`Platform.dll` 另有 `USER32/SHELL32`）；`MahoEditorApp.exe` /
  `MahoScene3DDemo.exe` = `MahoRuntime.dll` + `MahoCore.dll` + CRT + `KERNEL32.dll`。
  **零跨插件 `.lib` 导入**。
- `Plugins/Editor/**` 与 `Plugins/GameEngine/UI/Public/**`：`<imgui.h>` **0** 处、`ImGui::` **0** 处、
  `Delegate`/`TMulticastEvent` **0** 处（`grep` 全目录）。ImGui 仍然只活在 `UIFeature.dll` 的 3 个 TU 里。
- **`Engine/Core/` 与 `Engine/Runtime/` 零改动**：本轮全部改动文件的 mtime 都落在本次会话
  （16:36–16:57），`Engine/` 下被触碰的文件数 = 0。
- `Samples/EditorApp/Config/EditorApp.ini` 仍是 `Width=150 / Height=150`。
- 命名一律 `Type`，本轮没有引入 `Kind` 语义。

### 14.9 醒来即用命令

```powershell
cd Maho
cmake --build --preset editor-debug ; cmake --build --preset editor-release
cmake --build --preset runtime-debug ; cmake --build --preset runtime-release ; cmake --build --preset runtime-shipping

.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=desktop --frames=40 --test-assets --test-panels --test-hotreload --test-resize --dump-trace=build\three_rt_editor_desk.json
.\build\editor\bin\Debug\MahoEditorApp.exe --feature-level=mobile  --frames=40 --test-assets --test-panels --test-hotreload --test-resize
.\build\editor\bin\Release\MahoEditorApp.exe --feature-level=desktop --frames=30 --test-assets --test-panels --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=desktop --frames=30 --test-hotreload --test-resize --dump-trace=build\three_rt_game_desk.json
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --feature-level=mobile  --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Shipping\MahoScene3DDemo.exe --feature-level=mobile --frames=30 --test-hotreload --test-resize
.\build\runtime\bin\Debug\MahoSandbox.exe
```

> 本轮生成的临时 trace（`build/three_rt_editor_desk.json` / `build/three_rt_game_desk.json`）已在验收后删除；
> 上面的命令可随时按需重新生成。`build/` 里保留的是本轮 5 份构建日志、12 份运行日志、
> `build/three_rt_dumpbin.txt`，以及**历史轮次**留下的 trace / 日志（第九~十三节的证据，未删除）。

### 14.10 本轮踩到的坑（一手经验）

1. **「新分配 / 刚重建的 RT 被采样」= `VUID-vkCmdDraw-None-09600`。**
   第一版严格按计划书「编辑器 Pass A 只在 `bViewportSeparate` 时跑」，结果用户用菜单把
   `Toggle 3D Viewport` 关掉的那一帧：`SetViewportRenderMode(false)` 把 `GameCompositeColor` 重建成窗口尺寸
   （全新 `VkImage`，layout = `UNDEFINED`），而这一帧没有 `DrawGameUI` 去写它，`EditorViewport` 却照样把
   新句柄塞进 `UI::Image` —— 采样时 layout 还是 `UNDEFINED`，Validation 立刻报
   `expects ... to be in layout VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL--instead, current layout is VK_IMAGE_LAYOUT_UNDEFINED`。
   **修法：编译期保证「谁读就必须本帧先被写」** —— 编辑器模式下 `DrawGameUI` 无条件产出合成靶
   （无独立视口时采样窗口尺寸的 `SceneColor`、合成靶也按窗口尺寸），shell Pass 也**无条件**声明
   `ReadTexture(GameCompositeColor, ShaderRead)`。这是对计划书 §3.2「Pass A 仅当 `bViewportSeparate`」的
   **必要偏离**（见 14.11），也是比「条件读」更稳的不变量。
2. **`LoadOp` 不能留在 `FUIRenderer::Draw` 里硬编码。** 旧代码是 `LoadOp::Load`（"3D 已经画在 UI 下面"），
   现在 UI 画的是自己独占的合成靶，`Load` 会残留上一帧脏像素；改成参数后**空 Packet 也必须 Clear**，
   否则「UI 一帧没声明任何控件」就留下未初始化的合成靶。
3. **`GetViewportColor()` 在 Game 模式会别名 `SceneColor`**，所以 `SceneColor` 的 Usage **必须含 `Sampled`**：
   漏掉的话 Game 模式第一次采样就是 `VUID` 里的 `VK_IMAGE_USAGE_SAMPLED_BIT` 缺失 / layout 错乱。
   同理 `ViewportColor` 必须含 `TransferSrc`（热卸载 UIFeature 时要被 present 直接 blit）。
4. **present 源不能写死 `SceneColors[Slot]`。** 热卸载 `UIFeature` 后没有人再写 `GameCompositeColor`，
   写死的 present 会把「上一帧的合成图」当本帧内容呈现（闪烁/脏帧）；改成每帧 `BeginFrame` 重置为纯 3D、
   由合成 Pass 显式 `SetPresentSource`，才是「卸载即回退」。
5. **`PresentPass` 的 setup lambda 里用到 `Builder`，捕获表必须带 `this`。**（本轮唯一一次编译错误：
   `error C3493: 无法隐式捕获"this"，因为尚未指定默认捕获模式`。）

### 14.11 已知边界（本轮的取舍）

- **编辑器模式下 `UIFeature.DrawGameUI` 无条件存在**（计划书写的是仅 `bViewportSeparate` 时）。
  理由见 14.10 #1：`EditorViewport` 只要 `GetGameCompositeTexture` 有效就会采样它，而合成靶在
  `SetViewportRenderMode(false)` 时会被重建；让「写」与「读」在同一帧无条件成对，是唯一不依赖时序的写法。
  副作用：菜单把独立 3D 视口关掉时，`Viewport` 面板显示的是**整窗尺寸**的 3D+Game UI 画面（被缩放进面板），
  而不是旧版那行占位文字 —— 观感更好，且没有任何 Validation 代价。
- **编辑器无独立视口的那一帧，`SceneColor` 先被 `DrawGameUI` 采样、再被 `DrawUI` 写**：这是一次
  read→write（WAR）跨 Pass 依赖，由宿主 ledger 按读写声明排序（`AccessLedger` 覆盖 read-read /
  read-write / write-read / write-write 四种组合）。40 帧 + 菜单往返 + resize 全程 0 Validation 即其证据。
- **present 回退时长宽比会变**：热卸载 `UIFeature` 时 `PresentSource` 回落到纯 3D 靶；编辑器模式下那是
  面板尺寸的 `ViewportColor`，被线性 blit 拉伸到整窗（`vkCmdBlitImage VK_FILTER_LINEAR`）。这是「不黑屏」
  的代价，且只在插件被卸载的那几帧出现。
- **`GameCompositeColor` 的尺寸跟随 3D 靶**：Game 模式 = 窗口尺寸，编辑器模式 = 面板尺寸（有 64 px 地板）。
  所以编辑器里 FPS 小条是画在**面板分辨率**上的，面板很小时字体也会跟着缩（与老 Maho 同一行为）。
- **`GetScene3DColorTexture()` 是本轮新增的 `IRenderService` 方法**（计划书没点名）：UI 翻译器必须在
  **setup 阶段**就把 texture id 写进 ImGui 帧，那时还没有任何 execute 上下文可以 `ResolveTexture`，
  而 `GetViewportColorTexture()` 在 Game 模式故意返回无效句柄。它的别名规则与 `IRDGBuilder::GetViewportColor()`
  逐字一致（含「半绑定对回落 `SceneColor`」），否则「采样的 id」与「声明的读」会指向两张不同的图。

## 15. 渲染阶段优先级（`ERenderFeatureStage`）——修掉「UI 先于 3D」的顺序 Bug（2026-12-01）

> 症状：Editor 与 Game 两种模式下，`UIFeature` 的合成 Pass 排在 `MeshFeature` 之前，于是 Game UI 采样到
> **尚未绘制的空白 3D RT**（只有 `Render.ViewportClearPass` 的清屏色），`Render.PresentPass` 在 3D 之前
> 就把 UI 画面送上了屏。**Vulkan Validation 全程 0 Error / 0 Warning** —— 这张图是合法写入的，只是内容为空。

### 15.1 根因（实测复现）

`InstallBatch` 是**乱序安装 + 拓扑排序**，拓扑只约束「谁依赖谁」，不约束「谁先画」。本机实测的注册顺序是：

```text
[Render] feature 'UIFeature' registered (stage=UI, features=1)
[Render] feature 'MeshFeature' registered (stage=Scene3D, features=2)
[Render] feature stages (registration order): UIFeature(UI), MeshFeature(Scene3D)
```

而 `RenderModule::BuildFrame` 原先**按 `Features` 的注册顺序**逐个调 `SetupPasses`，host 的
`FMemoryAccessLedger` 又是「**按声明到达的先后**决定写/读谁先」，所以第一帧的 Pass 链被推导成：

```text
Render.SceneClearPass -> Render.ViewportClearPass -> Render.TransientProbe
  -> UIFeature.DrawGameUI   (采样空的 ViewportColor!)
  -> UIFeature.DrawUI
  -> MeshFeature.DrawMeshes (最后才画 3D)
  -> Render.PresentPass
```

即：**模块安装顺序 / 热重装顺序泄漏进了每帧的渲染顺序**。这是设计上的漏项，不是某次运气不好。

### 15.2 修复（4 处，`Stage` 而非 `Kind`）

| 文件 | 改动 |
|---|---|
| `Plugins/GameEngine/Render/Public/Render/IRender.h` | 新增 `enum class ERenderFeatureStage : std::uint8_t { Scene3D = 0, PostProcess = 1, UI = 2 }`（对齐 `World` 的 `EWorldSystemPhase`；命名用 `Stage`，**不是 `Kind`**）；`IRenderFeature` 新增 `virtual ERenderFeatureStage GetStage() const noexcept`，**默认 `Scene3D`**（旧 feature 一行不改、行为不变）；`IRenderService::BuildFrame` 的注释写明阶段顺序契约 |
| `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp` | 覆写 `GetStage()` 返回 `Maho::ERenderFeatureStage::UI`（带注释：合成 Pass 永远最后） |
| `Plugins/GameEngine/Render/Private/RenderModule.cpp` | `KRenderStageOrder = {Scene3D, PostProcess, UI}`；`BuildFrame` 改为**三趟遍历**（每趟扫一遍 `Features`，只调当前阶段的 feature）——顺序**只**由 `GetStage()` 决定，与安装/热重装/重注册顺序彻底解耦；`RegisterFeature` / `Initialize` 打印每个 feature 的 stage；**第 1 帧打印完整 Pass 顺序** |
| `Plugins/GameEngine/Render/Private/RDGBuilder.h/.cpp` | `FRDGSlotState::PassNames[]` + `GetPassName(PassIndex)`：**纯观测**（永不参与排序），只为「一眼可核对」的那行日志 |

第 1 帧的日志现在本身就是证据（`build\*.log` 里可直接 grep）：

```text
[Render] frame 1 pass order: Render.SceneClearPass -> Render.ViewportClearPass -> Render.TransientProbe
                             -> MeshFeature.DrawMeshes -> UIFeature.DrawGameUI -> UIFeature.DrawUI
                             -> Render.PresentPass
```

同一个修复对热插拔也成立：`MeshFeature` 卸载再装回后（`features=` 从 2 → 1 → 2）它重新注册在
`UIFeature` **之后**，而 Pass 顺序不变 —— 因为顺序不再看注册表。

### 15.3 不可作弊的顺序硬断言（防回归）

只断言「8 个节点名字都在 JSON 里」是这个 Bug 抓不住的（名字全在，只是顺序反了）。所以两份 sample 的
`--dump-trace` 校验都升级为**解析 + 逐帧断言**：

- `ParseTraceSpans()`：把导出的 Chrome Trace 逐条解析成 `{name, ts}`（导出器字段顺序固定，线性扫描即可，
  不引入 JSON 依赖）；
- `AnalyzeFrameOrder(Spans, UiPassName)`：以 `Render.SceneClearPass` 为**帧边界**把 span 分组（宿主帧循环
  严格串行：上一帧的 submit 被 `Wait` 之后才 `BuildFrame` 下一帧），在**同一帧内**断言
  `MeshFeature.DrawMeshes.ts` **严格小于** UI Pass 的 `ts`；
- 缺帧不算违规而是不计入（热插拔的那几帧只有一个 Pass），但要求「至少一半的帧两个 Pass 都在」，
  避免分组为空导致断言空转。

Editor 断言两条链：`MeshFeature.DrawMeshes < UIFeature.DrawGameUI` 与 `< UIFeature.DrawUI`；
Game 断言一条：`< UIFeature.DrawUI`（Game 模式没有 GameComposite 那一段）。

**负向验证（证明断言不是空转）**：临时把 `KRenderStageOrder` 改成 `{UI, Scene3D, PostProcess}` 重新编译
`Render.dll` 再跑，立刻 3 条失败并 `exit 1`：

```text
[FAIL] HARD ORDER: MeshFeature.DrawMeshes starts strictly BEFORE UIFeature.DrawGameUI in every frame ...
[FAIL] HARD ORDER: MeshFeature.DrawMeshes starts strictly BEFORE UIFeature.DrawUI in every frame ...
[FAIL] every checked frame has a strictly positive 3D -> UI gap (never a simultaneous sample)
[EditorApp] ... validationErrors=0 validationWarnings=0 checks=103 failures=3
```

注意最后一行：**Validation 依然 0/0**。这就是为什么这条断言必须存在 —— 它守的是
「谁先画」，不是「API 用得对不对」。恢复顺序后同一命令 `failures=0`。

独立复核（不经过 sample 代码，直接读导出的 JSON 重算）：

```text
build\order_editor_desk.json  spans=434  framesChecked=35  violations=0   # 40 帧，5 帧 MeshFeature 被卸载
build\order_game_desk.json    spans=320  framesChecked=23  violations=0   # 30 帧，7 帧缺一个 Pass
```

### 15.4 交互体验修复（`Samples/EditorApp`、`Samples/Scene3DDemo`）

1. **`bTestMenu` 默认值 `true` → `false`**：菜单脚本会在第 24 帧**关掉独立 3D 视口**、第 24/26 帧**切主题**
   —— 这是回归时间线，不是交互启动该做的事。现在
   `bTestMenu = --test-menu || --test-panels || --test-hotreload`：显式点名才跑，或由别的自动化开关隐含带入。
   实测无参 `MahoEditorApp.exe --frames=30` 全程**没有** `separate 3D viewport target disabled` /
   第二次 `UI theme applied` 日志，`viewportSeparateFrames=30`（30 帧全程在岗），`failures=0`；
   对照 `--test-menu` 同一命令则出现 `disabled (64x64)` → `engaged (64x64)` 与两次主题重放。
2. **`EInputEventType::WindowResize` → `RHI->Resize(Event.X, Event.Y)`**：`WM_SIZE` 不会自动重建 swapchain，
   不转发的话用户把 150×150 拖大后画面永远停在旧 extent。两份 sample 的输入循环都加上了
   （`Scene3DDemo` 原本完全没有转发）：读 client area（`X`/`Y`，最小化时是 0x0 → 跳过），且**先比对
   `GetSwapchainExtent()`**，只有真的变了才 `Resize`，避免一次拖拽把 swapchain 重建几十次。
   之后 `Render` 侧照旧自己跟随：`SceneColor`/`SceneDepth`、`GameCompositeColor`、ImGui 的 display size
   （= render extent）全部在下一帧自适应，DockSpace 随之重排。

   **真机拖拽实测**（外部 `MoveWindow` 依次改成 700×500 → 900×640，`--frames=600` 运行中）：

   ```text
   [EditorViewport] viewport resized -> 684x438 (render mode separate)
   [EditorViewport] viewport resized -> 390x292 (render mode separate)
   [EditorViewport] viewport resized -> 590x432 (render mode separate)
   [EditorApp] ... frames=600 ... validationErrors=0 validationWarnings=0 checks=87 failures=0
   ```

   同长度、不拖拽的对照运行是 `checks=83 failures=0`：多出来的 **4 条**正是 `Main.cpp` 里那两条
   「resize 真的落地了」的**条件断言**（每次落地 +2：场景靶跟随新 swapchain extent + 独立 3D 视口
   仍在岗），它们只由真实 `WindowResize` 事件武装，无窗口拖拽的自动化运行一条都不加。
   日志里三条 `viewport resized` 是面板被测到新尺寸后回推的 `ViewportResized`（窗口→swapchain→靶→
   ImGui display size→DockSpace 的整条回路）。

### 15.5 全 5 矩阵构建（0 Error / 0 C++ Warning）

```powershell
cd Maho
cmake --build build\editor  --config Debug    # 0 / 0   build\fix_editor_debug.log
cmake --build build\editor  --config Release  # 0 / 0   build\fix_editor_release.log
cmake --build build\runtime --config Debug    # 0 / 0   build\fix_runtime_debug.log
cmake --build build\runtime --config Release  # 0 / 0   build\fix_runtime_release.log
cmake --build build\runtime --config Shipping # 0 / 0   build\fix_runtime_shipping.log
```

`IRender.h` 是跨插件头，按仓库已知的坑做了**逐个配置确认**：五份日志里
`UIFeatureModule.cpp` / `MeshFeatureModule.cpp` / `RenderModule.cpp` / `RDGBuilder.cpp` / 两份 `Main.cpp`
**都重新编译过**（否则 `UIFeature.dll` 的 vtable 会缺 `GetStage()` 这一槽——这正是「改头文件必须顺手
touch 调用方」那条红线）。

### 15.6 实测结果（本机 RTX 5070，Vulkan Validation 全开）

| 构建 | 运行 | checks | failures | validation E/W |
|---|---|---|---|---|
| editor/Debug | `MahoEditorApp` Desktop 40f（5 开关 + **trace**） | 158 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Mobile 40f（5 开关） | 138 | **0** | 0 / 0 |
| editor/Release | `MahoEditorApp` Desktop 30f（5 开关） | 138 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp --frames=30`（**无参交互**） | 83 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Desktop 30f（hotreload + resize + **trace**） | 127 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Mobile 30f（hotreload + resize） | 110 | **0** | 0 / 0 |
| runtime/Shipping | `MahoScene3DDemo` Mobile 30f（hotreload + resize） | 109 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp --frames=600`（**外部真实拖拽窗口**两次） | 87 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp --frames=600`（对照：不拖拽） | 83 | **0** | 0 / 0 |

原始输出留在 `build\fix_run_editor_dbg_desk.log` / `fix_run_editor_dbg_noargs.log` /
`fix_run_editor_dbg_mob.log` / `fix_run_editor_rel_desk.log` / `fix_run_s3d_dbg_desk.log` /
`fix_run_s3d_dbg_mob.log` / `fix_run_s3d_shp_mob.log` / `fix_run_editor_drag.log`；导出的 trace 是临时
文件，验收后已删除（重跑上面的命令即可再生）。

Game 模式的第 1 帧 Pass 链（`MahoScene3DDemo`，注意没有 `ViewportClearPass` / `DrawGameUI`）：

```text
[Render] frame 1 pass order: Render.SceneClearPass -> Render.TransientProbe
                             -> MeshFeature.DrawMeshes -> UIFeature.DrawUI -> Render.PresentPass
```

### 15.7 已知边界

- **同一 stage 内仍按注册顺序**：这是刻意的（两个 3D feature 的相对顺序不做保证也不应被自动重排）；
  跨 stage 的顺序才是承重的。
- **stage 是每帧读一次**（`GetStage()` 不是缓存值），所以将来若有 feature 需要在运行期换 stage，写
  setter 即可生效；本轮没有 feature 需要，故不加状态。
- **`PassNames[]` 只用于日志**：它不参与排序、不参与校验，删掉它只会让第 1 帧那行日志少一半信息。
- **`WindowResize` 转发只做「换大小」，不做 DPI/显示器迁移**：`WM_DPICHANGED` 等仍由 Platform 侧另行处理。

## 16. 拖拽窗口卡死（Win32 模态 Move/Size 循环 + 每事件重建 Swapchain）—— 2026-12-01

> 症状：把 150x150 的编辑器窗口按住边框拖大，**整个程序卡住**（数秒），画面不跟手；松手后一次性跳过去。
> 复现基线（旧二进制，同一台机器）：一次 30 步 150x150 → 1280x720 的拖拽里，帧循环最大空档
> **8834 ms**（见 §16.4）。

### 16.1 根因（两条叠加，缺一不可）

**A. 模态 Move/Size 循环吃掉了唯一的消息泵，而 `PollEvents` 同步等它。**
`WM_NCLBUTTONDOWN`（按边框）会让 `DefWindowProcW` 进入 Win32 的**模态 move/size 循环**
（`WM_ENTERSIZEMOVE` … `WM_EXITSIZEMOVE`），这个循环**在 `DispatchMessageW` 内部**跑到用户松手为止。
旧实现里 `Platform` 只有 `FThreadedServer` 那一条亲和线程，`PollEvents` 是
`Server.Invoke(PollEventsOnServerThread)`——**主线程同步等 Platform 线程返回**。于是：

    Platform 线程: DispatchMessageW ──(模态循环, 卡住整个拖拽)──> 返回
    主线程:       PollEvents -> future.get() ──(等)────────────> 拿到结果

整条渲染循环在拖拽期间彻底停摆。**并且**这条路还是死锁温床：NVIDIA 驱动在
`vkCreateSwapchainKHR` / `vkGetPhysicalDeviceSurfaceCapabilitiesKHR` 内部会对 `HWND` 发同步
`SendMessage`；只要 Platform 线程不在自己的消息循环里，跨线程 `SendMessage` 就可能和
主线程 ↔ RHI 线程 ↔ Platform 线程互相咬死。

**B. 一次拖拽把 Swapchain 重建了几十次。**
旧的两份 sample 在 `for (Event : Events)` 里对**每一条** `WindowResize` 直接
`RHI->Resize(NewWidth, NewHeight)`。而一次边框拖拽里 `WM_SIZE` 是**每像素一条**。每次
`Resize` 内部都是 `vkDeviceWaitIdle()` + 销毁并重建整个 swapchain（连带 `SceneColor` /
`SceneDepth` / `GameCompositeColor` / ImGui display size 的跟随）。旧基线实测：一次拖拽 **34 次**
`viewport resized`，耗时 4318 ms（新实现 1249–1264 ms）。

### 16.2 架构级修复（5 处）

**(1) `Plugins/Platform/Private/PlatformModule.cpp` —— 真正非阻塞的独立消息泵。**
`FPlatformModule` 不再派生 `FThreadedServer`：后者的循环「取一个任务 → 执行 → 回到
`condition_variable` 等下一个任务」，空闲时**不泵任何 Win32 消息**，正是 A 的病根。
现在它自己拥有一条 Win32 亲和线程（`std::thread`，只在**真的要开真窗口**时才创建，headless 一个线程都不开）：

- 线程主循环 = `MsgWaitForMultipleObjectsEx`（等「唤醒事件 + `QS_ALLINPUT`」，`MWMO_INPUTAVAILABLE`）
  → `PeekMessageW` / `TranslateMessage` / `DispatchMessageW` → 再回来执行排队的生命周期命令。
  **它永远在泵**，所以 `DispatchMessageW` 里跑模态循环期间窗口照样响应、驱动发来的
  `SendMessage` 照样被处理。
- 生命周期操作（`CreateWindowExW` / `DestroyWindow` / `SetWindowTextW`）仍**同步**跑在这条线上
  （窗口必须在创建它的线程上创建/销毁），但 `PollEvents` **不再等它**：
  `PollEvents(FrameNumber)` 只加短锁把 `PendingEvents` 换出来、把 `LastMouseX/Y` 抄走，
  然后发布一个 `FInputFrame` 槽（O(1)、微秒级、拖拽中也一样）。
- `WM_SIZE` **原地合并**：如果待发事件的最后一条已经是 `WindowResize`，就改它的 `X`/`Y`
  而不是再 push 一条 —— 一帧最多带**一条最新**的 `WindowResize`。
- `WM_ENTERSIZEMOVE` / `WM_EXITSIZEMOVE` 记录到 `bInSizeMove` 并打日志（可观测证据）；
  `DestroyWindow` 在 `bInSizeMove` 为真时先 `PostMessage(WM_CANCELMODE)`，
  所以「用户正按着边框时关程序」不会被模态循环拖住（实测 211 ms 退出，见 §16.4）。
- headless / 非 Windows 走轻量路径：不建线程，`PollEvents` 直接发布快照（0 额外线程、0 CPU）。

**(2) 两份 sample 每帧最多 1 次 `RHI->Resize`。**
`Samples/EditorApp/Private/Main.cpp` 与 `Samples/Scene3DDemo/Private/Main.cpp` 的输入循环
只把本轮事件**扫描**成 `LatestResizeWidth/Height`（最后一条胜出）——另有一个 `bResizeEventSeen`
区分「本帧没有 resize」与「本帧被最小化成 0x0」：`0x0` 也是合法请求（释放 swapchain），照样转发。
循环结束后**只**在「和 `GetSwapchainExtent()` 不同」时调一次 `Resize`。

**(3) `Plugins/Editor/EditorViewport/Private/EditorViewportModule.cpp`。**
`DrainViewportEvents()` 同样只取**最后一条可用尺寸**，循环外最多一次
`Render->SetViewportRenderMode(true, Extent)`（每次重建都要销毁并重建独立 3D 靶）。

**(4) `Plugins/GameEngine/UIFeature/Private/UIFeatureModule.cpp` —— DockSpace 随窗口长大（核查 + 可观测）。**
核查结论：`BuildEditorDockSpace()` 的
`SetNextWindowPos(VP->WorkPos)` / `SetNextWindowSize(VP->WorkSize)` 默认就是
`ImGuiCond_Always`（本次把它**显式写出来**，契约可见）；`DockSpace(id, 0x0, ...)` 填满宿主，
Dock 节点按 `SizeRef` 比例分配，所以窗口长大时中心 `Viewport` 会跟着长大。
150x150 时中心只有 64x64（渲染侧 64 px 地板），拖到 1280x720 后实测中心靶 **1181x632**。
新增一行「尺寸真的变了才打」的日志作为证据：

    [UIFeature] editor main dockspace host -> 150x150 (one-time layout)
    [UIFeature] editor main dockspace host -> 1280x697 (existing layout)
    [EditorViewport] viewport resized -> 1181x632 (render mode separate)

**(5) `Plugins/GameEngine/RHI/Private/VulkanRHIModule.cpp` / `VulkanSwapchain.cpp` —— 高频 Resize 的健壮性。**
- `Resize` 失败（拖拽中 surface 在 capabilities 查询与 `vkCreateSwapchainKHR` 之间瞬间变化）
  **不再把 `bResizeRequested` 清掉**，而是 `store(!bOk)`，下一帧自动重试；
  `vkCreateSwapchainKHR` 返回 `OUT_OF_DATE` / `SUBOPTIMAL` / `SURFACE_LOST` 只记 INFO
  （瞬时状态，不是错误），并 `DestroyObjects()` 保证不会发布半死状态。
- `Resize` 到**当前已等于**的 extent 直接返回（不 `WaitDeviceIdle`、不重建）。
- `SubmitOnServer` 每到一帧就比对 `QueryWindowExtent()` 与 `Swapchain.GetExtent()`：
  若窗口**这一帧没动**但 swapchain 仍然是旧尺寸（丢了 `WM_SIZE`、0x0 最小化、驱动侧 OUT_OF_DATE、
  或宿主根本不在转发），RHI 自己重建一次自愈；若窗口**正在动**（拖拽中），交给宿主那一次/帧的
  `Resize`，避免一帧内重建两次。

### 16.3 复现与验证脚本（新增）

    # 真机「持续拖拽放大」压力验证（Phase A 合作式 30 步 + Phase B 真模态循环）
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\DragResizeStress.ps1 -Frames 900
    powershell -NoProfile -ExecutionPolicy Bypass -File Scripts\RunRegressionMatrix.ps1 -Config Debug

`Scripts\DragResizeStress.ps1` 做两件事：

- **Phase A**：`WM_ENTERSIZEMOVE` + **30 次递增 `MoveWindow`**（150x150 → 1280x720，每步再补 3 条
  `WM_SIZE` 模拟「每像素一条」）+ `WM_EXITSIZEMOVE`；
- **Phase B**：`PostMessage(WM_NCLBUTTONDOWN, HTBOTTOMRIGHT)` 让 `DefWindowProcW` **真的进入模态
  size 循环**，在循环里再走 30 步，最后 `PostMessage(WM_LBUTTONUP)` 结束（这正是旧实现的死穴）。

判据（全部来自被测程序自己的输出，不靠脚本臆测）：

| 判据 | 来源 |
|---|---|
| 进程自己退出且 `exit=0`（不挂起、不崩溃） | 进程退出码 |
| `failures=0` / `validationErrors=0` / `validationWarnings=0` | 程序汇总行 |
| 最终窗口客户区 = 1280x720，且 `swapchain`/`renderTarget` 都 = 1280x720 | `GetClientRect` + 汇总行新字段 |
| 独立 3D 视口靶远大于 64x64 | 汇总行 `viewportTarget=` |
| **帧循环没有停摆**：`Render.SubmitFrame` span 的最大间隔 | `--dump-trace` 导出的 Chrome Trace |

### 16.4 实测（本机 RTX 5070，Vulkan Validation 全开）

一次运行 = 150x150 → 1280x720 的 30 步拖拽 + 模态循环相位：

| | 旧实现（editor/Release 旧二进制） | 新实现（editor/Debug） |
|---|---|---|
| Phase A 耗时 | 4318 ms | **1164–1264 ms** |
| 重建节奏 | 每条 `WM_SIZE` 一次（34 条事件 → 34 次重建，每次都阻塞主线程） | 每帧最多 1 次（≤ 拖拽期间的帧数） |
| **帧循环最大空档** | **8834 ms** | **86–153 ms**（Debug 101.8 / Release 95.5 为最终两次） |
| 模态循环相位 | 卡在 `DispatchMessageW` 里 | 1.0–1.2 s 正常跑完，`hung=False` |
| 最终 window / swapchain | 旧二进制无此字段 | **1280x720 / 1280x720** |
| 最终 viewportTarget | — | **1181x632** |
| checks / failures | 167 / 0 | **159 / 0**（Debug）· **167 / 0**（Release）；随拖拽落地次数在 155–167 之间 |
| validation E/W | 0 / 0 | **0 / 0** |
| exit | 0 | **0** |

`Scripts\DragResizeStress.ps1` 的完整判据输出（新实现，editor/Debug，`--frames=1800`）：

    max inter-frame gap: 101.8 ms
    app summary        : [EditorApp] ... validationErrors=0 validationWarnings=0 checks=159 failures=0
                         ... window=1280x720 swapchain=1280x720 renderTarget=1280x720 viewportTarget=1181x632
    RESULT             : PASS

同一脚本对 `MahoScene3DDemo`（游戏侧，无编辑器 DockSpace）也是 PASS：最大空档 **89–108 ms**、
`window=1280x720 swapchain=1280x720`、`failures=0`、validation `0/0`。

交互路径回归（无 `--frames`，外部发消息，均 `exit=0` / `failures=0` / validation `0/0`）：

| 操作 | 结果 |
|---|---|
| 窗口关闭按钮（`WM_CLOSE`） | 457 帧后正常退出，`exit=0` |
| `ESC`（`WM_KEYDOWN`，证明键盘消息仍由亲和线程泵到） | 342 帧后正常退出，`exit=0` |
| **正按着边框拖拽时关窗口**（模态循环未退出） | `WM_CANCELMODE` 打断模态循环，**211 ms** 退出，`exit=0` |

产物：`build\drag_MahoEditorApp_run.log` / `build\drag_MahoEditorApp_trace.json`（Debug）+
`build\drag_MahoEditorApp_release{.log,_trace.json}`（Release）/
`build\drag_MahoScene3DDemo_run.log` / `build\drag_MahoScene3DDemo_trace.json` / 基线 `build\drag_baseline_old_release{.log,_trace.json}`。
基线那次的完整脚本输出（含 8834 ms 与 4318 ms 两个数字）另存为 `build\drag_baseline_measurement.txt`：
旧二进制已被本轮的 Release 重建覆盖，所以那份记录是逐字保留的实测输出。

### 16.5 全 5 矩阵构建（0 Error / 0 C++ Warning）

    cd Maho
    cmake --build build\editor  --config Debug    # 0 / 0   build\dragfix_editor_debug.log
    cmake --build build\editor  --config Release  # 0 / 0   build\dragfix_editor_release.log
    cmake --build build\runtime --config Debug    # 0 / 0   build\dragfix_runtime_debug.log
    cmake --build build\runtime --config Release  # 0 / 0   build\dragfix_runtime_release.log
    cmake --build build\runtime --config Shipping # 0 / 0   build\dragfix_runtime_shipping.log

`IPlatform.h` 是跨插件头（`EngineRuntime.cpp` / 两份 sample / `EditorViewport` / `UIFeature` /
`RHI` 都 include 它），按仓库已知的坑确认过这些 TU 在每个配置里都重新编译过。

### 16.6 全量既有回归（`Scripts\RunRegressionMatrix.ps1`，每行都是 0 failures / 0 validation error）

| 构建 | 运行 | checks | failures | validation E/W |
|---|---|---|---|---|
| editor/Debug | `MahoEditorApp` Desktop 40f（5 开关 + trace） | 162 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Mobile 40f（5 开关） | 142 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Headless Desktop 40f（5 开关 + trace） | 150 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp` Headless Mobile 40f（5 开关） | 130 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp --frames=30`（**无参**） | 87 | **0** | 0 / 0 |
| editor/Debug | `MahoEditorApp --headless --frames=30`（无参） | 82 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Desktop 30f（hotreload+resize+trace） | 129 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Mobile 30f | 112 | **0** | 0 / 0 |
| runtime/Debug | `MahoScene3DDemo` Headless 30f | 102 | **0** | 0 / 0 |
| runtime/Debug | `MahoRHIDemo` Desktop 30f（resize） | 46 | **0** | 0 / 0 |
| runtime/Debug | `MahoRHIDemo` Headless 30f | 43 | **0** | 0 / 0 |
| runtime/Debug | `MahoWindowDemo` Win32 / Headless 10f | 26 / 26 | **0** | —（不装 RHI） |
| runtime/Debug | `MahoSandbox` CLI | 168 | **0** | — |
| runtime/Release | 同上 14 行（editor 走 editor/Release：162/142/150/130/87/82） | 同 Debug | **0** | 0 / 0 |
| runtime/Shipping | `Scene3DDemo` D/M/Headless + `RHIDemo` ×2 + `WindowDemo` ×2 + `Sandbox` | 111/111/101/45/42/26/26/167 | **0** | 0 / 0 |

明细与逐行判定：`build\regress_summary_{Debug,Release,Shipping}.json` + `build\regress_*.log`
（Shipping 没有 editor 目标，那 6 行按设计 SKIP）。

### 16.7 红线核查

| 项 | 结果 |
|---|---|
| `Engine/Core/` + `Engine/Runtime/` 零改动 | 38 个文件 SHA256 前后对比 **diff=0**（`build\redline_before/after.sha256`） |
| `Platform.dll` 导入表 | `USER32 / SHELL32 / MahoCore / KERNEL32 / CRT`（Debug: MSVCP140D+VCRUNTIME140D+ucrtbased；Release/Shipping: MSVCP140+VCRUNTIME140+api-ms-win-crt-*）。**没有** Log/RHI/Render/UI/vulkan-1 |
| 样本零 GUI 库调用 | 两份 `Main.cpp` 里 `ImGui` 只出现在注释中，0 个调用、0 个 `<imgui.h>` |
| 命名用 `Type` 不用 `Kind` | 本轮改动文件里 `\bKind\b` 命中 **0** |

### 16.8 已知边界

- **拖拽期间不是 60 fps，是「不卡死」**：每帧仍然要 `vkDeviceWaitIdle` + 重建 swapchain 与三张靶，
  本机 Debug + Validation 全开时最差一帧 153 ms（≈6–7 fps 的瞬时谷底），Release 更快。
  换来的是**窗口跟着手走、帧循环不停摆**；把 WaitDeviceIdle 换成按帧 fence 才能进一步压平，
  那是 RHI 提交模型的重构，不在本轮范围。
- **`Resize` 到相同 extent 变成 no-op**：`--test-resize` 的两条断言（`Resize(0,0)` / `Resize(1280,720)`
  的返回值与即时 extent）不受影响，因为它们请求的都不是「已经是当前尺寸」。
- **0x0 最小化现在会自愈**：宿主不转发 `WM_SIZE` 时，RHI 在窗口尺寸连续两次提交不变的下一帧
  自己重建（或释放）。这是「安全自适应」，不是「每帧重建」。
- **`WM_DPICHANGED` 仍未处理**：拖拽放大只改尺寸，不做 DPI / 显示器迁移（与上一轮一致）。
- **Platform 不再派生 `FThreadedServer`**：这是本轮唯一的架构性取舍。`FThreadedServer` 的循环
  空闲时阻塞在 `condition_variable` 上，无法同时持续泵 Win32 消息；而 `Engine/Core` 是红线，
  所以泵线程由插件自己拥有。代价是插件里多了一段「唤醒事件 + 任务队列」的同步代码（约 80 行）。
---

## 17. M3.5 泛型异步资产系统（`TAssetCodec<T>` + `Asset.dll` 纯 CPU 化 + `Render` 下游 GPU 镜像）—— 2026-12-01 本机实测

> 执行规范：`docs/M3_5_GENERIC_ASSET_CODEC_PLAN.md`。**`Engine/Core/` 与 `Engine/Runtime/` 零改动**
> （本轮所有改动都在 `Plugins/`、`Samples/`、`docs/` 下）。

### 17.1 一句话结论

`Asset.dll` 从「硬编码 `Texture2D`/`StaticMesh`、并**反向依赖 RHI + Render** 去上传 GPU」重构成
**纯 CPU 的泛型资产层**：读字节 → 跑调用方给的编解码器（`TAssetCodec<TAsset>`）→ 持有载荷 → 回答目录
查询；**任意业务/第三方插件只要偏特化 `TAssetCodec<T>` 就获得了异步导入与导出，无需改动 `Asset.dll`
一行代码**（Sandbox 用一个 Asset.dll 完全不认识的 `FCustomLevelManifest` 实测了这条闭环）。`Render.dll`
成为**唯一的下游消费者**：`ResolveTextureAsset` / `ResolveMeshAsset` 上传 GPU 镜像后**立刻**
`ReleasePayload`，CPU 大块内存（4K RGBA = 32 MB、整条顶点流）在设备拥有副本的那一刻即释放，而目录条目、
路径、类型 token 与句柄继续有效（`bHasPayload == false`）。

### 17.2 变更清单（逐文件）

**① `Plugins/GameEngine/Asset/`（重写为纯 CPU 泛型层）**

| 文件 | 变更 |
|---|---|
| `CMakeLists.txt` | `INTERFACE_DEPS` 仅 `Math`（+ 自动 `MahoCore`），`PRIVATE_DEPS` 仅 `Paths/Name/Log.Interfaces`；`windowscodecs ole32` 仍 PRIVATE。**移除** `RHI.Interfaces` / `Render.Interfaces` |
| `Public/Asset/IAsset.h` | 重写：`EAssetLoadState` / `EAssetExportState` / `FAssetHandle` / `FAssetExportHandle` / `FAssetTypeDesc` + `MakeAssetTypeDesc<T>()` / `TAssetCodec<T>` 主模板 / `FAssetInfo`；`IAssetService` 纯虚 ABI：`Initialize` `Shutdown` `ImportRawAsync` `ExportBytesAsync` `RegisterAssetRaw` `PumpCompleted(Out*)` `WaitForAll` `ReleasePayload` `ReleaseAsset` `GetState` `GetExportState` `GetTypeId` `GetPayloadRaw` `FindByPath` `ListAssets` `GetAssetCount` + 纯 CPU 字节编解码 `DecodeImageBytes` `EncodePngBytes` `DecodeObjBytes` `EncodeObjBytes` + C++20 模板糖 `ImportAsync<T>` `ExportAsync<T>(值/句柄两版)` `RegisterAsset<T>` `Get<T>` `Find<T>`；文件头写清卸载顺序 `@warning` |
| `Public/Asset/StandardAssets.h`（新增） | `FTexture2DAsset` / `FMeshVertexData`（`static_assert(sizeof == 32)`）/ `FStaticMeshAsset` + 两个 `TAssetCodec` 偏特化 + 纯 CPU 生成器 `MakeCheckerTextureAsset` / `MakeGradientTextureAsset` / `MakePyramidMeshAsset` |
| `Private/ImageDecoder.h/.cpp` | 改为**字节进 / 字节出**：`DecodeImageBytes`（WIC 内存流解码）+ **`EncodePngBytes`（WIC PNG 编码，新增）**；COM 公寓改为「IO 线程常驻 + 其它线程 scoped」的 thread_local 策略 |
| `Private/ObjLoader.h/.cpp` | 脱离 `Render/IRender.h`（不再 include，也不再用 `FStaticMeshVertex`）：`DecodeObjBytes` 直接产出 `Pos(3)+Norm(3)+UV(2)` 交错 float 流，**新增 `EncodeObjMesh`**（`std::to_chars` 最短往返 + 每个顶点一组 `v/vt/vn` + 每三角形一条 `f a/a/a`） |
| `Private/AssetModule.cpp` | 重写：纯 CPU 泛型异步导入/导出 + 目录；幂等键 `(规范化路径, TypeId)`；`PumpCompleted` 排干两个 `TMailbox` 并把 `OutNewlyReady` 只发布一次；`ReleasePayload` 只丢载荷、`ReleaseAsset` 递增代次；`Shutdown` 先 `WaitForAll` 再 join；`KAssetDependencies = { "Paths", "Name", "Log", nullptr }` |

**② `Plugins/GameEngine/Render/`（下游 GPU 镜像）**

| 文件 | 变更 |
|---|---|
| `CMakeLists.txt` | `INTERFACE_DEPS` 加 `Asset.Interfaces`（纯头文件，零 `.lib`） |
| `Public/Render/IRender.h` | `#include <Asset/IAsset.h>`；新增 `ResolveTextureAsset(FAssetHandle)` / `ResolveMeshAsset(FAssetHandle)` / `ReleaseAssetMirror(FAssetHandle)` / `GetMirroredAssetCount()`，并在注释里写明「上传后立刻 `ReleasePayload`」 |
| `Private/RenderModule.cpp` | 镜像缓存 `unordered_map<(Generation<<32)|Index, ...>`（代次进键，避免旧镜像命中新资产）+ `AssetMirrorMutex`；`UploadRgba8Texture`（整 mip 上传）；`ResolveTextureAsset` / `ResolveMeshAsset` 上传后调 `Asset->ReleasePayload`；`ReleaseAssetMirror` 销毁纹理/断映射；`Shutdown()` 里 `ReleaseAssetMirrors()`（纹理在 RHI 仍活着时销毁） |

**③ 调用方迁移**

| 文件 | 变更 |
|---|---|
| `Plugins/Editor/EditorPlugins/Private/EditorPluginsModule.cpp` + `CMakeLists.txt` | 拖入 `.png/.jpg/.bmp` → `Asset->ImportAsync<FTexture2DAsset>`，`.obj` → `ImportAsync<FStaticMeshAsset>`；资产浏览器的类型判断改成 `Info.TypeId == TypeToken<FTexture2DAsset>()`（不再有 `EAssetType`），缩略图/网格 id 全部改走 `Render->ResolveTextureAsset` / `ResolveMeshAsset`；`ApplyToSelected` 用同一镜像句柄。`PRIVATE_DEPS` 加 `Render.Interfaces` |
| `Samples/Scene3DDemo/Private/Main.cpp` | 删除自写 PNG/OBJ 写入器（约 180 行）；棋盘格改 `RegisterAsset("procedural://DemoChecker", MakeCheckerTextureAsset(...))` + `Render->ResolveTextureAsset`；真 PNG/OBJ 改由**插件自己** `ExportAsync<FTexture2DAsset/FStaticMeshAsset>` 写出 → `ImportAsync<T>` 读回 → 断言像素/顶点**逐字节/逐位**一致 → `Render->Resolve*Asset` 上传并断言 `Get<T>()` 变 `nullptr`（`bHasPayload == false`）；收尾断言镜像数量与 `Render::Shutdown` 清空 |
| `Samples/EditorApp/Private/Main.cpp` | 同上一行（`--test-assets`），另外把「往返精确性」断言放在帧循环**之前**（见 17.7 第 4 条：编辑器自己的资产浏览器会在资产变 `Ready` 的第一帧就把 CPU payload 吃掉） |
| `Samples/Sandbox/Private/Main.cpp` + `CMakeLists.txt` | 新增 `TestGenericAssetPluginStandalone()`：纯 CLI、**不装 Platform/RHI/Render**；自定义 `FCustomLevelManifest` + `TAssetCodec` 偏特化（二进制 `MLMF` 格式）；异步 Export → `WaitForAll` → ExportState 断言 → 异步 Import → 字段逐项精确还原、幂等、`Find<T>`、错类型 `Get` 返回 `nullptr`；真 PNG（签名 + 像素逐字节）/ 真 OBJ（`# Maho...` 头 + 顶点/索引逐个）往返；`ReleasePayload` 前后 `bHasPayload` 与 `Get<T>` 行为；`PumpCompleted(&Out)` 只在就绪那一次发布；`ReleaseAsset` 代次语义 + 重新导入得到新句柄；最后 `Shutdown` + `UninstallAll` + 删除临时文件 |

**④ 构建顺序**：`Plugins/GameEngine/CMakeLists.txt` 把 `Asset` 放到 `Render` **之前**（`Render.Interfaces`
现在引用 `Asset.Interfaces`）。运行期安装顺序不受影响（仍是各模块 `Dependencies`）。

### 17.3 新接口速览（给下游插件用）

```cpp
// —— Asset：纯 CPU，任意类型都能接进来 ——
template <> struct Maho::TAssetCodec<FMyAsset>
{
    static bool Decode(std::span<const std::byte> Bytes, FMyAsset& Out);          // 必选（AssetIO 线程）
    static bool Encode(const FMyAsset& Asset, std::vector<std::byte>& Out);      // 可选（调用线程）
};

Maho::IAssetService* Asset = Maho::GetAssetService();
Asset->Initialize();
Maho::FAssetHandle H = Asset->ImportAsync<FMyAsset>("Project/Data/a.bin");       // 异步
Asset->PumpCompleted();                                                          // 帧安全点
std::shared_ptr<const FMyAsset> P = Asset->Get<FMyAsset>(H);                      // 类型不安全则 nullptr
Maho::FAssetExportHandle E = Asset->ExportAsync<FMyAsset>("Project/Out/a.bin", *P);   // 异步写盘
Asset->ReleasePayload(H);                                                        // 丢 CPU bulk，句柄仍活

// —— Render：唯一的下游，上传镜像 + 自动释放 CPU ——
Maho::FRHITextureHandle Tex  = Render->ResolveTextureAsset(TextureAssetHandle);  // 首次上传，之后 O(1)
std::uint32_t           Mesh = Render->ResolveMeshAsset(MeshAssetHandle);        // > 2（避开内置网格）
Render->ReleaseAssetMirror(TextureAssetHandle);                                  // 丢纹理镜像
Render->GetMirroredAssetCount();                                                 // 回归断言用
```

命令式契约（一句话）：**`Asset` 只认识字节与 codec，`Render` 才认识设备；`Render` 每次上传后必须
`ReleasePayload`，`Asset` 永远不删 GPU 对象。**

### 17.4 全 5 矩阵构建（0 Error / 0 C++ Warning，`--clean-first`）

```powershell
cd Maho
cmake --build build\runtime --config Debug    --clean-first   # 0 error / 0 warning
cmake --build build\runtime --config Release  --clean-first   # 0 error / 0 warning
cmake --build build\runtime --config Shipping --clean-first   # 0 error / 0 warning
cmake --build build\editor  --config Debug    --clean-first   # 0 error / 0 warning
cmake --build build\editor  --config Release  --clean-first   # 0 error / 0 warning
```

计数口径 `: warning [A-Z]+\d+` / `: error`（MSVC `/W4 /permissive- /Zc:preprocessor /utf-8`）；五格
**warnings=0 / errors=0 / exit=0**。

### 17.5 真机回归（5 格 × 11~13 项 = **58 次运行，全部 `failures=0`、validation `0/0`**）

| 可执行（参数） | runtime D | runtime R | runtime S | editor D | editor R |
|---|---|---|---|---|---|
| `MahoSandbox`（CLI） | 226 / 0 | 226 / 0 | 225 / 0 | 226 / 0 | 226 / 0 |
| `Scene3DDemo --headless` Desktop（hotreload+resize+trace） | 133 / 0 | 133 / 0 | 115 / 0 | 133 / 0 | 133 / 0 |
| `Scene3DDemo --headless` Mobile（同上） | 133 / 0 | 133 / 0 | 115 / 0 | 133 / 0 | 133 / 0 |
| `Scene3DDemo` Win32 Desktop（hotreload+resize） | 126 / 0 | 126 / 0 | 125 / 0 | 126 / 0 | 126 / 0 |
| `Scene3DDemo` Win32 Mobile | 99 / 0 | 99 / 0 | 98 / 0 | 99 / 0 | 99 / 0 |
| `RHIDemo` Win32 Desktop（resize） | 45 / 0 | 45 / 0 | 44 / 0 | 45 / 0 | 45 / 0 |
| `RHIDemo --headless` | 43 / 0 | 43 / 0 | 42 / 0 | 43 / 0 | 43 / 0 |
| `WindowDemo` Win32 / `--cli-only` / `--headless` | 26 / 20 / 26，全 0 | 同左 | 同左 | 同左 | 同左 |
| `EditorApp --headless` Desktop（`--test-assets --test-panels --test-hotreload --test-resize --test-menu --dump-trace`） | — | — | — | 160 / 0 | 160 / 0 |
| `EditorApp --headless` Mobile（同上） | — | — | — | 160 / 0 | 160 / 0 |
| `EditorApp` Win32 Desktop（同 5 开关） | — | — | — | 152 / 0 | 152 / 0 |
| `EditorApp` Win32 Mobile（同 5 开关） | — | — | — | 152 / 0 | 152 / 0 |

- 表中 `a / b` = `checks / failures`；每格 `validationErrors=0 validationWarnings=0`。
- `Sandbox` 168 → **226**：新增的 `TestGenericAssetPluginStandalone` 带来 58 条断言（Shipping 225，
  因为一条 `MAHO_DO_CHECK` 断言编译掉，既有行为）。
- `Scene3DDemo`/`EditorApp` 的 check 数按既有口径浮动：`--dump-trace` 多 11~12 条 trace 断言、
  无头/窗口/Shipping 各有增减；Shipping 无 trace（`MAHO_WITH_TRACE == 0`）。
- Chrome Trace 实测：`Scene3DDemo` headless 各 **320 spans**、`EditorApp` headless 各 **324 spans**
  （两者都仍严格断言 `MeshFeature.DrawMeshes` 早于 UI pass）。
- 明细（58 行，逐行 exit/fails/summary）：本轮临时日志 `build\m35\tests.txt` 已按计划清理；
  数字即上表。

### 17.6 PE 导入表 / include 隔离（硬核查，`violations=0`）

| 目标（5 格 × 6 目标） | 实测 `dumpbin /DEPENDENTS` |
|---|---|
| `Asset.dll` | `ole32.dll`, `MahoCore.dll`, CRT, `KERNEL32.dll` —— **无** `RHI.dll` / `Render.dll` / `vulkan-1.dll` / `Paths.dll` / `Log.dll` / `Name.dll`（`windowscodecs` 也不在：WIC 工厂是 `CoCreateInstance` 出来的） |
| `Render.dll` | `MahoCore.dll`, `KERNEL32.dll`, CRT（`RHI` 是运行期 `GetService` 取的，导入表里没有） |
| `EditorPlugins.dll` | `MahoCore.dll`, CRT, `KERNEL32.dll` |
| `MahoSandbox.exe` | `MahoCore.dll`, CRT, `KERNEL32.dll` |
| `MahoScene3DDemo.exe` / `MahoEditorApp.exe` | `MahoRuntime.dll`, `MahoCore.dll`, CRT, `KERNEL32.dll` |

`Asset.vcxproj` 的 `AdditionalIncludeDirectories`（runtime 与 editor 两套生成目录、全部配置）实测：
`Asset/Public` + 生成头 + `Asset/Private` + `Engine/Core/Public` + `Math/Public` + `Paths/Name/Log/Public`
—— **不含 `GameEngine/RHI/`、`GameEngine/Render/`、`Plugins/Platform/`**（脚本判定 0 命中）。
这同时解释了 `Asset.dll` 为什么能在 `MahoSandbox`（无窗口、无 Vulkan、无 Render）里单独安装并跑完整套
泛型异步导入/导出。

### 17.7 本轮踩到的坑（一手经验，给下一个窗口）

1. **WIC 的 PNG 编码器只吃 `32bppBGRA`，而且 `SetPixelFormat` 是「就近改写」而不是报错**：请求
   `GUID_WICPixelFormat32bppRGBA` 时它**成功返回**，但把 `Format` 改成了 BGRA —— 于是像素通道被交换，
   解码回来「看起来能开、颜色全错」。正确做法：显式请求 `32bppBGRA` 并在写入前做一次 R/B 交换
   （本轮 `EncodePngBytes` 就是这么做的，并断言返回的 GUID 仍是 BGRA）。
2. **`IWICStream::InitializeFromMemory` 是定长缓冲**：没有「自动扩容」，写超了就是
   `STG_E_MEDIUMFULL`/`Commit` 失败。所以编码走「上界 + 失败翻倍重试」，并且**用 `Seek` 后的流位置
   + 在 `IEND` 处裁剪**得到精确长度（内存流的 `Stat().cbSize` 可能报的是**容量**而不是已写字节数）。
3. **`ExportAsync<T>` 的 Encode 在调用线程同步执行**（文件写入才是异步的）。这意味着一帧线程会碰 WIC，
   而 COM 公寓是按线程的：`CoInitializeEx` 若只在 `AssetIO` 上做过，帧线程的 `CoCreateInstance` 直接
   `CO_E_NOTINITIALIZED`。解法是 thread_local 状态机（`Owned` / `Borrowed`(RPC_E_CHANGED_MODE) /
   `Unavailable`）+ 作用域公寓，只有自己 `CoInitializeEx` 成功的那次才配对 `CoUninitialize`。
4. **编辑器面板会「吃掉」CPU payload，这是设计而不是 bug**：资产一旦 `Ready`，下一帧的资产浏览器
   就会 `ResolveTextureAsset` 把它上传并 `ReleasePayload`。所以「导出→导入→逐字节比对」这条断言必须
   放在**面板第一次 Resolve 之前**（EditorApp 放在帧循环之前；Sandbox 没有面板，放在帧内也没问题）。
   反过来说，这条「意外」正好证明了自动释放真的在发生。
5. **OBJ 往返要保持顶点数组逐字节一致，取决于「首次出现顺序」**：解码器按 face corner 首次出现的顺序
   发射顶点，所以生成器必须让索引列表**先写底面两个三角形**、且顶点索引升序首次出现，否则解码结果的
   顶点顺序是原数组的一个置换（索引会跟着重映射，肉眼无差别，断言会失败）。浮点用
   `std::to_chars`（最短往返表示）+ 解码端 `std::from_chars` 才能做到 bit-exact。
6. **`Asset` 的模块依赖里 `Log` 还要 `Config`**：Sandbox 的安装批次必须带 `Config`，否则
   `InstallBatch` 以「module 'Log' missing dependency 'Config'」整体拒绝（本轮就是这么被打回来的）。
7. **插件目录顺序是编译契约**：`Render` 的 `INTERFACE_DEPS` 现在含 `Asset.Interfaces`，所以
   `Plugins/GameEngine/CMakeLists.txt` 必须把 `add_subdirectory(Asset)` 放到 `Render` 之前，否则
   configure 阶段直接「target 不存在」。
8. **异步层的自洽**（沿用 Step 3.1 的结论）：`AssetIO` 不在依赖图里，`Asset::Shutdown` 必须先
   `WaitForAll()` → `CoUninitialize`（在 IO 线程上）→ `join`，然后才清槽位；`ReleasePayload` 只 `reset`
   载荷，**不动代次**，所以「GPU 已拥有副本」与「句柄仍有效」可以同时成立。

### 17.8 已知边界（明确不做的事）

- **网格镜像的 GPU buffer 不释放**：`IRenderService::UploadStaticMesh` 的池活到渲染器关闭，
  `ReleaseAssetMirror` 对 mesh 只断映射（纹理镜像会真的销毁）。这是 M3 起就有的限制，本轮未变。
- **`ExportAsync<T>` 的编码是同步的**：只有「写盘」异步。要连编码也异步，得把 `Encode` 挪到
  `AssetIO` 线程（`ExportRawAsync` + 编码闭包），属于接口增量，不在本轮范围。
- **槽位索引不复用**：`ReleaseAsset` 递增代次并清空槽位，但索引只增不减（长跑进程反复创建/释放上万
  资产需要空闲链表）。
- **`ReleasePayload` 之后 `State` 仍是 `Ready`**：句柄、路径、类型 token、目录条目都还在，
  `Get<T>()` 返回 `nullptr`。这是刻意的语义（"目录知道它，设备拥有它，CPU 不再持有它"）。
- **纹理镜像一次性整 mip 上传**（`FRHITextureCopyRegion{}` 的 `{0,0,0}` = 整个 mip），沿用 Step 3.1
  的约定：必须在纹理第一次被采样前上传；运行期换图请新建资产/镜像。