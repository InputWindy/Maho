/// @file
/// @brief `IShaderProgramLibrary` -- the Runtime side of the F3-F7 dependency inversion -- plus the two
///        small contracts it needs (`FShaderBlobView`, `FShaderLibraryStats`) and the reverse-registration
///        callback `IShaderFallbackCompiler`.
///
/// ## The shape of the inversion (no back door, no forward include)
///
/// `ShaderProgram` (`TYPE Runtime`) owns this header. `ShaderProgramCompiler` (`TYPE Compiler`) owns the
/// `shaderc` stack. The dependency runs ONE way:
///
/// ```text
///   ShaderProgramCompiler  ──include──►  ShaderProgram/Public/Shader/IShaderProgramLibrary.h
///   ShaderProgram          ── include ──►  (nothing from the compiler; not even a name)
/// ```
///
/// At `Startup()` the compiler module calls `GetShaderProgramLibrary()->RegisterFallbackCompiler(this)`,
/// and at `Shutdown()` it unregisters. Runtime callers (today `Render`'s `CompileGlsl*` bridge, tomorrow
/// the material system) therefore compile GLSL through an interface they can see in full, while a build
/// that ships WITHOUT the compiler DLL has a `nullptr` callback and says so in one readable line instead
/// of failing to load.
///
/// `IShaderFallbackCompiler` is deliberately TINY and shaderc-free: seven virtuals, no type from any
/// third-party header, no `FShaderProgramDesc`. That is what lets it live in a Runtime header that a
/// `Compiler` plugin implements, instead of the other way round.
#pragma once

#include <Shader/ContentHash.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The value types
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A READ-ONLY view of one compiled SPIR-V program, together with the key it is filed under.
///
/// The words ALIAS the library's own storage (the `MHSL` blob region copied at load time), so the view
/// is valid exactly as long as the library stays loaded. Nothing here is owned and nothing is copied:
/// `Acquire` is a lookup, which is the whole reason a shipped build never compiles a shader.
struct FShaderBlobView
{
	/// @brief The SPIR-V words (the module starts with the `0x07230203` magic).
	std::span<const std::uint32_t> Words{};

	/// @brief The content key these words are filed under.
	FProgramKey Key{};

	[[nodiscard]] constexpr bool IsValid() const noexcept { return !Words.empty(); }
};

/// @brief Cumulative counters of the library service (a shipped build should show `FallbackCompiles == 0`).
struct FShaderLibraryStats
{
	/// @brief `true` while a `ShaderLibrary.bin` is loaded.
	bool LibraryLoaded = false;

	/// @brief `Resolve` / `AcquireProgram` calls answered from the loaded catalog.
	std::uint64_t CatalogHits = 0;

	/// @brief `Acquire` / `AcquireProgram` calls answered from the loaded blob region.
	std::uint64_t BlobHits = 0;

	/// @brief Programs compiled through the reverse-registered fallback (dev / editor only).
	std::uint64_t FallbackCompiles = 0;

	/// @brief `Resolve` misses -- the catalog had no entry for `(Id, Stage, Defines, Platform)`.
	std::uint64_t ResolveMisses = 0;

	/// @brief `Acquire` misses -- the key is not in the loaded library.
	std::uint64_t AcquireMisses = 0;

	/// @brief Fallback compilations that FAILED (the GLSL did not compile).
	std::uint64_t CompileErrors = 0;
};

/// @brief The compiler's own cache counters, reported through `IShaderFallbackCompiler::GetCacheStats`.
///
/// Declared here (a Runtime header) for the same reason as `FShaderLibraryStats`: a Runtime consumer has
/// to be able to PRINT the numbers without seeing a compiler type.
struct FShaderCompilerCacheStats
{
	/// @brief The toolchain fingerprint the cache was keyed with (`shaderc_combined.lib`'s SHA-256 high 64).
	std::uint64_t ToolchainDigest64 = 0;

	/// @brief The compiler ABI the cache was keyed with.
	std::uint32_t CompilerAbi = 0;

	/// @brief Requests answered from the in-memory LRU.
	std::uint64_t MemoryHits = 0;

	/// @brief Requests the in-memory LRU could not answer.
	std::uint64_t MemoryMisses = 0;

	/// @brief Misses answered from the `/Saved/ShaderDDC` layer.
	std::uint64_t DiskHits = 0;

	/// @brief Misses the disk layer could not answer.
	std::uint64_t DiskMisses = 0;

