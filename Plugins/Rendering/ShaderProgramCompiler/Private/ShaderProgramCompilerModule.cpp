/// @file
/// @brief Anonymous `ShaderProgramCompiler.dll` -- the ONLY `shaderc` owner in the repository, and the
///        reverse-registered `IShaderFallbackCompiler` the Runtime shader library calls.
///
/// ## What it is
///
///   - `IShaderProgramCompiler` -- the tool-facing service (`MahoShaderCook`, `MaterialCompiler`): compile
///     GLSL, report the toolchain / ABI identity, read and reset the ShaderDDC counters, and enumerate the
///     build's program catalog (`GetProgramRegistry`);
///   - `IShaderFallbackCompiler` -- the Runtime-facing callback: `Render`'s `CompileGlsl*` bridge and any
///     other dev-time caller reaches the compiler through `IShaderProgramLibrary`, without a single line
///     of Runtime code naming this module;
///   - `FShaderProgramRegistry` -- the build's `(Id, Stage) -> Assemble` catalog. It is filled ONCE, in
///     `Startup()`, by the generated `Maho::ShaderCompiler::RegisterAllEngineShaderCatalogs` (one call per
///     `maho_register_shader_catalog` declaration of layer `Engine`), and it is what turns
///     `AcquireProgram("Render.GpuSkinCompute", ...)` from an honest refusal into a real compile;
///   - `FShaderProgramCacheCore` -- the memory LRU + in-flight de-duplication + `/Saved/ShaderDDC`
///     persistence described in `ShaderProgramCacheCore.h`.
///
/// ## The dependency inversion, mechanically
///
/// `Startup()` registers itself into the already-installed `IShaderProgramLibrary`
/// (`RegisterFallbackCompiler(this)`), which is why the module's dependency array names `"ShaderProgram"`
/// and NOT the other way round. `Shutdown()` unregisters it again -- in the SAME order a hot reload needs,
/// because the library holds a raw pointer to this image.
///
/// ## VFS is OPTIONAL, deliberately
///
/// The disk cache writes through `Maho::GetVFS()`, which answers `nullptr` in a process that installed no
/// `VFS.dll`. That is a supported shape: a headless GPU test that installs only `RHI` / `Render` /
/// `ShaderProgram` / `ShaderProgramCompiler` still gets a fully working in-memory cache, and it costs one
/// null check rather than a module dependency. It also keeps `dumpbin /DEPENDENTS` of this DLL at
/// `MahoCore.dll + CRT + KERNEL32.dll` (plus no `VFS.dll` import): the probe is a registry lookup.
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderCompiler/IShaderProgramCompiler.h>
#include <ShaderCompiler/IShaderProgramRegistry.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>

#include "ShaderCompilerBackend.h"
#include "ShaderProgramCacheCore.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <format>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

namespace
{

/// @brief The concrete program catalog (`IShaderProgramRegistry`): the build's `(Id, Stage) -> Assemble`
///        table, filled ONCE by the generated `RegisterAllEngineShaderCatalogs` during `Startup()`.
///
/// Two decisions, both about the pointer `Find` hands out:
///   - the entries live in a `std::deque`, so a pointer stays valid across later `push_back`s. A
///     `std::vector` would reallocate and a compilation that is inside `Entry->Assemble(...)` when the
///     next catalog registers would be holding a dangling reference -- a crash whose trigger (another
///     catalog being added) is in a different plugin than its symptom;
///   - `RegisterProgram` is serialized by ONE mutex and refuses a duplicate `(Id, Stage)`. Two catalogs
///     claiming one program would let the ShaderDDC answer a key assembled by the other one, which is
///     the silent-drift class this whole catalog exists to remove. A defect must be a log line at
///     startup, not a different shader at frame 400.
class FShaderProgramRegistry final : public IShaderProgramRegistry
{
public:
	[[nodiscard]] bool RegisterProgram(FRegisteredShaderProgram Entry) override
	{
		if (!Entry.Id.IsValid())
		{
			MAHO_LOG_ERROR("ShaderCompiler", "ShaderCatalog: refusing a program with an EMPTY id");
			return false;
		}
		if (Entry.Name.empty())
		{
			MAHO_LOG_ERROR("ShaderCompiler",
				"ShaderCatalog: refusing program {}: it has no name (a shader map with an unnamed entry "
				"cannot be diagnosed)", Entry.Id.ToHexString());
			return false;
		}
		if (!Entry.Assemble)
		{
			MAHO_LOG_ERROR("ShaderCompiler",
				"ShaderCatalog: refusing '{}': it carries no assembly thunk, so its id could never be "
				"resolved to GLSL", Entry.Name);
			return false;
		}

		std::string DuplicateName;
		std::string DuplicateId;
		{
			const std::lock_guard Lock(Mutex);
			for (const FRegisteredShaderProgram& Existing : Entries)
			{
				if (Existing.Id == Entry.Id && Existing.Stage == Entry.Stage)
				{
					DuplicateName = Existing.Name;
					DuplicateId   = Existing.Id.ToHexString();
					break;
				}
			}
			if (DuplicateName.empty())
			{
				Entries.push_back(std::move(Entry));
				return true;
			}
		}

		MAHO_LOG_ERROR("ShaderCompiler",
			"ShaderCatalog: '{}' is already registered at this stage (id {}); a second catalog must not "
			"claim one program", DuplicateName, DuplicateId);
		return false;
	}

