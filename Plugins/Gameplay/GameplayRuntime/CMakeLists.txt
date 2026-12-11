# Anonymous gameplay-runtime plugin (`GameplayRuntime.dll`): the entity behaviour host, the
# frame-safe gameplay message bus, the deterministic timer manager and the fixed-step / game-phase
# skeleton behind `IGameplayRuntimeService`.
#
# This is the mechanism that replaces UE's `UObject` lifecycle without simulating `UObject`: a gameplay
# entity attaches four plain callbacks (`OnSpawn` / `OnTick` / `OnEvent` / `OnDestroy`) plus a tick
# group, and the host invokes them at a deterministic point in the fixed step. There is no reflection,
# no GC and no blueprint VM anywhere in this target.
#
# Zero third-party, zero cross-plugin `.lib`: the only headers it needs are `Math` (value vectors for a
# message payload) and the header-only `Log.Interfaces` (the log macros resolve through the service
# registry, so they cost zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `IGameplayRuntimeService` header.
maho_add_plugin(
	NAME GameplayRuntime
	TYPE Runtime
	HEADERS
		Public/GameplayRuntime/IGameplayRuntime.h
	SOURCES
		Private/GameplayRuntimeModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
