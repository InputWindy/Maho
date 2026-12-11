# `MaterialCompiler.dll` -- the material COMPILER (`TYPE Compiler`): static analyzer, GLSL 460 emitter,
# named-parameter template engine, CPU-math oracle, the two fallback stages, and the `.mcmat` cook.
#
# M3 / F6.3 (`docs/MAHO_M2_M3_VARIANTS_AND_MATERIAL_SPLIT_PLAN.md` §二 M3-2/M3-3,
# `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §1.1/§1.2/§4) split `Material` into:
#
#   Material (Runtime, SHIPS)          MaterialCompiler (Compiler, dev/editor only)
#   ─────────────────────────          ────────────────────────────────────────────
#   registry / instances / SSBO        analyzer + sandbox
#   PSO cache / parameter upload       GLSL 460 emitter + template engine
#   `.mcmat` decode + validation       CPU-math oracle
#   fallback PSO from the library      the two fallback stages (registered into the ShaderCatalog)
#
# What "Compiler" means here (see `cmake/MahoPlugin.cmake`):
#   - an `Editor` configure always builds it;
#   - a `Runtime` configure builds it only while `MAHO_BUILD_COMPILER` is ON (the M0..M4 transition);
#   - it may depend on Runtime modules and on other Compiler modules -- the LEGAL direction of the
#     inversion. The reverse edge (a `TYPE Runtime` target naming THIS target or
#     `MaterialCompiler.Interfaces`) is a CONFIGURE error in `maho_finalize_module_manifest()`.
#
# ZERO cross-plugin `.lib` (`dumpbin /DEPENDENTS MaterialCompiler.dll` is MahoCore + CRT + KERNEL32):
#   INTERFACE_DEPS  Material.Interfaces        (the IR, the frozen layout, the shader ABI, `.mcmat`)
#                   ShaderProgram.Interfaces   (the stage / platform enums, `FProgramKey`, the library)
#   PRIVATE_DEPS    ShaderProgramCompiler.Interfaces  (`IShaderProgramCompiler::CompileGlsl`, the ONE
#                                                     `shaderc` owner: a Compiler -> Compiler edge)
#                   Log.Interfaces
#
# `Render.Interfaces` is NOT in this list: the emitter no longer includes `<Render/IRender.h>` (it needs
# `EShaderStageType`, which `Shader/ShaderPlatform.h` owns). The fallback CATALOG names it, because the
# fallback descs are `FShaderProgramDesc`s -- and that catalog is compiled into `ShaderProgramCompiler`,
# not into this DLL, so the declaration below carries the dependency (`DEPS Render.Interfaces`).
#
# `maho_embed_shaders(TARGET MaterialCompiler)` generates `Shaders/KMaterialFallback*Glsl.glsl.h` from the
# two `.glsl` files. Those headers are consumed by `Private/MaterialFallbackShaders.h`, which is consumed by
# `Private/MaterialFallbackCatalog.cpp` -- a translation unit compiled INTO `ShaderProgramCompiler` by the
# `maho_register_shader_catalog` call below. That call therefore exports this plugin's `Private/` directory
# (for the header) and this plugin's binary directory (for the generated `Shaders/` headers), and it names
# `MaterialCompiler.Interfaces` in its `DEPS` so `cmake/MahoShaderHeader.cmake`'s finalizer emits the
# `add_dependencies(ShaderProgramCompiler MahoShaderHeaders_MaterialCompiler)` that a clean build needs.
maho_add_plugin(
	NAME MaterialCompiler
	TYPE Compiler
	HEADERS
		Public/MaterialCompiler/IMaterialCompiler.h
		# Private headers listed for IDE grouping only; every one of them is compiled into this target.
		Private/MaterialCpuMath.h
		Private/MaterialFallbackShaders.h
		Private/MaterialGlslEmitter.h
		Private/MaterialShadersCommon.h
		Private/MaterialStaticAnalyzer.h
		Private/MaterialTemplate.h
		# Shader sources: pure GLSL, embedded at BUILD time into `Shaders/<VarName>.glsl.h` (see the
		# `maho_embed_shaders` call below). Listed for IDE grouping only, never a translation unit.
		Private/Shaders/KMaterialFallbackFragmentGlsl.glsl
		Private/Shaders/KMaterialFallbackVertexGlsl.glsl
	SOURCES
		Private/MaterialCompilerModule.cpp
		Private/MaterialCpuMath.cpp
		Private/MaterialGlslEmitter.cpp
		Private/MaterialStaticAnalyzer.cpp
		Private/MaterialTemplate.cpp
	INTERFACE_DEPS
		Material.Interfaces
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		ShaderProgramCompiler.Interfaces
		Log.Interfaces
)