	[[nodiscard]] const FRegisteredShaderProgram* Find(const FProgramId& Id,
		EShaderStageType Stage) const override
	{
		const std::lock_guard Lock(Mutex);
		for (const FRegisteredShaderProgram& Entry : Entries)
		{
			if (Entry.Id == Id && Entry.Stage == Stage)
			{
				return &Entry;
			}
		}
		return nullptr;
	}

	[[nodiscard]] std::size_t GetRegisteredCount() const override
	{
		const std::lock_guard Lock(Mutex);
		return Entries.size();
	}

	void ForEachProgram(const std::function<void(const FRegisteredShaderProgram&)>& Fn) const override
	{
		if (!Fn)
		{
			return;
		}
		// A SNAPSHOT, deliberately: `Fn` is a caller's code (a cook that compiles, a test that prints),
		// and running it under this mutex would turn any re-entrant call into a deadlock. Every entry is
		// copyable by design (`std::function` and a `std::string`), so a copy is the cheap, safe answer.
		std::vector<FRegisteredShaderProgram> Snapshot;
		{
			const std::lock_guard Lock(Mutex);
			Snapshot.assign(Entries.begin(), Entries.end());
		}
		for (const FRegisteredShaderProgram& Entry : Snapshot)
		{
			Fn(Entry);
		}
	}

private:
	mutable std::mutex Mutex;
	std::deque<FRegisteredShaderProgram> Entries;
};

} // namespace

/// @brief The `ShaderProgramCompiler` module: `IModule` + both compiler contracts.
class FShaderProgramCompilerModule final
	: public IModule
	, public IShaderProgramCompiler
	, public IShaderFallbackCompiler
{
public:
	FShaderProgramCompilerModule();

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IShaderProgramCompiler (the tool-facing half) ─────────────────────────────────────────
	[[nodiscard]] bool CompileGlsl(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) override;

	[[nodiscard]] std::uint64_t GetToolchainDigest64() const noexcept override;
	[[nodiscard]] std::uint32_t GetCompilerAbi() const noexcept override;
	[[nodiscard]] FShaderCompilerCacheStats GetCacheStats() const override;
	void ClearCacheMemory() override;
	[[nodiscard]] const IShaderProgramRegistry* GetProgramRegistry() const noexcept override;

	// ── IShaderFallbackCompiler (the Runtime-facing half) ─────────────────────────────────────
	[[nodiscard]] bool CompileRawGlsl(std::string_view Source, EShaderStageType Stage,
		EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) override;

	[[nodiscard]] bool ResolveAndCompileById(const FProgramId& Id, EShaderStageType Stage,
		std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr) override;

	void SetCacheDirectory(std::string_view VirtualDirectory) override;

private:
	/// @brief `true` while this module is the registered fallback of the shader library.
	bool bFallbackRegistered = false;

	/// @brief The build's program catalog (filled at `Startup`, read-only afterwards).
	FShaderProgramRegistry ProgramRegistry;

	/// @brief The ShaderDDC (memory LRU + in-flight de-duplication + VFS persistence).
	ShaderCompiler::FShaderProgramCacheCore Cache;
};

namespace
{

/// @brief The cache configuration this module runs with (256 MiB memory + `/Saved/ShaderDDC`).
///
/// The toolchain / ABI identity comes from the ONE backend translation unit, so a cache written by a
/// previous run of a DIFFERENT shaderc build is rejected (and recompiled) rather than trusted.
[[nodiscard]] ShaderCompiler::FShaderProgramCacheConfig MakeCacheConfig()
{
	ShaderCompiler::FShaderProgramCacheConfig Config;
	Config.MaxMemoryBytes    = ShaderCompiler::KDefaultShaderCacheCapacityBytes;
	Config.bEnableDiskLayer  = true;
	Config.DiskDirectory     = std::string(ShaderCompiler::KShaderDdcDirectory);
	Config.ToolchainDigest64 = ShaderCompiler::GetToolchainDigest64();
	Config.CompilerAbi       = ShaderCompiler::GetCompilerAbi();
	return Config;
}

} // namespace

