/// @file
/// @brief Anonymous `ShaderProgram.dll` -- the Runtime owner of the shader IDENTITY layer:
///
///   - the ONE SHA-256 in the repository (`Shader/ContentHash.h`, header-only);
///   - the stage / platform enumerations (`Shader/ShaderPlatform.h`, header-only);
///   - `FProgramKey` / `FProgramId` / `FShaderDefineItem` (`Shader/ShaderProgramKey.h`, header-only);
///   - the engine-level declarative variant framework (`Shader/ShaderVariantDomain.h`, header-only);
///   - the `MHSL` v1 container reader / writer (`Shader/ShaderLibraryFormat.h`, header-only);
///   - and THIS translation unit: the `IShaderProgramLibrary` service that loads a baked library, resolves
///     `(Id, Stage, Defines, Platform)` to a key, hands out SPIR-V views, and hosts the reverse-registered
///     `IShaderFallbackCompiler` callback.
///
/// ## Why this module has no device, no RHI DLL and no third-party dependency
///
/// Every header above is pure CPU and header-only, and the only thing this `.cpp` adds is the service
/// object. `dumpbin /DEPENDENTS ShaderProgram.dll` is therefore `MahoCore.dll + CRT + KERNEL32.dll`:
/// the module installs in a cook process, a CLI process and a headless Gradle-style build machine with
/// no Vulkan loader at all, and it can be unloaded without a device ever having existed.
///
/// ## The thread contract
///
/// One `std::mutex` guards the loaded library, the fallback pointer and the counters. The fallback is
/// COPIED out under the lock and then called with the lock RELEASED, so a slow `shaderc` compile never
/// blocks another thread's `Resolve` / `Acquire` (and can never deadlock against the compiler module's
/// own `Startup`/`Shutdown`).
///
/// ## `MAHO_SPIRV_ONLY` -- the shipped shape is compiled in, not merely exercised (M5-1 / G-R)
///
/// `MAHO_SPIRV_ONLY` is `1` for the `Shipping` configuration only (`cmake/MahoBuildConfig.cmake`). In that
/// configuration the fallback half of this module does not exist:
///
///   * `RegisterFallbackCompiler` REFUSES every registration (logged, `false`) -- a compiler that somehow
///     got loaded next to a ship build still cannot take root in the service;
///   * `CompileGlslViaFallback` and the compiler half of `AcquireProgram` are `#if`-ed OUT, so the
///     `IShaderFallbackCompiler` vtable is never called and no `shaderc`-owning code can be reached from
///     here at all;
///   * a program miss becomes a `[FATAL]`-prefixed `stderr` line plus `MAHO_LOG_ERROR` and a `false`
///     return, naming the `(Id, Stage, Defines, Platform)` triple. It is deliberately NOT an `abort()`:
///     `MAHO_BUILD_SHIPPING=1` also sets `MAHO_DO_CHECK=0`, and a library that is merely stale must make
///     the pipeline creation REFUSE (which the host turns into a readable non-zero exit) instead of
///     tearing down a process that may be running an unrelated probe.
///
/// The host's own gate is stricter than this one: `MahoGamePlayer` refuses to start at all when
/// `ShaderLibrary.bin` is absent or its revision does not match `KShaderRevision`, so a ship build can
/// never reach the miss path with an empty library in the first place.
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderLibraryFormat.h>

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace Maho
{

namespace
{

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
/// @brief 16 lower-case hex characters of a 64-bit table hash (diagnostics only, no allocation tricks).
///
/// Only the SPIR-V-only build needs it: the dev shape hands a miss to the compiler, which reports its own
/// diagnostic. Declared inside the same `#if` as its one caller so a Debug / Release build never carries an
/// unreferenced static function (MSVC /W4 `C4505`).
[[nodiscard]] std::string ToHex64(std::uint64_t Value)
{
	static constexpr char KDigits[] = "0123456789abcdef";
	std::string           Text(16u, '0');
	for (std::uint32_t Index = 0; Index < 16u; ++Index)
	{
		Text[Index] = KDigits[(Value >> ((15u - Index) * 4u)) & 0x0Fu];
	}
	return Text;
}
#endif

} // namespace

/// @brief The `ShaderProgram` module: `IModule` + the `IShaderProgramLibrary` service.
class FShaderProgramModule final
	: public IModule
	, public IShaderProgramLibrary
{
public:
	// 鈹€鈹€ IModule 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// 鈹€鈹€ Library management 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] bool LoadLibraryFromBytes(std::span<const std::byte> Bytes,
		std::uint64_t ExpectedRevision, std::string* OutError = nullptr) override;
	[[nodiscard]] bool LoadLibraryFromFile(std::string_view Path, std::uint64_t ExpectedRevision,
		std::string* OutError = nullptr) override;
	void UnloadLibrary() override;
	[[nodiscard]] bool IsLibraryLoaded() const noexcept override;

	[[nodiscard]] bool Resolve(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform,
		FProgramKey& OutKey) override;
	[[nodiscard]] bool Acquire(const FProgramKey& Key, EShaderPlatformType Platform,
		std::span<const std::uint32_t>& OutWords) override;

	// 鈹€鈹€ The program entry point 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] bool AcquireProgram(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform,
		std::vector<std::uint32_t>& OutSpirv, FProgramKey& OutKey,
		std::string* OutDiagnostic = nullptr) override;

	[[nodiscard]] bool CompileGlslViaFallback(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
		std::string& OutDiagnostic) override;

	// 鈹€鈹€ Fallback registration 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] bool RegisterFallbackCompiler(IShaderFallbackCompiler* Compiler) override;
	[[nodiscard]] bool UnregisterFallbackCompiler(IShaderFallbackCompiler* Compiler) override;
	[[nodiscard]] bool HasFallbackCompiler() const noexcept override;

	// 鈹€鈹€ Observability 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] FShaderLibraryStats GetStats() const override;

	// 鈹€鈹€ The compiler cache, forwarded through the fallback callback 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	[[nodiscard]] FShaderCompilerCacheStats GetFallbackCacheStats() const override;
	void ClearFallbackCacheMemory() override;
	void SetFallbackCacheDirectory(std::string_view VirtualDirectory) override;

