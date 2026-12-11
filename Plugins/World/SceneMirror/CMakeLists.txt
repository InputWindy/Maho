# Anonymous Game -> Render bridge plugin (`SceneMirror.dll`).
#
# It used to be a header-only protocol; it is now an independent anonymous plugin so that the ECS
# systems which BAKE the snapshot (archetype chunk reads, `FMat4::MakeTRS`, ...) live OUTSIDE
# `ECS.dll` -- that is what lets `ECS.dll` keep zero `Math` / `SceneMirror` dependency. It is also
# outside `GameWorld.dll`: the world owns the phase order and the active container, the mirror only
# publishes a snapshot of whatever container is active this frame.
#
# `maho_add_plugin` auto-creates the header-only `SceneMirror.Interfaces` target for `Public/`, so
# consumers (Sandbox / SceneRenderer) include `ISceneMirror.h` while importing NO .lib.
maho_add_plugin(
	NAME SceneMirror
	TYPE Runtime
	HEADERS
		Public/SceneMirror/ISceneMirror.h
	SOURCES
		Private/SceneMirrorModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
	PRIVATE_DEPS
		GameWorld.Interfaces
		ECS.Interfaces
		Components
		Log.Interfaces
		# Wave B2b-2: the ECS-side skeletal half this publisher now consults. `SkeletalRuntime.Interfaces`
		# is a HEADER-ONLY include path (`ISkeletalWorldBridge.h` / `ISkeletalRuntime.h`) and the service
		# itself is reached through `Maho::GetSkeletalWorldBridge()`, so `SkeletalRuntime.dll` never enters
		# this DLL's import table and a process without the plugin simply publishes no skinned primitive.
		# PRIVATE (not INTERFACE) on purpose: this is a producer-side detail and must not become part of
		# what a consumer of `ISceneMirror.h` has to link.
		SkeletalRuntime.Interfaces
		# Wave B2b-2: the ONE `KInvalidMeshId` sentinel a skinned primitive publishes in `MeshId` (the
		# renderer fills the real dynamic id). `Render.Interfaces` is header-only here, exactly like the
		# `SkeletalRuntime.Interfaces` entry above: no `.lib`, no import, and the constant keeps ONE owner.
		Render.Interfaces
)