FShaderProgramCompilerModule::FShaderProgramCompilerModule()
	: Cache(MakeCacheConfig())
{
}

bool FShaderProgramCompilerModule::Startup(FModuleContext& Context)
{
	if (GetShaderProgramCompiler() != nullptr)
	{
		MAHO_LOG_ERROR("ShaderCompiler",
			"an IShaderProgramCompiler is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<IShaderProgramCompiler>(this))
	{
		MAHO_LOG_ERROR("ShaderCompiler", "the IShaderProgramCompiler slot was rejected by the service registry");
		return false;
	}

	// THE CATALOG, before the fallback registration: `RegisterAllEngineShaderCatalogs` is the symbol the
	// BUILD generated (`cmake/MahoShaderCatalog.cmake` -> `RegisterEngineShaderCatalogs.generated.cpp`),
	// and it calls one `Register<OWNER>ShaderCatalog(Registry)` per plugin that declared a catalog. Doing
	// it FIRST is what makes "the catalog is complete" a property of the moment the library can reach
	// this object, so no compile can ever race an incomplete registry: after this call the registry is
	// read-only for the life of the process.
	ShaderCompiler::RegisterAllEngineShaderCatalogs(ProgramRegistry);
	MAHO_LOG_INFO("ShaderCompiler",
		"ShaderCatalog: {} engine program(s) registered (id -> assembled GLSL -> ShaderDDC -> SPIR-V)",
		ProgramRegistry.GetRegisteredCount());

	// THE dependency inversion: the Runtime library is already installed (`"ShaderProgram"` is a declared
	// dependency), and it is told about this object through its OWN pure callback interface.
	bFallbackRegistered = false;
	IShaderProgramLibrary* Library = GetShaderProgramLibrary();
	if (Library != nullptr)
	{
		bFallbackRegistered = Library->RegisterFallbackCompiler(this);
		if (!bFallbackRegistered)
		{
			MAHO_LOG_ERROR("ShaderCompiler",
				"the IShaderProgramLibrary refused the fallback registration (another compiler is live)");
		}
	}
	else
	{
		MAHO_LOG_WARN("ShaderCompiler",
			"no IShaderProgramLibrary is installed; this module can compile but nothing will call it");
	}

	MAHO_LOG_INFO("ShaderCompiler",
		"shaderc GLSL -> SPIR-V installed: toolchainDigest64={} compilerAbi={} (fallback registered: {})",
		ShaderCompiler::GetToolchainDigest64(), ShaderCompiler::GetCompilerAbi(),
		bFallbackRegistered ? "yes" : "no");
	return true;
}

void FShaderProgramCompilerModule::Shutdown(FModuleContext& Context)
{
	// Unregister BEFORE the service goes away: the library keeps a raw pointer to this image, and this
	// image is about to be unloaded.
	if (bFallbackRegistered)
	{
		if (IShaderProgramLibrary* Library = GetShaderProgramLibrary())
		{
			(void)Library->UnregisterFallbackCompiler(this);
		}
	}
	bFallbackRegistered = false;
	Context.Services.Unregister<IShaderProgramCompiler>(this);
}

bool FShaderProgramCompilerModule::CompileGlsl(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
	std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic)
{
	OutSpirv.clear();
	if (OutDiagnostic != nullptr)
	{
		OutDiagnostic->clear();
	}
	return CompileRawGlsl(Source, Stage, Platform, DebugName, OutKey, OutSpirv, OutDiagnostic);
}

bool FShaderProgramCompilerModule::CompileRawGlsl(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::string_view DebugName, FProgramKey& OutKey,
	std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic)
{
	OutSpirv.clear();
	if (OutDiagnostic != nullptr)
	{
		OutDiagnostic->clear();
	}
	if (Source.empty())
	{
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = "the GLSL source is empty";
		}
		return false;
	}

	// The key is derived from the SAME bytes the compiler is handed (see `ComputeProgramKey`), so the
	// cache entry and the module it stores can never describe different source text.
	const FProgramKey Key = ShaderCompiler::ComputeProgramKey(Stage, Platform,
		ShaderCompiler::GetCompilerAbi(), ShaderCompiler::GetToolchainDigest64(), Source);

	std::vector<std::uint32_t> Words;
	std::string Diagnostic;
	const auto Compile = [&](const FProgramKey&, std::vector<std::uint32_t>& OutWords,
		std::string& OutDiag) -> bool
	{
		return ShaderCompiler::CompileStageToSpirvWithDiagnostics(Source, Stage, Platform, DebugName,
			OutWords, OutDiag);
	};

	const bool bCompiled = Cache.GetOrCompile(Key, Stage, Platform, Compile, Words, &Diagnostic);
	if (!bCompiled)
	{
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Diagnostic;
		}
		return false;
	}

	OutKey   = Key;
	OutSpirv = std::move(Words);
	return true;
}

