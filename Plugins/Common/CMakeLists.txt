add_subdirectory(Paths)
add_subdirectory(Name)
add_subdirectory(Config)
add_subdirectory(Log)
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