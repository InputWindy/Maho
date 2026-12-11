# `Script.dll` — the language-agnostic scripting HOST.
#
# Zero third-party code: no `<lua.h>`, no `<sol/sol.hpp>`, no Lua `.lib`. The only thing this plugin
# exports is the header-only `Script.Interfaces` target (include path + MahoCore), which is how a
# consumer reaches `IScriptService` / `IScriptLanguage` without linking this DLL.
#
# `Log.Interfaces` is a PRIVATE dependency: `IScript.h` itself needs nothing but `Core/`, and the log
# calls in `ScriptModule.cpp` must not become a transitive include requirement of every consumer.
maho_add_plugin(
	NAME Script
	TYPE Runtime
	HEADERS
		Public/Script/IScript.h
	SOURCES
		Private/ScriptModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)