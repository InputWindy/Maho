# `Material.dll` — the RUN-TIME material mechanism: the material REGISTRY (cooked `.mcmat` + source
# `.mmat`), the frozen parameter layout, the instance/parameter table, the unified `MaterialParamSSBO`
# ring and the PSO cache.
#
# What it owns:
#   - the frozen `.mmat` / `.mmatlayer` / `.mmatinst` schemas and their deterministic JSON / Binary codecs;
#   - the `.mcmat` (`MHMC` v1) decoder + validator: header / ABI / `SHA256_64` / platform section / one
#     `Acquire(Key, Platform, Words)` per non-empty `FProgramKey` (`MaterialCookedFormat.h`);
#   - the single unified `MaterialParamSSBO` ring (one Set 0 SSBO slot for the whole material table) plus
#     the four reserved 1x1 default textures;
#   - the permutation job table, the PSO cache and the built-in checkerboard FALLBACK -- whose two stages
#     are ACQUIRED BY PROGRAM ID from the precompiled library (`"Material.Fallback.Vertex"` /
#     `"Material.Fallback.Fragment"`, through `IShaderProgramLibrary::AcquireProgramForDevice`), never
#     embedded here and never compiled here.
#
# ZERO EMBEDDED GLSL — and zero shader compiler:
#   - this manifest embeds no `.glsl` and generates no `.glsl.h`: no `#version` text ever reaches
#     `Material.dll` (R22: an embedded header lives in the build tree, and this target does not ask for one);
#   - the two fallback stages ARE ordinary GLSL sources under `Private/Shaders/`, and they are inputs of the
#     OFFLINE packer (`cmake/MahoOfflineShaderPack.py`), which compiles them into `ShaderLibrary.bin` at
#     build time. The plugin reads SPIR-V out of that library at run time and holds no GLSL text;
#   - the `.block` files below therefore STAY: they are the declarative source of the UBO / push-constant
#     layout, and the packer splices the generated GLSL declarations into those two `.glsl` stages at their
#     `//@MAHO_UBO_BLOCK@` markers. This target keeps the layouts, not the programs.
#
# What it does NOT own: the GLSL emitter, the static analyzer and the named-parameter template engine.
# They are cook-side passes and are not part of this engine tree; `Public/Material/IMaterial.h` keeps the
# tiny `IMaterialFallbackCompiler` ABI only so a Runtime build that has no compiler can answer
# `HasFallbackCompiler() == false` and refuse a source `.mmat` with a diagnostic instead of crashing.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Material.dll`):
#   INTERFACE_DEPS  RHI.Interfaces       (`FRHITextureHandle` / `FRHIBufferHandle` / `FRHIPipelineHandle`
#                                         and `IRHI::CreateGraphicsPipeline` / `CreateComputePipeline`:
#                                         header-only, no `.lib`)
#                   Asset.Interfaces     (`FAssetGuid` in the `.mmat` schema: header-only)
#                   Math                 (a consumer of this header very likely works in engine vectors)
#                   ShaderProgram.Interfaces  (`EShaderStageType` / `EShaderPlatformType` / `FProgramKey` /
#                                         `FProgramId` / `IShaderProgramLibrary`: the fallback stages and
#                                         every cooked key)
#   PRIVATE_DEPS    Log.Interfaces      (log macros resolve through the service registry)
#                   VFS.Interfaces      (the unified ShaderDDC's disk layer is retargeted through it;
#                                        resolved at RUN time through `Maho::GetVFS()`)
#                   Reflect.Interfaces  (the reflection table the Archive codec reads)
#                   Archive.Interfaces  (the JSON / Binary codec hub, resolved at RUN time)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# NO `Render.Interfaces`: the stage enum moved to `ShaderProgram`, the pipelines are `IRHI`'s own calls, and
# this plugin contains no `<Render/...>` include at all. A consumer of `Material.Interfaces` that needs
# `Render` names it itself.
#
# Independence red line: this target names no EXCLUDED plugin interface (see
# `docs/MAHO_ENGINEERING_RED_LINES.md` for the authoritative list) and its sources include no such header.
# Every consumer reaches the service anonymously through `Maho::GetMaterialService()`, so the plugin
# installs, hot-reloads and unloads without any of them.
#
# `RHI` / `Asset` / `ShaderProgram` are configured BEFORE this directory in `Plugins/CMakeLists.txt`, so
# naming their header-only `.Interfaces` targets here is a forward reference the configure order satisfies.
maho_add_plugin(
	NAME Material
	TYPE Runtime
	HEADERS
		Public/Material/MaterialTypes.h
		Public/Material/MaterialIR.h
		# R7A: the unified `MaterialParamSSBO`'s capacity ABI -- the four region byte offsets, the emitted
		# `std430` declaration text and the slot allocator. `MaterialParamLayout.h` / `MaterialTypes.h`
		# include it and `MaterialParamBuffer.cpp` lays the ring out from it.
		Public/Material/MaterialSsboCapacity.h
		Public/Material/MaterialParamLayout.h
		Public/Material/MaterialShaderABI.h
		# The `.mcmat` (`MHMC` v1) record + its fixed-width codec: the ONE artefact a shipped build reads.
		Public/Material/MaterialCookedFormat.h
		Public/Material/IMaterial.h
		# The declarative sources of UBO 0 and the per-draw push range. `maho_generate_ubo_layout` (see the
		# call below) turns each into `GeneratedUboLayout/<Name>.generated.h`; listed here for IDE grouping
		# only -- the generation is attached by that call.
		Private/Shaders/Blocks/MaterialFrameConstants.block
		Private/Shaders/Blocks/MaterialPushConstants.block
		# The two fallback stages, as PURE GLSL. They are NOT embedded into this DLL: the offline packer
		# (`cmake/MahoOfflineShaderPack.py`) reads them from the source tree and bakes them into
		# `ShaderLibrary.bin` under the ids `Material.Fallback.Vertex` / `.Fragment`. Listed for IDE grouping.
		Private/Shaders/KMaterialFallbackVertexGlsl.glsl
		Private/Shaders/KMaterialFallbackFragmentGlsl.glsl
	SOURCES
		Private/MaterialCodec.cpp
		Private/MaterialModule.cpp
		Private/MaterialParamBuffer.cpp
		Private/MaterialShaderMap.cpp
	INTERFACE_DEPS
		RHI.Interfaces
		Asset.Interfaces
		Math
		# `Public/Material/MaterialShaderABI.h` takes its SHA-256 from `<Shader/ContentHash.h>`
		# (`FMaterialHash128` / `FMaterialHasher` are `using` aliases of `FContentHash128` /
		# `FContentHasher`), so the engine has exactly ONE hash implementation; the `.mcmat` codec hashes its
		# payload with the same primitive, and every stage key is a standard `FProgramKey`. Header-only,
		# `Runtime -> Runtime`.
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
		VFS.Interfaces
		Reflect.Interfaces
		Archive.Interfaces
)

