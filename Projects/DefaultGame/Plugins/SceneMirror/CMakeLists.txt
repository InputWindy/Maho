# Anonymous Game -> Render bridge plugin (`SceneMirror.dll`).
#
# It used to be a header-only protocol; it is now an independent anonymous plugin so that the ECS
# systems which BAKE the snapshot (archetype chunk reads, `FMat4::MakeTRS`, ...) live OUTSIDE
# `ECS.dll` -- that is what lets `ECS.dll` keep zero `Math` / `SceneMirror` dependency. It is also
# outside `GameWorld.dll`: the world owns the phase order and the active container, the mirror only
# publishes a snapshot of whatever container is active this frame.
#
# `maho_add_plugin` auto-creates the header-only `SceneMirror.Interfaces` target for `Public/`, so
# consumers (Sandbox / Scene3DDemo / MeshFeature) include `ISceneMirror.h` while importing NO .lib.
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
)