private:
	/// @brief The registered fallback, COPIED out under the lock.
	///
	/// Every forwarding call follows the same discipline the compile path already documents: the pointer
	/// is read while `Mutex` is held and used after it is released, so a slow `shaderc` invocation can
	/// never block another thread's `Resolve`, and the compiler module's own `Startup` / `Shutdown`
	/// (which mutate `Fallback` under this same lock) can never deadlock against a cache query.
	[[nodiscard]] IShaderFallbackCompiler* CopyFallbackPointer() const noexcept;

	/// @brief One `AcquireProgram` resolution step, so the two halves can be counted separately.
	[[nodiscard]] bool ResolveUnlocked(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey);
	[[nodiscard]] bool AcquireUnlocked(const FProgramKey& Key, EShaderPlatformType Platform,
		std::span<const std::uint32_t>& OutWords);

	/// @brief Everything the mutex protects.
	mutable std::mutex Mutex;

	FShaderLibraryReader Reader;

	/// @brief The reverse-registered compiler, or `nullptr` (the shipped shape).
	IShaderFallbackCompiler* Fallback = nullptr;

	FShaderLibraryStats Stats;
};

bool FShaderProgramModule::Startup(FModuleContext& Context)
{
	if (GetShaderProgramLibrary() != nullptr)
	{
		MAHO_LOG_ERROR("ShaderProgram",
			"an IShaderProgramLibrary is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<IShaderProgramLibrary>(this))
	{
		MAHO_LOG_ERROR("ShaderProgram", "the IShaderProgramLibrary slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("ShaderProgram",
		"shader identity layer installed (SHA-256 content hash, MHSL v1 container, key/variant value "
		"types); no device, no compiler and no third-party library required");
	return true;
}

void FShaderProgramModule::Shutdown(FModuleContext& Context)
{
	// The FALLBACK is withdrawn first: a compiler module that is already gone must not be called through
	// a dangling pointer, and a compiler module that is still up will unregister itself right after.
	{
		const std::lock_guard Lock(Mutex);
		Fallback = nullptr;
		Reader.Reset();
		Stats = FShaderLibraryStats{};
	}
	Context.Services.Unregister<IShaderProgramLibrary>(this);
}

bool FShaderProgramModule::LoadLibraryFromBytes(std::span<const std::byte> Bytes,
	std::uint64_t ExpectedRevision, std::string* OutError)
{
	if (OutError != nullptr)
	{
		OutError->clear();
	}

	FShaderLibraryReader Candidate;
	if (!Candidate.Load(Bytes, ExpectedRevision))
	{
		const std::string Message = std::string(ToString(Candidate.GetLastError())) + ": "
			+ Candidate.GetLastErrorMessage();
		if (OutError != nullptr)
		{
			*OutError = Message;
		}
		MAHO_LOG_ERROR("ShaderProgram", "ShaderLibrary rejected: {}", Message);
		return false;
	}

	const std::lock_guard Lock(Mutex);
	Reader = std::move(Candidate);
	Stats.LibraryLoaded = true;
	MAHO_LOG_INFO("ShaderProgram",
		"ShaderLibrary loaded: revision={} toolchainDigest64={} compilerAbi={} platforms={}",
		Reader.GetHeader().ShaderRevision, Reader.GetHeader().ToolchainDigest64,
		Reader.GetHeader().CompilerAbi, Reader.GetPlatformCount());
	return true;
}

bool FShaderProgramModule::LoadLibraryFromFile(std::string_view Path, std::uint64_t ExpectedRevision,
	std::string* OutError)
{
	if (OutError != nullptr)
	{
		OutError->clear();
	}
	if (Path.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = "the library path is empty";
		}
		return false;
	}

	const std::string PhysicalPath(Path.data(), Path.size());
	std::ifstream Stream(PhysicalPath, std::ios::binary);
	if (!Stream)
	{
		const std::string Message = "cannot open ShaderLibrary '" + PhysicalPath + "'";
		if (OutError != nullptr)
		{
			*OutError = Message;
		}
		MAHO_LOG_ERROR("ShaderProgram", "{}", Message);
		return false;
	}

	std::vector<char> RawBytes((std::istreambuf_iterator<char>(Stream)),
		std::istreambuf_iterator<char>());
	std::vector<std::byte> Bytes(RawBytes.size());
	for (std::size_t Index = 0; Index < RawBytes.size(); ++Index)
	{
		Bytes[Index] = static_cast<std::byte>(static_cast<unsigned char>(RawBytes[Index]));
	}
	return LoadLibraryFromBytes(std::span<const std::byte>(Bytes.data(), Bytes.size()),
		ExpectedRevision, OutError);
}

void FShaderProgramModule::UnloadLibrary()
{
	const std::lock_guard Lock(Mutex);
	Reader.Reset();
	Stats.LibraryLoaded = false;
}

bool FShaderProgramModule::IsLibraryLoaded() const noexcept
{
	const std::lock_guard Lock(Mutex);
	return Stats.LibraryLoaded;
}

bool FShaderProgramModule::ResolveUnlocked(const FProgramId& Id, EShaderStageType Stage,
	std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey)
{
	if (!Stats.LibraryLoaded)
	{
		++Stats.ResolveMisses;
		return false;
	}
	const std::uint64_t IdHash      = ComputeProgramIdHash64(Id);
	const std::uint64_t DefinesHash = ComputeDefinesHash64(Defines);
	if (!Reader.Resolve(IdHash, Stage, DefinesHash, Platform, OutKey))
	{
		++Stats.ResolveMisses;
		return false;
	}
	++Stats.CatalogHits;
	return true;
}

bool FShaderProgramModule::AcquireUnlocked(const FProgramKey& Key, EShaderPlatformType Platform,
	std::span<const std::uint32_t>& OutWords)
{
	OutWords = {};
	if (!Stats.LibraryLoaded)
	{
		++Stats.AcquireMisses;
		return false;
	}
	if (!Reader.Acquire(Key, Platform, OutWords) || OutWords.empty())
	{
		OutWords = {};
		++Stats.AcquireMisses;
		return false;
	}
	++Stats.BlobHits;
	return true;
}

bool FShaderProgramModule::Resolve(const FProgramId& Id, EShaderStageType Stage,
	std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey)
{
	const std::lock_guard Lock(Mutex);
	return ResolveUnlocked(Id, Stage, Defines, Platform, OutKey);
}

bool FShaderProgramModule::Acquire(const FProgramKey& Key, EShaderPlatformType Platform,
	std::span<const std::uint32_t>& OutWords)
{
	const std::lock_guard Lock(Mutex);
	return AcquireUnlocked(Key, Platform, OutWords);
}

bool FShaderProgramModule::AcquireProgram(const FProgramId& Id, EShaderStageType Stage,
	std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform,
	std::vector<std::uint32_t>& OutSpirv, FProgramKey& OutKey, std::string* OutDiagnostic)
{
	OutSpirv.clear();
	if (OutDiagnostic != nullptr)
	{
		OutDiagnostic->clear();
	}

	// 1) The LIBRARY half -- the only path a shipped build ever takes.
	{
		const std::lock_guard Lock(Mutex);
		FProgramKey ResolvedKey{};
		if (ResolveUnlocked(Id, Stage, Defines, Platform, ResolvedKey))
		{
			std::span<const std::uint32_t> Words;
			if (AcquireUnlocked(ResolvedKey, Platform, Words))
			{
				OutKey = ResolvedKey;
				OutSpirv.assign(Words.begin(), Words.end());
				return true;
			}
		}
	}

	// 2) The FALLBACK half -- a dev/editor build only, and never while the lock is held.
#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: a SPIR-V-only build has no second half AT ALL ────────────────────────────────────────
	//
	// The compiler branch above is not "skipped", it does not exist: `IShaderFallbackCompiler` is never
	// called from this translation unit, so a compiler DLL that somehow appeared next to a shipped build
	// could not be reached even if it registered itself (and `RegisterFallbackCompiler` refuses that too).
	//
	// A miss is therefore a REAL ship defect -- the cook did not bake this program, or the library is
	// stale -- and it is reported loudly and precisely: the `(Id, Stage, Defines, Platform)` triple, the
	// library state and the cumulative miss counters, on both the log and `stderr` so a host that runs
	// without a logger (a shipped build has none) still prints it. `false` is returned so the CALLER's
	// pipeline creation fails; the host turns that into a readable non-zero exit code.
	{
		const bool                bLibraryLoaded = IsLibraryLoaded();
		const FShaderLibraryStats Snapshot      = GetStats();
		std::string               Diagnostic    = "MAHO_SPIRV_ONLY build cannot compile shaders: ";
		Diagnostic += bLibraryLoaded ? "the loaded ShaderLibrary has no entry for"
									 : "no ShaderLibrary is loaded, so there is no entry for";
		Diagnostic += " id=";
		Diagnostic += Id.ToHexString();
		Diagnostic += " stage=";
		Diagnostic += ToString(Stage);
		Diagnostic += " defines=";
		Diagnostic += std::to_string(Defines.size());
		Diagnostic += " definesHash=";
		Diagnostic += ToHex64(ComputeDefinesHash64(Defines));
		Diagnostic += " platform=";
		Diagnostic += ToString(Platform);
		Diagnostic += " (resolveMisses=";
		Diagnostic += std::to_string(Snapshot.ResolveMisses);
		Diagnostic += " acquireMisses=";
		Diagnostic += std::to_string(Snapshot.AcquireMisses);
		Diagnostic += ")";

		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Diagnostic;
		}
		MAHO_LOG_ERROR("ShaderProgram", "{}", Diagnostic);
		std::fprintf(stderr, "[FATAL] [ShaderProgram] %s\n", Diagnostic.c_str());
		return false;
	}
#else
	IShaderFallbackCompiler* Compiler = nullptr;
	{
		const std::lock_guard Lock(Mutex);
		Compiler = Fallback;
	}
	if (Compiler == nullptr)
	{
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic =
				"the program is not in the loaded ShaderLibrary and no IShaderFallbackCompiler is "
				"registered (a shipped build has no compiler: the cook must have baked this program)";
		}
		return false;
	}

	std::string Diagnostic;
	if (!Compiler->ResolveAndCompileById(Id, Stage, Defines, Platform, OutKey, OutSpirv, &Diagnostic))
	{
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Diagnostic;
		}
		OutSpirv.clear();
		const std::lock_guard Lock(Mutex);
		++Stats.CompileErrors;
		return false;
	}
	{
		const std::lock_guard Lock(Mutex);
		++Stats.FallbackCompiles;
	}
	return true;
