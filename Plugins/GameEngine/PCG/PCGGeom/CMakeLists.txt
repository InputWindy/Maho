# Anonymous procedural-geometry plugin (`PCGGeom.dll`): hard-surface primitives, bevels, lathes,
# polygon-with-hole extrusion, Catmull-Rom tube sweeps, struts, deterministic 3D value-noise vertex
# weathering, mesh batching, bone rigs and an analytic two-bone IK solver -- plus (M4-A) the four
# natural / fantasy-world generators: recursive-branch trees, faceted rock bodies and floating islands,
# parametric stone arches and parametric fantasy towers.
#
# Zero third-party: there is no earcut / libtess / CGAL / libigl / GLM include path and no such source
# anywhere in this target, so its PE import table cannot gain a geometry DLL even by accident. The only
# headers it needs are `Math` (the value vectors) and the header-only `Log.Interfaces` (the log macros
# resolve through the service registry, so they cost zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice, and `Projects/DefaultGame/` is never
# included: everything lives behind the pure `IPCGGeom.h` value ABI, and the produced `FPCGMeshData` is a
# plain SoA that a project converts to its own upload descriptor (or to `FStaticMeshAsset`) itself.
maho_add_plugin(
	NAME PCGGeom
	TYPE Runtime
	HEADERS
		Public/PCGGeom/IPCGGeom.h
	SOURCES
		Private/PCGGeomInternal.h
		Private/PCGGeomModule.cpp
		Private/PCGGeomPrimitives.cpp
		Private/PCGGeomExtrude.cpp
		Private/PCGGeomSkinning.cpp
		Private/PCGGeomNature.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)