	/// @brief `.mspirv` files written.
	std::uint64_t DiskWrites = 0;

	/// @brief Cache files REJECTED as corrupt / stale (they are recompiled and overwritten: self-healing).
	std::uint64_t InvalidBlobs = 0;

	/// @brief `shaderc` invocations (a healthy warm run keeps this at 0).
	std::uint64_t Compiles = 0;

	/// @brief Requests that waited on another thread's in-flight compilation of the SAME key.
	std::uint64_t InFlightWaits = 0;

	/// @brief LRU evictions.
	std::uint64_t Evictions = 0;

	/// @brief Bytes currently resident in the in-memory LRU.
	std::uint64_t CachedBytes = 0;

	/// @brief Entries currently resident in the in-memory LRU.
	std::uint64_t EntryCount = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The reverse-registration callback (implemented by the Compiler plugin)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `ShaderProgramCompiler` exposes to the Runtime shader library -- and NOTHING else.
///
/// An implementation must be thread-safe: `CompileGlslViaFallback` is reachable from the renderer's
/// setup thread and from any tool that resolves programs in parallel.
class IShaderFallbackCompiler
{
public:
	virtual ~IShaderFallbackCompiler() = default;

	/// @brief Compiles one GLSL stage and files the result under `OutKey`.
	///
	/// This is the M0 bridge: `Render`'s `CompileGlsl*` entry points forward here so the 130 existing
	/// call sites keep working unchanged while the compiler lives in its own DLL. It is ALSO the
	/// supported dev-time path for a tool that legitimately holds GLSL text.
	/// @param OutKey        The content key of the compiled program (always filled on success).
	/// @param OutDiagnostic Optional: receives the compiler's raw, line-numbered error text.
	[[nodiscard]] virtual bool CompileRawGlsl(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) = 0;

	/// @brief Resolves `(Id, Stage, Defines, Platform)` and compiles it -- the M1 terminal call site.
	///
	/// Since M1-Core the compiler answers this from the build's declarative `ShaderCatalog`: the id is
	/// looked up in the registry the CMake aggregation fills (`maho_register_shader_catalog`), the entry's
	/// assembly thunk produces the GLSL stage, and THAT goes through the same content key / LRU / disk DDC
	/// / `shaderc` path every direct call site uses.
	///
	/// It stays a TOTAL function rather than an assert, on purpose: an id this build never registered is
	/// a refusal with a diagnostic that names the mechanism (`AcquireProgram` then reports it to the
	/// caller), because a shipped build has no compiler at all and a lookup that cannot be answered must
	/// not be a crash.
	[[nodiscard]] virtual bool ResolveAndCompileById(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) = 0;

	/// @brief `shaderc_combined.lib`'s SHA-256 high 64 bits -- folded into every program key, so a
	///        Vulkan SDK upgrade invalidates the whole `ShaderDDC` automatically.
	[[nodiscard]] virtual std::uint64_t GetToolchainDigest64() const noexcept = 0;

	/// @brief The compiler ABI (backend identity + optimisation flags + target SPIR-V version).
	[[nodiscard]] virtual std::uint32_t GetCompilerAbi() const noexcept = 0;

	/// @brief The compiler cache's counters.
	[[nodiscard]] virtual FShaderCompilerCacheStats GetCacheStats() const = 0;

	/// @brief Drops the in-memory LRU (the disk layer is left alone).
	virtual void ClearCacheMemory() = 0;

	/// @brief Retargets the disk layer at `VirtualDirectory` -- the ONE knob a consumer uses to give its
	///        shaders their own cache (the material system points it at `/Saved/MaterialDDC`, a cook or a
	///        tool at `/Saved/ShaderDDC`, a test at a scratch directory).
	///
	/// An EMPTY `VirtualDirectory` restores the default (`/Saved/ShaderDDC`), never "disable the disk
	/// layer": a caller that clears the setting gets the standard cache back rather than a silent
	/// behaviour change. Already-cached entries are NOT migrated -- the directory is part of where a blob
	/// lives, not of its key -- so a retarget simply makes the next request a miss in the new directory.
	///
	/// The Runtime side exposes this as `IShaderProgramLibrary::SetFallbackCacheDirectory`, which is the
	/// only spelling a Runtime caller may use (this interface is reached through that service).
	virtual void SetCacheDirectory(std::string_view VirtualDirectory) = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The library service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The anonymous shader-program library service (`Maho::GetShaderProgramLibrary()`).
///
/// Two halves, in the order that makes a shipped build impossible to get wrong:
///   1. the LOADED LIBRARY (`MHSL` v1, see `Shader/ShaderLibraryFormat.h`): `Resolve` maps an author's
///      `(Id, Stage, Defines, Platform)` to a `FProgramKey`, and `Acquire` maps a key to SPIR-V words.
///      Neither ever compiles anything;
///   2. the optional FALLBACK: a dev/editor build with `ShaderProgramCompiler.dll` installed can compile
///      on demand. `AcquireProgram` tries (1) first and only then (2), which is exactly the ordering
///      that makes a cache hit the normal case and a compile the exception.
class IShaderProgramLibrary
{
public:
	virtual ~IShaderProgramLibrary() = default;