# ── The two build-time attachments: BOTH only exist when this plugin was really configured ───────
#
# A `Runtime` configure with `MAHO_BUILD_COMPILER=OFF` (the M5 ship shape) SKIPS the `maho_add_plugin`
# call above, so neither `MaterialCompiler` nor `MaterialCompiler.Interfaces` exists. Calling
# `maho_embed_shaders` / `maho_register_shader_catalog` unconditionally would then fail the CONFIGURE with
# "unknown target", which is exactly the class of bug the ship preset must never see -- and emitting a
# ShaderCatalog in a build that contains no compiler would be meaningless anyway (`IShaderProgramCompiler`
# is absent, so nothing could ever assemble an entry). The guard makes "no compiler in this configure" a
# supported state instead of a configure error.
if(TARGET MaterialCompiler)
	# `Shaders/<VarName>.glsl.h` for the two fallback stages. The DEFAULT `const char*` type is kept: the
	# descs in `Private/MaterialFallbackShaders.h` use the literals as `std::string_view` parts (a
	# `const char*` converts without a copy and `MakeMarkedProgramParts` is `constexpr` over it), which is
	# exactly what the plugin shipped before the split -- the bytes are an R0 invariant, so the type stays.
	maho_embed_shaders(TARGET MaterialCompiler)

	# ── The two fallback stages enter the global ShaderCatalog ───────────────────────────────────
	#
	# THIS is what removes the last GLSL text from `Material.dll`: the Runtime names
	# `"Material.Fallback.Vertex"` / `"Material.Fallback.Fragment"` and gets SPIR-V back from
	# `IShaderProgramLibrary::AcquireProgramForDevice`, whether that answer comes from this catalog (a dev
	# build: assemble -> ShaderDDC -> `shaderc`) or from a baked `ShaderLibrary.bin` (a shipped build: no
	# compiler on disk at all).
	#
	# `SOURCES` is compiled into `ShaderProgramCompiler` (never into this DLL), `LAYER Engine` files it with
	# the engine catalogs, and `DEPS` are INTERFACE targets only -- the macro refuses a real library, because
	# a catalog needs include paths and inline code and nothing else. `MaterialCompiler.Interfaces` is in the
	# list for the ORDERING it buys: `cmake/MahoShaderHeader.cmake`'s finalizer emits
	# `add_dependencies(ShaderProgramCompiler MahoShaderHeaders_MaterialCompiler)` for every target that
	# links it, which is what makes a clean build generate the embedded headers before compiling the catalog.
	maho_register_shader_catalog(
		OWNER MaterialCompiler
		LAYER Engine
		SOURCES Private/MaterialFallbackCatalog.cpp
		DEPS Material.Interfaces Render.Interfaces ShaderProgram.Interfaces MaterialCompiler.Interfaces
		INCLUDE_DIRS Private ${CMAKE_CURRENT_BINARY_DIR})
else()
	message(STATUS
		"[Maho] MaterialCompiler skipped (MAHO_BUILD_COMPILER=OFF): no fallback ShaderCatalog and no "
		"embedded fallback stages in this configure -- a shipped process loads both from ShaderLibrary.bin.")
endif()