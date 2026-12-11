# Editor-only, third-party-free MCP server (`MahoMCP.dll`, `TYPE Editor`).
#
# The whole point of this plugin is that it adds NO dependency to the engine graph:
#
#   1. **Zero third-party library.** The JSON codec (`Private/MiniJson.h`) is hand-written RFC-8259,
#      and the sockets are the OS's own `ws2_32` -- there is no `nlohmann/json`, no HTTP server, no
#      `asio`, no `cpp-httplib`. `dumpbin /DEPENDENTS MahoMCP.dll` is therefore
#      `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`, which is what lets the agent surface ship
#      inside the engine binary set instead of next to it.
#   2. **Zero cross-plugin `.lib`.** Every `PRIVATE_DEPS` entry below is a header-only
#      `*.Interfaces` target (include paths, never an import library); the plugin resolves every
#      service through `Maho::GetService<T>()` at CALL time, so an uninstalled plugin turns the
#      matching tools into a clean `isError` result rather than a link-time/load-time requirement.
#   3. **A `Runtime` configure never sees it.** `maho_add_plugin(TYPE Editor)` prints one
#      `[Maho] Skipping Editor-only plugin` line and creates no target, so `build/runtime/bin` cannot
#      contain a single `*MCP*` artefact -- a build-system property, not a checklist item.
#
# `ws2_32` is linked PRIVATE and only on Windows: it is an OS library, not a bundled dependency.
maho_add_plugin(
	NAME MahoMCP
	TYPE Editor
	HEADERS
		Public/MahoMCP/IMCP.h
	SOURCES
		Private/MahoMCPModule.cpp
		Private/MiniJson.h
		Private/McpTransport.h
		Private/McpTools.h
		Private/PerfCollector.h
	# `IMCP.h` includes ONLY `<Core/Module/ServiceRegistry.h>`, so the public interface target carries
	# no include path of its own; everything below is implementation-only (Private/).
	PRIVATE_DEPS
		Asset.Interfaces
		AssimpImporter.Interfaces
		# `Diag.Interfaces` is a pure header (`Diag/IDiag.h` + `Maho::GetDiagService()`), so the
		# `inspect.diag_snapshot` tool and the `maho://diag/counters` resource see every subsystem counter
		# WITHOUT adding an import edge: `dumpbin /DEPENDENTS MahoMCP.dll` cannot list `Diag.dll`.
		Diag.Interfaces
		GPUDriven.Interfaces
		Archive.Interfaces
		Components
		ECS.Interfaces
		GameWorld.Interfaces
		Log.Interfaces
		# Stage 4: the typed Material IR (`IMaterialService` + `.mmat` / `.mmatinst` value types). The
		# target is header-only -- an include path plus `MahoCore`, never an import library -- so
		# `dumpbin /DEPENDENTS MahoMCP.dll` stays `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
		Material.Interfaces
		Math
		Paths.Interfaces
		Render.Interfaces
		RenderKit.Interfaces
		Script.Interfaces
		StandardAssets.Interfaces
		Transaction.Interfaces
		VFS.Interfaces
)

# The ONE OS library of the plugin (Winsock2). PRIVATE, so it never becomes a consumer's problem.
# `TARGET` guard: a `Runtime` configure skips the plugin entirely (`maho_add_plugin` returns before
# creating the target), so this file must not assume the target exists.
if(WIN32 AND TARGET MahoMCP)
	target_link_libraries(MahoMCP PRIVATE ws2_32)
endif()