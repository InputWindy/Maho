# `MahoShaderCook.exe` -- the OFFLINE shader cook (F3-F7 / M4-2).
#
# WHAT IT IS: the ONE build-time tool that turns this build's declarative `ShaderCatalog` (and, with
# `--content-dir`, a project's `.mmat` assets) into the two artefacts a SHIPPED process reads:
#
#   * `ShaderLibrary.bin` (`MHSL` v1, `Plugins/ShaderProgram/Public/Shader/ShaderLibraryFormat.h`) -- every
#     built-in program's SPIR-V, keyed by the standard 128-bit `FProgramKey`, stamped with `KShaderRevision`;
#   * `<material>.mcmat` (`MHMC` v1, `Plugins/Material/Public/Material/MaterialCookedFormat.h`) -- the cooked
#     record of one Master Material, whose pass keys resolve into the SAME library.
#
# WHY IT IS AN `add_executable` AND NOT A PLUGIN: it is a tool, so it may link `MahoRuntime` and name the
# `TYPE Compiler` modules' `.Interfaces`. A plugin could not: `cmake/MahoPlugin.cmake`'s
# `maho_finalize_module_manifest()` fails the CONFIGURE when a `TYPE Runtime` target (or a Runtime
# `.Interfaces` chain) names a Compiler target, and that gate is what makes "a shipped build contains no
# compiler" a build fact instead of a promise.
#
# ZERO PLUGIN `.lib`:
#   * the ONLY import library is `MahoRuntime` (`MahoCore` arrives through it), exactly like
#     `MahoGamePlayer`;
#   * every capability -- `IShaderProgramLibrary`, `IShaderProgramCompiler` (+ its `IShaderProgramRegistry`),
#     `IMaterialService`, `IMaterialCompiler`, `IVirtualFileSystem`, `IPaths` -- is resolved ANONYMOUSLY at
#     run time (`Maho::GetService<T>()`) from the `Config.StartupModules` batch below;
#   * everything else named here is a header-only `*.Interfaces` target, i.e. an include path and never a
#     link edge. `dumpbin /DEPENDENTS MahoShaderCook.exe` answers
#     `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
#
# ZERO GPU, ON PURPOSE: `Config.StartupModules` in `Private/Main.cpp` names NO `RHI` and NO `Platform`, so
# the cook runs on a machine that has no Vulkan device at all -- which is what makes "the same inputs
# produce the same bytes on any machine" testable in CI. Installing `RHI` here would silently couple the
# cook to a driver.
#
# BUILD ORDER ONLY (`add_dependencies`): the plugin DLLs must exist next to the executable before its first
# run. Every one of them is installed anonymously at run time, so not one contributes an import.
add_executable(MahoShaderCook
	Private/Main.cpp
)

# Every self-built EXE allocates through MahoCore's `FMemory` like every DLL in the process: one module left
# out of the global `operator new` takeover is one module whose objects live on the CRT heap while its
# neighbours release them on `FMemory`'s (a silent 0xC0000005 rather than a build error).
maho_attach_global_new(MahoShaderCook)
maho_group_sources(MahoShaderCook)

# The exact module set the executable boots (`FEngineConfig::StartupModules`). `ShaderProgram` owns the
# `IShaderProgramLibrary`; `ShaderProgramCompiler` owns `shaderc` and the generated `ShaderCatalog`
# aggregation; `Material` owns `IMaterialService` (the `.mmat` codecs) and `MaterialCompiler` owns the cook.
# `VFS` is what `--ddc-dir` mounts and what the ShaderDDC's `/Saved/ShaderDDC` layer writes through.
add_dependencies(MahoShaderCook
	Paths
	Name
	Config
	Log
	VFS
	Reflect
	Archive
	Asset
	ShaderProgram
	ShaderProgramCompiler
	Material
	MaterialCompiler
)

# Header-only interface targets ONLY (see the header comment): include paths, zero plugin `.lib` imports.
target_link_libraries(MahoShaderCook PRIVATE
	MahoRuntime
	Paths.Interfaces
	Config.Interfaces
	Log.Interfaces
	VFS.Interfaces
	Reflect.Interfaces
	Archive.Interfaces
	Asset.Interfaces
	# `Shader/IShaderProgramLibrary.h`, `Shader/ShaderLibraryFormat.h`, `Shader/ShaderProgramKey.h`,
	# `Shader/ShaderPlatform.h` and -- through this target -- `Generated/ShaderRevision/
	# ShaderRevision.generated.h` (`KShaderRevision`), which this tool stamps into the library it writes.
	ShaderProgram.Interfaces
	# `ShaderCompiler/IShaderProgramCompiler.h` + `ShaderCompiler/IShaderProgramRegistry.h`: the catalog
	# enumeration and the `CompileGlsl` entry point. Header-only; the module itself is loaded anonymously.
	ShaderProgramCompiler.Interfaces
	# `Material/IMaterial.h` + `Material/MaterialCookedFormat.h`: the `.mmat` codec and the `.mcmat` writer.
	Material.Interfaces
	# `MaterialCompiler/IMaterialCompiler.h`: `CookMaterialToRecord`.
	MaterialCompiler.Interfaces
)
target_compile_features(MahoShaderCook PRIVATE cxx_std_20)

# The cook is the largest single translation unit outside the Sandbox (every codec, every catalog type and
# the whole CLI are walked in one TU). Debug builds can exceed the default COFF section budget and stop with
# C1128, so this one target asks for the larger object format. It is a compiler-capacity switch only: no
# diagnostic is suppressed and `/W4` still applies.
if(MSVC)
	target_compile_options(MahoShaderCook PRIVATE /bigobj)
endif()