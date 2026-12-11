# Anonymous typed-tabular-data plugin (`DataTable.dll`): typed row tables, sampled curves with three
# interpolation modes and three extrapolation policies, and generic key/value data assets, all with a
# byte-exact `.mtable` / `.mcurve` JSON round trip and hot swap by name.
#
# Zero third-party and zero cross-plugin link: the JSON reader / writer is implemented inside this target
# (`std::from_chars` for exact integer tokens, `std::to_chars` for shortest round-trip floats), so
# `dumpbin /DEPENDENTS` stays at MahoCore + KERNEL32 + CRT. `Math` is named as an INTERFACE dependency
# because `Public/DataTable/IDataTable.h` exposes `FVec3` in the `Vec3` column payload; `Log.Interfaces`
# is Private-only (the log macros resolve through the service registry, so they cost no link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IDataTableService` header.
maho_add_plugin(
	NAME DataTable
	TYPE Runtime
	HEADERS
		Public/DataTable/IDataTable.h
	SOURCES
		Private/DataTableModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
