# Maho — 插件边界重构执行文档（彻底清空 `Engine/` 中的业务概念）

> **目标读者**：新开窗口的 AI / 开发者。  
> **重构背景**：Step 2.1 虽然已通过全矩阵测试，但沿用了 M1 遗留的全局 `Engine/Interfaces/` 与 `Engine/Plugins/` 目录布局，导致 `Math` / `SceneMirror` / `World` / `RHI` / `Render` 等游戏与渲染业务概念被放进了 `Engine/` 下，且 `MahoRuntime` 链接了大杂烩目标 `MahoInterfaces`，破坏了 **“Engine 纯底座零业务假设，一切具体功能皆独立插件”** 的架构边界。  
> **本任务目标**：在不破坏匿名 DLL 热插拔（零跨插件 `.lib` 链接）的前提下，彻底拆散 `Engine/Interfaces/` 与 `Engine/Plugins/`，将所有功能插件及其 `Public/` 接口头全部归位到顶层 `Plugins/`，让 `Engine/` 里只剩纯粹的 `Core/` 与 `Runtime/`。

---

## 0. 必须死守的架构铁律

1. **`Engine/` 绝对边界**：
   - `Engine/Core/`（`MahoCore.dll`）：零第三方依赖，零业务概念，不依赖任何插件或插件接口（只包含 `Base/`、`Module/`、`Task/`）。
   - `Engine/Runtime/`（`MahoRuntime.dll`）：极简宿主壳，**仅**可按需引用通用基础设施插件的纯头文件接口（`Config.Interfaces`、`Log.Interfaces`、`Platform.Interfaces`），**绝不得引用或可见** `Math`、`SceneMirror`、`World`、`RHI`、`Render` 等业务/渲染域接口。
   - **彻底删除** `Engine/Interfaces/` 与 `Engine/Plugins/` 两个目录（不要留空壳或兼容转发头）。
2. **零跨插件 `.lib` 链接（匿名插件红线不变）**：
   - 每个插件自己持有自己的 `Public/<PluginName>/IXxx.h`，通过 CMake 自动生成的纯头文件 `INTERFACE` 目标 `<PluginName>.Interfaces` 对外暴露；
   - 消费者插件 / 宿主 / Sample **只能链接 `<PluginName>.Interfaces`**（纯 include 路径，**绝不链接 `<PluginName>` 动态库 / `.lib`**）；
   - 构建顺序仍仅用 `add_dependencies(MyExe World Log ...)` 保证 DLL 输出在可执行文件同目录，运行期一律通过 `FModuleManager::InstallBatch` + `Maho::GetService<IXxx>()` 匿名解析。
3. **仅做边界归位，不改既有业务行为**：
   - 不提前实现 `RHI.dll` / `Render.dll` / `MeshFeature.dll`；
   - 原有 M0 / M1 / Step 2.1 的全部测试用例与断言数量必须 100% 保留并通过。

---

## 1. 重构后的目标目录树

