# Anonymous versioned-save-container plugin (`GameplaySave.dll`): `MSAV` magic + format/schema header +
# SHA-256 integrity digest + canonical little-endian payload + a registered `From -> To` migration chain.
#
# Zero third-party and zero cross-plugin link: SHA-256 (FIPS 180-4) is implemented inside this target and
# the payload is written byte by byte, so there is no crypto library, no OS header and no extra DLL in the
# import table (`dumpbin /DEPENDENTS` stays at MahoCore + KERNEL32 + CRT). `Math` is deliberately NOT
# named -- a save document is names, strings and opaque byte blobs, never a vector. `Log.Interfaces` is
# Private-only (the log macros resolve through the service registry, so they cost no link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IGameplaySaveService` header.
maho_add_plugin(
	NAME GameplaySave
	TYPE Runtime
	HEADERS
		Public/GameplaySave/IGameplaySave.h
	SOURCES
		Private/GameplaySaveModule.cpp
	PRIVATE_DEPS
		Log.Interfaces
)