	// ── The loaded library ────────────────────────────────────────────────────────────────────

	/// @brief Parses and installs a `MHSL` image. Replaces any previously loaded library.
	/// @param ExpectedRevision The build's shader revision; a mismatch is REFUSED (a library baked for a
	///        different source revision must never be used, because its keys name other programs).
	/// @param OutError Optional: the reader's precise rejection reason.
	[[nodiscard]] virtual bool LoadLibraryFromBytes(std::span<const std::byte> Bytes,
		std::uint64_t ExpectedRevision, std::string* OutError = nullptr) = 0;

	/// @brief Reads `Path` through the physical filesystem (or the VFS when it is installed) and loads it.
	[[nodiscard]] virtual bool LoadLibraryFromFile(std::string_view Path, std::uint64_t ExpectedRevision,
		std::string* OutError = nullptr) = 0;

	/// @brief Drops the loaded library (subsequent `Resolve` / `Acquire` miss).
	virtual void UnloadLibrary() = 0;

	[[nodiscard]] virtual bool IsLibraryLoaded() const noexcept = 0;

	/// @brief Maps `(Id, Stage, Defines, Platform)` to the key the cook wrote. Does NOT compile.
	[[nodiscard]] virtual bool Resolve(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform,
		FProgramKey& OutKey) = 0;

	/// @brief Looks `Key` up in the loaded library's blob region. Does NOT compile.
	[[nodiscard]] virtual bool Acquire(const FProgramKey& Key, EShaderPlatformType Platform,
		std::span<const std::uint32_t>& OutWords) = 0;

	// ── The program entry point ───────────────────────────────────────────────────────────────

	/// @brief Library first, fallback second. The ONE call a Runtime system makes.
	///
	/// @param OutDiagnostic Optional: why it failed (empty on success).
	[[nodiscard]] virtual bool AcquireProgram(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform,
		std::vector<std::uint32_t>& OutSpirv, FProgramKey& OutKey,
		std::string* OutDiagnostic = nullptr) = 0;

	/// @brief Compiles raw GLSL through the registered fallback (the M0 `Render::CompileGlsl*` bridge).
	///
	/// Exists so a Runtime caller can hand over GLSL TEXT without including anything from the compiler.
	/// @return `false` -- with `OutDiagnostic` filled and `OutSpirv` cleared -- when no fallback is
	///         registered (a shipped build) or the compilation failed.
	[[nodiscard]] virtual bool CompileGlslViaFallback(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
		std::string& OutDiagnostic) = 0;

	// ── The DEVICE-DERIVED convenience entry points (M1 call sites) ──────────────────────────
	//
	// Both are NON-virtual inline members: the platform they need is a property of the installed
	// device, so deriving it is pure glue that must not cost a vtable slot (the compiler module and any
	// future implementation implement `AcquireProgram` / `CompileGlslViaFallback`, never these).
	//
	// The "no device" answer is a REFUSAL with a readable diagnostic, never a guessed platform: compiling
	// for a target nobody probed is exactly the class of silent drift `Shader/ShaderPlatform.h`'s
	// `GetDeviceShaderPlatform` exists to make impossible.

