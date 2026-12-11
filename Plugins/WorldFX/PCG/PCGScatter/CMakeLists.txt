# The ecology-scatter / offline-bake orchestrator (`PCGScatter.dll`): a deterministic Bridson blue-noise
# scatter engine over a caller-supplied height field (zero coupling to `Terrain.dll`), the offline
# `FScatterSourceMesh -> NanoMesh Cluster-LOD DAG + MeshSDF -> .masset` asset bakery, and the declarative
# PCG node graph (a topological-order DAG evaluated by a `switch`, with no bytecode VM anywhere).
#
# Zero RHI / Render / WorldFX / GPUDriven / VirtualTexture: the plugin never names a GPU type, so its PE
# import table cannot gain a renderer DLL even by accident. Everything it needs is a header-only
# interface -- `Math` (values), `NanoMesh.Interfaces` (the DAG ABI), `VoxelSDF.Interfaces` (the SDF ABI),
# `Asset.Interfaces` (the `.masset` container) -- resolved at run time through `GetNanoMesh()` /
# `GetVoxelSDF()`. The bakery's mesh input is the plugin's OWN lightweight `FScatterSourceMesh` value type,
# so `PCGScatter` has zero dependency on any geometry plugin. `VFS` / `Log` are implementation detail only
# (the bakery writes through `GetVFS()` when one is mounted and falls back to a physical directory
# otherwise), so they stay PRIVATE.
#
# The whole plugin is one translation unit on purpose: `Private/ScatterEngine.h`,
# `Private/GraphEngine.h` and `Private/AssetBakery.h` are pure, allocation-light algorithm headers with no
# state, and the module `.cpp` binds them behind `IPCGScatterService`. That keeps the DLL's import table at
# `MahoCore.dll + CRT + KERNEL32.dll` and lets a cook / CLI / headless process run the whole production
# workflow with no device at all.
maho_add_plugin(
	NAME PCGScatter
	TYPE Runtime
	HEADERS
		Public/PCGScatter/IPCGScatter.h
		Private/ScatterEngine.h
		Private/GraphEngine.h
		Private/AssetBakery.h
	SOURCES
		Private/PCGScatterModule.cpp
	INTERFACE_DEPS
		Math
		NanoMesh.Interfaces
		VoxelSDF.Interfaces
		Asset.Interfaces
	PRIVATE_DEPS
		VFS.Interfaces
		Log.Interfaces
)