# ── UBO 0 and the push range, generated from their `.block` declarations ─────────────────────────
#
# ONE `GeneratedUboLayout/<Name>.generated.h` per block, holding -- from ONE layout pass (std140 for UBO
# 0, std430 for the push range) -- `KMaterialFrameBlockBytes` (288) / `KMaterialPushBlockBytes` (80), the
# per-field `Offset_` / `Span_` constants, `KMaterialFrameSet` / `KMaterialFrameBinding` (the `.block`
# spells both as numbers) and `K<Prefix>BlockGlsl`, the GLSL declaration itself.
#
# These two blocks STAY HERE even though the emitter is not: `MaterialParamLayout.h` is a PUBLIC header and
# its `offsetof` asserts read the generated numbers, and `IMaterial.h` reads the push half next to
# `KMaterialPushConstantBytes`. The generated directory is exported through `Material.Interfaces` by the
# generator itself, exactly like `IAtmosphere.h` / `IPostProcess.h` do for their own blocks -- which is
# ALSO how the offline packer reaches `KMaterialFrameBlockGlsl` / `KMaterialPushBlockGlsl` (it reads the
# generated headers out of the build tree) without this plugin owning a program.
#
# THREE consumers of the same two texts, so a field cannot reach one without the others:
#   * the two fallback stages splice it at their `//@MAHO_UBO_BLOCK@` marker -- at PACK time, in
#     `cmake/MahoOfflineShaderPack.py`, so the bytes the GPU receives and the bytes the CPU asserts are
#     generated from the same declaration;
#   * the CPU records assert their `offsetof`s against it (`MaterialParamLayout.h` / `IMaterial.h`);
#   * `FMaterialParamBuffer` (the SSBO at binding 12) is NOT one of these `.block` files because its array
#     lengths are C++ constants rather than std140 field offsets: since R7A its declaration -- text AND
#     lengths -- comes from `Material/MaterialSsboCapacity.h::BuildMaterialParamSsboGlslDeclaration()`,
#     the same header that produces the CPU region offsets, so the CPU and the shader cannot disagree
#     (R22: C++ composes the text, the constants are injected with `std::to_string`).
maho_generate_ubo_layout(TARGET Material
	BLOCKS
		Private/Shaders/Blocks/MaterialFrameConstants.block
		Private/Shaders/Blocks/MaterialPushConstants.block)
