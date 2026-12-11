# `FileWatch.dll` -- the asynchronous, debounced directory watcher (`IFileWatchService`).
#
# Purity (verified with `dumpbin /DEPENDENTS`):
#   - **The public header is `<Windows.h>`-free.** `Public/FileWatch/IFileWatch.h` is one enum, two value
#     types and one pure interface; the Win32 `ReadDirectoryChangesW` / `OVERLAPPED` machinery lives in
#     `Private/FileWatchModule.cpp` only.
#   - **No cross-plugin `.lib`.** `PRIVATE_DEPS` (`Paths.Interfaces`, `Log.Interfaces`) are header-only
#     INTERFACE targets carrying include paths, so `FileWatch.dll` sees `MahoCore.dll`, `KERNEL32.dll`
#     and the CRT -- nothing else.
#   - `Paths` is a PROBED runtime dependency (`GetPaths()`), so a virtual directory alias resolves when
#     that plugin is installed and a plain physical path works when it is not.
maho_add_plugin(
	NAME FileWatch
	TYPE Runtime
	HEADERS
		Public/FileWatch/IFileWatch.h
	SOURCES
		Private/FileWatchModule.cpp
	PRIVATE_DEPS
		Paths.Interfaces
		Log.Interfaces
)
