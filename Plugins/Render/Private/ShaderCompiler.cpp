/// @file
/// @brief The single `shaderc` consumer in the repository: GLSL -> SPIR-V 1.3 for `Render.dll`.
/// @note `#pragma warning(push, 0)` wraps ONLY the third-party header. The plugin still compiles under
///       the project's `/W4 /permissive-` settings with zero warnings — the suppression is scoped to the
///       include, never to our own code.

#include "ShaderCompiler.h"

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <shaderc/shaderc.hpp>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <Log/ILog.h>

#include <string>

namespace Maho::Render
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

/// @brief True when the GLSL uses the DESCRIPTOR-INDEXING extensions (Set 1 bindless table).
///
/// Such a shader needs `OpCapability RuntimeDescriptorArray` / `ShaderNonUniform` plus
/// `OpExtension "SPV_EXT_descriptor_indexing"`, which `glslang` only emits for a SPIR-V target that
/// knows about the extension. A Vulkan 1.1 target is tried FIRST (so every pre-existing Mobile /
/// Desktop shader keeps exactly the bytecode it had); this predicate only arms the compat retry.
[[nodiscard]] bool UsesDescriptorIndexing(std::string_view Source) noexcept
{
	return Source.find("GL_EXT_nonuniform_qualifier") != std::string_view::npos
		|| Source.find("nonuniformEXT") != std::string_view::npos
		|| Source.find("GL_EXT_descriptor_indexing") != std::string_view::npos;
}

/// @brief Compiles ONE stage for `Target` and reports the raw shaderc result.
[[nodiscard]] shaderc::SpvCompilationResult CompileForTarget(shaderc::Compiler& Compiler,
	std::string_view Source, EShaderStageType Stage, const std::string& Name,
	shaderc_env_version Target)
{
	shaderc::CompileOptions Options;
	Options.SetSourceLanguage(shaderc_source_language_glsl);
	// Vulkan 1.1 target == SPIR-V 1.3: valid on the Mobile (1.1) track AND on Desktop/HighEnd (1.3).
	Options.SetTargetEnvironment(shaderc_target_env_vulkan, Target);
	Options.SetOptimizationLevel(shaderc_optimization_level_performance);
	return Compiler.CompileGlslToSpv(Source.data(), Source.size(), ToShaderCStage(Stage),
		Name.c_str(), Options);
}

} // namespace

bool CompileGlslStageToSpirv(std::string_view Source, EShaderStageType Stage,
	std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv)
{
	OutSpirv.clear();
	if (Source.empty())
	{
		MAHO_LOG_ERROR("Render.Shader", "CompileGlslStageToSpirv rejected empty GLSL source");
		return false;
	}

	const std::string Name = MakeShaderName(DebugName, Stage);

	shaderc::Compiler Compiler;
	shaderc::SpvCompilationResult Result =
		CompileForTarget(Compiler, Source, Stage, Name, shaderc_env_version_vulkan_1_1);

	// Set 1 bindless shaders (`GL_EXT_nonuniform_qualifier` + a runtime descriptor array) are only
	// reachable on HighEnd, where the device is a Vulkan 1.3 one: retrying those — and ONLY those — at
	// the Vulkan 1.2 target (SPIR-V 1.5, which carries the descriptor-indexing capabilities)
	// keeps every Mobile / Desktop shader on the 1.1 target it has always used.
	if (Result.GetCompilationStatus() != shaderc_compilation_status_success
		&& UsesDescriptorIndexing(Source))
	{
		MAHO_LOG_INFO("Render.Shader",
			"{} needs descriptor indexing; retrying at the Vulkan 1.2 target (HighEnd only)",
			Name);
		Result = CompileForTarget(Compiler, Source, Stage, Name, shaderc_env_version_vulkan_1_2);
	}

	if (Result.GetCompilationStatus() != shaderc_compilation_status_success)
	{
		MAHO_LOG_ERROR("Render.Shader", "GLSL compile failed ({}): {}", Name, Result.GetErrorMessage());
		return false;
	}

	OutSpirv.assign(Result.cbegin(), Result.cend());
	if (OutSpirv.empty())
	{
		MAHO_LOG_ERROR("Render.Shader", "GLSL compile produced no SPIR-V words ({})", Name);
		return false;
	}
	return true;
}

bool CompileGlslToSpirv(std::string_view Source, bool bIsFragment, std::string_view DebugName,
	std::vector<std::uint32_t>& OutSpirv)
{
	return CompileGlslStageToSpirv(Source,
		bIsFragment ? EShaderStageType::Fragment : EShaderStageType::Vertex, DebugName, OutSpirv);
}

} // namespace Maho::Render