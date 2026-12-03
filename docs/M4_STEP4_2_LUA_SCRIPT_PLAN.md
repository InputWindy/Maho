# Maho — 机制插件 `Script` + Lua 5.4 语言后端插件 `LuaScript` 执行文档

> **设计对齐**：严格继承老 Maho [Script.h](<Plugins/GameEngine/EngineCore/Script/Public/Script.h>) 的「多语言抽象主机 + 可插拔语言后端」思想，同时彻底消除老架构的 3 处遗留债（`TMulticastEvent` Delegate、`new sol::object` 跨 DLL 裸指针 `delete`、把 `sol2/lua` 泄露到 `Public` 与调用方链接图里），100% 贴合 Maho 刚刚纯化完成的「引擎纯机制 + 零三方头泄露 + 值句柄」架构！

---

## 0. 必须死守的架构红线

1. **绝不修改 `Engine/Core/` 或 `Engine/Runtime/`**；
2. **两插件职责彻底分离（都在 `Plugins/` 纯机制层，因为脚本机制本身是零业务假设的通用引擎能力）**：
   - **`Plugins/Script/`（`Script.dll` + `Script.Interfaces`）**：**绝对零 Lua、零 `sol2`、零三方库**！只定义语言无关的纯机制契约：`FScriptHandle{Index, Generation}`、`FScriptValue`（纯值变体：`Nil / Bool / Int64 / Double / String / Handle`）、`FScriptNativeFn`（C++ 宿主注册可被任意脚本语言调用的原生函数！）、`IScriptLanguage`、`IScriptService`（管理多语言后端、切换活跃语言、转发加载/调用/热重载/原生函数注册）；
   - **`Plugins/LuaScript/`（`LuaScript.dll`，匿名插件，零 `Public/` 依赖！）**：唯一包含 `Lua 5.4.7` + `sol2 3.3.1` 的私有后端！启动时自动向 `IScriptService` 注册 `"Lua"` 语言后端，卸载时自动注销并安全销毁 `lua_State`；
3. **现成本机三方源码直拷（零网络等待！）**：
   - 本机 `Intermediate/_deps/lua_src-src/` 已有完整 **Lua 5.4.7** 源码，复制到 `ThirdParty/lua/`（仅需 32 个核心 `.c` + 头文件 + README，不拷 `lua.c`/`onelua.c`/`testes`/`manual`/`.git`）；
   - 本机 `Intermediate/_deps/sol2-src/include/sol/` 已有完整 **sol2 3.3.1** 头文件，复制到 `ThirdParty/sol2/include/sol/`（连同 `LICENSE.txt`）；
   - **CMake 语言启用**：在 `CMakeLists.txt` 中把 `project(Maho LANGUAGES CXX)` 改为 `project(Maho LANGUAGES C CXX)`（Lua 5.4 是标准 C99）；
   - `lua` 静态库只在 `Plugins/LuaScript/CMakeLists.txt` 里以 `STATIC` 编译并 `PRIVATE` 链接到 `LuaScript.dll`（加 `/W0` 与 `_CRT_SECURE_NO_WARNINGS` 确保主工程 0 Warning），**不导出到任何其他目标**！
4. **零跨插件 `.lib` 导入 & 零三方头泄露**：
   - `Script.dll`：`dumpbin /DEPENDENTS` 仅 `MahoCore.dll + CRT + KERNEL32`；
   - `LuaScript.dll`：`dumpbin /DEPENDENTS` 仅 `MahoCore.dll + CRT + KERNEL32`（静态吸收 Lua 5.4.7，零外部三方 DLL！）；
   - `Script/Public/` 零 `<lua.h>`、零 `<sol/sol.hpp>`、零 `Delegate`、零 `Kind`（类别命名一律用 **`Type`**！）；
5. **项目侧挂接示范（`Projects/DefaultGame/Plugins/ScriptBindings/` 或在 `MahoSandbox` + `EditorApp` 接入）**：
   - 在 `Projects/DefaultGame/Plugins/DefaultGameScript/`（可选或直接在 `EditorApp`/`Scene3DDemo` + `Sandbox` 中验证）通过纯语言无关的 `IScriptService::RegisterNativeFunction(...)` 把引擎日志、ECS 实体查询/变换读写等能力暴露给 Lua 脚本（**项目代码零 `#include <sol/sol.hpp>`、零 `#include <lua.h>`！**），并让 `MahoEditorApp` / `MahoSandbox` 跑通完整 Lua 脚本驱动 + 热重载！
   - 保持 `runtime` 与 `editor` 全 5 矩阵 **0 Error / 0 Warning / 0 Validation Error / 0 Validation Warning**！

