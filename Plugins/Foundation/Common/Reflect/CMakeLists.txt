# `Reflect.dll` -- the lightweight, UHT-free reflection table (`IReflectRegistry`).
#
# Purity (verified with `dumpbin /DEPENDENTS`):
#   - **No third-party, no cross-plugin `.lib`.** `PRIVATE_DEPS` lists only `Log.Interfaces`, a
#     header-only INTERFACE target that carries an include path and never a DLL import library, so
#     `Reflect.dll` sees `MahoCore.dll`, `KERNEL32.dll` and the CRT -- nothing else.
#   - **No `Math`, no `Asset`, no `Windows.h`.** `Public/Reflect/IReflect.h` describes vectors and guids
#     by their BYTE LAYOUT (2/3/4 contiguous floats, 2 contiguous uint64_t) instead of including the
#     engine's math / asset headers, so any plugin can use it without dragging a dependency along.
#   - `Log` is a RUNTIME dependency (three informational lines); the table itself is pure data.
maho_add_plugin(
	NAME Reflect
	TYPE Runtime
	HEADERS
		Public/Reflect/IReflect.h
	SOURCES
		Private/ReflectModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)