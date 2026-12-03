# `Archive.dll` -- the versioned, two-backend serialization service (`IArchiveService`).
#
# Purity (verified with `dumpbin /DEPENDENTS`):
#   - **No third-party JSON library.** Both codecs (`Private/BinaryCodec.h` for the compact `"MARC"`
#     stream, `Private/JsonCodec.h` for RFC-8259 JSON + a recursive-descent parser) are hand-written and
#     header-only, compiled into this one DLL.
#   - **No cross-plugin `.lib`.** `INTERFACE_DEPS` / `PRIVATE_DEPS` list only header-only INTERFACE
#     targets (`Reflect.Interfaces`, `Log.Interfaces`) -- include paths, never an import library -- so
#     `Archive.dll` sees `MahoCore.dll`, `KERNEL32.dll` and the CRT, nothing else.
#   - The wire format lives entirely in `Private/`: it is an implementation detail, not a second ABI.
maho_add_plugin(
	NAME Archive
	TYPE Runtime
	HEADERS
		Public/Archive/IArchive.h
	SOURCES
		Private/ArchiveModule.cpp
		Private/BinaryCodec.h
		Private/JsonCodec.h
	INTERFACE_DEPS
		Reflect.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)