```text

├── CMakeLists.txt
├── cmake/
│   ├── MahoBuildConfig.cmake
│   ├── MahoPlugin.cmake                         # 升级：自动生成 <Name>.Interfaces + 新增 maho_add_interface_plugin()
│   └── PluginApi.h.in
├── Engine/                                      # 纯引擎底座（彻底清空业务概念）
│   ├── Core/                                    # MahoCore.dll（不动）
│   └── Runtime/                                 # MahoRuntime.dll（仅引用 Config/Log/Platform.Interfaces）
├── Plugins/                                     # 所有具体功能全部平级外挂为插件
│   ├── CMakeLists.txt                           # 统一挂接 Common / Platform / Math / GameEngine
│   ├── Common/
│   │   ├── CMakeLists.txt
│   │   ├── Paths/
│   │   │   ├── CMakeLists.txt
│   │   │   ├── Public/Paths/IPaths.h
│   │   │   └── Private/PathsModule.cpp
│   │   ├── Name/
│   │   │   ├── CMakeLists.txt
│   │   │   ├── Public/Name/IName.h
│   │   │   └── Private/NameModule.cpp
│   │   ├── Config/
│   │   │   ├── CMakeLists.txt
│   │   │   ├── Public/Config/IConfig.h
│   │   │   └── Private/ConfigModule.cpp
│   │   └── Log/
│   │       ├── CMakeLists.txt
│   │       ├── Public/Log/ILog.h
│   │       └── Private/LogModule.cpp
│   ├── Platform/
│   │   ├── CMakeLists.txt
│   │   ├── Public/Platform/IPlatform.h
│   │   └── Private/PlatformModule.cpp
│   ├── Math/                                    # 纯头文件数学插件（无 DLL，INTERFACE-only）
│   │   ├── CMakeLists.txt
│   │   └── Public/Math/IMath.h
│   └── GameEngine/                              # 游戏与渲染插件套件（Engine 层完全不可见）
│       ├── CMakeLists.txt
│       ├── SceneMirror/                         # 纯接口协议插件（无 DLL，INTERFACE-only）
│       │   ├── CMakeLists.txt
│       │   └── Public/SceneMirror/ISceneMirror.h
│       ├── World/                               # World.dll + World.Interfaces
│       │   ├── CMakeLists.txt
│       │   ├── Public/World/IWorld.h
│       │   └── Private/WorldModule.cpp
│       ├── RHI/                                 # Step 2.1 先提供 RHI.Interfaces；Step 2.2 在此补 Private/ + RHI.dll
│       │   ├── CMakeLists.txt
│       │   └── Public/RHI/IRHI.h
│       └── Render/                              # Step 2.1 先提供 Render.Interfaces；Step 2.3 在此补 Private/ + Render.dll
│           ├── CMakeLists.txt
│           └── Public/Render/IRender.h
└── Samples/
    ├── SandboxInterfaces/ & SandboxPlugin/ & Sandbox/
    └── WindowDemo/
```

---

## 2. CMake 插件设施升级（`cmake/MahoPlugin.cmake`）

在 `cmake/MahoPlugin.cmake` 中做以下两处干净扩展：

### 2.1 新增 `maho_add_interface_plugin(...)`
用于纯头文件插件（如 `Math`、`SceneMirror`）或“接口已冻结、实现待下阶段补齐”的插件接口目标（如 `RHI.Interfaces`、`Render.Interfaces`）：

```cmake
# Usage:
#   maho_add_interface_plugin(
#       NAME       Math                       # 目标名，如 Math / SceneMirror / RHI.Interfaces
#       HEADERS    Public/Math/IMath.h ...    # 可选
#       DEPS       ...                        # 可选：传递的其他 INTERFACE 目标（禁止传入动态库 .lib）
#       NO_CORE                               # 可选：不默认传递 MahoCore（如纯数学库 Math 甚至可不需要 MahoCore）
#   )
function(maho_add_interface_plugin)
	set(options NO_CORE)
	set(oneValueArgs NAME)
	set(multiValueArgs HEADERS DEPS)
	cmake_parse_arguments(ARG "${options}" "${oneValueArgs}" "${multiValueArgs}" ${ARGN})

	if(NOT ARG_NAME)
		message(FATAL_ERROR "maho_add_interface_plugin: NAME is required.")
	endif()

	add_library(${ARG_NAME} INTERFACE ${ARG_HEADERS})
	target_include_directories(${ARG_NAME} INTERFACE
		"${CMAKE_CURRENT_SOURCE_DIR}/Public"
	)
	target_compile_features(${ARG_NAME} INTERFACE cxx_std_20)

	if(NOT ARG_NO_CORE)
		target_link_libraries(${ARG_NAME} INTERFACE MahoCore)
	endif()

	if(ARG_DEPS)
		target_link_libraries(${ARG_NAME} INTERFACE ${ARG_DEPS})
	endif()
endfunction()
```

### 2.2 升级 `maho_add_plugin(...)`
保留原有参数完全兼容，新增两个清晰参数，并自动创建 `<Name>.Interfaces` 纯头文件目标：

