# Anonymous camera plugin (`Camera.dll`): the camera rig stack with priority / weight blending,
# `ECameraBlendType` transitions, the collision-aware spring arm, the deterministic shake
# superposition and the soft look-at tracker behind `ICameraService`.
#
# Zero physics coupling at build AND run time: the spring arm's collision query is a plain C function
# pointer (`FCameraProbeRayFn`) plus an opaque `void*`, so this target links no physics `.lib` and its
# import table cannot gain one. Zero renderer coupling too: a `FCameraPose` is a value, and the render
# side is what turns it into a view matrix. The only headers it needs are `Math` (value vectors) and
# the header-only `Log.Interfaces` (the log macros resolve through the service registry, so they cost
# zero link dependency).
#
# `Engine/Core/` and `Engine/Runtime/` are untouched by this slice: everything lives behind the pure
# `ICameraService` header.
maho_add_plugin(
	NAME Camera
	TYPE Runtime
	HEADERS
		Public/Camera/ICamera.h
	SOURCES
		Private/CameraModule.cpp
	INTERFACE_DEPS
		Math
	PRIVATE_DEPS
		Log.Interfaces
)
