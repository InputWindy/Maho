# `ShaderProgramCompiler.dll` -- the ONLY `shaderc` owner in the repository (`TYPE Compiler`).
#
# Moved here verbatim from `Plugins/Render/CMakeLists.txt`: the `find_package(Vulkan)` call, the static
# `shaderc_combined(d).lib` link and the MSVC `/IGNORE:4099` option. What that buys is the whole point of
# the F3-F7 split: `Render.dll` drops from ~5.4 MB to a few hundred KB, and a SHIPPED build (a Runtime
# configure with `MAHO_BUILD_COMPILER=OFF`) contains no compiler DLL and no 69 MB static compiler at all.
#
# `TYPE Compiler` means:
#   - an `Editor` configure always builds it (its tools need it);
#   - a `Runtime` configure builds it only while `MAHO_BUILD_COMPILER` is ON (the M0..M4 transition).
#
# THE DEPENDENCY GATE: no `TYPE Runtime` target may name this target or `ShaderProgramCompiler.Interfaces`
# in any dependency list. `maho_finalize_module_manifest()` in the root `CMakeLists.txt` fails the
# CONFIGURE if one does -- there is no exemption and no "just this once". Runtime code reaches the
# compiler only through the reverse-registered `IShaderFallbackCompiler` callback.
# When `MAHO_TARGET_TYPE == Runtime` and `MAHO_BUILD_COMPILER == OFF`, skip the entire compiler plugin
# BEFORE looking for `shaderc_combined.lib`: a pure Runtime ship configure needs no shader compiler SDK.
if(MAHO_TARGET_TYPE STREQUAL "Runtime" AND NOT MAHO_BUILD_COMPILER)
	message(STATUS "[Maho] Skipping Compiler-only plugin: ShaderProgramCompiler (MAHO_BUILD_COMPILER=OFF)")
	return()
endif()

find_package(Vulkan REQUIRED)

# Resolve the Vulkan SDK lib directory robustly (Vulkan_INCLUDE_DIRS -> parent/Lib, or $ENV{VULKAN_SDK}/Lib)
get_filename_component(_maho_vk_root "${Vulkan_INCLUDE_DIRS}" DIRECTORY)
set(_maho_shaderc_release "${_maho_vk_root}/Lib/shaderc_combined.lib")
set(_maho_shaderc_debug   "${_maho_vk_root}/Lib/shaderc_combinedd.lib")

if(NOT EXISTS "${_maho_shaderc_release}")
	message(FATAL_ERROR
		"ShaderProgramCompiler needs '${_maho_shaderc_release}'. Install the Vulkan SDK (LunarG) and "
		"re-configure; the GLSL -> SPIR-V compiler is statically isolated inside "
		"ShaderProgramCompiler.dll.")
endif()
if(NOT EXISTS "${_maho_shaderc_debug}")
	message(FATAL_ERROR
		"ShaderProgramCompiler needs '${_maho_shaderc_debug}' for Debug builds (MSVC /MDd must not link "
		"the /MD shaderc_combined.lib).")
endif()

maho_add_plugin(
	NAME ShaderProgramCompiler
	TYPE Compiler
	HEADERS
		Public/ShaderCompiler/IShaderProgramCompiler.h
		# The DECLARATIVE program catalog (`IShaderProgramRegistry` + `FRegisteredShaderProgram`). It is a
		# `TYPE Compiler` header for the same reason `IShaderProgramCompiler.h` is: only a build-time tool
		# (this module and `MahoShaderCook`) may enumerate a program's assembly thunk. Each plugin's catalog
		# translation unit (`Private/<Owner>ShaderCatalog.cpp`) includes it, but those files are compiled
		# INTO THIS TARGET by `maho_finalize_shader_catalogs()` -- never into a Runtime plugin.
		Public/ShaderCompiler/IShaderProgramRegistry.h
		# Private headers listed for IDE grouping only: `ShaderCompilerBackend.h` is the ONE `shaderc`
		# translation unit's header, `ShaderProgramCacheCore.h` is the header-only ShaderDDC core the
		# Sandbox includes by relative path to grade the LRU / in-flight / disk layer with no device.
		Private/ShaderCompilerBackend.h
		Private/ShaderProgramCacheCore.h
	SOURCES
		Private/ShaderCompilerBackend.cpp
		Private/ShaderProgramCompilerModule.cpp
	INTERFACE_DEPS
		# `Public/ShaderCompiler/IShaderProgramCompiler.h` names `EShaderStageType` / `EShaderPlatformType`
		# / `FProgramKey` / `FShaderCompilerCacheStats`, all of which `ShaderProgram` owns. Compiler ->
		# Runtime is the LEGAL direction of the inversion (the reverse is a configure error).
		ShaderProgram.Interfaces
	PRIVATE_DEPS
		# `ShaderProgramCacheCore.h` probes `Maho::GetVFS()` (an inline registry lookup, so no `VFS.dll`
		# import appears) and `ShaderCompilerBackend.cpp` logs through the service registry.
		ShaderProgram.Interfaces
		Log.Interfaces
		VFS.Interfaces
)