- 新增参数：
  - `INTERFACE_DEPS`：本插件 `Public/` 头文件自身依赖的其他插件接口目标（传递到 `<Name>.Interfaces`，同时也给插件自身可见）；
  - `PRIVATE_DEPS`：仅本插件 `Private/` 实现文件用到的其他插件接口目标或系统库（不对外传递）。
  - 选项 `NO_INTERFACE_TARGET`：给 `MahoCore`、`MahoRuntime`、`SandboxPlugin` 等不需要自动生成 `<Name>.Interfaces` 的目标使用（也可仅在存在 `Public/` 目录或未设 `NO_INTERFACE_TARGET` 时自动生成；推荐默认对非 `NO_CORE` 且存在 `${CMAKE_CURRENT_SOURCE_DIR}/Public` 目录的插件自动生成 `<Name>.Interfaces`，这样 `MahoCore` / `SandboxPlugin` 不受影响，且极度直观！）。
- 自动生成规则：
  - 当 `${CMAKE_CURRENT_SOURCE_DIR}/Public` 存在、且未传入 `NO_INTERFACE_TARGET`、且目标 `${ARG_NAME}.Interfaces` 尚未定义时：
    ```cmake
    add_library(${ARG_NAME}.Interfaces INTERFACE)
    target_include_directories(${ARG_NAME}.Interfaces INTERFACE
        "${CMAKE_CURRENT_SOURCE_DIR}/Public"
    )
    target_compile_features(${ARG_NAME}.Interfaces INTERFACE cxx_std_20)
    if(NOT ARG_NO_CORE)
        target_link_libraries(${ARG_NAME}.Interfaces INTERFACE MahoCore)
    endif()
    if(ARG_INTERFACE_DEPS)
        target_link_libraries(${ARG_NAME}.Interfaces INTERFACE ${ARG_INTERFACE_DEPS})
    endif()
    ```
  - 插件动态库 `${ARG_NAME}` 自身：
    - 若有 `ARG_INTERFACE_DEPS`，链接 `PRIVATE ${ARG_INTERFACE_DEPS}`；
    - 若有 `ARG_PRIVATE_DEPS`，链接 `PRIVATE ${ARG_PRIVATE_DEPS}`；
    - 重点：**`${ARG_NAME}.Interfaces` 绝对不得链接 `${ARG_NAME}`！** 这样消费者写 `target_link_libraries(Consumer PRIVATE World.Interfaces)` 永远只会获得 `World/Public/` 及其传递的接口头文件目录，**绝对零 `World.lib` 链接**。

---

## 3. 逐文件搬迁与 `#include` 路径映射表

### 3.1 文件移动清单

| 原路径（删除） | 新路径 |
|---|---|
| `Engine/Interfaces/Public/Interfaces/IPaths.h` | `Plugins/Common/Paths/Public/Paths/IPaths.h` |
| `Engine/Interfaces/Public/Interfaces/IName.h` | `Plugins/Common/Name/Public/Name/IName.h` |
| `Engine/Interfaces/Public/Interfaces/IConfig.h` | `Plugins/Common/Config/Public/Config/IConfig.h` |
| `Engine/Interfaces/Public/Interfaces/ILog.h` | `Plugins/Common/Log/Public/Log/ILog.h` |
| `Engine/Interfaces/Public/Interfaces/IPlatform.h` | `Plugins/Platform/Public/Platform/IPlatform.h` |
| `Engine/Interfaces/Public/Interfaces/IMath.h` | `Plugins/Math/Public/Math/IMath.h` |
| `Engine/Interfaces/Public/Interfaces/ISceneMirror.h` | `Plugins/GameEngine/SceneMirror/Public/SceneMirror/ISceneMirror.h` |
| `Engine/Interfaces/Public/Interfaces/IWorld.h` | `Plugins/GameEngine/World/Public/World/IWorld.h` |
| `Engine/Interfaces/Public/Interfaces/IRHI.h` | `Plugins/GameEngine/RHI/Public/RHI/IRHI.h` |
| `Engine/Interfaces/Public/Interfaces/IRender.h` | `Plugins/GameEngine/Render/Public/Render/IRender.h` |
| `Engine/Plugins/Common/Paths/Private/PathsModule.cpp` | `Plugins/Common/Paths/Private/PathsModule.cpp` |
| `Engine/Plugins/Common/Name/Private/NameModule.cpp` | `Plugins/Common/Name/Private/NameModule.cpp` |
| `Engine/Plugins/Common/Config/Private/ConfigModule.cpp` | `Plugins/Common/Config/Private/ConfigModule.cpp` |
| `Engine/Plugins/Common/Log/Private/LogModule.cpp` | `Plugins/Common/Log/Private/LogModule.cpp` |
| `Engine/Plugins/Platform/Private/PlatformModule.cpp` | `Plugins/Platform/Private/PlatformModule.cpp` |
| `Engine/Plugins/World/Private/WorldModule.cpp` | `Plugins/GameEngine/World/Private/WorldModule.cpp` |
| 整个 `Engine/Interfaces/` 目录 | **彻底删除** |
| 整个 `Engine/Plugins/` 目录 | **彻底删除** |

