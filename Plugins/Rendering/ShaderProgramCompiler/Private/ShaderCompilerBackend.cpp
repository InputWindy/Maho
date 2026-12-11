/// @file
/// @brief The single `shaderc` consumer in the repository (moved out of `Render`, see the header).
/// @note `#pragma warning(push, 0)` wraps ONLY the third-party header. The module still compiles under
///       the project's `/W4 /permissive-` settings with zero warnings -- the suppression is scoped to the
///       include, never to our own code. This is the ONLY warning pragma the F3-F7 split allows.

#include "ShaderCompilerBackend.h"

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <shaderc/shaderc.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <Log/ILog.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Maho::ShaderCompiler
{

namespace
{

/// @brief The `shaderc_shader_kind` a stage compiles as.
[[nodiscard]] shaderc_shader_kind ToShaderCStage(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return shaderc_vertex_shader;
	case EShaderStageType::Fragment: return shaderc_fragment_shader;
	case EShaderStageType::Compute:  return shaderc_compute_shader;
	}
	return shaderc_vertex_shader;
}

/// @brief The filename suffix `shaderc` prints in front of every diagnostic line.
[[nodiscard]] const char* ToStageSuffix(EShaderStageType Stage) noexcept
{
	switch (Stage)
	{
	case EShaderStageType::Vertex:   return ".vert";
	case EShaderStageType::Fragment: return ".frag";
	case EShaderStageType::Compute:  return ".comp";
	}
	return ".glsl";
}

/// @brief Builds the diagnostic name shaderc prints in front of every message.
[[nodiscard]] std::string MakeShaderName(std::string_view DebugName, EShaderStageType Stage)
{
	std::string Name;
	if (DebugName.empty())
	{
		Name = "MahoShader";
	}
	else
	{
		Name.assign(DebugName.data(), DebugName.size());
	}
	Name += ToStageSuffix(Stage);
	return Name;
}

/// @brief The `shaderc` target environment a shader platform compiles for.
///
/// The mapping is the platform's DEFINITION, not a per-shader decision: `Vulkan11` emits SPIR-V 1.3
/// (accepted by every device track this engine has), `Vulkan12` emits SPIR-V 1.5, which is where
/// `RuntimeDescriptorArray` (descriptor indexing), `PhysicalStorageBuffer` (BDA) and `GroupNonUniform*`
/// live. UE resolves exactly this way -- the machine's shader platform decides the target
/// (`Engine/Source/Runtime/RHI/Public/RHIGlobals.h:965`, over `RHIShaderPlatform.h:10`).
[[nodiscard]] shaderc_env_version ToTargetEnvironment(EShaderPlatformType Platform) noexcept
{
	switch (Platform)
	{
	case EShaderPlatformType::Vulkan11: return shaderc_env_version_vulkan_1_1;
	case EShaderPlatformType::Vulkan12: return shaderc_env_version_vulkan_1_2;
	}
	return shaderc_env_version_vulkan_1_1;
}

/// @brief Compiles ONE stage for `Target` and reports the raw shaderc result.
[[nodiscard]] shaderc::SpvCompilationResult CompileForTarget(shaderc::Compiler& Compiler,
	std::string_view Source, EShaderStageType Stage, const std::string& Name,
	shaderc_env_version Target)
{
	shaderc::CompileOptions Options;
	Options.SetSourceLanguage(shaderc_source_language_glsl);
	Options.SetTargetEnvironment(shaderc_target_env_vulkan, Target);
	Options.SetOptimizationLevel(shaderc_optimization_level_performance);
	return Compiler.CompileGlslToSpv(Source.data(), Source.size(), ToShaderCStage(Stage),
		Name.c_str(), Options);
}

} // namespace

std::uint32_t GetCompilerAbi() noexcept
{
	// The shaderc-reported SPIR-V version the linked library will produce.
	unsigned int SpvVersion  = 0;
	unsigned int SpvRevision = 0;
	shaderc_get_spv_version(&SpvVersion, &SpvRevision);

	const std::uint32_t Backend =
		(KShaderCompilerBackendAbiVersion & 0xFFu) << 24u;
	const std::uint32_t Flags =
		(KShaderCompilerOptimizationFlagsVersion & 0xFFu) << 16u;
	const std::uint32_t VersionBits =
		((SpvVersion & 0xFFu) << 8u) | (SpvRevision & 0xFFu);
	return Backend | Flags | VersionBits;
}

bool CompileStageToSpirvWithDiagnostics(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
	std::string& OutErrorMessage)
{
	OutSpirv.clear();
	OutErrorMessage.clear();
	if (Source.empty())
	{
		MAHO_LOG_ERROR("ShaderCompiler", "CompileStageToSpirv rejected empty GLSL source");
		OutErrorMessage = "the GLSL source is empty";
		return false;
	}

	// The target environment is the platform the HOST resolved from the DEVICE -- one explicit, typed
	// input, decided before the source is even looked at. There is no "try one target, inspect the source
	// text, try again" path: sniffing extension strings made the bytecode depend on how a shader happened
	// to be written, and a retry could hand a Vulkan 1.1 device a SPIR-V 1.5 module.
	const std::string Name = MakeShaderName(DebugName, Stage);

	shaderc::Compiler Compiler;
	const shaderc::SpvCompilationResult Result = CompileForTarget(Compiler, Source, Stage, Name,
		ToTargetEnvironment(Platform));

	if (Result.GetCompilationStatus() != shaderc_compilation_status_success)
	{
		// The RAW text is handed to the caller as well as logged: a material emitter maps its `#line`
		// sentinels back onto the author's `.mmat` blocks from exactly this string.
		OutErrorMessage.assign(Result.GetErrorMessage().data(), Result.GetErrorMessage().size());
		if (OutErrorMessage.empty())
		{
			OutErrorMessage = "the GLSL compiler failed without reporting a message";
		}
		MAHO_LOG_ERROR("ShaderCompiler", "GLSL compile failed for the {} target ({}): {}", ToString(Platform),
			Name, OutErrorMessage);
		return false;
	}

	OutSpirv.assign(Result.cbegin(), Result.cend());
	if (OutSpirv.empty())
	{
		MAHO_LOG_ERROR("ShaderCompiler", "GLSL compile produced no SPIR-V words ({})", Name);
		OutErrorMessage = "the GLSL compiler produced no SPIR-V words";
		return false;
	}
	// A module must start with the SPIR-V magic; anything else is a compiler that lied.
	if (OutSpirv[0] != 0x07230203u)
	{
		MAHO_LOG_ERROR("ShaderCompiler", "GLSL compile produced a module without the SPIR-V magic ({})", Name);
		OutSpirv.clear();
		OutErrorMessage = "the GLSL compiler produced a module without the SPIR-V magic";
		return false;
	}
	return true;
}

} // namespace Maho::ShaderCompiler