# ── The shaderc static link (moved out of Render) ────────────────────────────────────────────────
#
# Debug uses `shaderc_combinedd.lib` because MSVC `/MDd` must never be mixed with a `/MD` static library:
# the C runtime is not interchangeable, and mixing produces link errors at best and heap corruption at
# worst.
target_include_directories(ShaderProgramCompiler PRIVATE "${Vulkan_INCLUDE_DIRS}")
target_link_libraries(ShaderProgramCompiler PRIVATE
	$<$<CONFIG:Debug>:${_maho_shaderc_debug}>
	$<$<NOT:$<CONFIG:Debug>>:${_maho_shaderc_release}>
)

if(MSVC)
	# LNK4099 fires once per object pulled out of the SDK's prebuilt `shaderc_combinedd.lib` in a Debug
	# build: those objects record `vc140.pdb` in their debug directory and LunarG does not ship it. The
	# warning says nothing about THIS project (only that a third-party prebuilt has no PDB). The library is
	# statically isolated inside this DLL, so there is no other consumer to attribute it to.
	target_link_options(ShaderProgramCompiler PRIVATE /IGNORE:4099)
endif()

# ── `MAHO_SHADERC_TOOLCHAIN_DIGEST64`: the toolchain fingerprint every program key carries ────────
#
# `shaderc_combined.lib` is ~66 MB, so hashing it on every configure would be a visible stall. The cache
# file below stores `size|mtime|first-16-hex-of-SHA256`; a configure whose size AND timestamp match reads
# the digest straight from it and never touches the library.
#
# The digest is the toolchain identity of the ShaderDDC: upgrade the Vulkan SDK and every cached
# `.mspirv` is invalid by construction, instead of handing a stale module to a compiler that no longer
# produces it.
set(_maho_digest_cache "${CMAKE_CURRENT_BINARY_DIR}/shaderc_digest.cache")

file(SIZE "${_maho_shaderc_release}" _maho_shaderc_bytes)
file(TIMESTAMP "${_maho_shaderc_release}" _maho_shaderc_mtime "%Y-%m-%dT%H:%M:%S" UTC)

set(_maho_shaderc_digest "")
if(EXISTS "${_maho_digest_cache}")
	file(STRINGS "${_maho_digest_cache}" _maho_cached_digest_line LIMIT_COUNT 1)
	string(REPLACE "|" ";" _maho_cached_parts "${_maho_cached_digest_line}")
	list(LENGTH _maho_cached_parts _maho_cached_count)
	if(_maho_cached_count EQUAL 3)
		list(GET _maho_cached_parts 0 _maho_cached_bytes)
		list(GET _maho_cached_parts 1 _maho_cached_mtime)
		list(GET _maho_cached_parts 2 _maho_cached_digest)
		if(NOT _maho_cached_bytes STREQUAL "${_maho_shaderc_bytes}"
				OR NOT _maho_cached_mtime STREQUAL "${_maho_shaderc_mtime}")
			set(_maho_cached_digest "")
		endif()
	endif()
	set(_maho_shaderc_digest "${_maho_cached_digest}")
endif()

if(_maho_shaderc_digest STREQUAL "")
	string(SHA256 _maho_shaderc_sha256 "${_maho_shaderc_release}")
	string(SUBSTRING "${_maho_shaderc_sha256}" 0 16 _maho_shaderc_digest)
	file(WRITE "${_maho_digest_cache}"
		"${_maho_shaderc_bytes}|${_maho_shaderc_mtime}|${_maho_shaderc_digest}\n")
	message(STATUS
		"[Maho] shaderc toolchain digest computed (${_maho_shaderc_bytes} bytes): "
		"0x${_maho_shaderc_digest}ull")
else()
	message(STATUS "[Maho] shaderc toolchain digest from cache: 0x${_maho_shaderc_digest}ull")
endif()

target_compile_definitions(ShaderProgramCompiler PRIVATE
	MAHO_SHADERC_TOOLCHAIN_DIGEST64=0x${_maho_shaderc_digest}ull
)