### 3.2 `#include` 替换映射（全仓统一）

| 旧 include | 新 include |
|---|---|
| `#include <Interfaces/IPaths.h>` | `#include <Paths/IPaths.h>` |
| `#include <Interfaces/IName.h>` | `#include <Name/IName.h>` |
| `#include <Interfaces/IConfig.h>` | `#include <Config/IConfig.h>` |
| `#include <Interfaces/ILog.h>` | `#include <Log/ILog.h>` |
| `#include <Interfaces/IPlatform.h>` | `#include <Platform/IPlatform.h>` |
| `#include <Interfaces/IMath.h>` | `#include <Math/IMath.h>` |
| `#include <Interfaces/ISceneMirror.h>` | `#include <SceneMirror/ISceneMirror.h>` |
| `#include <Interfaces/IWorld.h>` | `#include <World/IWorld.h>` |
| `#include <Interfaces/IRHI.h>` | `#include <RHI/IRHI.h>` |
| `#include <Interfaces/IRender.h>` | `#include <Render/IRender.h>` |

> 迁移完后全仓 `grep` 检查：`Maho` 源码中（不含旧归档文档）不得再出现任何 `Interfaces/` 头路径或 `MahoInterfaces` 目标名。

---

## 4. 各目录 `CMakeLists.txt` 精确配置

1. **`CMakeLists.txt`**：
   ```cmake
   add_subdirectory(Engine/Core)
   add_subdirectory(Plugins)
   add_subdirectory(Engine/Runtime)

   if(MAHO_BUILD_SAMPLES)
       add_subdirectory(Samples/SandboxPlugin)
       add_subdirectory(Samples/Sandbox)
       add_subdirectory(Samples/WindowDemo)
   endif()
   ```
   > 注意 `add_subdirectory(Plugins)` 放在 `Engine/Runtime` 之前，确保 `Config.Interfaces` / `Log.Interfaces` / `Platform.Interfaces` 在配置 `MahoRuntime` 时已存在。

2. **`Engine/Runtime/CMakeLists.txt`**：
   - `NO_INTERFACE_TARGET`
   - `DEPS` 改为 `Platform.Interfaces`（`EngineRuntime.h` 用到 `FWindowDesc`）；
   - `PRIVATE_DEPS` 加上 `Config.Interfaces Log.Interfaces`（仅 `EngineRuntime.cpp` 用到）；
   - **验证**：`MahoRuntime` 的 include 路径里完全不包含 `Math`、`SceneMirror`、`World`、`RHI`、`Render`！

3. **`Plugins/CMakeLists.txt`**：
   ```cmake
   add_subdirectory(Common)
   add_subdirectory(Platform)
   add_subdirectory(Math)
   add_subdirectory(GameEngine)
   ```

