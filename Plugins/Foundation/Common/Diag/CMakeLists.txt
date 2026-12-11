# `Diag` — the unified diagnostic telemetry service (Wave 0 / W0-1).
#
# It is a PURE-MECHANISM plugin: the public header is `Diag/IDiag.h` (standard library only), the DLL
# implements an anonymous `IDiagService`, and consumers reach it through `Maho::GetDiagService()`.
#
# `Log` is an OPTIONAL runtime dependency, not a link dependency: `Private/DiagModule.cpp` forwards the
# throttled warnings through `MAHO_LOG_WARN`, which null-checks `GetLog()` itself, so `Diag.dll` installs
# on its own (a headless cook / a CPU-only unit test) and still accumulates every counter. Naming only the
# header-only `Log.Interfaces` target keeps `Log.lib` (and every other plugin `.lib`) out of the PE import
# table -- `dumpbin /DEPENDENTS Diag.dll` is MahoCore + KERNEL32 + CRT only.
maho_add_plugin(
	NAME Diag
	TYPE Runtime
	HEADERS
		Public/Diag/IDiag.h
	SOURCES
		Private/DiagModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)
