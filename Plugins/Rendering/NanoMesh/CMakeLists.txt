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
# `.masset` persistence (Task 1): `Public/NanoMesh/NanoMeshCodec.h` specializes `TAssetCodec<
# FNanoMeshAsset>`, so it needs the header-only `Asset.Interfaces` include path. That dependency is
# PRIVATE on purpose -- `INanoMesh.h` stays a pure `Math` + `Core` contract, and `NanoMesh.Interfaces`
# therefore does NOT drag `Asset` into every caller that only wants to build a DAG. `Asset.Interfaces`
# is include-paths only, so no `Asset.lib` appears in this DLL's import table, and the runtime Hub is
# probed through `GetAssetService()` (never a module dependency): `NanoMesh` installs and runs in a
# process that has no `Asset` at all.
#
# `Engine/` is untouched by this slice: everything lives behind the pure `INanoMesh.h` value ABI.
#
# Wave 2 (W2-5) added three PRIVATE headers, none of which leaks through `NanoMesh.Interfaces`:
#   - `Private/QuadricAttr.h`      -- the Hoppe attribute quadric + `FEdgeQuadric` + `VOLUME_CONSTRAINT`;
#   - `Private/GraphPartitioner.h` -- `BuildLocalityLinks` + the zero-METIS 8..32 graph partitioner;
#   - `Private/NanoMeshEncoder.h`  -- build-time page quantization planning / byte accounting.
# They are header-only and dependency-free (Math + the C++ standard library only), so the DLL's import
# table stays `MahoCore.dll + CRT + KERNEL32.dll`. The builder also touches the HOST `FTaskSystem`
# (`<Core/Task/TaskSystem.h>`, already part of `MahoCore`) for the parallel group pass -- it never creates a
# private thread pool.
maho_add_plugin(
	NAME NanoMesh
	TYPE Runtime
	HEADERS
		Public/NanoMesh/INanoMesh.h
		Public/NanoMesh/NanoMeshCodec.h
		Public/NanoMesh/NanoMeshHierarchy.h
		Private/NanoMeshBuilder.h
		Private/QuadricAttr.h
		Private/GraphPartitioner.h
		Private/NanoMeshEncoder.h
	SOURCES
		Private/NanoMeshModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
		Asset.Interfaces
)