# Project-side 3D render kit (`RenderKit.dll` + header-only `RenderKit.Interfaces`).
#
# This is where the DEFAULT GAME pipeline lives; the engine's `Render.dll` stays pure mechanism. It owns:
#   - the shared render-target names (`Scene3DColor` / `Scene3DDepth` / the HDR `Scene3DColorHdr` and the
#     4-cascade sun atlas `Scene3DCsmAtlas`) and the `Setup`-stage feature that sizes / clears them every
#     frame;
#   - `FLocalVertexFactory` (the standard 4-stream / position-only vertex-binding policy);
#   - the three built-in meshes (`Cube` / `Plane` / `Sphere`, ids `0..2`) and the GPU mesh upload door;
#   - the GPU asset mirrors, which upload on first use and then drop the CPU payload;
#   - the HDR RESOLVE pass (`"Scene3DColorHdr"` -> `"Scene3DColor"`), whose two stages are ACQUIRED BY ID
#     (`"RenderKit.HdrResolve.Vertex"` / `"RenderKit.HdrResolve.Fragment"`) from the precompiled
#     `ShaderLibrary.bin` -- this plugin's own code compiles and holds no GLSL text at all;
#   - the MEASUREMENT / scene resolve switch (`ERenderKitResolveType`), owned here instead of by any
#     rendering plugin, so a debug view can be measured without a look applied to it;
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
#
# THE SHADERS ARE BAKED OFFLINE. `RenderKit.HdrResolve` used to be assembled from GLSL text at run time;
# it is now compiled offline by `cmake/MahoOfflineShaderPack.py` (invoked from the root `CMakeLists.txt`)
# into `ShaderLibrary.bin`, and this module acquires the two SPIR-V modules by PROGRAM ID through
# `IShaderProgramLibrary::AcquireProgramForDevice`. No source file of this plugin includes a shader string:
# the `.glsl` files below are inputs of the packer (which reads them from the source tree), and the build
# time embedding that remains (see the `maho_embed_shaders` call further down) exists for the CONTRACT TEST
# that grades the CPU mirror of the transfer function against the real kernel text.
maho_add_plugin(
	NAME RenderKit
	TYPE Runtime
	HEADERS
		Public/RenderKit/IRenderKit.h
		# The declarative source of the kit's ONE GPU parameter block (the HDR resolve's std140
		# uniform block). `maho_generate_ubo_layout` (see the call below) turns it into
		# `GeneratedUboLayout/HdrResolve.generated.h`; it is listed here for IDE grouping only -- the
		# generation is attached by that call, which also re-adds it as a target source.
		Private/Shaders/Blocks/HdrResolve.block
		# The OFFLINE shader inputs of this plugin. They are pure GLSL (`#version 450` at byte 0) and are
		# baked into `ShaderLibrary.bin` by `cmake/MahoOfflineShaderPack.py`, which splices the generated
		# `HdrResolveBlock` at the `//@MAHO_UBO_BLOCK@` marker of the block snippet and prepends the
		# shared tone-curve text to the fragment body. Listed for IDE grouping only.
		Private/Shaders/KHdrResolveFragmentBody.glsl
		Private/Shaders/KHdrResolveUniformBlockGlsl.glsl
		Private/Shaders/KHdrResolveVertexShader.glsl
	SOURCES
		Private/LocalVertexFactory.cpp
		Private/BuiltinMeshes.cpp
		Private/RenderKitModule.cpp
	INTERFACE_DEPS
		Render.Interfaces
		Asset.Interfaces
		StandardAssets.Interfaces
		RHI.Interfaces
		# `FProgramId` / `EShaderStageType` / `IShaderProgramLibrary`: the two HDR-resolve stages are
		# acquired BY ID from the precompiled library. Header-only, so this adds an include path and no
		# import.
		ShaderProgram.Interfaces
		# Stage 3 / 3A. Both are HEADER-ONLY include paths, never a `.lib`:
		#   SceneMirror.Interfaces -> the camera + the physical environment the HDR resolve reads
		#                             (`ISceneMirror::GetActiveScene`, `GetEnvironment` at startup), probed
		#                             anonymously every frame so an absent `SceneMirror` degrades to the
		#                             default mid-day environment instead of failing;
		#   PostProcess.Interfaces -> `KPostProcessMathGlsl`'s companion declarations and the chain this
		#                             kit drives (Bloom / histogram exposure / tone map / FXAA / TAA).
		SceneMirror.Interfaces
		PostProcess.Interfaces
		# Stage 3 / 3A: the ENGINE's physical sky + 4-cascade CSM (`IAtmosphereService`), probed anonymously
		# through `Maho::GetAtmosphere()`. HEADER-ONLY: this adds an include path and NO import, so
		# `dumpbin /DEPENDENTS` stays `MahoCore.dll + CRT + KERNEL32.dll` and a process that never installs
		# `Atmosphere.dll` renders against its cleared backdrop instead of a project-side copy of the sky.
		Atmosphere.Interfaces
		Math
	PRIVATE_DEPS
		Config.Interfaces
		Log.Interfaces
		VFS.Interfaces
)

