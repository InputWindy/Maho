# Anonymous pure-CPU geometry plugin (`NanoMesh.dll`): the deterministic Cluster-LOD DAG builder.
#
# Zero RHI / zero Render / zero platform: the whole service is one header-only builder plus a
# `std::vector`-valued ABI, so it installs in a CLI / server / headless process exactly like it does
# inside the game -- a GPU-driven renderer (a project-side concern) merely consumes `FNanoMeshAsset`.
#
# Zero third-party: there is no meshoptimizer / mesh simplification library include path and no such
# source anywhere in this target, so its PE import table can never gain anything beyond
# `MahoCore.dll + CRT + KERNEL32.dll`. The only headers it needs are `Math` (value vectors) and the
# header-only `Log.Interfaces` (the log macros resolve through the service registry, so they cost zero
# link dependency).
#
# `Engine/` is untouched by this slice: everything lives behind the pure `INanoMesh.h` value ABI.
maho_add_plugin(
	NAME NanoMesh
	TYPE Runtime
	HEADERS
		Public/NanoMesh/INanoMesh.h
		Private/NanoMeshBuilder.h
	SOURCES
		Private/NanoMeshModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)