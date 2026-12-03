# Project-side 3D render kit (`RenderKit.dll` + header-only `RenderKit.Interfaces`).
#
# This is where the DEFAULT GAME pipeline lives; the engine's `Render.dll` stays pure mechanism. It owns:
#   - the three shared render-target names (`Scene3DColor` / `Scene3DDepth` / `GameCompositeColor`) and
#     the `Setup`-stage feature that sizes / clears them every frame (a 2-RT pipeline: the game UI samples
#     the 3D image while it writes the composite, never the other way round);
#   - `FLocalVertexFactory` (the standard 4-stream / position-only vertex-binding policy);
#   - the three built-in meshes (`Cube` / `Plane` / `Sphere`);
#   - the GPU asset mirrors, which upload on first use and then drop the CPU payload;
#   - `CaptureFrameToRgba8` / `CaptureFrameToPng` -- the AI / agent eye (`IRHI::ReadbackTexture` +
#     `stb_image_write`).
#
# `StandardAssets.Interfaces` is what makes the mirrors AND the PNG encoder possible: the concrete
# texture / mesh payload types and the codec service live there, and `Asset.Interfaces` keeps the async
# service reachable without any `.lib`. `VFS.Interfaces` is include-path only as well: a `"/..."`
# capture destination is written through `GetVFS()`, which is probed at call time and may be absent.
#
# PRIVATE links are header-only interface targets only, so `dumpbin /DEPENDENTS RenderKit.dll` is
# `MahoCore.dll + CRT + KERNEL32.dll` (no `Render.dll`, no `Asset.dll`, no `vulkan-1.dll`).
maho_add_plugin(
	NAME RenderKit
	TYPE Runtime
	HEADERS
		Public/RenderKit/IRenderKit.h
	SOURCES
		Private/LocalVertexFactory.cpp
		Private/BuiltinMeshes.cpp
		Private/RenderKitModule.cpp
	INTERFACE_DEPS
		Render.Interfaces
		Asset.Interfaces
		StandardAssets.Interfaces
		RHI.Interfaces
		# The pure-CPU Cluster-LOD container (`FNanoMeshAsset`). Header-only: `INanoMesh.h` names `Math`
		# and the standard library, so this adds an include path and NO import.
		NanoMesh.Interfaces
		Math
	PRIVATE_DEPS
		Config.Interfaces
		Log.Interfaces
		VFS.Interfaces
)