---

## 1. 需要新增 / 修改的文件清单

### 新增文件
1. `ThirdParty/lua/`（从 `Intermediate/_deps/lua_src-src/` 拷贝 Lua 5.4.7 核心 C 源码与头文件）
2. `ThirdParty/sol2/include/sol/`（从 `Intermediate/_deps/sol2-src/include/sol/` 拷贝 sol2 3.3.1 头文件）
3. `Plugins/Script/CMakeLists.txt`
4. `Plugins/Script/Public/Script/IScript.h`
5. `Plugins/Script/Private/ScriptModule.cpp`
6. `Plugins/LuaScript/CMakeLists.txt`
7. `Plugins/LuaScript/Private/LuaScriptModule.cpp`
8. `docs/M4_STEP4_2_LUA_SCRIPT_PLAN.md`（本文件）

### 修改文件
1. `CMakeLists.txt`：`project(Maho LANGUAGES C CXX)`
2. `Plugins/CMakeLists.txt`：追加 `add_subdirectory(Script)` 与 `add_subdirectory(LuaScript)`
3. `Samples/Sandbox/CMakeLists.txt` & `Private/Main.cpp`：新增 `TestScriptAndLuaPlugin()`（详见第 3 节）
4. `Samples/EditorApp/CMakeLists.txt` & `Private/Main.cpp`：
   - `StartupModules` 加入 `"Script"` 与 `"LuaScript"`（乱序安装，23 个匿名插件）；
   - 将 `EditorConsole` 或主循环接入 Lua 控制台/热脚本能力验证：在 `--test-assets` / 默认回归中跑一段真实 Lua 脚本（调用引擎原生绑定的 `Maho.Log`、`Maho.GetEntityCount`、`Maho.GetEntityPosition`、`Maho.SetEntityPosition`，真正驱动 ECS 实体运动，并验证运行期 **热卸载/热重装 `LuaScript.dll`** 零崩溃！）；
5. `docs/M4_HANDOFF.md` & `README.md`：记录 `Script` + `LuaScript` 交付与架构图更新。

---

## 2. 精确接口与模块设计

### 2.1 `Plugins/Script/Public/Script/IScript.h`（语言无关纯机制，零 Lua/sol2）

```cpp
enum class EScriptValueType : std::uint8_t
{
	Nil     = 0,
	Bool    = 1,
	Int64   = 2,
	Double  = 3,
	String  = 4,
};

struct FScriptValue
{
	EScriptValueType Type        = EScriptValueType::Nil;
	bool             BoolValue   = false;
	std::int64_t     IntValue    = 0;
	double           DoubleValue = 0.0;
	std::string      StringValue;

	[[nodiscard]] static FScriptValue MakeNil() noexcept { return {}; }
	[[nodiscard]] static FScriptValue MakeBool(bool V) noexcept { ... }
	[[nodiscard]] static FScriptValue MakeInt(std::int64_t V) noexcept { ... }
	[[nodiscard]] static FScriptValue MakeDouble(double V) noexcept { ... }
	[[nodiscard]] static FScriptValue MakeString(std::string V) { ... }

	[[nodiscard]] bool IsNil() const noexcept { return Type == EScriptValueType::Nil; }
	[[nodiscard]] double AsNumber(double Default = 0.0) const noexcept;
	[[nodiscard]] std::int64_t AsInt(std::int64_t Default = 0) const noexcept;
	[[nodiscard]] bool AsBool(bool Default = false) const noexcept;
};

/// @brief 8 字节代次值句柄，引用脚本语言里加载返回的一个脚本对象/表实例（零裸指针 delete！）。
struct FScriptHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FScriptHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FScriptHandle&) const noexcept = default;
};

struct FScriptCallResult
{
	bool         bSucceeded = false;
	FScriptValue ReturnValue;
	std::string  ErrorMessage;
};

/// @brief C++ 侧向任意脚本语言注册的原生函数回调（语言无关，零 sol2/lua 耦合！）。
///        Args = 脚本传入的参数列表；返回值自动封送回脚本。
using FScriptNativeFn = TUniqueFunction<FScriptValue(std::span<const FScriptValue> Args)>;
```