bool FShaderProgramCompilerModule::ResolveAndCompileById(const FProgramId& Id, EShaderStageType Stage,
	std::span<const FShaderDefineItem> Defines, EShaderPlatformType Platform, FProgramKey& OutKey,
	std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic)
{
	OutSpirv.clear();
	if (OutDiagnostic != nullptr)
	{
		OutDiagnostic->clear();
	}

	// ── 1) The catalog lookup. An id nobody registered is a REFUSAL with a readable reason, never a
	//    guess: there is no assembly for it, so there is nothing to compile.
	const FRegisteredShaderProgram* const Entry = ProgramRegistry.Find(Id, Stage);
	if (Entry == nullptr)
	{
		const std::string Message = std::format(
			"no ShaderCatalog program is registered for id {} at stage {}: a program must be declared by "
			"a `maho_register_shader_catalog` catalog (LAYER Engine) and registered through the generated "
			"RegisterAllEngineShaderCatalogs ({} program(s) are registered in this build)",
			Id.ToHexString(), ToString(Stage), ProgramRegistry.GetRegisteredCount());
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Message;
		}
		MAHO_LOG_WARN("ShaderCompiler", "{}", Message);
		return false;
	}

	// ── 2) The assembly. The thunk is the program's OWN definition of "what GLSL am I", so this module
	//    never learns a plugin's types: `Render.GpuSkinCompute` and a define-driven variant are one call.
	std::string AssembledGlsl;
	std::string AssembleError;
	if (!Entry->Assemble(Defines, AssembledGlsl, &AssembleError))
	{
		const std::string Message = std::format("'{}' could not be assembled for this define set: {}",
			Entry->Name,
			AssembleError.empty() ? "the catalog thunk refused it without a reason" : AssembleError);
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Message;
		}
		MAHO_LOG_ERROR("ShaderCompiler", "{}", Message);
		return false;
	}
	if (AssembledGlsl.empty())
	{
		const std::string Message = std::format(
			"'{}' assembled to ZERO bytes: a catalog thunk that reports success must produce a stage",
			Entry->Name);
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Message;
		}
		MAHO_LOG_ERROR("ShaderCompiler", "{}", Message);
		return false;
	}

	// ── 3) The compile, through the SAME path every other caller takes: content key over the assembled
	//    bytes, the memory LRU, in-flight de-duplication, `/Saved/ShaderDDC` and `shaderc` last. Calling
	//    the cache-free backend here instead would give a catalog program a different key derivation and
	//    a private, uncached compile -- two shader pipelines inside one module.
	if (!CompileGlsl(AssembledGlsl, Stage, Platform, Entry->Name, OutKey, OutSpirv, OutDiagnostic))
	{
		OutSpirv.clear();
		return false;
	}
	return true;
}

void FShaderProgramCompilerModule::SetCacheDirectory(std::string_view VirtualDirectory)
{
	Cache.SetDirectory(VirtualDirectory);
	MAHO_LOG_INFO("ShaderCompiler", "ShaderDDC disk layer retargeted at '{}'",
		Cache.GetDirectory());
}

const IShaderProgramRegistry* FShaderProgramCompilerModule::GetProgramRegistry() const noexcept
{
	return &ProgramRegistry;
}

std::uint64_t FShaderProgramCompilerModule::GetToolchainDigest64() const noexcept
{
	return ShaderCompiler::GetToolchainDigest64();
}

std::uint32_t FShaderProgramCompilerModule::GetCompilerAbi() const noexcept
{
	return ShaderCompiler::GetCompilerAbi();
}

FShaderCompilerCacheStats FShaderProgramCompilerModule::GetCacheStats() const
{
	return Cache.GetStats();
}

void FShaderProgramCompilerModule::ClearCacheMemory()
{
	Cache.ClearMemory();
}

} // namespace Maho

// `ShaderProgram` first: the shader library must be installed so `Startup()` can register the fallback
// through `GetShaderProgramLibrary()`. `Log` is the leaf that must precede both. `VFS` is NOT declared --
// the disk cache probes `Maho::GetVFS()` at run time and works without it.
static constexpr const char* KShaderProgramCompilerDependencies[] = { "ShaderProgram", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::FShaderProgramCompilerModule, "ShaderProgramCompiler",
	KShaderProgramCompilerDependencies)