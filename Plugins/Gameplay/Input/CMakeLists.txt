# Anonymous input plugin (`Input.dll`): the Enhanced-Input-shaped action / mapping-context /
# modifier-chain / trigger-state-machine pipeline behind `IInputService`.
#
# Zero device, zero window, zero third-party: the plugin never opens a device and never reads a
# platform key state -- the host hands it one `std::span<const FRawKeySample>` per frame, so the
# whole mechanism runs in a window-less CLI process (input replay, deterministic regression runs).
# The only headers it needs are `Math` (value vectors) and the header-only `Log.Interfaces` (the log
# macros resolve through the service registry, so they cost zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IInputService` header.
maho_add_plugin(
	NAME Input
	TYPE Runtime
	HEADERS
		Public/Input/IInput.h
	SOURCES
		Private/InputModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