# ── GLSL sources: baked OFFLINE into `ShaderLibrary.bin`, and embedded at BUILD time for the CONTRACT ──
#
# Contract + pitfalls: `docs/MAHO_OFFLINE_SHADER_PACK_PLAN.md` and `cmake/MahoOfflineShaderPack.py`.
#
# The packer is the consumer that ships: it compiles each stage with `glslangValidator` for both Vulkan11
# (SPIR-V 1.3) and Vulkan12 (SPIR-V 1.5), files the blobs under the program ids
# `RenderKit.HdrResolve.Vertex` / `.Fragment`, and stamps the library with `Maho::KShaderRevision`. This
# plugin ACQUIRES those two modules by id and holds no GLSL text in its binary.
#
# `maho_embed_shaders` is STILL called, and for exactly ONE reason: the measurement-resolve CONTRACT test
# (`Tests/Private/DebugViewExposureTests.cpp`) grades the CPU mirror of the transfer function
# (`RenderKitMeasurementDisplayByte` in `Public/RenderKit/IRenderKit.h`) against the SHA-of-the-real-kernel
# it includes as `Shaders/KHdrResolveFragmentBody.glsl.h`. That test is the reason the two halves cannot
# drift, and the generated header is how it reaches the bytes -- the call also exports
# `${CMAKE_CURRENT_BINARY_DIR}` through `RenderKit.Interfaces`, which is the include path the test uses.
# No translation unit of this plugin includes a generated shader header any more.
maho_embed_shaders(TARGET RenderKit TYPE std::string_view)

# ── The HDR resolve's GPU parameter block, generated from its `.block` declaration ────────────────
#
# ONE `GeneratedUboLayout/HdrResolve.generated.h`, holding -- from ONE std140 pass --
# `KHdrResolveBlockBytes` (176), the per-field `Offset_` / `Span_` constants, `KHdrResolveSet` /
# `KHdrResolveBinding` (the `.block` spells both as numbers) and `KHdrResolveBlockGlsl` (the GLSL
# declaration itself, every member carrying `layout(offset = N)`).
#
# `Private/Shaders/KHdrResolveUniformBlockGlsl.glsl` keeps the single line `//@MAHO_UBO_BLOCK@` where
# its `layout(set = 0, binding = 0) uniform HdrResolveBlock { ... } uHdr;` used to sit, and the OFFLINE
# packer replaces it while it assembles the fragment stage. The generated directory is added PRIVATE
# here and exported through `RenderKit.Interfaces` by the generator itself.
maho_generate_ubo_layout(TARGET RenderKit BLOCKS Private/Shaders/Blocks/HdrResolve.block)
