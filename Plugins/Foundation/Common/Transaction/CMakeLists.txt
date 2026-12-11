# `Transaction.dll` -- the pure-mechanism transaction / undo-redo service (`ITransactionService`).
#
# Purity (verified with `dumpbin /DEPENDENTS`):
#   - **No third-party, no cross-plugin `.lib`.** `INTERFACE_DEPS` (`Reflect.Interfaces`,
#     `Archive.Interfaces`) and `PRIVATE_DEPS` (`Log.Interfaces`) are all header-only INTERFACE targets,
#     i.e. include paths and never a DLL import library, so `Transaction.dll` sees `MahoCore.dll`,
#     `KERNEL32.dll` and the CRT -- nothing else.
#   - **No `Delegate`, no `Windows.h`, no `Kind`.** The public header is one action value, one summary
#     value, one pure interface and an RAII scope guard; the reflected-diff path is plain `Archive`
#     binary snapshots replayed through `IArchiveService`.
#   - The plugin declares only `Log` as a RUNTIME dependency: `Reflect` / `Archive` are PROBED at call
#     time (`GetReflectRegistry()` / `GetArchiveService()`), so generic-command undo keeps working in a
#     process that never installed them.
maho_add_plugin(
	NAME Transaction
	TYPE Runtime
	HEADERS
		Public/Transaction/ITransaction.h
	SOURCES
		Private/TransactionModule.cpp
	INTERFACE_DEPS
		Reflect.Interfaces
		Archive.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)
