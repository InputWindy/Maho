# Maho — five physical layers, one direction each (arrow = configured/linked later):
#   Engine/Core        MahoCore.dll   : type-agnostic infrastructure only
#   Engine/Runtime     MahoRuntime.dll: the thin host shell, depends on MahoCore and NOTHING else
#   Plugins/           the engine-mechanism plugins                             [no app assumption]
#   Projects/DefaultGame/  project importer and game player
#   Samples/AgentHost/  editor host for the project and agent interfaces
#
# Engine and Plugins never depend on Projects or on the editor host.
cmake_minimum_required(VERSION 3.25)

# `C` is enabled for exactly one reason: the Lua 5.4.7 sources vendored under `ThirdParty/lua/` are
# C99 and are compiled into a private static library of `LuaScript.dll` (see `Plugins/LuaScript`).
# No engine translation unit is C.
project(Maho LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# Unified output directories: every executable and plugin DLL lands side by side
# so runtime dynamic loading needs zero PATH hacks.
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin")
set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib")

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")

include(MahoBuildConfig)
include(MahoPlugin)
include(MahoSolutionTree)
# Build-time GLSL embedding: `maho_embed_shaders(TARGET <t>)` turns a plugin's `Shaders/*.glsl` into
# `${CMAKE_CURRENT_BINARY_DIR}/Shaders/<VarName>.glsl.h` (see docs/MAHO_SHADER_SOURCE_SEPARATION_PLAN.md
# and Appendix A there). Included once here so every plugin can call it globally.
include(MahoShaderHeader)
# Build-time std140 UBO layout: `maho_generate_ubo_layout(TARGET <t> BLOCKS <a.block> ...)` turns a
# declarative `.block` into `${CMAKE_CURRENT_BINARY_DIR}/GeneratedUboLayout/<Name>.generated.h`, which
# carries the C++ offset constants AND the GLSL block text from ONE std140 pass -- so a uniform block
# has exactly one source of truth and the CPU/GLSL halves cannot drift. Included once here so every
# plugin can call it globally.
include(MahoUboLayout)
# Build-time SPIR-V offset gate: every block the generator above produced is compiled to SPIR-V by
# `glslangValidator` (declaration only, explicit `layout(offset = N)` removed) and the compiler's
# `OpMemberDecorate ... Offset` / `ArrayStride` / `MatrixStride` are compared with the generated
# `K<Prefix>Offset_*` / `Span_*` / `Stride_*` constants -- a mismatch fails the build. This is the only
# check that can see a wrong std140/std430 RULE: the constants and the GLSL text share it, so the C++
# `static_assert`s cannot. Included after `MahoUboLayout` (it imports that module's layout pass instead
# of writing a second one) and once here, so it wires itself up for every target globally.
# `-DMAHO_VERIFY_SHADER_LAYOUT=OFF` removes it from the build graph; a missing `glslangValidator` only
# skips it. See `cmake/MahoUboVerify.cmake`.
include(MahoUboVerify)
# Declarative engine shader catalogs: `maho_register_shader_catalog(OWNER <Name> LAYER Engine|Project
# SOURCES <cpp...> DEPS <interface-targets...> [INCLUDE_DIRS <dir...>])` records ONE plugin's program
# catalog at configure time, and `maho_finalize_shader_catalogs()` (called at the bottom of this file,
# after every `add_subdirectory`, and BEFORE `maho_finalize_module_manifest()`) generates the single
# `RegisterAllEngineShaderCatalogs` dispatcher and attaches every engine catalog's translation unit and
# interface dependency to `ShaderProgramCompiler` (`TYPE Compiler`).
#
# That ordering is the whole trick: `ShaderProgramCompiler` is configured BEFORE `Render` / `VoxelSDF` in
# `Plugins/CMakeLists.txt`, but by the time this finalizer runs `Render.Interfaces` and `VoxelSDF.Interfaces`
# exist, so the edge Compiler -> Runtime is a plain `target_link_libraries` with no cycle and no
# `target_link_libraries` forward reference. See `cmake/MahoShaderCatalog.cmake`.
include(MahoShaderCatalog)

# ── M4-1: the deterministic build-time SHADER REVISION (`KShaderRevision`) ───────────────────────
#
# `cmake/MahoShaderRevision.cmake` computes ONE 64-bit digest over the bytes that can change a compiled
# program (every `.glsl` / `.block` of the three source layers, plus the two `TYPE Compiler` modules'
# `Private/` sources) at CONFIGURE time, and writes it only when it changed:
#
#   ${CMAKE_BINARY_DIR}/Generated/ShaderRevision/ShaderRevision.generated.h   `Maho::KShaderRevision`
#   ${CMAKE_BINARY_DIR}/Generated/MahoShaderRevision.txt                      16 lower-case hex digits
#
# It is included BEFORE `add_subdirectory(Plugins)` on purpose: `Plugins/ShaderProgram/CMakeLists.txt`
# exports the generated header's directory through the header-only `ShaderProgram.Interfaces` target, so
# Runtime modules and MahoShaderCook resolve
# `#include <ShaderRevision.generated.h>` out of their own include list -- and the header has to exist by
# the time that target is configured.
include(MahoShaderRevision)

# Configure-time layout invariants (see cmake/MahoLayoutInvariants.cmake).
include(MahoLayoutInvariants)
# Configure-time layout invariants: the two rules that must not regress while the blocks are migrated.
# (1) NO hand-written block declaration survives in a `.glsl` (`layout(...) uniform|buffer|push_constant
#     Name { ... }`) -- a block is declared once, in a `.block`, and spliced at `//@MAHO_UBO_BLOCK@`;
#     commented-out old declarations are recognized as comments, not as violations.
# (2) A `K...Bytes` that a `static_assert(sizeof(T) == K...Bytes)` pins must be `sizeof(T)` or the generated
#     `K<Prefix>BlockBytes`, never a bare literal, unless it is documented as an EXTERNAL byte format.
# These checks run at configure time, before build targets are generated.

# ── CTest: the LONG-LIVED mechanism regression entry point ─────────────────────────────────────
#
# `include(CTest)` defines the standard `BUILD_TESTING` option (default ON, so a plain configure
# carries the suite) and calls `enable_testing()`, which is what makes `ctest --preset <name>` work
# against the `testPresets` in `CMakePresets.json`. `-DBUILD_TESTING=OFF` is the documented way to
# configure a tree with no test target at all; `Tests/` additionally keeps its binary out of the
# `Shipping` configuration (see `Tests/CMakeLists.txt`), because a shipped build carries no tests.
include(CTest)

# Engine/ holds ONLY the pure base: Core (MahoCore.dll) + Runtime (the thin host shell).
add_subdirectory(Engine/Core)

# STRICT one-way layer order: Core -> Runtime -> Plugins -> Projects -> Samples.
# Engine/Runtime is configured BEFORE Plugins on purpose: MahoRuntime may only see `MahoCore`, so any
# plugin include added there fails at configure/compile time instead of silently re-coupling the layer.
add_subdirectory(Engine/Runtime)

# `Plugins/` contains the pure mechanism plugins and nothing else.
add_subdirectory(Plugins)

# DefaultGame owns the project importer and the game player.
add_subdirectory(Projects/DefaultGame)

# AgentHost is an editor application. Its own target-type guard excludes it from Runtime builds.
add_subdirectory(Samples/AgentHost)

# The LONG-LIVED mechanism regression suite (CTest). Configured after every plugin it installs
# anonymously, and only when `BUILD_TESTING` is ON; `Tests/CMakeLists.txt` keeps its executable out
# of the `Shipping` configuration, so the shipped shape stays test-free.
if(BUILD_TESTING)
	add_subdirectory(Tests)
else()
	message(STATUS "[Maho] BUILD_TESTING=OFF: the engine contract suite (Tests/) is not configured")
endif()

# ── M4-2: `Tools/MahoShaderCook` -- the OFFLINE shader cook (Editor / `MAHO_BUILD_COMPILER=ON` only) ──
#
# The one executable that turns this build's `ShaderCatalog` + a project's `.mmat` assets into the
# `ShaderLibrary.bin` (`MHSL` v1) and `.mcmat` files a SHIPPED build reads. It is a tool, not a plugin: an
# `add_executable` that links `MahoRuntime` plus header-only `*.Interfaces` targets and installs every
# plugin it needs ANONYMOUSLY (`FEngineRuntime` / `Config.StartupModules`), so it imports no plugin `.lib`
# and -- because `RHI` and `Platform` are deliberately absent from that list -- runs on a machine with NO
# GPU at all.
#
# Configured only when a compiler really exists: with `-DMAHO_BUILD_COMPILER=OFF` the `TYPE Compiler`
# modules are skipped, so the cook would have no catalog to enumerate and no `shaderc` to compile with.
# The `TARGET` test (rather than the option alone) is what keeps that state a supported configure instead
# of "unknown target" errors from the tool's `add_dependencies`.
if(MAHO_BUILD_COMPILER AND TARGET ShaderProgramCompiler AND TARGET MaterialCompiler)
	add_subdirectory(Tools/MahoShaderCook)
else()
	message(STATUS
		"[Maho] MahoShaderCook skipped (MAHO_BUILD_COMPILER=OFF or no compiler target in this "
		"configure): a shipped build loads ShaderLibrary.bin instead of baking one.")
endif()

# The declarative ShaderCatalog aggregation. MUST run after the LAST `add_subdirectory` (every catalog
# source and every `*.Interfaces` target it names has to exist) and BEFORE
# `maho_finalize_module_manifest()` (so the dependency-inversion gate reads the link graph this call
# completes). It attaches sources and PRIVATE interface links to `ShaderProgramCompiler`; it is a no-op in
# a configure that has no such target (`MAHO_BUILD_COMPILER=OFF`).
maho_finalize_shader_catalogs()

# F3-F7 / M0: the dependency-inversion gate (`TYPE Runtime` must never depend on a `TYPE Compiler`
# target or its `.Interfaces`) and the deterministic `${CMAKE_BINARY_DIR}/ModuleManifest.json` that
# `maho ship` reads to copy Runtime-only modules. Must run after the LAST add_subdirectory and before
# the solution tree, because it reads the complete plugin registry.
maho_finalize_module_manifest()

# Generates the Visual Studio solution folders from the real directory tree (must run after the
# last add_subdirectory, so every target -- including ThirdParty/assimp and AgentHost -- exists).
maho_apply_solution_tree()