#endif
}

bool FShaderProgramModule::CompileGlslViaFallback(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv,
	std::string& OutDiagnostic)
{
	OutSpirv.clear();
	OutDiagnostic.clear();

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: the fallback branch is CUT OUT of a SPIR-V-only build ───────────────────────────────
	//
	// A shipped Maho never compiles GLSL: every stage it draws was baked into `ShaderLibrary.bin` by
	// `MahoShaderCook`. The whole `shaderc` path therefore does not exist in this configuration, and the
	// honest answer to a caller that still holds GLSL text is a named refusal -- not a silent empty
	// module, and not a call into a compiler object that cannot be there.
	//
	// `Source` / `DebugName` are report-only here (the diagnostic below cannot quote arbitrary GLSL:
	// that would put shader source bytes into a shipped binary's log). They are named in `(void)` form so
	// MSVC /W4 keeps `C4100` at zero for every configuration.
	(void)Source;
	(void)Stage;
	(void)Platform;
	(void)DebugName;
	OutDiagnostic = "MAHO_SPIRV_ONLY build forbids runtime GLSL compilation";
	MAHO_LOG_ERROR("ShaderProgram", "CompileGlslViaFallback refused ({} / {} target): {}", ToString(Stage),
		ToString(Platform), OutDiagnostic);
	return false;
#else
	IShaderFallbackCompiler* Compiler = nullptr;
	{
		const std::lock_guard Lock(Mutex);
		Compiler = Fallback;
	}
	if (Compiler == nullptr)
	{
		OutDiagnostic =
			"no IShaderFallbackCompiler is registered: install ShaderProgramCompiler.dll to compile GLSL "
			"in this process (a shipped build compiles nothing and reads a baked ShaderLibrary instead)";
		MAHO_LOG_ERROR("ShaderProgram", "CompileGlslViaFallback refused: {}", OutDiagnostic);
		return false;
	}

	FProgramKey Key{};
	std::string Diagnostic;
	if (!Compiler->CompileRawGlsl(Source, Stage, Platform, DebugName, Key, OutSpirv, &Diagnostic))
	{
		OutDiagnostic = Diagnostic.empty() ? "the fallback compiler failed without a diagnostic" : Diagnostic;
		OutSpirv.clear();
		{
			const std::lock_guard Lock(Mutex);
			++Stats.CompileErrors;
		}
		MAHO_LOG_ERROR("ShaderProgram", "fallback GLSL compile failed ({} / {} target): {}", ToString(Stage),
			ToString(Platform), OutDiagnostic);
		return false;
	}

	{
		const std::lock_guard Lock(Mutex);
		++Stats.FallbackCompiles;
	}
	return true;
#endif
}

