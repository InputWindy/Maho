/// @file
/// @brief The ONE `shaderc` translation unit in the whole repository -- GLSL -> SPIR-V for the
///        `ShaderProgramCompiler` (`TYPE Compiler`) module.
///
/// ## What changed when this moved out of `Render`
///
/// Before the F3-F7 split this file was `Plugins/Rendering/Render/Private/ShaderCompiler.cpp`, and `Render.dll`
/// statically linked the Vulkan SDK's `shaderc_combined(d).lib`. That made `Render.dll` 5.4 MB and put a
/// ~69 MB static C++ compiler inside a plugin that a shipped game has to load on every boot -- and it
/// put the compiler in the Runtime layer, where the F6 contract says it must not exist at all.
///
/// It now lives here, in a `TYPE Compiler` plugin that a shipped build simply does not contain. The
/// translation unit itself is unchanged in behaviour: same target-environment mapping, same
/// optimisation level, same diagnostic name, same "the platform is a REQUIRED parameter, never sniffed
/// from the source" rule. `#pragma warning(push, 0)` wraps ONLY the third-party header.
///
/// ## The ABI identity (`MAHO_SHADERC_TOOLCHAIN_DIGEST64`)
///
/// `CMakeLists.txt` computes the SHA-256 of `shaderc_combined.lib` at configure time (cached by file
/// size + mtime, so a reconfigure does not re-read 69 MB) and injects its first 16 hex digits as
/// `MAHO_SHADERC_TOOLCHAIN_DIGEST64`. It is folded into every `FProgramKey`, which is what makes a
/// Vulkan SDK upgrade invalidate the entire `ShaderDDC` automatically instead of handing a stale module
/// to a compiler that no longer produces it.
#pragma once

#include <Shader/ShaderPlatform.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::ShaderCompiler
{

/// @brief The backend ABI scheme version. Bump it whenever the OPTIONS below change.
///
/// It is folded into `GetCompilerAbi()` and therefore into every program key: a build that starts
/// passing, say, `shaderc_optimization_level_zero` must not reuse the previous build's cached modules.
inline constexpr std::uint32_t KShaderCompilerBackendAbiVersion = 1u;

/// @brief The optimisation-flag set's version (`CompileOptions` below), folded into the ABI as well.
inline constexpr std::uint32_t KShaderCompilerOptimizationFlagsVersion = 1u;

/// @brief `shaderc_combined.lib`'s SHA-256 high 64 bits, injected by CMake.
///
/// The fallback keeps the translation unit compilable outside the CMake build (a scratch tool); a zero
/// digest simply means "unknown toolchain", which invalidates every cache entry rather than sharing one.
#ifndef MAHO_SHADERC_TOOLCHAIN_DIGEST64
#	define MAHO_SHADERC_TOOLCHAIN_DIGEST64 0ull
#endif

/// @brief The toolchain fingerprint every `FProgramKey` is derived from.
[[nodiscard]] inline std::uint64_t GetToolchainDigest64() noexcept
{
	return static_cast<std::uint64_t>(MAHO_SHADERC_TOOLCHAIN_DIGEST64);
}

/// @brief Compiles one GLSL stage to SPIR-V words for `Platform`, reporting `shaderc`'s own text.
///
/// This is the WHOLE backend surface: one function, one stage, one explicit target. The two legacy
/// spellings that used to sit beside it (a no-diagnostic wrapper and a `bIsFragment` two-stage wrapper)
/// are gone with `IRenderService::CompileGlsl*` (M1): the single caller is
/// `FShaderProgramCompilerModule::CompileRawGlsl`, which needs the diagnostic text for the material
/// emitter's line mapping and derives the stage from the caller. Keeping a wrapper pair nobody calls
/// would be a second way to compile GLSL, which is exactly what the M1 funnel removes.
///
/// Thread safety: a fresh `shaderc::Compiler` is created per call, so concurrent compilation is safe
/// with no shared mutable state. The cache core is what makes that rare in practice.
/// @param Source     Complete GLSL source (including its `#version` directive).
/// @param Stage      Which stage to compile (`Vertex` / `Fragment` / `Compute`).
/// @param Platform   The DEVICE's shader platform: the SPIR-V target. Required, never defaulted -- a
///                   default would be exactly the "compile for a target nobody chose" that the
///                   device-derived target exists to prevent.
/// @param DebugName  Base name used for the shader's diagnostics (the stage suffix is appended).
/// @param OutSpirv   Receives the SPIR-V words; cleared on failure.
/// @param OutErrorMessage Cleared on success; replaced with the complete multi-line compiler text on
///        failure (it is the UNPARSED text: `shaderc` prefixes every line with the shader name).
/// @return `true` on success.
[[nodiscard]] bool CompileStageToSpirvWithDiagnostics(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
	std::string& OutErrorMessage);

/// @brief The compiler ABI: backend scheme + optimisation flags + the shaderc-reported SPIR-V version.
///
/// `0xBB OO sa re` where `BB` is `KShaderCompilerBackendAbiVersion`, `OO` is
/// `KShaderCompilerOptimizationFlagsVersion`, `sa` is the produced SPIR-V major.minor and `re` is its
/// revision. Every field changes when the produced bytecode could change, which is exactly the
/// invalidation contract a cache needs.
[[nodiscard]] std::uint32_t GetCompilerAbi() noexcept;

} // namespace Maho::ShaderCompiler