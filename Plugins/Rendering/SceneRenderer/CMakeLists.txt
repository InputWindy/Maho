# Anonymous scene-rendering plugin (`SceneRenderer.dll`), a pure implementation plugin:
#   - no `Public/` directory at all: nothing includes this plugin, it only registers itself into
#     `IRenderService` through the frozen `Render.Interfaces` header;
#   - INTERFACE links only header-only targets (`Render.Interfaces` / `RHI.Interfaces` /
#     `SceneMirror.Interfaces` / `RenderKit.Interfaces` / `ShaderProgram.Interfaces` /
#     `PostProcess.Interfaces` / `Math`), so its PE import table can never contain `Render.dll`,
#     `SceneMirror.dll`, `RenderKit.dll`, `RHI.dll` or `vulkan-1.dll` (R3);
#   - zero third-party headers, and ZERO GLSL text in the binary: both stages are acquired BY ID from the
#     precompiled `ShaderLibrary.bin` (`cmake/MahoOfflineShaderPack.py`).
#
# What it is: the DEFAULT GAME's classic FORWARD 3D renderer. It draws the immutable
# `FRenderSceneSnapshot` into `RenderKit`'s linear HDR target while the HDR pipeline is on
# (`R16G16B16A16_SFloat`) and into its LDR target while it is off (`R8G8B8A8_UNorm`), with the
# per-primitive alpha-blended set drawn in a second, depth-write-off pass. It owns NOTHING else: the
# target set + clear (`Setup`), the physical sky / volumetric fog / HDR resolve (`PostProcess`) and the
# post-process chain all belong to the plugins that own those mechanisms.
#
# One translation unit on purpose: the module is small enough that the whole draw fits in one readable
# file, and the shared records / helpers / the class declaration live in `Private/SceneRendererInternal.h`.
maho_add_plugin(
	NAME SceneRenderer
	TYPE Runtime
	HEADERS
		# The declarative sources of the plugin's TWO GPU parameter blocks (the std140 per-slot scene block
		# and the std430 per-draw push range). `maho_generate_ubo_layout` (see the call below) turns each
		# into `GeneratedUboLayout/<Name>.generated.h`; they are listed here for IDE grouping only -- the
		# generation is attached by that call, which also re-adds them as target sources.
		#
		# The `.block` FILE NAMES are the single source of the generated `KMeshScene*` / `KMeshObjectPush*`
		# constants the internal header pins its `offsetof` / `sizeof` asserts against, AND of the GLSL text
		# the offline packer splices into the two stages, so a rename would move both halves at once.
		Private/Shaders/Blocks/MeshSceneUniform.block
		Private/Shaders/Blocks/MeshObjectPush.block
		# The TWO offline shader inputs of this plugin. They are pure GLSL (`#version 450` at byte 0) and are
		# baked into `ShaderLibrary.bin` by `cmake/MahoOfflineShaderPack.py`, which splices the generated
		# scene / push declarations at their `//@MAHO_UBO_BLOCK@` markers. Listed for IDE grouping only.
		Private/Shaders/KMeshFeatureVertexShader.glsl
		Private/Shaders/KMeshFeatureFragmentShader.glsl
		# The shared internal header (constants, the two GPU records, the pure helpers and the module class)
		# and the program-id table. `Private/` is already on this target's PRIVATE include path.
		Private/SceneRendererInternal.h
		Private/SceneRendererShaders.h
	SOURCES
		Private/SceneRendererModule.cpp
	# This plugin has NO `Public/` directory, so `maho_add_plugin` creates no `SceneRenderer.Interfaces`
	# target: every dependency below is an implementation detail of the one translation unit and is
	# therefore listed as PRIVATE. All of them are HEADER-ONLY interface targets -- the services are reached
	# through inline registry probes -- so `dumpbin /DEPENDENTS SceneRenderer.dll` stays
	# `MahoCore.dll + CRT + KERNEL32.dll` (R3).
	PRIVATE_DEPS
		Render.Interfaces
		RenderKit.Interfaces
		SceneMirror.Interfaces
		# `FProgramId` / `EShaderStageType` / `IShaderProgramLibrary`: the two stages are acquired BY ID from
		# the precompiled library. Header-only, so this adds an include path and no import.
		ShaderProgram.Interfaces
		# `Maho::PostProcessApplyProjectionJitter` (the inline projection jitter) is the ONE symbol used from
		# that header: the kit decides the Halton phase and the renderer must bake the SAME phase into its
		# camera. HEADER-ONLY, so `PostProcess.dll` stays out of the import table and a process without the
		# chain still renders (it simply has no temporal resolve to agree with).
		PostProcess.Interfaces
		RHI.Interfaces
		Log.Interfaces
		Math
)

# ── The TWO GPU parameter blocks, generated from their `.block` declarations ─────────────────────
#
# ONE `GeneratedUboLayout/<Name>.generated.h` per block, holding -- from ONE layout pass per block --
# `KMeshSceneBlockBytes` (std140, 96) / `KMeshObjectPushBlockBytes` (std430, 80), the per-field `Offset_`
# / `Span_` constants, `KMeshSceneSet` / `KMeshSceneBinding` (the `.block` spells both as numbers) and
# `K<Prefix>BlockGlsl` (the GLSL declaration itself, every member carrying `layout(offset = N)`).
#
# `MeshSceneUniform.block` is declared by BOTH stages (they read the same 96 B per-slot upload), so it is
# one block and one generated text, spliced into each by the offline packer. The CPU records
# (`FSceneUniform` / `FObjectPushConstants`) pin every generated number with `offsetof`, so a reordering on
# either side is a build failure rather than a silently shifted GPU buffer.
#
# The build-side directory is added PRIVATE here (this plugin is the only block user), and because this
# plugin has no `Public/` there is no `SceneRenderer.Interfaces` target for the generator to export it
# through -- which is exactly right for an anonymous feature plugin.
maho_generate_ubo_layout(TARGET SceneRenderer
	BLOCKS
		Private/Shaders/Blocks/MeshSceneUniform.block
		Private/Shaders/Blocks/MeshObjectPush.block)