bool FShaderProgramModule::RegisterFallbackCompiler(IShaderFallbackCompiler* Compiler)
{
	if (Compiler == nullptr)
	{
		return false;
	}
#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	// ── G-R: a shipped build REFUSES every compiler registration ─────────────────────────────────
	//
	// Two independent guarantees, both required:
	//   1. the compiler DLL is not built and is not named in `Config.StartupModules` for a Shipping
	//      configuration (`cmake/MahoPlugin.cmake` skips `TYPE Compiler` targets when the switch is off,
	//      and a Shipping build is by definition a `MAHO_SPIRV_ONLY=1` one);
	//   2. even if one WERE loaded (a hand-copied DLL, a developer's `PATH`), it cannot install itself:
	//      the service refuses here, so `HasFallbackCompiler()` stays `false` and the fallback half of
	//      `AcquireProgram` -- which does not exist in this configuration -- is unreachable.
	//
	// This is the runtime half of the same invariant `MAHO_BUILD_COMPILER=OFF` enforces at configure time.
	(void)Compiler;
	MAHO_LOG_ERROR("ShaderProgram",
		"RegisterFallbackCompiler REFUSED: this is a MAHO_SPIRV_ONLY build, which has no shader compiler "
		"(every program must come from the baked ShaderLibrary)");
	std::fprintf(stderr,
		"[FATAL] [ShaderProgram] RegisterFallbackCompiler refused: a MAHO_SPIRV_ONLY build installs no "
		"shader compiler\n");
	return false;
#else
	const std::lock_guard Lock(Mutex);
	if (Fallback != nullptr && Fallback != Compiler)
	{
		MAHO_LOG_ERROR("ShaderProgram",
			"a different IShaderFallbackCompiler is already registered; refusing to replace it");
		return false;
	}
	Fallback = Compiler;
	return true;
#endif
}

