# Anonymous deterministic navigation plugin (`Navigation.dll`): a per-tile UE 5.6 Recast/Detour style
# pipeline -- conservative multi-span voxelization -> clearance / ledge / obstacle / agent-radius
# filtering -> 2-pass Chamfer distance field -> area-homogeneous watershed regions -> contour extraction
# + Douglas-Peucker simplification -> convex polygon mesh (<= 6 vertices) with span-graph portals
# (including cross-tile ones) -> flat-array polygon A* -> portal funnel, plus `AreaCost` filtered
# queries, off-mesh links, budgeted dirty-tile rebuilds and the reciprocal avoidance solver.
#
# Zero third-party: there is no Recast / Detour include path and no such source anywhere in this target,
# so its PE import table cannot gain a navigation DLL even by accident. The only headers it needs are
# `Math` (value vectors) and the header-only `Log.Interfaces` (the log macros resolve through the service
# registry, so they cost zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `INavigationService` header, and `dumpbin /DEPENDENTS Navigation.dll` stays MahoCore + KERNEL32 + CRT.
maho_add_plugin(
	NAME Navigation
	TYPE Runtime
	HEADERS
		Public/Navigation/INavigation.h
	SOURCES
		Private/NavigationModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
