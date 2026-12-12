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
		# The declarative source of the kit's ONE GPU parameter block (the HDR resolve's std140
		# uniform block). `maho_generate_ubo_layout` (see the call below) turns it into
		# `GeneratedUboLayout/HdrResolve.generated.h`; it is listed here for IDE grouping only -- the
		# generation is attached by that call, which also re-adds it as a target source.
		Private/Shaders/Blocks/HdrResolve.block
		# Shader sources: pure GLSL, embedded at build time into `Shaders/<VarName>.glsl.h`
		# (see the `maho_embed_shaders` call below). Listed for IDE grouping only.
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
		# The pure-CPU Cluster-LOD container (`FNanoMeshAsset`). Header-only: `INanoMesh.h` names `Math`
		# and the standard library, so this adds an include path and NO import.
		NanoMesh.Interfaces
		# Stage 3 / 3A. Both are HEADER-ONLY include paths, never a `.lib`:
		#   SceneMirror.Interfaces -> the camera + the physical environment the HDR resolve reads
		#                             (`ISceneMirror::AcquireLatestSnapshot` / `GetEnvironment`), probed
		#                             anonymously every frame so an absent `SceneMirror` degrades to the
		#                             default mid-day environment instead of failing;
		#   PostProcess.Interfaces -> `KPostProcessMathGlsl`, the SHARED tone-curve text (AgX / ACES-fitted
		#                             / Reinhard + sRGB + IGN dither). Using the same TEXT is what keeps the
		#                             kit's resolve and the plugin's own chain from disagreeing about the
		#                             curve, and it costs no descriptor and no import.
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
		# `GPUDriven/IGPUDriven.h`: the OWNER of the shader debug view (`EGPUDrivenDebugViewType`). The HDR
		# resolve asks it whether THIS frame is a measurement (`IGPUDrivenService::GetDebugView`, reached
		# anonymously through `Maho::GetGPUDriven()`), which is what selects the neutral transfer function
		# (`ERenderKitResolveType`). HEADER-ONLY: this adds an include path and NO import, so a host that
		# never installs `GPUDriven.dll` resolves `Scene` frames and `dumpbin /DEPENDENTS` still reports
		# `MahoCore.dll + CRT + KERNEL32.dll`.
		GPUDriven.Interfaces
)

# ── GLSL sources (pure `.glsl`, embedded at BUILD time)
#    Contract + pitfalls: docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md §1 and Appendix A.
#
# Each kernel is now a real shader source file under `Private/Shaders/`, with `#version ...` at byte 0
# wherever the legacy literal carried one (a few are BODIES appended to a shared snippet, exactly as
# before -- they are fragments, not standalone shaders, and stay that way byte for byte).
# `maho_embed_shaders` regenerates `Shaders/<VarName>.glsl.h` in the build tree from these files,
# holding the SAME BYTES, so the C++ changed only by the `#include` path (plus, where a site sat inside
# a function or a struct, one statement that binds the legacy name to the embedded variable).
#
# The file stem IS the C++ variable name (contract 1.1). The legacy `/// @file / @brief / 原文件:行号`
# block lives HERE and not inside the `.glsl`: the embedded bytes are the frozen shader text, and a
# leading comment would push `#version` off byte 0.
#
#   KHdrResolveFragmentBody.glsl             The HDR resolve's fragment BODY (the `#version` + the shared tone-curve text + the uniform block are
#                                            prepended).
#                                            was Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp:329-347; legacy declaration `constexpr const char* KHdrResolveFragmentBody`; UE provenance: none recorded above the original definition.
#   KHdrResolveUniformBlockGlsl.glsl         The `std140` block the HDR resolve AND the sky backplate share (byte-identical to
#                                            `FHdrResolveUniforms`).
#                                            was Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp:294-309; legacy declaration `constexpr std::string_view KHdrResolveUniformBlockGlsl`; UE provenance: none recorded above the original definition.
#   KHdrResolveVertexShader.glsl             The full-screen triangle: no vertex buffer, no attribute, three vertices covering the viewport.
#                                            was Projects/DefaultGame/Plugins/RenderKit/Private/RenderKitModule.cpp:273-286; legacy declaration `constexpr const char* KHdrResolveVertexShader`; UE provenance: none recorded above the original definition.

maho_embed_shaders(TARGET RenderKit TYPE std::string_view)

# ── The HDR resolve's GPU parameter block, generated from its `.block` declaration ────────────────
#
# ONE `GeneratedUboLayout/HdrResolve.generated.h`, holding -- from ONE std140 pass --
# `KHdrResolveBlockBytes` (176), the per-field `Offset_` / `Span_` constants, `KHdrResolveSet` /
# `KHdrResolveBinding` (the `.block` spells both as numbers) and `KHdrResolveBlockGlsl` (the GLSL
# declaration itself, every member carrying `layout(offset = N)`).
#
# `Private/Shaders/KHdrResolveUniformBlockGlsl.glsl` keeps the single line `//@MAHO_UBO_BLOCK@` where
# its `layout(set = 0, binding = 0) uniform HdrResolveBlock { ... } uHdr;` used to sit, and
# `SubstituteUboBlockMarker` (`Private/RenderKitModule.cpp`) replaces it while the module assembles the
# fragment source. The generated directory is added PRIVATE here and exported through
# `RenderKit.Interfaces` by the generator itself.
maho_generate_ubo_layout(TARGET RenderKit BLOCKS Private/Shaders/Blocks/HdrResolve.block)