- **`IScriptLanguage`（后端插件实现，例如 `LuaScript.dll` 实现 `"Lua"`）**：
  - `GetName() -> std::string_view`
  - `Initialize(std::string_view ScriptsDirectory) -> bool`
  - `Shutdown() -> void`
  - `IsInitialized() -> bool`
  - `ExecuteString(std::string_view Code, std::string_view ChunkName = {}) -> FScriptCallResult`
  - `ExecuteFile(std::string_view VirtualOrPhysicalPath) -> FScriptCallResult`
  - `LoadModule(std::string_view VirtualOrPhysicalPath, std::string* OutError = nullptr) -> FScriptHandle`（加载返回表/对象的脚本文件，由后端内部用 `Index/Generation` 槽表管理 `sol::object`，**彻底消灭 `new sol::object` 跨 DLL delete**！）
  - `LoadModuleFromString(std::string_view Code, std::string_view ChunkName = {}, std::string* OutError = nullptr) -> FScriptHandle`
  - `ReloadModule(FScriptHandle Handle, std::string_view VirtualOrPhysicalPath, std::string* OutError = nullptr) -> bool`（原地热重载脚本表，保持 `FScriptHandle` 稳定！）
  - `ReleaseModule(FScriptHandle Handle) -> bool`
  - `CallGlobal(std::string_view FunctionName, std::span<const FScriptValue> Args = {}) -> FScriptCallResult`
  - `CallMethod(FScriptHandle Handle, std::string_view MethodName, std::span<const FScriptValue> Args = {}) -> FScriptCallResult`（支持脚本表上的 `obj.fn(...)` / `obj:fn(...)`：先按普通函数 `fn(args...)` 调用，或在表里带 `self` 语义时支持清晰约定——**约定**：`CallMethod(Handle, "OnUpdate", { dt })` 自动把 `Table` 作为第一参 `self` 传入即 `Table:OnUpdate(dt)`，与 Lua 惯例 `function M:OnUpdate(dt)` 100% 吻合！并补 `CallTableFunction` 或统一说明）
  - `RegisterNativeFunction(std::string_view ModuleName, std::string_view FunctionName, FScriptNativeFn Fn) -> bool`（在脚本的 `ModuleName` 全局表下绑定 `FunctionName`，如 `Maho.Log(...)`、`Maho.Add(a, b)`；若 `ModuleName` 为空则挂在全局；若在 `Initialize` 之前注册则排队在 `Initialize` 后自动绑定！）
  - `UnregisterNativeModule(std::string_view ModuleName) -> void`（方便项目插件热卸载前撤掉自己注册的 C++ lambda，防止悬垂代码指针！）
  - `CollectGarbage() -> void`
  - `GetLoadedModuleCount() -> std::size_t`

- **`IScriptService`（`Script.dll` 实现，匿名服务 `GetScriptService()`）**：
  - `RegisterLanguage(IScriptLanguage* Language) -> bool` / `UnregisterLanguage(IScriptLanguage* Language) -> bool`
  - `GetLanguage(std::string_view Name) -> IScriptLanguage*` / `GetActiveLanguage() -> IScriptLanguage*` / `SetActiveLanguage(std::string_view Name) -> bool` / `GetLanguageCount() -> std::size_t`
  - `Initialize(std::string_view ScriptsDirectory = "Scripts") -> bool` / `Shutdown() -> void` / `IsInitialized() -> bool`
  - 便捷转发到 Active Language：`ExecuteString`、`ExecuteFile`、`LoadModule`、`LoadModuleFromString`、`ReloadModule`、`ReleaseModule`、`CallGlobal`、`CallMethod`、`RegisterNativeFunction`、`UnregisterNativeModule`、`CollectGarbage`；
  - **关键自洽设计**：在 `IScriptService::RegisterNativeFunction` 中，如果当前还没有语言后端或后端刚初始化完，直接转发给已注册后端；并且在 `LuaScript.dll` 卸载时 `UnregisterLanguage(this)` 自动把 `ActiveLanguage` 切空或切到剩余后端，**不会悬垂！**

