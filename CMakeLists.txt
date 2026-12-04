# Maho — five physical layers, one direction each (arrow = configured/linked later):
#   Engine/Core        MahoCore.dll   : type-agnostic infrastructure only
#   Engine/Runtime     MahoRuntime.dll: the thin host shell, depends on MahoCore and NOTHING else
#   Plugins/           the engine-mechanism plugins                             [no app assumption]
#   Projects/DefaultGame/  every concrete game / standard-asset / render-kit / editor plugin
#   Samples/           the executables that host a project
#
# `Engine/Core -> Engine/Runtime -> Plugins -> Projects/DefaultGame -> Samples`. `Engine/` and `Plugins/`
# never see `Projects/`: the project side includes downward, and the samples are the only place a
# project and the engine meet.
cmake_minimum_required(VERSION 3.25)

# `C` is enabled for exactly one reason: the Lua 5.4.7 sources vendored under `ThirdParty/lua/` are
# C99 and are compiled into a private static library of `LuaScript.dll` (see `Plugins/LuaScript`).
# No engine translation unit is C.
project(Maho LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Unified output directories: every executable and plugin DLL lands side by side
# so runtime dynamic loading needs zero PATH hacks.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(MahoBuildConfig)
include(MahoPlugin)
include(MahoSolutionTree)

option(MAHO_BUILD_SAMPLES "Build sample and verification targets under Samples/" ON)

# Engine/ holds ONLY the pure base: Core (MahoCore.dll) + Runtime (the thin host shell).
add_subdirectory(Engine/Core)

# STRICT one-way layer order: Core -> Runtime -> Plugins -> Projects -> Samples.
# Engine/Runtime is configured BEFORE Plugins on purpose: MahoRuntime may only see `MahoCore`, so any
# plugin include added there fails at configure/compile time instead of silently re-coupling the layer.
add_subdirectory(Engine/Runtime)

# `Plugins/` contains the pure mechanism plugins and nothing else.
add_subdirectory(Plugins)

# The project side: every concrete asset type and the 3D render kit. It links the engine plugins'
# header-only `.Interfaces` targets (never a `.lib`), so it is configured after them.
add_subdirectory(Projects/DefaultGame)

# 《几猫》: a SECOND, independent game project. It is configured after `DefaultGame` for the same
# header-only-interface reason, but it shares nothing with it -- `JimaoRender.dll` owns its own vertex
# factory, render targets and material table, and imports no `DefaultGame` target in any form.
add_subdirectory(Projects/JimaoGame)

add_subdirectory(Projects/FantasyWorld)

if(MAHO_BUILD_SAMPLES)
	add_subdirectory(Samples/SandboxPlugin)
	add_subdirectory(Samples/Sandbox)
	add_subdirectory(Samples/WindowDemo)
	add_subdirectory(Samples/RHIDemo)
	add_subdirectory(Samples/Scene3DDemo)
	# The AI-native agent host (`MahoAgentHost.exe`). Its own CMakeLists returns immediately unless
	# MAHO_TARGET_TYPE == Editor, so a Runtime configure generates no extra target at all (and therefore
	# never produces a `*AgentHost*` artefact in build/runtime/bin).
	add_subdirectory(Samples/AgentHost)
endif()

# Generates the Visual Studio solution folders from the real directory tree (must run after the
# last add_subdirectory, so every target -- including ThirdParty/assimp and the samples -- exists).
maho_apply_solution_tree()