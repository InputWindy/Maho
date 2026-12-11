# `SkeletalRuntime.dll` -- the pure-CPU skeletal character runtime, in two halves that share one DLL:
#
#   * the INSTANCE runtime (Wave B1): the asset bridge (`.mskel` / `.mskm` / `.manim` ->
#     `IAnimationService`), the per-instance double-buffered pose / component-space / palette evaluation,
#     and the socket world-transform query. It knows no ECS entity, no component, no renderer and no world.
#   * the WORLD bridge (Wave B2a): the entity <-> instance binding, the two-phase attachment hierarchy
#     (rigid then socket) and the write-back into `FWorldTransformComponent` / `FSkeletalMeshComponent`.
#
# Both live here because the bridge is the only legitimate consumer of an instance handle and because
# instance identity must have exactly ONE authority in the process. The bridge reaches `IECSRegistry`
# through the CALLER's pointer (a pure virtual value ABI), so it never links `ECS.dll`.
#
# This is the FIRST composite gameplay runtime rather than a leaf: it is the piece that finally connects
# the asset layer (`StandardAssets`), the animation service (`Animation`) and the ECS components
# (`Components`) without any of them knowing the others. Everything it needs from a neighbour is a
# HEADER-ONLY `.Interfaces` target -- `Animation.Interfaces` (the service declaration),
# `StandardAssets.Interfaces` (the three skeletal asset types), `Asset.Interfaces` (`FAssetGuid`),
# `Math` (`FVec4` / `FMat4`), `ECS.Interfaces` (`IECSRegistry` / the query builder) and `Components`
# (the three `F...Component` value types) -- so `dumpbin /DEPENDENTS SkeletalRuntime.dll` is still
# `MahoCore + CRT + KERNEL32`, and both services resolve their peers anonymously.
maho_add_plugin(
	NAME SkeletalRuntime
	TYPE Runtime
	HEADERS
		Public/SkeletalRuntime/ISkeletalRuntime.h
		Public/SkeletalRuntime/ISkeletalWorldBridge.h
	SOURCES
		Private/SkeletalRuntimeModule.cpp
		Private/SkeletalWorldBridge.cpp
	INTERFACE_DEPS
		Animation.Interfaces
		StandardAssets.Interfaces
		Asset.Interfaces
		Math
		# Wave B2a: `ISkeletalWorldBridge::Tick` takes an `IECSRegistry&`, so the container contract is
		# part of this plugin's PUBLIC surface (header-only: `ECS.lib` is never linked).
		ECS.Interfaces
		# Wave B2a: the three POC components are plain values from the header-only `Components` plugin
		# (`RHI.Interfaces` / `Asset.Interfaces` / `Math` arrive through it, still as headers only).
		Components
		# Wave C1 (§12.2): `StepCharacters` calls `IPhysicsService::StepCharacterMovement` and embeds the
		# locomotion VALUE types (`FCharacterMovementState` / `FCharacterMovementConfig`) that
		# `FCharacterControllerComponent` carries by value. Include path only: `Physics.dll` is reached
		# through `Maho::GetPhysicsService()` at run time, so this adds no import to
		# `dumpbin /DEPENDENTS SkeletalRuntime.dll` (still `MahoCore + CRT + KERNEL32`).
		Physics.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)