bool FShaderProgramModule::UnregisterFallbackCompiler(IShaderFallbackCompiler* Compiler)
{
	const std::lock_guard Lock(Mutex);
	if (Fallback == nullptr || Fallback != Compiler)
	{
		return false;
	}
	Fallback = nullptr;
	return true;
}

bool FShaderProgramModule::HasFallbackCompiler() const noexcept
{
	const std::lock_guard Lock(Mutex);
	return Fallback != nullptr;
}

FShaderLibraryStats FShaderProgramModule::GetStats() const
{
	const std::lock_guard Lock(Mutex);
	return Stats;
}

IShaderFallbackCompiler* FShaderProgramModule::CopyFallbackPointer() const noexcept
{
	const std::lock_guard Lock(Mutex);
	return Fallback;
}

FShaderCompilerCacheStats FShaderProgramModule::GetFallbackCacheStats() const
{
	// A shipped build installs no compiler, so `Fallback` is `nullptr` and the honest answer is zeros --
	// NOT a "the default cache has no entries" fabrication: there is no cache at all.
	const IShaderFallbackCompiler* const Compiler = CopyFallbackPointer();
	if (Compiler == nullptr)
	{
		return FShaderCompilerCacheStats{};
	}
	return Compiler->GetCacheStats();
}

void FShaderProgramModule::ClearFallbackCacheMemory()
{
	IShaderFallbackCompiler* const Compiler = CopyFallbackPointer();
	if (Compiler == nullptr)
	{
		return;
	}
	Compiler->ClearCacheMemory();
}

void FShaderProgramModule::SetFallbackCacheDirectory(std::string_view VirtualDirectory)
{
	IShaderFallbackCompiler* const Compiler = CopyFallbackPointer();
	if (Compiler == nullptr)
	{
		// Deliberately silent: a Runtime caller that configures its DDC directory runs the same code in a
		// shipped build, where only the container changed. The COMPILE that follows is the call that has
		// to report "no compiler is installed", and it does.
		return;
	}
	Compiler->SetCacheDirectory(VirtualDirectory);
}

} // namespace Maho

// `Log` is the only module dependency: it is a leaf, must install before this one so the log macros
// resolve, and it is the ONLY name in the array -- the shader identity layer must install in a pure-CPU
// process with no device, no VFS and no compiler.
static constexpr const char* KShaderProgramDependencies[] = { "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::FShaderProgramModule, "ShaderProgram", KShaderProgramDependencies)