# Anonymous declarative-AI plugin (`AI.dll`): flat StateTree IR runner + classic BehaviorTree runner +
# perception memory + EQS grid scoring.
#
# Zero graph VM, zero scripting runtime: a state / node is a plain value in a flat array and a task is a
# move-only `TUniqueFunction` the HOST binds by name (a C++ lambda and a Lua-backed closure are the same
# thing here, and `AI.dll` links neither). The only headers it needs are `Math` (value vectors), the
# header-only `Core/Base/UniqueFunction.h` (already inside MahoCore) and the header-only `Log.Interfaces`
# whose macros resolve through the service registry and therefore cost zero link dependency.
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IAIService` header, and `dumpbin /DEPENDENTS AI.dll` stays MahoCore + KERNEL32 + MSVC CRT.
maho_add_plugin(
	NAME AI
	TYPE Runtime
	HEADERS
		Public/AI/IAI.h
	SOURCES
		Private/AIModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
