/// @file
/// @brief `IShaderProgramCompiler` -- the pure, public contract of the `ShaderProgramCompiler`
///        (`TYPE Compiler`) module, for the tools that will own shader cooking in later milestones
///        (`MahoShaderCook`, `MaterialCompiler`).
///
/// ## HARD RULE: a `TYPE Runtime` target may NEVER include this header
///
/// This header is the Compiler side of the F3-F7 inversion. `MahoPlugin.cmake`'s
/// `maho_finalize_module_manifest()` fails the CONFIGURE if any `TYPE Runtime` target (or a Runtime
/// `*.Interfaces` chain) names `ShaderProgramCompiler` or `ShaderProgramCompiler.Interfaces`, so the rule
/// is enforced by the build rather than by review. Runtime code sees only
/// `Shader/IShaderProgramLibrary.h`.
///
/// ## What a compiler service is for
///
/// A cook tool needs three things a Runtime caller never does:
///   - compile GLSL it assembled ITSELF (a `.mmat` emitter, a `ShaderCatalog` entry, a permutation);
///   - ask what the toolchain / ABI identity IS, so the artefact it writes records the exact compiler
///     that produced it;
///   - read and reset the cache counters, so `--jobs=N` progress and hit rates are observable.
///
/// `MahoShaderCook` will resolve this through `Maho::GetShaderProgramCompiler()` -- anonymously, at run
/// time, with no `.lib` link -- exactly like every other Maho service.
#pragma once

#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The build's program catalog (`IShaderProgramRegistry.h` owns the full definition).
///
/// FORWARD-DECLARED on purpose: `GetProgramRegistry()` returns a POINTER to it, so a consumer of this
/// header compiles without the registry's definition, and the only translation units that need to
/// DEREFERENCE the catalog include `ShaderCompiler/IShaderProgramRegistry.h` themselves. That is what keeps
/// this header usable from a tree that carries the compiler's `Public/` directory without also carrying the
/// catalog's -- which is exactly the shape every hand-written probe and the Sandbox acceptance suite have
/// (they reach these two headers by relative path, so no include directory names either of them).
class IShaderProgramRegistry;

/// @brief The compiler service (see the file comment).
class IShaderProgramCompiler
{
public:
	virtual ~IShaderProgramCompiler() = default;

	/// @brief Compiles one assembled GLSL stage and returns its content key.
	///
	/// The key is derived from the bytes handed to `shaderc` (see `ComputeProgramKey`), so a cook that
	/// records it can later `Acquire` the very same module from the `MHSL` library.
	/// @param OutKey        The content key (always filled on success).
	/// @param OutDiagnostic Optional: the compiler's raw, line-numbered error text on failure.
	[[nodiscard]] virtual bool CompileGlsl(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) = 0;

	/// @brief `shaderc_combined.lib`'s SHA-256 high 64 bits (the toolchain fingerprint).
	[[nodiscard]] virtual std::uint64_t GetToolchainDigest64() const noexcept = 0;

	/// @brief The compiler ABI (backend scheme + optimisation flags + produced SPIR-V version).
	[[nodiscard]] virtual std::uint32_t GetCompilerAbi() const noexcept = 0;

	/// @brief The ShaderDDC's counters (memory / disk / in-flight / evictions / invalid blobs).
	[[nodiscard]] virtual FShaderCompilerCacheStats GetCacheStats() const = 0;

	/// @brief Drops the in-memory LRU (the disk layer is untouched).
	virtual void ClearCacheMemory() = 0;

	/// @brief The build's program catalog: every `(Id, Stage)` this build can assemble.
	///
	/// The reason it is exposed and not private: `MahoShaderCook` (M4) has to ENUMERATE every registered
	/// program to bake the `MHSL` library, and it is the SAME list `ResolveAndCompileById` searches, so
	/// one lookup path serves the dev fallback and the cook. Never `nullptr` for this module -- a build
	/// with zero catalogs reports an empty registry, not a missing one.
	///
	/// The pointer is owned by the compiler module and is valid as long as its service is registered.
	[[nodiscard]] virtual const IShaderProgramRegistry* GetProgramRegistry() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the compiler (`nullptr` in a process without the compiler DLL).
[[nodiscard]] inline IShaderProgramCompiler* GetShaderProgramCompiler() noexcept
{
	return GetService<IShaderProgramCompiler>();
}

} // namespace Maho