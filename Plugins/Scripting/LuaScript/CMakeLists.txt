# `LuaScript.dll` — the Lua 5.4.7 + sol2 3.x language backend (ANONYMOUS: no `Public/`, no interface
# target, nothing importable). It is the ONLY target in the whole build that sees Lua or sol2.
#
# Two rules make "zero third-party leakage" structural rather than aspirational:
#   1. The Lua sources are built as a PRIVATE static library (`MahoLua`) and linked PRIVATE into this
#      DLL only -- no other target can name it, so no `.lib` and no `#include <lua.h>` can spread.
#   2. `ThirdParty/sol2/include` and `ThirdParty/lua` are PRIVATE include directories: they are not on
#      any INTERFACE, so `Script.dll`, a project plugin or a sample can never inherit them.
#
# `/W0` + `_CRT_SECURE_NO_WARNINGS` on the C library: Lua 5.4 is upstream C99 and is compiled exactly
# as shipped, which keeps the engine's own 0-warning bar meaningful (it covers OUR code, not theirs).

set(MAHO_LUA_ROOT "${CMAKE_SOURCE_DIR}/ThirdParty/lua")

file(GLOB MAHO_LUA_SOURCES CONFIGURE_DEPENDS "${MAHO_LUA_ROOT}/*.c")

add_library(MahoLua STATIC ${MAHO_LUA_SOURCES})
target_include_directories(MahoLua PUBLIC "${MAHO_LUA_ROOT}")
maho_group_sources(MahoLua)

# Lua 5.4 is C99; the project's C++ standard (C++20) does not apply to these sources.
set_target_properties(MahoLua PROPERTIES
	C_STANDARD 99
	C_STANDARD_REQUIRED ON
	C_EXTENSIONS OFF
	# The Shipping configuration is custom, so the default MSVC runtime selection does not apply to C:
	# pin the dynamic CRT explicitly or a Shipping build would mix `/MT` Lua with `/MD` C++.
	MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>DLL"
)

if(MSVC)
	# Upstream Lua warnings are silenced wholesale; the engine's `/W4` applies to the engine.
	target_compile_options(MahoLua PRIVATE /W0)
	target_compile_definitions(MahoLua PRIVATE _CRT_SECURE_NO_WARNINGS)
else()
	target_compile_options(MahoLua PRIVATE -w)
endif()

maho_add_plugin(
	NAME LuaScript
	TYPE Runtime
	SOURCES
		Private/LuaScriptModule.cpp
	PRIVATE_DEPS
		Script.Interfaces
		Log.Interfaces
		VFS.Interfaces
)

# PRIVATE: neither include path nor the Lua static library escapes this DLL.
target_include_directories(LuaScript PRIVATE
	"${CMAKE_SOURCE_DIR}/ThirdParty/sol2/include"
	"${MAHO_LUA_ROOT}"
)
target_link_libraries(LuaScript PRIVATE MahoLua)