4. **`Plugins/Common/` 下 4 个插件**：
   - `Paths`：`HEADERS Public/Paths/IPaths.h`，无额外依赖；
   - `Name`：`HEADERS Public/Name/IName.h`，无额外依赖；
   - `Config`：`HEADERS Public/Config/IConfig.h`，`PRIVATE_DEPS Paths.Interfaces`；
   - `Log`：`HEADERS Public/Log/ILog.h`，`PRIVATE_DEPS Paths.Interfaces Config.Interfaces`；

5. **`Plugins/Platform/CMakeLists.txt`**：
   - `HEADERS Public/Platform/IPlatform.h`，`PRIVATE_DEPS Log.Interfaces`（以及 Win32 下的 `user32 shell32`）。

6. **`Plugins/Math/CMakeLists.txt`**：
   ```cmake
   maho_add_interface_plugin(
       NAME Math
       NO_CORE
       HEADERS
           Public/Math/IMath.h
   )
   ```
   > 纯数学库甚至不强绑定 `MahoCore`，真正做到零冗余耦合！

7. **`Plugins/GameEngine/CMakeLists.txt`**：
   ```cmake
   add_subdirectory(SceneMirror)
   add_subdirectory(World)
   add_subdirectory(RHI)
   add_subdirectory(Render)
   ```

8. **`Plugins/GameEngine/SceneMirror/CMakeLists.txt`**：
   ```cmake
   maho_add_interface_plugin(
       NAME SceneMirror
       HEADERS
           Public/SceneMirror/ISceneMirror.h
       DEPS
           Math
   )
   ```

9. **`Plugins/GameEngine/World/CMakeLists.txt`**：
   ```cmake
   maho_add_plugin(
       NAME World
       TYPE Runtime
       HEADERS
           Public/World/IWorld.h
       SOURCES
           Private/WorldModule.cpp
       INTERFACE_DEPS
           Math
           SceneMirror
       PRIVATE_DEPS
           Log.Interfaces
   )
   ```

10. **`Plugins/GameEngine/RHI/CMakeLists.txt`**（Step 2.2 将直接在此文件追加 `maho_add_plugin(NAME RHI ...)`）：
    ```cmake
    maho_add_interface_plugin(
        NAME RHI.Interfaces
        HEADERS
            Public/RHI/IRHI.h
    )
    ```

11. **`Plugins/GameEngine/Render/CMakeLists.txt`**（Step 2.3 将直接在此文件追加 `maho_add_plugin(NAME Render ...)`）：
    ```cmake
    maho_add_interface_plugin(
        NAME Render.Interfaces
        HEADERS
            Public/Render/IRender.h
        DEPS
            Math
            RHI.Interfaces
    )
    ```

12. **`Samples/WindowDemo/CMakeLists.txt`**：
    - `target_link_libraries(MahoWindowDemo PRIVATE MahoRuntime Paths.Interfaces Name.Interfaces Config.Interfaces Log.Interfaces Platform.Interfaces)`；
    - `add_dependencies(MahoWindowDemo Paths Name Config Log Platform)`（保持零插件 `.lib` 链接）。

13. **`Samples/Sandbox/CMakeLists.txt`**：
    - `target_link_libraries(MahoSandbox PRIVATE MahoCore Math SceneMirror World.Interfaces RHI.Interfaces Render.Interfaces Platform.Interfaces)`；
    - `add_dependencies(MahoSandbox SandboxPlugin Paths Config Log World)`（保持零插件 `.lib` 链接）。

---

## 5. 文档同步更新（防止后续 Step 2.2 / 2.3 再次走歪）

重构编译通过后，同步更新 **`docs/M2_HANDOFF.md`** 中受影响的路径说明：
- 更新 1.2 节目录树：反映 `Engine/{Core,Runtime}` + 顶层 `Plugins/{Common,Platform,Math,GameEngine/{SceneMirror,World,RHI,Render}}`；
- 更新第 2 节第 3 条与第 3 节模块路径：明确**每个插件在自身 `Public/<PluginName>/` 下维护纯接口，并通过 `<PluginName>.Interfaces` 零 `.lib` 暴露**；
- 标明 Step 2.2 的 `RHI.dll` 写在 `Plugins/GameEngine/RHI/`，Step 2.3 的 `Render.dll` / `MeshFeature.dll` 写在 `Plugins/GameEngine/Render/` 与 `Plugins/GameEngine/MeshFeature/`。

