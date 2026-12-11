# Anonymous render plugin: the FLAT RDG (`Render.dll`) built on the host's single `FTaskSystem`.
#
# This target is PURE MECHANISM: the frame graph, the named persistent render-target registry, the
# multi-stream geometry pool, the vertex-factory registry and the PSO cache. It contains NO concrete
# topology (no SceneColor / ViewportColor / GameCompositeColor), NO clear colour, NO built-in mesh and NO
# built-in vertex factory: every one of those is a project-side concern
# (`Projects/DefaultGame/Plugins/RenderKit`).
#
# F3-F7 / M0 + M1 -- THE COMPILER IS GONE FROM THIS DLL, AND SO IS THE ENTRY POINT:
#   - `find_package(Vulkan)`, the static `shaderc_combined(d).lib` link, `Private/ShaderCompiler.cpp` and
#     `/IGNORE:4099` all MOVED to `Plugins/ShaderProgramCompiler` (`TYPE Compiler`), together with the
#     `shaderc/shaderc.hpp` include. `Render.dll` therefore has ZERO third-party dependency and drops from
#     ~5.4 MB to a few hundred KB;
#   - M1 deleted the `IRenderService::CompileGlsl*` virtuals themselves (`Public/Render/IRender.h`) and
#     their implementations (`Private/RenderModule.cpp`). Every former call site -- 130 of them -- compiles
#     through `IShaderProgramLibrary` (`<Shader/IShaderProgramLibrary.h>`, `ShaderProgram`, Runtime) or
#     through a `ShaderCatalog` program id (header-only `AcquireProgramForDevice`, e.g.
#     `Public/Render/GpuSkinning.h`). No compiler type, no compiler header, no compiler link;
#   - a build that ships without `ShaderProgramCompiler.dll` still loads `Render.dll`; the shader library
#     simply reports "no fallback compiler registered" the first time someone asks it to compile.
#   - `cmake/MahoLayoutInvariants.cmake` invariant 3 now makes a reappearance of a `CompileGlsl*ToSpirv`
#     entry point a CONFIGURE error anywhere under Engine/Plugins/Projects/Samples.
#
# Third-party isolation, as a build-level guarantee rather than a convention:
#   - `Public/Render/IRender.h` stays zero-third-party (Core + Math + RHI + Shader interface headers);
#   - the generated `Render.Interfaces` target carries include paths ONLY, so a consumer never puts
#     `Render.dll` into its PE import table;
#   - `AdditionalIncludeDirectories` of `Render.vcxproj` contains no `Asset` and no `Projects` path.
#
# GLSL SOURCE SEPARATION (S4, docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md):
# `Public/Render/Shaders/KGpuSkinComputeGlsl.glsl` is the pure-GLSL compute skinning kernel, and
# `maho_embed_shaders(TARGET Render ...)` generates `Shaders/KGpuSkinComputeGlsl.glsl.h` into the build
# tree at build time. It is reached from the header-only `Public/Render/GpuSkinning.h`, so the function
# also exports that build-side include directory through `Render.Interfaces` -- that is what lets a
# consumer (e.g. `Samples/Sandbox`) resolve `#include "Shaders/KGpuSkinComputeGlsl.glsl.h"` from its own
# `-I` list.
#
# This target is the ONE in this group that needs `TYPE std::string_view`: `GpuSkinning.h:184-185` calls
# `KGpuSkinComputeGlsl.find(KGpuSkinGlslThreadGroupMarker)` and compares against
# `std::string_view::npos`. The old declaration was `inline constexpr std::string_view KGpuSkinComputeGlsl`
# and stays that way; a `const char*` would break `.find`. The C++ edit is the `#include` PATH in
# `Public/Render/GpuSkinning.h`, which moves from the old short name (`"Shaders/GpuSkinCompute.glsl.h"`)
# to the variable name (`"Shaders/KGpuSkinComputeGlsl.glsl.h"`) because contract 1.1 makes the file stem
# the variable name. No consuming statement changed.
#
# Provenance (this NOTE has to stay here: `.glsl` bytes are frozen shader text). Unlike the snippet
# consumers in this group, this kernel is handed to the compiler VERBATIM (no prepended `#version`), so the
# file opens with `#version 450` at offset 0 and `GpuSkinning.h:184` additionally asserts the source still
# contains the `local_size_x = 64` and `SkinnedVertices[VertexIndex].CurrTangent` markers. The file stem IS
# the C++ variable name (contract 1.1).
#   KGpuSkinComputeGlsl.glsl  the complete compute skinning shader: one dispatch writes current AND previous
#                             frame CurrPosition / PrevPosition / CurrNormal / CurrTangent for one mesh
#                             (was GpuSkinning.h:117-290; follows UE 5.6
#                             `GpuSkinCacheComputeShader.usf` + `GpuSkinCommon.ush`).
maho_add_plugin(
	NAME Render
	TYPE Runtime
	HEADERS
		Public/Render/IRender.h
		Public/Render/VertexFactory.h
		# W1B.2: the GPU skinning mechanism. Both headers are HEADER-ONLY (no translation unit, no export,
		# no new virtual on `IRenderService`), so a consumer instantiates the context / factory in its own
		# module and `Render.dll`'s export table and `IRenderService` vtable are byte-identical to before.
		Public/Render/GpuSkinning.h
		Public/Render/SkinnedMeshVertexFactory.h
		# The declarative source of the skinning push-constant range. `maho_generate_ubo_layout` (see
		# the call below) turns it into `GeneratedUboLayout/GpuSkinPushConstants.generated.h`; listed
		# here for IDE grouping only.
		Public/Render/Shaders/Blocks/GpuSkinPushConstants.block
		# Shader source: pure GLSL, embedded at build time into `Shaders/KGpuSkinComputeGlsl.glsl.h` (see
		# the `maho_embed_shaders` call below). Listed for IDE grouping only.
		Public/Render/Shaders/KGpuSkinComputeGlsl.glsl
	SOURCES
		Private/RDGBuilder.cpp
		Private/RenderModule.cpp
	INTERFACE_DEPS
		Math
		RHI.Interfaces
		# F3-F7 / M0+M1: `Public/Render/ShaderProgramDesc.h` and `Public/Render/IRender.h` take their
		# stage / platform enumerations from `<Shader/ShaderPlatform.h>`, and the header-only
		# `Public/Render/GpuSkinning.h` acquires its kernel through `<Shader/IShaderProgramLibrary.h>`.
		# Both are header-only Runtime interfaces (`Render -> ShaderProgram`, legal), so `Render.dll` still
		# imports nothing but MahoCore + CRT + KERNEL32 -- and in particular NOT the compiler, which is a
		# `TYPE Compiler` plugin.
		ShaderProgram.Interfaces
		# W1B.2: `Public/Render/GpuSkinning.h` and `Public/Render/SkinnedMeshVertexFactory.h` consume the
		# CROSS-DLL skinning ABI (`FGpuSkinSourceVertex` / `FGpuSkinnedVertex` / `FGpuSkinDispatchDesc`),
		# which `Animation` owns because `Animation` owns the skinning MATH. The direction is acyclic and
		# header-only (`Animation.Interfaces` is include paths + `Math`, never `Animation.lib`), so
		# `Render.dll` still imports nothing but MahoCore + CRT + KERNEL32.
		Animation.Interfaces
	PRIVATE_DEPS
		Platform.Interfaces
		Config.Interfaces
		Log.Interfaces
)

