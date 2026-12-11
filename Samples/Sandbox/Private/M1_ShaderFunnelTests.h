/// @file
/// @brief ACCEPTANCE SUITE for F3-F7 / M1 -- the shader COMPILE FUNNEL, finalised.
///
/// What M1 changed, and what this header therefore grades:
///   1. `IRenderService` lost ALL THREE compile entry points (`CompileGlslToSpirv` /
///      `CompileGlslStageToSpirv` / `CompileGlslStageToSpirvWithDiagnostics`). That is a COMPILE-TIME
///      property, so it is graded by `static_assert` on a concept, not by a run-time probe:
///      `M1Detail::CMentions*` is satisfied exactly when the member exists, so these asserts fail to
///      compile the instant anyone puts one back. (The configure-time half of the same guarantee is
///      `MAHO_VERIFY_NO_LEGACY_SHADER_COMPILE` in `cmake/MahoLayoutInvariants.cmake`.)
///   2. The 130 migrated call sites -- and every future one -- go through `IShaderProgramLibrary`. The
///      ENGINE programs that used to be GLSL strings at a call site are now declared in a `ShaderCatalog`
///      (`maho_register_shader_catalog`), so the id-only terminal call
///      `AcquireProgramForDevice(Id, Stage, Defines)` must assemble, compile and cache:
///      `Render.GpuSkinCompute`, `VoxelSDF.CullObjectsToClipmap`, `VoxelSDF.CompositeObjects`.
///   3. There is ONE persistent cache (`ShaderDDC`, `/Saved/ShaderDDC`), not a private one per plugin. The
///      material system reaches it through the same `IShaderProgramLibrary` control surface
///      (`GetFallbackCacheStats` / `ClearFallbackCacheMemory` / `SetFallbackCacheDirectory`), which M1-P4
///      relies on after deleting `MaterialDDC` -- graded here with a REAL VFS write into a scratch
///      directory, a memory-LRU clear and a disk HIT that costs zero `shaderc` invocations.
///
/// Contract of this header (identical to every other `*Tests.h`):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunM1ShaderFunnelTests()` once, after `RunM0ShaderProgramTests()`.
///   2. It links NOTHING: every plugin it names is installed ANONYMOUSLY through `Maho::FModuleManager`
///      and resolved with `GetService<T>()`. `ShaderProgramCacheCore.h` is reached by a RELATIVE path for
///      the same reason `M0_ShaderProgramTests.h` does it -- a `TYPE Runtime` target must never name
///      `ShaderProgramCompiler.Interfaces`, and `Samples/` may include a Compiler plugin's private header
///      directly (zero link, zero include-path dependency).
///   3. No `#pragma warning`, no helper that swallows a failure, no device required: the whole suite runs
///      on a CPU-only process with the RHI MODULE installed (its default `Desktop` feature level is what
///      `GetDeviceShaderPlatform` reads for the SPIR-V target), and it SKIPS LOUDLY -- never silently --
///      if a plugin refuses to load.
#pragma once

// The `TYPE Compiler` plugin's cache core, by RELATIVE path: it owns `KShaderDdcDirectory` and the ONE
// spelling of a blob's path, so this suite asserts the file the compiler wrote instead of guessing a
// file-name format of its own.
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h"

