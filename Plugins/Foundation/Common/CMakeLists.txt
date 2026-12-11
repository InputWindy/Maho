add_subdirectory(Paths)
add_subdirectory(Name)
add_subdirectory(Config)
add_subdirectory(Log)
# W0-1: the unified telemetry service (`Diag.dll`). It comes directly after `Log` because its throttled
# warnings go through `MAHO_LOG_WARN`, and it names `Log.Interfaces` (header-only) as its ONLY dependency:
# `Diag` has no runtime dependency at all, so it installs alone in a headless cook / CPU-only unit test.
add_subdirectory(Diag)
add_subdirectory(VFS)
# B2 foundation: the reflection table (`Reflect.dll`) and the two-backend serializer (`Archive.dll`).
# `Reflect` comes first: `Archive`'s Public header includes `<Reflect/IReflect.h>` and its module declares
# `{ "Reflect", "Log", nullptr }` as runtime dependencies.
add_subdirectory(Reflect)
add_subdirectory(Archive)
# B5 foundation: the transaction / undo-redo service (`Transaction.dll`) and the asynchronous directory
# watcher (`FileWatch.dll`). `Transaction` sits after `Archive` because it replays reflected diffs through
# `IArchiveService` (the include path, never an import library); `FileWatch` depends only on `Paths` /
# `Log` include paths and uses the Win32 API from its own `Private/` translation unit.
add_subdirectory(Transaction)
add_subdirectory(FileWatch)