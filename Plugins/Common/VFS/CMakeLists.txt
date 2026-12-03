# `VFS.dll` — the virtual file system: ONE priority-ordered mount table over physical directories,
# in-memory stores, `.mpak` archives and externally supplied backends.
#
# Purity (verified with `dumpbin /DEPENDENTS`):
#   - **No third-party, no cross-plugin `.lib`.** `PRIVATE_DEPS` lists only the two header-only
#     `.Interfaces` targets (`Paths` / `Log`), which carry include paths and never a DLL import library.
#     `VFS.dll` therefore sees `MahoCore.dll`, `KERNEL32.dll` and the CRT, and nothing else.
#   - `Paths` / `Log` are OPTIONAL at run time (resolved through `GetService<T>()`), so this DLL can be
#     installed alone in a window-less CLI process: `MahoSandbox`'s `TestVFSPlugin` does exactly that.
#   - `Public/VFS/IVFS.h` is the whole public surface: a pure interface plus value types. No platform
#     header, no `Delegate`, no `Kind` — category names are `Type`.
maho_add_plugin(
	NAME VFS
	TYPE Runtime
	HEADERS
		Public/VFS/IVFS.h
	SOURCES
		Private/VFSModule.cpp
		Private/PakFormat.h
	PRIVATE_DEPS
		Paths.Interfaces
		Log.Interfaces
)