#include <Core/Module/Module.h>
#include <Material/IMaterial.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderPlatform.h>
#include <VFS/IVFS.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxM1
{

using Maho::EShaderPlatformType;
using Maho::EShaderStageType;
using Maho::FProgramId;
using Maho::FProgramKey;
using Maho::FShaderCompilerCacheStats;
using Maho::IMaterialService;
using Maho::IShaderProgramLibrary;
using Maho::IVirtualFileSystem;

// ================================================================================================
// G1. The compile-time half: `IRenderService` no longer owns a compile entry point.
// ================================================================================================
//
// Each concept is satisfied exactly when `T` declares that member, so the asserts below are a NEGATIVE
// proof that the M1 deletion really happened -- and a permanent tripwire: a reintroduced virtual stops
// the BUILD here, before it can become a second funnel (the configure-time gate catches the text even in
// a translation unit this suite never sees).
//
// The concept NAMES are deliberately prefixed (they are not the member names); the only place the members
// themselves are named is the paren-free `&T::<member>` inside each requires-expression, which can neither
// call nor declare anything. That is also the only form
// `cmake/MahoLayoutInvariants.cmake` invariant 3 permits in this file (it rejects a `(` after the name).
namespace M1Detail
{

/// @brief `true` when `T` has the deleted two-stage (`bIsFragment`) entry point.
template <typename T>
concept CMentionsGlslToSpirv = requires { &T::CompileGlslToSpirv; };

/// @brief `true` when `T` has the deleted stage-explicit entry point.
template <typename T>
concept CMentionsStageGlslToSpirv = requires { &T::CompileGlslStageToSpirv; };

/// @brief `true` when `T` has the deleted diagnostic-carrying entry point.
template <typename T>
concept CMentionsStageGlslToSpirvWithDiagnostics =
	requires { &T::CompileGlslStageToSpirvWithDiagnostics; };

/// @brief The three negative assertions, spelled ONCE so the runtime half can report the same values.
[[nodiscard]] constexpr bool RenderServiceIsCompileFree() noexcept
{
	return !CMentionsGlslToSpirv<Maho::IRenderService>
		&& !CMentionsStageGlslToSpirv<Maho::IRenderService>
		&& !CMentionsStageGlslToSpirvWithDiagnostics<Maho::IRenderService>;
}

} // namespace M1Detail

static_assert(!M1Detail::CMentionsGlslToSpirv<Maho::IRenderService>,
	"M1.G1: IRenderService must not declare the legacy two-stage compile entry point any more -- GLSL is "
	"compiled through IShaderProgramLibrary (docs/MAHO_M1_SHADER_FUNNEL_AND_CATALOG_PLAN.md section 1.4)");
static_assert(!M1Detail::CMentionsStageGlslToSpirv<Maho::IRenderService>,
	"M1.G1: IRenderService must not declare the legacy stage-explicit compile entry point any more");
static_assert(!M1Detail::CMentionsStageGlslToSpirvWithDiagnostics<Maho::IRenderService>,
	"M1.G1: IRenderService must not declare the legacy diagnostic compile entry point any more");

// ================================================================================================
// Helpers
// ================================================================================================

/// @brief The three engine programs `ShaderCatalog` registers, all compute stages (M1-Core's pilot set).
struct FProgramProbe
{
	std::string_view Id;
};

inline constexpr std::array<FProgramProbe, 3> KProbePrograms{ {
	{ "Render.GpuSkinCompute" },
	{ "VoxelSDF.CullObjectsToClipmap" },
	{ "VoxelSDF.CompositeObjects" },
} };

/// @brief The scratch directory this suite retargets the unified `ShaderDDC` at (`SetFallbackCacheDirectory`).
inline constexpr std::string_view KScratchDdcDirectory = "/Saved/M1FunnelDDC";

/// @brief A `.mspirv` blob's path under `Directory`, spelled by the CACHE (one source of truth).
[[nodiscard]] inline std::string DdcBlobPath(std::string_view Directory, const FProgramKey& Key)
{
	return Maho::ShaderCompiler::GetShaderDdcPath(Directory, Key);
}

/// @brief Reads `After - Before` for one counter pair (all counters are monotonic by contract).
[[nodiscard]] inline std::uint64_t Delta(std::uint64_t After, std::uint64_t Before) noexcept
{
	return (After >= Before) ? (After - Before) : 0u;
}

/// @brief One `AcquireProgramForDevice` attempt, with everything a caller can observe.
struct FAcquireResult
{
	bool                       bAcquired = false;
	std::vector<std::uint32_t> Spirv;
	FProgramKey                Key{};
	std::string                Diagnostic;
};

/// @brief Acquires one catalog program for THIS device (`GetDeviceShaderPlatform` first step included).
[[nodiscard]] inline FAcquireResult AcquireCatalogProgram(IShaderProgramLibrary& Library,
	std::string_view Id, EShaderStageType Stage)
{
	FAcquireResult Result;
	Result.bAcquired = Library.AcquireProgramForDevice(FProgramId::FromName(Id), Stage, {},
		Result.Spirv, &Result.Key, &Result.Diagnostic);
	return Result;
}

/// @brief `true` when the module produced a real SPIR-V module (`0x07230203` magic, at least one word).
[[nodiscard]] inline bool IsValidSpirv(const std::vector<std::uint32_t>& Words) noexcept
{
	return Words.size() >= 5u && Words[0] == 0x07230203u;
}

// ================================================================================================
// G2..G8. The run-time half
// ================================================================================================

inline void RunM1ShaderFunnelTests()
{
	std::printf("[M1] shader compile funnel: catalog programs / unified ShaderDDC / material reuse\n");
	std::fflush(stdout);

	// ---- G1: the compile-time proof, reported through the same `Expect` ledger ---------------------
	Expect(M1Detail::RenderServiceIsCompileFree(),
		"M1.G1: IRenderService owns ZERO compile entry points (all three deleted; static_assert-enforced)");

	// ---- G2: install the whole funnel anonymously --------------------------------------------------
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Material` declares `ShaderProgram` (Runtime -> Runtime) since M1, `RHI` declares `Platform` /
	// `Config` / `Log`, and `Material`'s `.masset` codecs publish into the optional `Asset` hub -- the batch
	// names the whole chain so `InstallBatch` can topologically sort it and refuse rather than half-wire.
	const std::array<std::string_view, 14> Batch{ "Log", "Paths", "Config", "Platform", "RHI", "VFS",
		"ShaderProgram", "ShaderProgramCompiler", "Material", "Archive", "Reflect", "Asset", "Name",
		"Transaction" };
	const bool bInstalled = Modules.InstallBatch(Batch) && Modules.IsInstalled("ShaderProgram")
		&& Modules.IsInstalled("ShaderProgramCompiler") && Modules.IsInstalled("Material")
		&& Modules.IsInstalled("RHI") && Modules.IsInstalled("VFS");
	Expect(bInstalled, "M1.G2: ShaderProgram + ShaderProgramCompiler + Material + RHI + VFS installed "
		"anonymously (zero .lib import from the Sandbox)");

	IShaderProgramLibrary* const Library = Maho::GetShaderProgramLibrary();
	IMaterialService* const      Material = Maho::GetMaterialService();
	Maho::IRHI* const            Rhi = Maho::GetRHI();
	IVirtualFileSystem* const    Vfs = Maho::GetVFS();
	Expect(Library != nullptr && Material != nullptr && Rhi != nullptr && Vfs != nullptr,
		"M1.G2: all four services resolved across the DLL boundaries");
	if (Library == nullptr || Material == nullptr || Rhi == nullptr || Vfs == nullptr || !bInstalled)
	{
		std::printf("[M1] SKIP: the shader funnel could not be installed on this machine\n");
		std::fflush(stdout);
		Modules.UninstallAll();
		return;
	}

	Expect(Library->HasFallbackCompiler(),
		"M1.G2: the compiler reverse-registered itself into the Runtime library at Startup()");

	// ---- G3: the SPIR-V target comes from the DEVICE, never from the source text -------------------
	EShaderPlatformType Platform{};
	const bool bHasPlatform = Maho::GetDeviceShaderPlatform(Platform);
	Expect(bHasPlatform,
		"M1.G3: GetDeviceShaderPlatform derives the SPIR-V target from the installed RHI service (a "
		"process with no device is refused, never guessed)");
	std::printf("[M1] device shader platform: %s\n", Maho::ToString(Platform));
	std::fflush(stdout);

	// ---- G4: retarget the unified ShaderDDC at a scratch VFS directory, then compile three programs --
	//
	// The cold path is graded with DELTAS, not absolute numbers: `Compiles` must move by exactly ONE per
	// program (three programs -> three `shaderc` invocations, no more), and every one of them must land a
	// `.mspirv` blob in the directory this suite mounted.
	const Maho::FVFSMountHandle ScratchMount = Vfs->MountMemory(KScratchDdcDirectory, 0);
	Expect(ScratchMount.IsValid(),
		"M1.G4: a memory VFS mount was created over the scratch ShaderDDC directory");
	Library->SetFallbackCacheDirectory(KScratchDdcDirectory);
	Library->ClearFallbackCacheMemory();

	const FShaderCompilerCacheStats ColdStart = Library->GetFallbackCacheStats();

	std::array<FProgramKey, 3>                ProgramKeys{};
	std::array<std::vector<std::uint32_t>, 3> ProgramSpirv{};
	std::size_t                               ProgramIndex = 0;
	for (const FProgramProbe& Probe : KProbePrograms)
	{
		const std::string Prefix = "M1.G4[" + std::string(Probe.Id) + "]: ";

		const FShaderCompilerCacheStats Before = Library->GetFallbackCacheStats();
		const FAcquireResult First = AcquireCatalogProgram(*Library, Probe.Id, EShaderStageType::Compute);
		const FShaderCompilerCacheStats AfterFirst = Library->GetFallbackCacheStats();
		if (!First.bAcquired)
		{
			std::printf("[M1] %s catalog acquisition refused: %s\n", std::string(Probe.Id).c_str(),
				First.Diagnostic.c_str());
			std::fflush(stdout);
		}
		Expect(First.bAcquired && IsValidSpirv(First.Spirv),
			(Prefix + "AcquireProgramForDevice assembled the catalog entry and produced a REAL SPIR-V "
				"module (0x07230203) with NO GLSL at the call site").c_str());
		Expect(First.bAcquired && First.Key.IsValid(),
			(Prefix + "the catalog path filled the program key").c_str());
		Expect(First.Diagnostic.empty(),
			(Prefix + "a successful catalog compile leaves the diagnostic empty").c_str());
		Expect(Delta(AfterFirst.Compiles, Before.Compiles) == 1u,
			(Prefix + "the cold request cost EXACTLY ONE shaderc invocation").c_str());
		Expect(Delta(AfterFirst.DiskWrites, Before.DiskWrites) == 1u
				&& Vfs->Exists(DdcBlobPath(KScratchDdcDirectory, First.Key)),
			(Prefix + "the module was persisted as a .mspirv blob in the RETARGETED ShaderDDC directory")
				.c_str());

		// The second request for the SAME id is a memory hit: the assembly is deterministic, so it derives
		// the same key and nothing reaches the compiler.
		const FAcquireResult Second = AcquireCatalogProgram(*Library, Probe.Id, EShaderStageType::Compute);
		const FShaderCompilerCacheStats AfterSecond = Library->GetFallbackCacheStats();
		Expect(Second.bAcquired && Second.Key == First.Key && Second.Spirv == First.Spirv,
			(Prefix + "the second request returned the IDENTICAL module and key (deterministic assembly)")
				.c_str());
		Expect(Delta(AfterSecond.Compiles, AfterFirst.Compiles) == 0u
				&& Delta(AfterSecond.MemoryHits, AfterFirst.MemoryHits) == 1u,
			(Prefix + "the second request did NOT invoke shaderc -- the memory LRU answered it").c_str());

		if (ProgramIndex < ProgramKeys.size())
		{
			ProgramKeys[ProgramIndex] = First.Key;
			ProgramSpirv[ProgramIndex] = First.Spirv;
		}
		++ProgramIndex;
	}
	Expect(Delta(Library->GetFallbackCacheStats().Compiles, ColdStart.Compiles) == KProbePrograms.size(),
		"M1.G4: the three cold catalog programs cost exactly three compiles in total (no duplicate key)");

	// ---- G5: a memory clear followed by a re-request is a DISK HIT (zero compiles) -----------------
	//
	// This is the whole point of a persistent ShaderDDC: a process restart loses the memory LRU, and the
	// FIRST request after it must read the blob the COLD run wrote instead of recompiling.
	const FProgramKey& SkinKey = ProgramKeys[0];
	Library->ClearFallbackCacheMemory();
	const FShaderCompilerCacheStats AfterClear = Library->GetFallbackCacheStats();
	const FAcquireResult AfterRestart = AcquireCatalogProgram(*Library, KProbePrograms[0].Id,
		EShaderStageType::Compute);
	const FShaderCompilerCacheStats AfterRestartStats = Library->GetFallbackCacheStats();
	Expect(AfterClear.EntryCount == 0u,
		"M1.G5: ClearFallbackCacheMemory() emptied the in-memory LRU (the disk layer is untouched)");
	Expect(AfterRestart.bAcquired && AfterRestart.Spirv == ProgramSpirv[0]
			&& AfterRestart.Key == SkinKey,
		"M1.G5: the first request after the clear returned the SAME module");
	Expect(Delta(AfterRestartStats.Compiles, AfterClear.Compiles) == 0u,
		"M1.G5: ... with ZERO shaderc invocations -- it could only have come from the disk layer");
	Expect(Delta(AfterRestartStats.DiskHits, AfterClear.DiskHits) == 1u,
		"M1.G5: ... and the read is counted as exactly one ShaderDDC disk hit");

	// ---- G6: the material system's DDC IS that same cache (M1 deleted its private one) --------------
	//
	// `MaterialDDC.h/.cpp` are gone. `IMaterialService::GetStats()` and `ClearDdcMemoryCache()` therefore
	// report and clear the UNIFIED cache: if the material plugin still owned a private DDC, clearing it
	// would leave the library's memory LRU populated and the numbers would disagree.
	const Maho::FMaterialServiceStats MatStats = Material->GetStats();
	const FShaderCompilerCacheStats   SharedStats = Library->GetFallbackCacheStats();
	Expect(MatStats.DdcDiskWrites == static_cast<std::uint32_t>(SharedStats.DiskWrites)
			&& MatStats.DdcMisses == static_cast<std::uint32_t>(SharedStats.Compiles)
			&& MatStats.DdcHits == static_cast<std::uint32_t>(SharedStats.MemoryHits + SharedStats.DiskHits),
		"M1.G6: IMaterialService::GetStats() reports the UNIFIED ShaderDDC counters (DdcHits / DdcMisses "
		"/ DdcDiskWrites), not a private cache's");

	const std::size_t MaterialCleared = Material->ClearDdcMemoryCache();
	const FShaderCompilerCacheStats AfterMaterialClear = Library->GetFallbackCacheStats();
	Expect(MaterialCleared >= 1u && AfterMaterialClear.EntryCount == 0u,
		"M1.G6: IMaterialService::ClearDdcMemoryCache() cleared the SAME memory LRU the library filled");
	const FAcquireResult AfterMaterialClearAcquire = AcquireCatalogProgram(*Library, KProbePrograms[0].Id,
		EShaderStageType::Compute);
	Expect(AfterMaterialClearAcquire.bAcquired
			&& Delta(Library->GetFallbackCacheStats().Compiles, AfterMaterialClear.Compiles) == 0u
			&& Delta(Library->GetFallbackCacheStats().DiskHits, AfterMaterialClear.DiskHits) == 1u,
		"M1.G6: after the MATERIAL cleared memory, the shader was still a DISK hit -- one cache, one "
		"persistence layer");

	// ---- G7: an EMPTY directory restores `/Saved/ShaderDDC` (it never disables the layer) -----------
	(void)Vfs->Unmount(ScratchMount);
	Expect(!Vfs->Exists(DdcBlobPath(KScratchDdcDirectory, SkinKey)),
		"M1.G7: unmounting the scratch directory removed the blobs written into it (no residue)");

	const Maho::FVFSMountHandle DefaultMount =
		Vfs->MountMemory(Maho::ShaderCompiler::KShaderDdcDirectory, 0);
	Expect(DefaultMount.IsValid(),
		"M1.G7: a memory mount was created over the DEFAULT ShaderDDC directory");
	Library->SetFallbackCacheDirectory({});
	Library->ClearFallbackCacheMemory();
	const FShaderCompilerCacheStats BeforeDefault = Library->GetFallbackCacheStats();
	const FAcquireResult DefaultAcquire = AcquireCatalogProgram(*Library, KProbePrograms[0].Id,
		EShaderStageType::Compute);
	const FShaderCompilerCacheStats AfterDefault = Library->GetFallbackCacheStats();
	Expect(DefaultAcquire.bAcquired && DefaultAcquire.Key == SkinKey,
		"M1.G7: the same program resolves to the SAME key after the directory was restored (the directory "
		"is not part of the key)");
	Expect(Delta(AfterDefault.DiskWrites, BeforeDefault.DiskWrites) == 1u
			&& Vfs->Exists(DdcBlobPath(Maho::ShaderCompiler::KShaderDdcDirectory, SkinKey)),
		"M1.G7: an EMPTY SetFallbackCacheDirectory restored /Saved/ShaderDDC and the blob landed there");
	(void)Vfs->Unmount(DefaultMount);

	// ---- G8: uninstall everything; no service, no module, no dangling callback ----------------------
	Modules.UninstallAll();
	Expect(Maho::GetShaderProgramLibrary() == nullptr && Maho::GetMaterialService() == nullptr
			&& Maho::GetRHI() == nullptr && Modules.InstalledCount() == 0u,
		"M1.G8: every plugin of the funnel uninstalled cleanly (library, material, RHI, module count 0)");

	std::printf("[M1] shader compile funnel done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxM1