# `Material.dll` — the RUN-TIME material mechanism (M3 / F6.3): the material REGISTRY (cooked `.mcmat` +
# dev-path source `.mmat`), the frozen parameter layout, the instance/parameter table, the unified
# `MaterialParamSSBO` ring and the PSO cache.
#
# What it owns NOW (after the split):
#   - the frozen `.mmat` / `.mmatlayer` / `.mmatinst` schemas and their deterministic JSON / Binary codecs;
#   - the `.mcmat` (`MHMC` v1) decoder + validator: header / ABI / `SHA256_64` / platform section / one
#     `Acquire(Key, Platform, Words)` per non-empty `FProgramKey` (`MaterialCookedFormat.h`);
#   - the single unified `MaterialParamSSBO` ring (one Set 0 SSBO slot for the whole material table) plus
#     the four reserved 1x1 default textures;
#   - the permutation job table, the PSO cache and the built-in checkerboard FALLBACK -- whose two stages
#     are ACQUIRED BY ID from `IShaderProgramLibrary` (`"Material.Fallback.Vertex"` / `...Fragment"`), not
#     embedded here;
#   - the reverse-registered `IMaterialFallbackCompiler` hook (`IMaterial.h`), which `MaterialCompiler.dll`
#     fills at ITS `Startup()`. A shipped process has no compiler and needs none.
#
# What it NO LONGER owns (and must never own again -- that is the whole point of the split):
#   - the GLSL 460 emitter, the static analyzer, the named-parameter template engine, the CPU-math oracle
#     and the two fallback `.glsl` files. They live in `Plugins/MaterialCompiler/` (`TYPE Compiler`), which
#     is why this plugin calls `maho_embed_shaders` ZERO times and ships ZERO `#version` text.
#
# Zero cross-plugin `.lib` (verified with `dumpbin /DEPENDENTS Material.dll`):
#   INTERFACE_DEPS  RHI.Interfaces       (`FRHITextureHandle` / `FRHIBufferHandle` / `FRHIPipelineHandle`
#                                         and `IRHI::CreateGraphicsPipeline` / `CreateComputePipeline`:
#                                         header-only, no `.lib`)
#                   Asset.Interfaces     (`FAssetGuid` in the `.mmat` schema: header-only)
#                   Math                 (a consumer of this header very likely works in engine vectors)
#                   ShaderProgram.Interfaces  (`EShaderStageType` / `EShaderPlatformType` / `FProgramKey` /
#                                         `IShaderProgramLibrary`: the fallback stages and every cooked key)
#   PRIVATE_DEPS    Log.Interfaces      (log macros resolve through the service registry)
#                   VFS.Interfaces      (the unified ShaderDDC's disk layer is retargeted through it;
#                                        resolved at RUN time through `Maho::GetVFS()`)
#                   Reflect.Interfaces  (the reflection table the Archive codec reads)
#                   Archive.Interfaces  (the JSON / Binary codec hub, resolved at RUN time)
#   => MahoCore.dll + CRT + KERNEL32.dll, and NOTHING else.
#
# NO `Render.Interfaces` (M3): the plugin used to name it for `EShaderStageType` and the
# `GetOrCreate*Pipeline` contracts. Both are gone -- the stage enum moved to `ShaderProgram` (F3-F7 / M0)
# and the pipelines are `IRHI`'s own calls, so `Material.dll` contains no `<Render/...>` include at all.
# That also removes the include path from every consumer of `Material.Interfaces`; each one that needs
# `Render` (all of them already did) names `Render.Interfaces` itself.
#
# Independence red line: this target names NO `GPUDriven` / `VirtualTexture` / `SurfaceCache` / `VoxelSDF` /
# `NanoMesh` / `ECS` / `UI` / `WorldFX` / `Projects` interface and its sources include no such header. Every
# consumer reaches the service anonymously through `Maho::GetMaterialService()`, so the plugin installs,
# hot-reloads and unloads without any of them.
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
		# include it, `MaterialParamBuffer.cpp` lays the ring out from it and the GLSL emitter appends it.
		Public/Material/MaterialSsboCapacity.h
		Public/Material/MaterialParamLayout.h
		Public/Material/MaterialShaderABI.h
		# The `.mcmat` (`MHMC` v1) record + its fixed-width codec: the ONE artefact a shipped build reads.
		Public/Material/MaterialCookedFormat.h
		Public/Material/IMaterial.h
		# The declarative sources of UBO 0 and the per-draw push range. `maho_generate_ubo_layout` (see
		# the call below) turns each into `GeneratedUboLayout/<Name>.generated.h`; listed here for IDE
		# grouping only -- the generation is attached by that call.
		Private/Shaders/Blocks/MaterialFrameConstants.block
		Private/Shaders/Blocks/MaterialPushConstants.block
	SOURCES
		Private/MaterialCodec.cpp
		Private/MaterialModule.cpp
		Private/MaterialParamBuffer.cpp
		Private/MaterialShaderMap.cpp
	INTERFACE_DEPS
		RHI.Interfaces
		Asset.Interfaces
		Math
		# F3-F7 / M0+M1: `Public/Material/MaterialShaderABI.h` takes its SHA-256 from
		# `<Shader/ContentHash.h>` (`FMaterialHash128` / `FMaterialHasher` are `using` aliases of
		# `FContentHash128` / `FContentHasher`), so the engine has exactly ONE hash implementation; the
		# `.mcmat` codec hashes its payload with the same primitive, and every stage key is a standard
		# `FProgramKey`. Header-only, `Runtime -> Runtime`.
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
# These two blocks STAY HERE (M3) even though the emitter moved: `MaterialParamLayout.h` is a PUBLIC header
# and its `offsetof` asserts read the generated numbers, and `IMaterial.h` reads the push half next to
# `KMaterialPushConstantBytes`. The generated directory is exported through `Material.Interfaces` by the
# generator itself, exactly like `IVFX.h` / `IWater.h` / `IAtmosphere.h` do for their own blocks -- which is
# ALSO how `Plugins/MaterialCompiler/Private/MaterialFallbackShaders.h` (compiled into
# `ShaderProgramCompiler`) reaches `KMaterialFrameBlockGlsl` / `KMaterialPushBlockGlsl` without owning them.
#
# THREE consumers of the same two texts, so a field cannot reach one without the others:
#   * the run-time emitter (`MaterialCompiler`'s `MaterialGlslEmitter.cpp`) appends `K<Prefix>BlockGlsl` to
#     every generated material shader. `FMaterialParamBuffer` (the SSBO at binding 12) is NOT one of these
#     `.block` files because its array lengths are C++ constants rather than std140 field offsets: since
#     R7A its declaration -- text AND lengths -- comes from
#     `Material/MaterialSsboCapacity.h::BuildMaterialParamSsboGlslDeclaration()`, the same header that
#     produces the CPU region offsets, so the CPU and the shader cannot disagree (R22: C++ composes the
#     text, the constants are injected with `std::to_string`).
#   * the two fallback stages splice it at their `//@MAHO_UBO_BLOCK@` marker (now compiled in
#     `MaterialCompiler`, registered into the ShaderCatalog).
#   * the CPU records assert their `offsetof`s against it (`MaterialParamLayout.h` / `IMaterial.h`).
maho_generate_ubo_layout(TARGET Material
	BLOCKS
		Private/Shaders/Blocks/MaterialFrameConstants.block
		Private/Shaders/Blocks/MaterialPushConstants.block)