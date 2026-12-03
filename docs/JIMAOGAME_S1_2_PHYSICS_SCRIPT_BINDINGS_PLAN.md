# Maho — 阶段① S1.2 执行计划（Physics 轻物理服务 + LuaScript VFS `require` + ECS/World/Input/Physics/UI 完整 Lua 绑定）

> **执行器**：`deepseek-v4.1-flash`（经 `architect-delegate-ds` 派发）。  
> **仓库根目录**：`<repo-root>`（注意：新的根目录就是 Maho，**严禁碰遗留未跟踪的旧 `Maho\` 子目录**！）。  
> **目标**：补齐《几猫》FPS 玩法逻辑所需的两大基础能力——**引擎纯机制轻物理插件 `Plugins/Physics`** 与 **完善的 `LuaScript` + `GameWorldLua` 绑定插件**，使得后续游戏玩法、第一人称移动碰撞、射线射击、视线 LOS、AI 决策与 HUD 驱动都可以在 Lua / ECS 中流畅编写与热重载。

---

## 0. 架构红线（绝不可违背）

1. **绝不修改 `Engine/Core/` 与 `Engine/Runtime/`** 下的任何文件。
2. **严格五层单向边界**：
   - `Plugins/Physics` 放在引擎纯机制层 `Plugins/`，只依赖 `Math` + `Log.Interfaces`（头文件），零业务假设、零第三方物理库、零跨插件 `.lib` 导入；
   - `Plugins/LuaScript` 依然是唯一包含 `<lua.h>` / `<sol/sol.hpp>` 的 DLL；
   - `Projects/DefaultGame/Plugins/ScriptBindings`（或 `WorldScript`）放在项目侧 `Projects/DefaultGame/Plugins/`，只通过 `*.Interfaces` + `IScriptService::RegisterNativeFunction` 暴露游戏侧绑定，**严禁引入任何 Lua / sol2 头文件**。
3. **命名红线**：所有分类枚举与字段名使用 **`Type`**，禁用 `Kind`。
4. **全 5 矩阵零警告零报错**：`runtime` (Debug / Release / Shipping) + `editor` (Debug / Release) 全部 **0 Error / 0 Warning**；`dumpbin /DEPENDENTS` 核查新 DLL 仅依赖 `MahoCore.dll` + CRT + `KERNEL32.dll`。
5. **Shipping 兼容**：所有日志在 Shipping 编译剔除后不得产生 unused variable 警告。

---

## 1. 精确任务清单

### 1.1 新增纯机制轻物理插件：`Plugins/Physics/`

目录结构：
- `Plugins/Physics/CMakeLists.txt`：`maho_add_plugin(NAME Physics TYPE Runtime HEADERS Public/Physics/IPhysics.h SOURCES Private/PhysicsModule.cpp INTERFACE_DEPS Math PRIVATE_DEPS Log.Interfaces)`
- `Plugins/CMakeLists.txt`：在 `add_subdirectory(Math)` 之后追加 `add_subdirectory(Physics)`。
- `Plugins/Physics/Public/Physics/IPhysics.h`（零第三方头、值语义句柄）：
  - 值句柄：`struct FPhysicsBoxHandle { std::uint32_t Index = 0; std::uint32_t Generation = 0; constexpr bool IsValid() const noexcept; ... };`（8 字节 POD，代次校验）。
  - 表面类型枚举：`enum class ESurfaceType : std::uint8_t { Concrete = 0, Metal, Wood, Water, Glass, Dirt, Rubber };`
  - 碰撞盒描述：
    ```cpp
    struct FPhysicsBoxDesc
    {
        FVec3        Min{};
        FVec3        Max{};
        ESurfaceType SurfaceType = ESurfaceType::Concrete;
        std::uint32_t LayerMask  = 0xFFFFFFFFu;
        std::uint32_t UserTag    = 0;
        bool          bBlockNav  = true;
    };
    ```
  - 射线命中结果：
    ```cpp
    struct FRaycastHit
    {
        bool              bHit        = false;
        float             Distance    = 0.0f;
        FVec3             Point{};
        FVec3             Normal{};
        ESurfaceType      SurfaceType = ESurfaceType::Concrete;
        FPhysicsBoxHandle Box{};
        std::uint32_t     UserTag     = 0;
    };
    ```
  - 胶囊体滑行移动结果：
    ```cpp
    struct FCapsuleMoveResult
    {
        FVec3        FinalPosition{};
        FVec3        Velocity{};
        bool         bOnGround     = false;
        bool         bHitWall      = false;
        bool         bHitCeiling   = false;
        ESurfaceType GroundSurface = ESurfaceType::Concrete;
    };
    ```
  - `IPhysicsService` 接口（并通过 `GetPhysicsService()` 匿名查询）：
    - `FPhysicsBoxHandle AddStaticBox(const FPhysicsBoxDesc& Desc)`
    - `bool RemoveStaticBox(FPhysicsBoxHandle Handle)`
    - `void Clear()`
    - `std::size_t GetBoxCount() const noexcept`
    - `bool Raycast(const FVec3& Origin, const FVec3& Direction, float MaxDistance, FRaycastHit& OutHit, std::uint32_t LayerMask = 0xFFFFFFFFu) const`
    - `bool LineOfSight(const FVec3& From, const FVec3& To, std::uint32_t LayerMask = 0xFFFFFFFFu) const`（若两点之间无阻挡返回 `true`）
    - `FCapsuleMoveResult MoveCapsule(const FVec3& Position, const FVec3& Velocity, float Radius, float Height, float Dt, float StepHeight = 0.35f, std::uint32_t LayerMask = 0xFFFFFFFFu) const`
      - 需正确实现：XZ 水平滑行解耦 + 自动上台阶（`StepHeight`）+ 垂直重力/地面落地检测 + 天花板碰头检测 + 防穿透推离（迭代最多 4 次解决墙角双面夹角卡死）。
    - 空间加速：内部维护简单的 2D XZ 均匀网格（如 4m 单元或扁平缓存 + 粗筛 AABB），支持千级静态盒高速射线/胶囊体查询；读写用 `std::shared_mutex` 保证多线程并发 `Raycast` / `LineOfSight` / `MoveCapsule` 绝对线程安全！

### 1.2 完善 `Plugins/LuaScript/`（VFS `require` + UTF-8 安全模块搜索）

审查发现 `Plugins/LuaScript/Private/LuaScriptModule.cpp` 目前 `Initialize` 里直接把 `package.path` 设成了物理路径字符串，导致两个实际问题：
1. Lua 内置 `package.searchers` 的 C 文件加载器在 Windows 上走 `fopen`（ANSI 代码页），遇到中文路径（如 `中文目录`）会失败；
2. 挂载在 VFS（如 `/Scripts/...` 或 `.mpak`）里的模块无法被 `require("foo.bar")` 加载！

改动要求：
- 在 `LuaScriptModule.cpp` 的 `Initialize()` 中，向 Lua 的 `package.searchers` 插入一个自定义 C++ searcher（位于 preload 之后、默认 file searcher 之前）：
  - 将模块名 `a.b.c` 转为 `a/b/c.lua` 与 `a/b/c/init.lua`；
  - 优先尝试通过 `ReadScriptSource` 按 `ScriptsDirectory` 拼接读取（同时支持 `ScriptsDirectory` 为 `/` 开头的 VFS 虚拟目录，以及含中文 UTF-8 的物理目录，全程使用 `PathFromUtf8` + `std::ifstream` 或 `VFS->ReadTextFile`）；
  - 读到源码后用 `luaL_loadbufferx` 编译为 Lua chunk 返回给 `require`。
- 保持沙箱安全（依然不开放 `os` / `io` / `debug`）。

### 1.3 新增项目侧脚本绑定插件：`Projects/DefaultGame/Plugins/ScriptBindings/`

将完整的游戏控制面通过 `IScriptService::RegisterNativeFunction` 统一注册给 Lua，**严禁在 `ScriptBindings` 内包含任何 `<lua.h>` 或 `<sol/sol.hpp>`**！

目录结构：
- `Projects/DefaultGame/Plugins/ScriptBindings/CMakeLists.txt`：
  - `maho_add_plugin(NAME ScriptBindings TYPE Runtime HEADERS Public/ScriptBindings/IScriptBindings.h SOURCES Private/ScriptBindingsModule.cpp INTERFACE_DEPS Script.Interfaces PRIVATE_DEPS GameWorld.Interfaces Components ECS.Interfaces Platform.Interfaces Physics.Interfaces UI.Interfaces Log.Interfaces Math)`
- `Projects/DefaultGame/Plugins/CMakeLists.txt`：追加 `add_subdirectory(ScriptBindings)`。
- 公开契约 `Public/ScriptBindings/IScriptBindings.h`：
  - `class IScriptBindingsService`（提供 `UpdateInputSnapshot(const FInputFrame& Frame)`、`ResetInputState()`、`BindAll()`、`UnbindAll()`、`GetBoundFunctionCount() const noexcept`）与 `GetScriptBindings()`。
- 通过 `IScriptService::RegisterNativeFunction` 注册的 **5 组标准化 Lua API**（全部使用 `FScriptValue` 安全边界，错误参数返回 `Nil`/`false` 绝不崩溃）：
  1. **`World.*`（ECS / 实体 / 组件 / 场景 / 试玩）**：
     - `World.GetEntityCount() -> int`
     - `World.CreateEntity(x, y, z, meshId?, r?, g?, b?, a?) -> int`（返回打包的 64 位实体句柄 `(gen << 32) | idx`）
     - `World.DestroyEntity(handle) -> bool`
     - `World.IsAlive(handle) -> bool`
     - `World.GetPosition(handle) -> string` 或分开 `World.GetPosX/Y/Z(handle) -> number`（注：因为 `FScriptValue` 单返回值，提供 `GetPosX/Y/Z`、`SetPosition(handle, x, y, z)`、`GetRotX/Y/Z`、`SetRotation(handle, rx, ry, rz)`、`SetScale(handle, sx, sy, sz)`、`SetColor(handle, r, g, b, a)`、`SetVisible(handle, bool)`、`SetMeshId(handle, meshId)`）
     - `World.SetPrimaryCamera(posX, posY, posZ, targetX, targetY, targetZ, fovDeg?) -> bool`（更新主相机实体的位置/目标/FOV）
     - `World.SaveScene(path) -> bool` / `World.LoadScene(path, clearFirst?) -> bool`
     - `World.EnterPlayMode() -> bool` / `World.ExitPlayMode() -> bool` / `World.IsInPlayMode() -> bool`
  2. **`Input.*`（键盘 / 鼠标 / Raw Delta / 锁定状态）**：
     - `Input.IsKeyDown(vkCode) -> bool`、`Input.WasKeyPressed(vkCode) -> bool`
     - `Input.IsMouseDown(button) -> bool`、`Input.WasMousePressed(button) -> bool`
     - `Input.GetMouseX() -> number`、`Input.GetMouseY() -> number`
     - `Input.GetMouseDeltaX() -> number`、`Input.GetMouseDeltaY() -> number`
     - `Input.SetCursorLocked(bool)`、`Input.IsCursorLocked() -> bool`
  3. **`Physics.*`（静态碰撞盒 / 射线 / 视线 / 胶囊体移动）**：
     - `Physics.AddBox(minX, minY, minZ, maxX, maxY, maxZ, surfaceType?, layerMask?, userTag?) -> int`（返回打包 64 位 `FPhysicsBoxHandle`）
     - `Physics.RemoveBox(handle) -> bool`
     - `Physics.Clear()`
     - `Physics.GetBoxCount() -> int`
     - `Physics.LineOfSight(x1, y1, z1, x2, y2, z2, layerMask?) -> bool`
     - `Physics.Raycast(ox, oy, oz, dx, dy, dz, maxDist, layerMask?) -> bool`（命中后把结果存入线程局部/模块内 `LastHit` 缓存，配合 `Physics.HitDistance()`、`Physics.HitPointX/Y/Z()`、`Physics.HitNormalX/Y/Z()`、`Physics.HitSurface()`、`Physics.HitUserTag()` 零分配读取！）
     - `Physics.MoveCapsule(px, py, pz, vx, vy, vz, radius, height, dt, stepHeight?) -> bool`（结果写入 `LastMove` 缓存，配合 `Physics.MovePosX/Y/Z()`、`Physics.MoveVelX/Y/Z()`、`Physics.MoveOnGround()`、`Physics.MoveHitWall()`、`Physics.MoveGroundSurface()` 零分配读取！）
  4. **`UI.*`（声明式 HUD 视图驱动，零 ImGui 泄露）**：
     - `UI.BeginView(viewId, title, x, y, w, h, noDecoration?) -> bool`（开启当前缓冲视图构建）
     - `UI.Text(id, text)`、`UI.ProgressBar(id, fraction, overlay?)`、`UI.Separator(id)`、`UI.SameLine(id)`、`UI.Button(id, label)`
     - `UI.EndView() -> bool`（提交到 `IUIService::SetViewTree`）
     - `UI.RemoveView(viewId) -> bool`
     - `UI.PopClicked(viewId, nodeId) -> bool`（消费本帧按钮点击事件）
  5. **`Time.*` / `Log.*`**：
     - `Log.Info(msg)`、`Log.Warn(msg)`、`Log.Error(msg)`

### 1.4 自动化验证增量（`Samples/Sandbox/Private/Main.cpp`）

在 `MahoSandbox` 中新增两套全自动单测函数：
1. **`TestPhysicsPlugin()`**：
   - 安装 `Physics.dll`，添加地面盒 + 墙体盒 + 台阶盒；
   - 验证 `Raycast` 精准命中距离、命中点、法线方向、表面类型与 `UserTag`，以及 `LayerMask` 过滤与 `RemoveStaticBox` 后失效；
   - 验证 `LineOfSight` 被墙遮挡为 `false`、越过墙顶为 `true`；
   - 验证 `MoveCapsule` 自由落体落地（`bOnGround == true`）、撞墙滑动（`bHitWall == true` 且不穿墙）、自动迈上 0.25m 台阶、以及多线程并发 `Raycast` 零数据竞争。
2. **`TestScriptBindingsAndVfsRequire()`**：
   - 装载 `VFS + Script + LuaScript + ECS + Asset + StandardAssets + GameWorld + Physics + UI + Platform + ScriptBindings`；
   - 在 `VFS` 内存挂载 `/Scripts/lib/math_ext.lua` 和 `/Scripts/fps_test.lua`，验证 `require("lib.math_ext")` 从 VFS 和含中文 UTF-8 物理目录均能成功加载；
   - 在 Lua 中端到端跑通：`Physics.AddBox` → `Physics.Raycast` → `Physics.MoveCapsule` → `World.CreateEntity` → `World.SetPosition` → `World.SetPrimaryCamera` → `Input` 快照读取 → `UI.BeginView / Text / EndView` → 卸载 `ScriptBindings` 后所有原生模块干净注销。

---

## 2. 本机验收命令（执行器必须亲跑全部）

```powershell
cd <repo-root>

# 1. 全 5 矩阵重新配置并构建（必须 0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug --parallel
cmake --build --preset runtime-release --parallel
cmake --build --preset runtime-shipping --parallel
cmake --preset editor
cmake --build --preset editor-debug --parallel
cmake --build --preset editor-release --parallel

# 2. 全量单测与样例回归
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=desktop
.\build\runtime\bin\Debug\MahoScene3DDemo.exe --frames=15 --headless --feature-level=mobile
.\build\editor\bin\Debug\MahoAgentHost.exe --frames=15 --headless --test-capture --test-scene --test-playmode --feature-level=desktop
```