# Generate `Shaders/KGpuSkinComputeGlsl.glsl.h`. `TYPE std::string_view` is REQUIRED here (not the default
# `const char*`): `GpuSkinning.h` calls `.find(...)` on the constant and compares with
# `std::string_view::npos`, which a `const char*` cannot do.
maho_embed_shaders(TARGET Render TYPE std::string_view)

# ── The skinning push-constant range, generated from its `.block` declaration ──────────────────────
#
# ONE `GeneratedUboLayout/GpuSkinPushConstants.generated.h`, holding -- from ONE std430 pass --
# `KGpuSkinPushBlockBytes` (32, i.e. `VkPushConstantRange::size`), the record's
# `KGpuSkinPushOffset_Dispatch` / `KGpuSkinPushStructBytes_Dispatch` / per-member
# `Offset_Dispatch_<Member>` constants and `KGpuSkinPushBlockGlsl`, the GLSL declaration itself.
#
# The kernel (`Public/Render/Shaders/KGpuSkinComputeGlsl.glsl`) carries the single line
# `//@MAHO_UBO_BLOCK@` where its `layout(push_constant) uniform GpuSkinPushConstants { ... };` used to
# sit, and `BuildGpuSkinComputeSource` (`Public/Render/GpuSkinning.h`) replaces it with that text before
# the kernel is compiled. `FGpuSkinningContext::Initialize` compiles the SPLICED source, so the block
# the shader declares and the range the pipeline declares (`KGpuSkinPushConstantBytes`, now the
# generated `KGpuSkinPushBlockBytes`) are one number. The header pins every CPU member of
# `FGpuSkinDispatchDesc` (`Animation/GpuSkinningTypes.h`) against the generated offsets.
#
# The four SSBOs (`set 0` storage slots 12..15) stay hand-written in the kernel ON PURPOSE: their
# element counts are runtime-sized arrays of the records the kernel itself declares, and they are not
# part of this block -- the push range is what the C++ and the GLSL shared by hand.
#
# `Render.Interfaces` exists, so the generator exports the build-side directory through it: this block's
# header is included by the PUBLIC `GpuSkinning.h`, which a consumer (e.g. `Samples/Sandbox`)
# instantiates in its own translation unit with no `-I` entry of its own.
maho_generate_ubo_layout(TARGET Render
	BLOCKS
		Public/Render/Shaders/Blocks/GpuSkinPushConstants.block)

# F3-F7 / M0: `Vulkan_INCLUDE_DIRS`, the `shaderc_combined(d).lib` static link and the LNK4099 suppression
# all moved to `Plugins/ShaderProgramCompiler/CMakeLists.txt`. `Render` has no third-party include path and
# no third-party `.lib` any more -- which is exactly what makes `Render.dll < 1.5 MB` a build fact.

# ── The declarative ShaderCatalog: `Render.GpuSkinCompute` by ID ──────────────────────────────────
#
# `Private/RenderShaderCatalog.cpp` describes the skinning kernel to the build's program catalog, so that
# `IShaderProgramLibrary::AcquireProgram("Render.GpuSkinCompute", Compute, {}, ...)` assembles and compiles
# it WITHOUT the caller holding GLSL. The translation unit is NOT part of this target: the declaration below
# attaches it to `ShaderProgramCompiler` (`TYPE Compiler`), which is the only module allowed to know what a
# program's assembly is. That is why the file can include `<ShaderCompiler/IShaderProgramRegistry.h>` and
# still leave `Render.dll`'s import table and `IRenderService`'s vtable byte-identical to before.
#
# `DEPS Render.Interfaces` is the include surface the catalog needs (`<Render/GpuSkinning.h>` and the
# generated `GpuSkinPushConstants.generated.h`); it is a header-only INTERFACE target, never a `.lib`.
maho_register_shader_catalog(
	OWNER Render
	LAYER Engine
	SOURCES Private/RenderShaderCatalog.cpp
	DEPS Render.Interfaces)