/// @file
/// @brief The ONE translation unit that owns `shaderc`: GLSL -> SPIR-V compilation for the anonymous
///        `Render.dll` plugin.
/// @note `shaderc/shaderc.hpp` is included by `ShaderCompiler.cpp` alone, and nowhere else in the whole
///       repository. That keeps the third-party graph at exactly one place: `Render.dll` statically
///       links `shaderc_combined`, no other plugin knows shaderc exists, and `Public/Render/IRender.h`
///       stays a zero-third-party interface header.
/// @note The compile target is deliberately **Vulkan 1.1** (`shaderc_env_version_vulkan_1_1`), which
///       emits SPIR-V 1.3. SPIR-V 1.3 is accepted by BOTH the Mobile (Vulkan 1.1) and Desktop/HighEnd
///       (Vulkan 1.3) device tracks; targeting 1.3 would emit SPIR-V 1.6 and the Mobile instance would
///       reject every shader module it is handed.
/// @note The ONE exception is a shader that uses the descriptor-indexing extensions
///       (`GL_EXT_nonuniform_qualifier`, a runtime `sampler2D[]` array): only that source is retried at
///       the Vulkan 1.2 target, because those capabilities live in SPIR-V 1.5. Such a shader is only
///       ever used on a HighEnd (Vulkan 1.3) device, so the Mobile bytecode path is untouched.
/// @note The STAGE is a parameter, not a bool: `EShaderStageType` (declared in the public
///       `Render/IRender.h`, because a consumer has to name it) covers `Vertex` / `Fragment` /
///       `Compute`. The legacy `bool bIsFragment` signature is kept and forwards to it, so no existing
///       caller changes.
#pragma once

#include <Render/IRender.h>

#include <cstdint>
#include <string_view>
#include <vector>

namespace Maho::Render
{

/// @brief Compiles one GLSL stage to SPIR-V 1.3 words.
///
/// Thread safety: a fresh `shaderc::Compiler` is created per call, so concurrent compilation is safe
/// with no shared mutable state (in practice it is only ever called from the serial setup thread).
/// @param Source     Complete GLSL source (including its `#version` directive).
/// @param Stage      Which stage to compile (`Vertex` / `Fragment` / `Compute`).
/// @param DebugName  Base name used for the shader's diagnostics (the stage suffix is appended).
/// @param OutSpirv   Receives the SPIR-V words; cleared on failure.
/// @return `true` on success; a failure logs the compiler's full line-numbered diagnostics.
[[nodiscard]] bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
	std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv);

/// @brief Legacy two-stage entry point (`true` == fragment, `false` == vertex).
///
/// Kept so every existing caller keeps compiling and behaving identically; a compute shader goes
/// through `CompileGlslStageToSpirv(..., EShaderStageType::Compute, ...)`.
/// @see CompileGlslStageToSpirv
[[nodiscard]] bool CompileGlslToSpirv(std::string_view Source, bool bIsFragment,
	std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv);

} // namespace Maho::Render