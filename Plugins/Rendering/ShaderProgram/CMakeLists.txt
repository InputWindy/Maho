# `ShaderProgram.dll` -- the Runtime owner of the shader IDENTITY layer (F3-F7 / M0).
#
# What it owns (every header below is header-only, pure CPU, zero third-party):
#   Public/Shader/ContentHash.h          the ONE FIPS 180-4 SHA-256 in the repository (64/128/256-bit
#                                        truncations, non-destructive finalization)
#   Public/Shader/ShaderPlatform.h       `EShaderStageType` (lifted out of Render/ShaderProgramDesc.h) and
#                                        `EShaderPlatformType` + `GetDeviceShaderPlatform` (lifted out of
#                                        Render/IRender.h) -- both source-compatible, both originals now
#                                        `#include <Shader/ShaderPlatform.h>`
#   Public/Shader/ShaderProgramKey.h     `FProgramKey`, `FProgramId`, `FShaderDefineToken` (16 B inline),
#                                        `FShaderDefineItem`, `ComputeProgramIdHash64`, `ComputeDefinesHash64`
#   Public/Shader/ShaderVariantDomain.h  the engine-level declarative variant framework (axis table,
#                                        mandatory usage table, legality, mixed-radix enumerator)
#   Public/Shader/ShaderLibraryFormat.h  `MHSL` v1 -- fixed-width container, SHA256_64 header/section
#                                        checks, deterministic de-duplicating writer, full-validation reader
#   Public/Shader/IShaderProgramLibrary.h `IShaderProgramLibrary` + `IShaderFallbackCompiler`
#   Private/ShaderProgramModule.cpp      the `IShaderProgramLibrary` service (library load / resolve /
#                                        acquire / fallback registration / counters)
#
# Dependency direction (the whole point of the F3-F7 split):
#   - `INTERFACE_DEPS RHI.Interfaces` -- `ShaderPlatform.h` names `GetRHI()` / `ERHIFeatureLevel`, which
#     are inline registry lookups + a plain enum. Header-only: `ShaderProgram.dll` imports NO RHI DLL.
#   - `PRIVATE_DEPS  Log.Interfaces`  -- the log macros resolve through the service registry, so the
#     import table is `MahoCore.dll + CRT + KERNEL32.dll` and NOTHING else.
#   - NO shaderc, NO Vulkan, NO <Render/...>, NO <Material/...>. The compiler stack lives in
#     `Plugins/ShaderProgramCompiler` (`TYPE Compiler`) and registers itself INTO this module at
#     `Startup()` through the pure `IShaderFallbackCompiler` callback.
#
# Configured in `Plugins/CMakeLists.txt` AFTER `RHI` (its only `.Interfaces` dependency) and BEFORE
# `Render` / `Material` / `ShaderProgramCompiler`, all of which name `ShaderProgram.Interfaces`.
maho_add_plugin(
	NAME ShaderProgram
	TYPE Runtime
	HEADERS
		Public/Shader/ContentHash.h
		Public/Shader/ShaderPlatform.h
		Public/Shader/ShaderProgramKey.h
		Public/Shader/ShaderVariantDomain.h
		Public/Shader/ShaderLibraryFormat.h
		Public/Shader/IShaderProgramLibrary.h
	SOURCES
		Private/ShaderProgramModule.cpp
	INTERFACE_DEPS
		RHI.Interfaces
	PRIVATE_DEPS
		Log.Interfaces
)

# ── M4-1: the generated shader revision, exported to EVERY consumer of `ShaderProgram.Interfaces` ─────
#
# `cmake/MahoShaderRevision.cmake` (included by the root `CMakeLists.txt` before `add_subdirectory(Plugins)`)
# writes `<build>/Generated/ShaderRevision/ShaderRevision.generated.h`, which declares
# `Maho::KShaderRevision` / `KShaderRevisionHex`. That number is the identity every `ShaderLibrary.bin` is
# stamped with, so the three consumers that need it are spread across all five layers:
#
#   * `Tools/MahoShaderCook` (links `ShaderProgram.Interfaces`) stamps it into the library it writes;
#   * `Projects/DefaultGame/App/MahoGamePlayer` (links `ShaderProgram.Interfaces`) passes it to
#     `IShaderProgramLibrary::LoadLibraryFromFile` as the expected revision;
#   * `Samples/Sandbox` (links `ShaderProgram.Interfaces`) asserts it is non-zero and refuses a wrong one.
#
# Exporting the directory HERE -- on the header-only interface target, never on the plugin's own private
# include list -- is what lets each of them write `#include <ShaderRevision.generated.h>` with no `-I`
# entry of its own and without a build-order edge (the header is written at CONFIGURE time). It is an
# include path only: no `.lib`, no `add_dependencies`, nothing that could make a Runtime consumer depend on
# a Compiler module.
if(NOT MAHO_SHADER_REVISION_INCLUDE_DIR)
	message(FATAL_ERROR
		"Plugins/ShaderProgram: 'MAHO_SHADER_REVISION_INCLUDE_DIR' is not set, so "
		"ShaderRevision.generated.h has no directory to export.\n"
		"The root CMakeLists.txt must `include(MahoShaderRevision)` BEFORE `add_subdirectory(Plugins)`; "
		"without it every ShaderLibrary.bin would be stamped with a number nobody honours.")
endif()
target_include_directories(ShaderProgram.Interfaces INTERFACE
	"${MAHO_SHADER_REVISION_INCLUDE_DIR}")