### 2.2 `Plugins/LuaScript/Private/LuaScriptModule.cpp`（唯一含 Lua 5.4.7 + sol2 3.3.1 的 TU）
- **沙箱安全库集合（对齐老 Maho）**：默认打开 `base, package, coroutine, string, table, math, utf8`（**不默认打开 `os` / `io` / `debug`**, 防止恶意脚本直接 `os.execute` 删文件）；
- **UTF-8 路径安全**：用 `IPaths` 解析虚拟/物理路径，并用 UTF-8 `std::filesystem::path(char8_t...)` 读文件内容后交给 `Lua.safe_script(Source, ChunkName)`（彻底避免 MSVC 下 `safe_script_file` 遇到非 ASCII 中文路径 失败的经典大坑！）；
- **`package.path` 同步配置**：指向 `ScriptsDirectory/?.lua` 和 `ScriptsDirectory/?/init.lua`（同样支持 `require`）；
- **原生函数桥接**：`RegisterNativeFunction(Module, Name, Fn)` 把 `FScriptNativeFn` 存在后端自己的表里，并在 `sol::state` 中注册一个 variadic lambda (`sol::variadic_args`)，把每个 Lua 参数转成 `FScriptValue` 调 `Fn`，再把返回的 `FScriptValue` 推回 Lua；
- **错误捕获绝不抛未处理异常/崩溃**：所有 `safe_script` / `sol::protected_function` 调用均检查 `.valid()`，失败时记录 `MAHO_LOG_ERROR("LuaScript", ...)` 并在 `FScriptCallResult::ErrorMessage` 返回精准 Lua 报错栈信息；
- **默认内置 `Maho.LogInfo` / `Maho.LogWarn` / `Maho.LogError`**（或只通过 `Log` 转发 Lua 的 `print(...)` 到 `MAHO_LOG_INFO("Lua", ...)`，非常实用！）。

---

## 3. 验收要求（全部本机实测）

1. **`MahoSandbox` 新增纯 CLI 测试 `TestScriptAndLuaPlugin()`（5 矩阵全绿！）**：
   - 乱序安装 `Script` + `LuaScript`（同时测试只装 `Script` 不装 `LuaScript` 时优雅返回失败不崩）；
   - 测试 `ExecuteString` 算术/字符串/布尔/Nil 返回值与语法错误捕获（`bSucceeded == false` 且 `ErrorMessage` 非空）；
   - 测试 C++ → Lua 原生函数注册（`RegisterNativeFunction("MathEx", "Add3", ...)`）并在 Lua 中调用并验证返回值、多参、字符串回传；
   - 测试 Lua 脚本文件（含中文路径 `Saved/SandboxTest/test_actor.lua`！）的 `LoadModule` → `CallMethod(H, "OnInit", ...)` → `CallMethod(H, "OnUpdate", { 0.5 })` → **`ReloadModule` 原地热重载新逻辑** → 再次 `CallMethod` 断言返回新逻辑结果 → `ReleaseModule` 后旧句柄失效；
   - 测试运行期热卸载 `LuaScript.dll`（`GetLanguageCount() == 0`、`GetActiveLanguage() == nullptr`）→ 重新热装 `LuaScript.dll` → `Initialize` → 再次执行 Lua 成功！
2. **`MahoEditorApp` 接入验证**：
   - 安装 `Script` + `LuaScript`（23 个匿名插件乱序安装）；
   - 通过纯 `IScriptService::RegisterNativeFunction` 注册 `World` 桥接函数（`Game.GetEntityCount`、`Game.GetPositionY`、`Game.SetPositionY` — **零 `#include <sol/sol.hpp>`！**）；
   - 加载一段真实 Lua 行为脚本，在真实帧循环里用 `CallMethod(ActorScript, "OnUpdate", { dt })` 驱动一个 ECS 实体做正弦浮动，并断言实体 Y 坐标确实被 Lua 脚本修改、且运行期正常渲染；
3. **全 5 构建矩阵**（`runtime` D/R/S + `editor` D/R）：**0 Error / 0 Warning**；
4. **PE 导入表 & 头文件隔离硬核核查**：
   - `Script.dll`：`MahoCore.dll + CRT + KERNEL32`（零 Lua/sol2）；
   - `LuaScript.dll`：`MahoCore.dll + CRT + KERNEL32`（静态吸收 Lua 5.4.7，零外部三方 DLL、零跨插件 `.lib`）；
   - `Plugins/Script/Public/` 零 `lua`/`sol`/`Delegate`/`Kind`；`Engine/Core/` 与 `Engine/Runtime/` 零改动；
5. **全量既有回归全部 PASS**：`MahoSandbox` ×5、`MahoEditorApp`（Desktop/Mobile/Release/Headless）、`MahoScene3DDemo`、`MahoRHIDemo`、`MahoWindowDemo` 全部 **0 Failures / 0 Validation Error / 0 Validation Warning**；更新 `docs/M4_HANDOFF.md` 与 `README.md`。