---

## 6. 本机验收与边界核查清单

> **提醒**：本次涉及目录大幅移动，请先清理或重新 configure 预设缓存目录（或直接重新运行 `cmake --preset`），确认没有残留旧 `.vcxproj` 引用旧路径。

```powershell
cd Maho

# 1. 静态边界检查：确认 Engine/ 下彻底没有 Interfaces/ 和 Plugins/，且无任何残留 #include <Interfaces/
Test-Path Engine\Interfaces   # 必须为 False
Test-Path Engine\Plugins      # 必须为 False

# 2. 重新配置并编译全 5 组合矩阵（0 Error / 0 Warning）
cmake --preset runtime
cmake --build --preset runtime-debug
cmake --build --preset runtime-release
cmake --build --preset runtime-shipping

cmake --preset editor
cmake --build --preset editor-debug
cmake --build --preset editor-release

# 3. 运行全矩阵测试（全部 0 failures）
.\build\runtime\bin\Debug\MahoSandbox.exe
.\build\runtime\bin\Release\MahoSandbox.exe
.\build\runtime\bin\Shipping\MahoSandbox.exe

.\build\runtime\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --headless --frames=10
.\build\runtime\bin\Debug\MahoWindowDemo.exe --frames=10
.\build\runtime\bin\Shipping\MahoWindowDemo.exe --cli-only --frames=10
.\build\runtime\bin\Shipping\MahoWindowDemo.exe --headless --frames=10

.\build\editor\bin\Debug\MahoSandbox.exe
.\build\editor\bin\Release\MahoSandbox.exe
.\build\editor\bin\Debug\MahoWindowDemo.exe --cli-only --frames=10
.\build\editor\bin\Debug\MahoWindowDemo.exe --headless --frames=10

# 4. 匿名插件零导入硬核验证（确认 EXE / World.dll 的导入表不含任何业务插件 DLL）
# 在 VS 开发者工具或通过 dumpbin /IMPORTS 验证：
#   - build\runtime\bin\Debug\World.dll       -> 仅依赖 MahoCore.dll + 系统运行库，不含 Log.dll
#   - build\runtime\bin\Debug\MahoSandbox.exe -> 仅依赖 MahoCore.dll + 系统运行库，不含 World.dll / Log.dll / SandboxPlugin.dll
#   - build\runtime\bin\Debug\MahoWindowDemo.exe -> 仅依赖 MahoCore.dll + MahoRuntime.dll + 系统运行库，不含 Platform.dll / Log.dll
```

---

## 7. 完成定义（DoD）

- [ ] `Engine/` 下仅存在 `Core/` 与 `Runtime/`，`Engine/Interfaces/` 与 `Engine/Plugins/` 已彻底删除；
- [ ] 所有插件及其 `Public/` 接口头全部归位到 `Plugins/`（`Common/`、`Platform/`、`Math/`、`GameEngine/{SceneMirror,World,RHI,Render}`）；
- [ ] `MahoPlugin.cmake` 已支持 `maho_add_interface_plugin()` 与自动生成 `<Name>.Interfaces` 纯头文件目标；
- [ ] `MahoCore` 与 `MahoRuntime` 彻底不感知 `Math` / `SceneMirror` / `World` / `RHI` / `Render`；
- [ ] 全 5 构建矩阵（`runtime` Debug/Release/Shipping + `editor` Debug/Release）0 Error / 0 Warning，全部测试 0 Failure；
- [ ] 导入表核查通过（零跨插件 `.lib` 静态导入）；
- [ ] `docs/M2_HANDOFF.md` 已同步更新为新目录规范。
