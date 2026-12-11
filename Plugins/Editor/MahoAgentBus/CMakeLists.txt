# Editor-only, third-party-free high-concurrency agent bus (`MahoAgentBus.dll`, `TYPE Editor`).
#
# What this plugin adds to the engine graph: **nothing**. Every dependency below is a header-only
# `*.Interfaces` target (include paths, never an import library), and every service is resolved through
# `Maho::GetService<T>()` at CALL time:
#
#   1. **Zero third-party library.** The transport is the OS's own `ws2_32` (Winsock2) driven by a real
#      I/O Completion Port. There is no `asio`, no `libuv`, no `flatbuffers`, no HTTP stack.
#      `dumpbin /DEPENDENTS MahoAgentBus.dll` is therefore
#      `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
#   2. **Zero cross-plugin `.lib`.** `Terrain` / `PCGScatter` / `GameWorld` / `ECS` appear ONLY as their
#      header-only interface targets; an uninstalled plugin turns the matching request into a clean
#      `Unsupported` reply instead of a link-time / load-time requirement.
#   3. **A `Runtime` configure never sees it.** `maho_add_plugin(TYPE Editor)` prints one
#      `[Maho] Skipping Editor-only plugin` line and creates no target at all, so `build/runtime/bin`
#      cannot contain a single `*AgentBus*` artefact -- a build-system property, not a checklist item.
#
# `ws2_32` is linked PRIVATE and only on Windows: it is an OS library, not a bundled dependency.
maho_add_plugin(
	NAME MahoAgentBus
	TYPE Editor
	HEADERS
		Public/MahoAgentBus/IAgentBus.h
		Public/MahoAgentBus/MaspProtocol.h
	SOURCES
		Private/AgentBusModule.cpp
		Private/AgentPerfCollector.h
		Private/IocpServer.h
		Private/SpatialScheduler.h
	# `IAgentBus.h` / `MaspProtocol.h` include ONLY `<Core/Module/ServiceRegistry.h>` plus the standard
	# library, so the public interface target needs no engine include path of its own. Everything below
	# is implementation-only (`Private/`).
	PRIVATE_DEPS
		Components
		ECS.Interfaces
		GameWorld.Interfaces
		Log.Interfaces
		Math
		PCGScatter.Interfaces
		Terrain.Interfaces
		# ── M-F1: four MORE header-only include paths, still zero cross-plugin `.lib` ───────────────
		#
		#   - `Asset.Interfaces`          : `EntityBatchSpawnPrefabReq` asks `IAssetService` whether the
		#                                   guid resolves before it spawns, and `AssetScanContentReq` /
		#                                   `AssetReloadReq` drive the content-root registry;
		#   - `Archive.Interfaces`        : `EntityComponentPatchJsonReq` needs the binary before / after
		#                                   image the reflection codec produces (that image IS the undo);
		#   - `Reflect.Interfaces`        : the same request resolves `IReflectRegistry` at call time, so
		#                                   "no reflection installed" is a clean `Unsupported` reply;
		#   - `StandardAssets.Interfaces` : `GameWorld.Interfaces` already names the standard asset
		#                                   types, so carrying the include path here keeps the include of
		#                                   `IGameWorld.h` honest for this translation unit as well.
		#
		# Each service is STILL reached through `Maho::GetService<T>()` at call time and never through a
		# link-time symbol: `dumpbin /DEPENDENTS MahoAgentBus.dll` stays
		# `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
		Asset.Interfaces
		Archive.Interfaces
		Reflect.Interfaces
		StandardAssets.Interfaces
		# ── M-F2: four MORE header-only include paths, still zero cross-plugin `.lib` ──────────────
		#
		#   - `Script.Interfaces`         : `ScriptExecReq (0x0064)` calls `IScriptService::ExecuteString`
		#                                   / `ExecuteFile` and renders the returned `FScriptValue`;
		#   - `ScriptBindings.Interfaces` : `PlayInjectInputReq (0x0063)` publishes the deterministic
		#                                   `FInputFrame` through `IScriptBindingsService` (whose own
		#                                   interface deps carry `Script` + `Platform`);
		#   - `Platform.Interfaces`       : the same request reads the window extent / cursor-lock flag of
		#                                   `IPlatform`, so the injected snapshot is self-describing;
		#   - `Render.Interfaces`         : `InspectTelemetryReq (0x0065)` aggregates
		#                                   `IRenderService::GetLastFrameGpuTimings` (its interface deps
		#                                   already carry `RHI.Interfaces` + `Math`, listed below for
		#                                   honesty rather than necessity).
		#
		# Every one of them is an include path plus `INTERFACE` properties; NOT ONE adds a link edge, so
		# `dumpbin /DEPENDENTS MahoAgentBus.dll` stays
		# `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll` after M-F2 exactly as it was before it.
		Script.Interfaces
		ScriptBindings.Interfaces
		Platform.Interfaces
		Render.Interfaces
		RHI.Interfaces
		# ── M-F3: TWO MORE header-only include paths for the performance window (`0x0066` / `0x0067`) ──
		#
		#   - `Diag.Interfaces`      : `InspectDiagReq` renders `IDiagService::CopySnapshots()` and the perf
		#                              window records the per-frame counter delta;
		#   - `GPUDriven.Interfaces` : the window records `FGPUDrivenFrameStats` + `GetUploadedBytesTotal()`.
		#
		# Both are include paths plus INTERFACE properties (never an import library), and both services are
		# resolved through `Maho::GetService<T>()` at CALL time -- so `dumpbin /DEPENDENTS MahoAgentBus.dll`
		# stays `MahoCore.dll + WS2_32.dll + CRT + KERNEL32.dll`.
		Diag.Interfaces
		GPUDriven.Interfaces
)

# The ONE OS library of the plugin (Winsock2 / IOCP). PRIVATE, so it never becomes a consumer's problem.
# `TARGET` guard: a `Runtime` configure skips the plugin entirely (`maho_add_plugin` returns before
# creating the target), so this file must not assume the target exists.
if(WIN32 AND TARGET MahoAgentBus)
	target_link_libraries(MahoAgentBus PRIVATE ws2_32)
endif()