	/// @brief Compiles one GLSL stage for the device THIS process drives.
	///
	/// The single call an M1 call site makes when it still holds GLSL text (a dynamically emitted
	/// material stage, a varianted `#define` splice that M2 will fold into `FShaderDefineItem`, a
	/// diagnostic probe). It goes through `CompileGlslViaFallback`, i.e. the SAME content key + memory
	/// LRU + in-flight de-duplication + `/Saved/ShaderDDC` persistence a cook writes.
	/// @param OutSpirv     Replaced with the module on success, CLEARED on every failure.
	/// @param OutDiagnostic Optional: `"cannot acquire shader without a device: no RHI service is
	///        installed"` when no device exists, otherwise the compiler's own error text.
	[[nodiscard]] bool AcquireGlslStage(std::string_view Source, EShaderStageType Stage,
		std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
		std::string* OutDiagnostic = nullptr)
	{
		EShaderPlatformType Platform{};
		if (!GetDeviceShaderPlatform(Platform))
		{
			OutSpirv.clear();
			if (OutDiagnostic != nullptr)
			{
				*OutDiagnostic = "cannot acquire shader without a device: no RHI service is installed";
			}
			return false;
		}
		std::string LocalDiag;
		const bool bOk = CompileGlslViaFallback(Source, Stage, Platform, DebugName, OutSpirv, LocalDiag);
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = std::move(LocalDiag);
		}
		return bOk;
	}

	/// @brief Acquires `(Id, Stage, Defines)` for the device THIS process drives.
	///
	/// The `AcquireProgram` complement of `AcquireGlslStage`: same `GetDeviceShaderPlatform` first step,
	/// same refusal (with the same diagnostic) when no device is installed, and then the M1 terminal call
	/// (`ShaderCatalog` -> assembled GLSL -> ShaderDDC -> SPIR-V).
	/// @param OutKey       Optional: the program key, filled on success only.
	/// @param OutDiagnostic Optional: why it failed (empty on success).
	[[nodiscard]] bool AcquireProgramForDevice(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, std::vector<std::uint32_t>& OutSpirv,
		FProgramKey* OutKey = nullptr, std::string* OutDiagnostic = nullptr)
	{
		EShaderPlatformType Platform{};
		if (!GetDeviceShaderPlatform(Platform))
		{
			OutSpirv.clear();
			if (OutDiagnostic != nullptr)
			{
				*OutDiagnostic = "cannot acquire shader without a device: no RHI service is installed";
			}
			return false;
		}
		FProgramKey ResolvedKey{};
		const bool bAcquired = AcquireProgram(Id, Stage, Defines, Platform, OutSpirv, ResolvedKey,
			OutDiagnostic);
		if (bAcquired && OutKey != nullptr)
		{
			*OutKey = ResolvedKey;
		}
		return bAcquired;
	}

	// ── Fallback registration (called BY the compiler module) ─────────────────────────────────

	/// @brief Registers `Compiler` as the fallback. A second, different registration is REFUSED.
	[[nodiscard]] virtual bool RegisterFallbackCompiler(IShaderFallbackCompiler* Compiler) = 0;

	/// @brief Unregisters `Compiler` if it is the registered one (the compiler's `Shutdown`).
	[[nodiscard]] virtual bool UnregisterFallbackCompiler(IShaderFallbackCompiler* Compiler) = 0;

	[[nodiscard]] virtual bool HasFallbackCompiler() const noexcept = 0;

	// ── Observability ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FShaderLibraryStats GetStats() const = 0;

	// ── The compiler cache, forwarded through the fallback callback ───────────────────────────
	//
	// Why the RUNTIME library hosts these three rather than a consumer reaching the compiler: the whole
	// point of the F3-F7 inversion is that `Render` / `Material` own no compiler type and no compiler
	// link. A caller that needs the cache's counters or wants its own DDC directory asks the library; the
	// library forwards to the reverse-registered `IShaderFallbackCompiler`, and in a shipped build (no
	// compiler installed) the answers are zeros and the operations are no-ops -- never a crash.

	/// @brief The fallback compiler's ShaderDDC counters; ALL ZERO when no fallback is registered.
	[[nodiscard]] virtual FShaderCompilerCacheStats GetFallbackCacheStats() const = 0;

	/// @brief Drops the fallback compiler's in-memory LRU (the disk layer is untouched). No-op when no
	///        fallback is registered.
	virtual void ClearFallbackCacheMemory() = 0;

	/// @brief Retargets the fallback compiler's disk layer at `VirtualDirectory` (empty restores
	///        `/Saved/ShaderDDC`). No-op when no fallback is registered.
	virtual void SetFallbackCacheDirectory(std::string_view VirtualDirectory) = 0;
};

/// @brief Anonymous cross-DLL lookup of the shader-program library (`nullptr` when it is not installed).
[[nodiscard]] inline IShaderProgramLibrary* GetShaderProgramLibrary() noexcept
{
	return GetService<IShaderProgramLibrary>();
}

} // namespace Maho