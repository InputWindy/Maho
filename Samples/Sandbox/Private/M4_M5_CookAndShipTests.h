/// @file
/// @brief ACCEPTANCE SUITE for F3-F7 / M4: the build-time `KShaderRevision`, the full engine `ShaderCatalog`
///        (17 programs / 21 variants, WorldFX included), and the "cook once, then run with ZERO compiler"
///        loop the whole milestone exists for.
///
/// Contract of this header (identical to every other `*Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunM4M5CookAndShipTests()` once, near the end of `main()`.
///   2. It links NOTHING: `ShaderProgram` / `ShaderProgramCompiler` are installed ANONYMOUSLY through
///      `Maho::FModuleManager` and resolved with `GetService<T>()`. The two compiler headers are reached by
///      RELATIVE path (`../../../Plugins/Rendering/ShaderProgramCompiler/Public/...`) because a `TYPE Runtime` target
///      must not name `ShaderProgramCompiler.Interfaces` -- the configure-time gate in
///      `maho_finalize_module_manifest()` would fail the build.
///   3. No `#pragma warning`, no helper that swallows a failure.
///
/// ## What is graded, in four blocks
///
///   A. **`KShaderRevision`** (`<ShaderRevision.generated.h>`) -- non-zero, 16 lower-case hex digits, and the
///      hex spelling agreeing with the integer. This is the number every `ShaderLibrary.bin` is stamped with
///      and the reason a library baked from other sources cannot be loaded.
///
///   B. **The catalog is complete and it really compiles.** With `ShaderProgram` + `ShaderProgramCompiler`
///      installed, `GetProgramRegistry()->GetRegisteredCount() >= 17`, the twelve WorldFX programs of M4-3
///      are registered under their exact ids (Water x3, Foliage x4, Terrain x5), `Water.Fragment` reports
///      FOUR variants and `Foliage.BladeVertex` TWO, and the whole catalog (>= 21 variants) is baked into an
///      in-memory `MHSL` image TWICE -- through the same `IShaderProgramLibrary::AcquireProgram` path a
///      running process uses, i.e. real `shaderc` compilation. The two images must be BYTE-IDENTICAL
///      (SHA-256 equal), which is the determinism property the cook relies on.
///
///   C. **The baked image runs in a process with NO compiler at all.** `ShaderProgramCompiler` is
///      UNINSTALLED, then:
///        - a library loaded with the WRONG revision (`KShaderRevision ^ 1`) is REFUSED;
///        - the same bytes with the right revision load, and every baked unit `Resolve`s + `Acquire`s with
///          the EXACT key and the EXACT SPIR-V words the compile produced (`AcquireProgram` -- the shipping
///          entry point -- returns them too, with no fallback compiler registered);
///        - a library with ONE catalog row dropped misses (`Resolve` returns false) for exactly that unit,
///          which is the "a missing program is a miss, not a hole" rule the ship audit grades.
///
///   D. **Zero residue.** Every module is uninstalled and both services are `nullptr` again (0 leaks).
///
/// @note The bake uses `Vulkan11` ONLY. The cook tool bakes both platforms; this suite grades the LOOP
///       (catalog -> image -> compiler-free load), and one platform is enough to prove it while keeping the
///       acceptance run's compile budget sane.
#pragma once

// The `TYPE Compiler` plugin's headers, by RELATIVE path (see the file contract above).
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Public/ShaderCompiler/IShaderProgramCompiler.h"
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Public/ShaderCompiler/IShaderProgramRegistry.h"

#include <Core/Module/Module.h>
#include <Shader/ContentHash.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderLibraryFormat.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>
#include <ShaderRevision.generated.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoSandboxM4M5
{

using Maho::CollectProgramVariantDefines;
using Maho::EShaderPlatformType;
using Maho::EShaderProgramEntryType;
using Maho::EShaderStageType;
using Maho::FContentHasher;
using Maho::FProgramId;
using Maho::FProgramKey;
using Maho::FRegisteredShaderProgram;
using Maho::FShaderDefineItem;
using Maho::FShaderLibraryWriter;
using Maho::IShaderProgramCompiler;
using Maho::IShaderProgramLibrary;
using Maho::IShaderProgramRegistry;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The shared helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `SHA256` of `Bytes` as 64 lower-case hex characters (the image's identity, not a checksum field).
[[nodiscard]] inline std::string Sha256Hex(std::span<const std::byte> Bytes)
{
	FContentHasher Hasher;
	if (!Bytes.empty())
	{
		Hasher.AppendBytes(Bytes.data(), Bytes.size());
	}
	return Hasher.Finalize256().ToHexString();
}

/// @brief `true` when `Text` is exactly `Count` characters of `[0-9a-f]` (the `KShaderRevisionHex` shape).
[[nodiscard]] inline bool IsLowerHex(std::string_view Text, std::size_t Count) noexcept
{
	if (Text.size() != Count)
	{
		return false;
	}
	for (const char Character : Text)
	{
		const bool bDigit = Character >= '0' && Character <= '9';
		const bool bLower = Character >= 'a' && Character <= 'f';
		if (!bDigit && !bLower)
		{
			return false;
		}
	}
	return true;
}

/// @brief ONE baked unit: a program + one of its define sets, on one platform, with its compiled bytes.
struct FBakedUnit
{
	FProgramId                          Id{};
	std::string                         Name;
	EShaderStageType                    Stage = EShaderStageType::Vertex;
	std::vector<FShaderDefineItem>      Defines;
	EShaderPlatformType                 Platform = EShaderPlatformType::Vulkan11;
	FProgramKey                         Key{};
	std::vector<std::uint32_t>          Words;
};

/// @brief The result of one whole-catalog bake.
struct FBakeResult
{
	bool                        bOk = false;
	std::string                 Error;
	std::vector<std::byte>      Bytes;
	std::string                 BytesSha256;
	std::uint64_t               Revision          = 0;
	std::uint64_t               ToolchainDigest64 = 0;
	std::uint32_t               CompilerAbi       = 0;
	std::size_t                 ProgramCount      = 0;
	std::size_t                 VariantCount      = 0;
	std::vector<FBakedUnit>     Units;
};

/// @brief The enumerated catalog, BY VALUE (see `CollectPrograms`).
///
/// `IShaderProgramRegistry::ForEachProgram` hands its callback a COPY of each entry -- it snapshots the
/// table so a caller's own code never runs under the registry's mutex -- so a pointer taken inside that
/// callback dangles as soon as the iteration ends. Copying the entry keeps the assembly thunk and the
/// variant enumerator valid for the whole suite.
using FProgramView = FRegisteredShaderProgram;

/// @brief Every registered program, sorted by `(Id, Stage)` so two runs enumerate identically.
[[nodiscard]] inline std::vector<FProgramView> CollectPrograms(const IShaderProgramRegistry& Registry)
{
	std::vector<FProgramView> Programs;
	Registry.ForEachProgram(
		[&Programs](const FRegisteredShaderProgram& Entry)
		{
			Programs.push_back(Entry);
		});
	std::sort(Programs.begin(), Programs.end(),
		[](const FProgramView& Lhs, const FProgramView& Rhs) noexcept
		{
			if (!(Lhs.Id == Rhs.Id))
			{
				return Lhs.Id < Rhs.Id;
			}
			return static_cast<std::uint8_t>(Lhs.Stage) < static_cast<std::uint8_t>(Rhs.Stage);
		});
	return Programs;
}

/// @brief Every variant of `Programs` on `Platform`, in `(Id, Stage, DefinesHash)` order.
[[nodiscard]] inline std::vector<std::pair<std::size_t, std::vector<FShaderDefineItem>>>
CollectTasks(const std::vector<FProgramView>& Programs, EShaderPlatformType Platform)
{
	std::vector<std::pair<std::size_t, std::vector<FShaderDefineItem>>> Tasks;
	for (std::size_t ProgramIndex = 0; ProgramIndex < Programs.size(); ++ProgramIndex)
	{
		std::vector<std::vector<FShaderDefineItem>> Sets =
			CollectProgramVariantDefines(Programs[ProgramIndex], Platform);
		std::sort(Sets.begin(), Sets.end(),
			[](const std::vector<FShaderDefineItem>& Lhs, const std::vector<FShaderDefineItem>& Rhs) noexcept
			{
				return Maho::ComputeDefinesHash64(std::span<const FShaderDefineItem>(Lhs.data(), Lhs.size()))
					< Maho::ComputeDefinesHash64(std::span<const FShaderDefineItem>(Rhs.data(), Rhs.size()));
			});
		for (std::vector<FShaderDefineItem>& Defines : Sets)
		{
			Tasks.emplace_back(ProgramIndex, std::move(Defines));
		}
	}
	return Tasks;
}

/// @brief Bakes the WHOLE catalog into an in-memory `MHSL` image (a real compile of every program variant).
///
/// The compile goes through `IShaderProgramLibrary::AcquireProgram` -- the shipping entry point, answered by
/// the reverse-registered compiler when no library is loaded -- so the key and the SPIR-V are exactly what a
/// dev build produces. `Writer.Reset` is stamped with `Maho::KShaderRevision`, which is what makes the image
/// loadable ONLY by a process of this same revision.
[[nodiscard]] inline FBakeResult BakeCatalog(IShaderProgramLibrary& Library,
	const IShaderProgramRegistry& Registry, IShaderProgramCompiler& Compiler, EShaderPlatformType Platform)
{
	FBakeResult Result;
	Result.Revision          = Maho::KShaderRevision;
	Result.ToolchainDigest64 = Compiler.GetToolchainDigest64();
	Result.CompilerAbi       = Compiler.GetCompilerAbi();

	const std::vector<FProgramView> Programs = CollectPrograms(Registry);
	Result.ProgramCount = Programs.size();

	const auto Tasks = CollectTasks(Programs, Platform);
	Result.VariantCount = Tasks.size();
	if (Tasks.empty())
	{
		Result.Error = "the catalog enumerated no variant, so there is nothing to bake";
		return Result;
	}

	FShaderLibraryWriter Writer;
	Writer.Reset(Result.Revision, Result.ToolchainDigest64, Result.CompilerAbi, 0);

	for (const auto& Task : Tasks)
	{
		const FProgramView& Program = Programs[Task.first];

		std::vector<std::uint32_t> Words;
		FProgramKey                Key{};
		std::string                Diagnostic;
		if (!Library.AcquireProgram(Program.Id, Program.Stage, Task.second, Platform, Words, Key, &Diagnostic)
			|| !Key.IsValid() || Words.empty())
		{
			Result.Error = "'" + Program.Name + "' (" + std::string(Maho::ToString(Program.Stage)) + ", "
				+ Maho::ToString(Platform) + ") could not be baked: "
				+ (Diagnostic.empty() ? "no module and no diagnostic" : Diagnostic);
			return Result;
		}

		if (!Writer.AddBlob(Platform, Key, Program.Stage, EShaderProgramEntryType::Builtin,
				std::span<const std::uint32_t>(Words.data(), Words.size())))
		{
			Result.Error = "'" + Program.Name + "' produced an invalid SPIR-V blob";
			return Result;
		}
		if (!Writer.AddCatalogEntry(Platform, Maho::ComputeProgramIdHash64(Program.Id),
				Maho::ComputeDefinesHash64(Task.second), Key, Program.Stage))
		{
			Result.Error = "the catalog row of '" + Program.Name + "' conflicts with another row";
			return Result;
		}

		FBakedUnit Unit;
		Unit.Id       = Program.Id;
		Unit.Name     = Program.Name;
		Unit.Stage    = Program.Stage;
		Unit.Defines  = Task.second;
		Unit.Platform = Platform;
		Unit.Key      = Key;
		Unit.Words    = std::move(Words);
		Result.Units.push_back(std::move(Unit));
	}

	if (!Writer.Write(Result.Bytes))
	{
		Result.Error = "FShaderLibraryWriter::Write refused the image";
		return Result;
	}
	Result.BytesSha256 = Sha256Hex(std::span<const std::byte>(Result.Bytes.data(), Result.Bytes.size()));
	Result.bOk         = true;
	return Result;
}

/// @brief Re-serializes the SAME baked units into a fresh image, optionally omitting ONE of them.
///
/// No compilation happens here at all -- this is how the "one catalog row dropped" negative is produced
/// inside a process that no longer owns a compiler: the words are already in memory.
[[nodiscard]] inline bool RewriteUnits(const FBakeResult& Bake, std::size_t OmitUnitIndex,
	std::vector<std::byte>& OutBytes, std::string& OutError)
{
	OutBytes.clear();
	OutError.clear();

	FShaderLibraryWriter Writer;
	Writer.Reset(Bake.Revision, Bake.ToolchainDigest64, Bake.CompilerAbi, 0);
	for (std::size_t Index = 0; Index < Bake.Units.size(); ++Index)
	{
		if (Index == OmitUnitIndex)
		{
			continue;
		}
		const FBakedUnit& Unit = Bake.Units[Index];
		if (!Writer.AddBlob(Unit.Platform, Unit.Key, Unit.Stage, EShaderProgramEntryType::Builtin,
				std::span<const std::uint32_t>(Unit.Words.data(), Unit.Words.size()))
			|| !Writer.AddCatalogEntry(Unit.Platform, Maho::ComputeProgramIdHash64(Unit.Id),
				Maho::ComputeDefinesHash64(Unit.Defines), Unit.Key, Unit.Stage))
		{
			OutError = "the writer refused unit '" + Unit.Name + "'";
			return false;
		}
	}
	if (!Writer.Write(OutBytes))
	{
		OutError = "FShaderLibraryWriter::Write refused the rewritten image";
		return false;
	}
	return true;
}

/// @brief `true` when `Left` and `Right` hold the same words.
[[nodiscard]] inline bool WordsEqual(std::span<const std::uint32_t> Left,
	std::span<const std::uint32_t> Right) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		if (Left[Index] != Right[Index])
		{
			return false;
		}
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A. The build-time shader revision
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunShaderRevisionTests()
{
	std::printf("[M4] KShaderRevision: the build-time deterministic revision of the shader sources\n");
	std::fflush(stdout);

	Expect(Maho::KShaderRevision != 0ull,
		"M4.A1: KShaderRevision is non-zero (a zero revision would silently accept EVERY library)");
	Expect(IsLowerHex(Maho::KShaderRevisionHex, 16u),
		"M4.A2: KShaderRevisionHex is exactly 16 lower-case hex digits (the MahoShaderRevision.txt spelling)");

	// The two spellings are ONE value: the hex line a ship audit reads and the integer a process compares
	// must never drift, or `--revision-file=` would hand the cook a number the loader then refuses.
	{
		static constexpr char KDigits[] = "0123456789abcdef";
		std::string Expected(16u, '0');
		for (std::uint32_t Index = 0; Index < 16u; ++Index)
		{
			const std::uint32_t Shift = (15u - Index) * 4u;
			Expected[Index] = KDigits[(Maho::KShaderRevision >> Shift) & 0x0Fu];
		}
		Expect(std::string_view(Expected) == Maho::KShaderRevisionHex,
			"M4.A3: KShaderRevisionHex is the 16-hex spelling OF KShaderRevision (one value, two forms)");
	}

	Expect(Maho::KShaderRevisionSourceCount > 0u,
		"M4.A4: the digest covers at least one source file (the configure-time discovery is live)");
	std::printf("[M4]   revision=%s (%u source file(s))\n", std::string(Maho::KShaderRevisionHex).c_str(),
		Maho::KShaderRevisionSourceCount);
	std::fflush(stdout);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B..D. The catalog, the bake, and the compiler-free load
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunCatalogAndCookLoopTests()
{
	std::printf("[M4] catalog + cook loop: enumerate, bake twice, uninstall the compiler, load, audit\n");
	std::fflush(stdout);

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// ── B1: the library service, WITHOUT a compiler, refuses to synthesize a program ─────────────
	Expect(Maho::GetShaderProgramLibrary() == nullptr,
		"M4.B0: no IShaderProgramLibrary exists before ShaderProgram.dll is installed");

	const std::array<std::string_view, 4> LibraryBatch{ "Paths", "Config", "Log", "ShaderProgram" };
	Expect(Modules.InstallBatch(LibraryBatch) && Modules.IsInstalled("ShaderProgram"),
		"M4.B0: ShaderProgram.dll installed anonymously (zero .lib import)");
	IShaderProgramLibrary* Library = Maho::GetShaderProgramLibrary();
	Expect(Library != nullptr, "M4.B0: IShaderProgramLibrary resolved across the DLL boundary");
	if (Library == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// ── B2: the compiler brings the catalog up ───────────────────────────────────────────────────
	const std::array<std::string_view, 1> CompilerBatch{ "ShaderProgramCompiler" };
	Expect(Modules.InstallBatch(CompilerBatch) && Modules.IsInstalled("ShaderProgramCompiler"),
		"M4.B2: ShaderProgramCompiler.dll installed anonymously");
	IShaderProgramCompiler* Compiler = Maho::GetShaderProgramCompiler();
	Expect(Compiler != nullptr, "M4.B2: IShaderProgramCompiler resolved across the DLL boundary");
	if (Compiler == nullptr)
	{
		Modules.UninstallAll();
		return;
	}
	Expect(Library->HasFallbackCompiler(),
		"M4.B2: the compiler reverse-registered itself into the shader library");

	const IShaderProgramRegistry* Registry = Compiler->GetProgramRegistry();
	Expect(Registry != nullptr,
		"M4.B2: GetProgramRegistry() is non-null (the cook enumerates exactly this object)");
	if (Registry == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	// M1/M3 registered 5 programs (Render x1, VoxelSDF x2, Material.Fallback x2); M4-3 adds the twelve
	// WorldFX ones, so 17 is the floor this milestone promises and the assertion says so.
	Expect(Registry->GetRegisteredCount() >= 17u,
		"M4.B3: the engine catalog holds at least 17 programs (M1 + M3 + the twelve WorldFX ones)");
	std::printf("[M4]   registered programs=%zu\n", Registry->GetRegisteredCount());
	std::fflush(stdout);

	std::vector<FProgramView> Programs = CollectPrograms(*Registry);
	Expect(Programs.size() == Registry->GetRegisteredCount(),
		"M4.B3: ForEachProgram visits exactly GetRegisteredCount() entries (no duplicate, no skip)");

	// The twelve WorldFX programs, by their exact catalog ids.
	struct FExpectedProgram
	{
		const char*       Id;
		EShaderStageType  Stage;
	};
	static constexpr std::array<FExpectedProgram, 12> KExpectedWorldFx{ {
		{ "Water.Vertex", EShaderStageType::Vertex },
		{ "Water.QuadTreeVertex", EShaderStageType::Vertex },
		{ "Water.Fragment", EShaderStageType::Fragment },
		{ "Foliage.Generate", EShaderStageType::Compute },
		{ "Foliage.Interaction", EShaderStageType::Compute },
		{ "Foliage.BladeVertex", EShaderStageType::Vertex },
		{ "Foliage.BladePixel", EShaderStageType::Fragment },
		{ "Terrain.Vertex", EShaderStageType::Vertex },
		{ "Terrain.Fragment", EShaderStageType::Fragment },
		{ "Terrain.ShadowFragment", EShaderStageType::Fragment },
		{ "Terrain.RvtFragment", EShaderStageType::Fragment },
		{ "Terrain.Bake", EShaderStageType::Compute },
	} };
	for (const FExpectedProgram& Expected : KExpectedWorldFx)
	{
		const FRegisteredShaderProgram* const Entry =
			Registry->Find(FProgramId::FromName(Expected.Id), Expected.Stage);
		if (Entry == nullptr)
		{
			std::printf("[M4]   MISSING catalog program: %s (%s)\n", Expected.Id,
				Maho::ToString(Expected.Stage));
		}
		Expect(Entry != nullptr,
			"M4.B4: every WorldFX program of M4-3 is registered under its exact id and stage");
	}

	// `Water.Fragment` is ONE program with FOUR optics variants and `Foliage.BladeVertex` ONE with TWO.
	{
		const std::size_t WaterVariants = Registry->Find(FProgramId::FromName("Water.Fragment"),
			EShaderStageType::Fragment) != nullptr
			? CollectProgramVariantDefines(
				*Registry->Find(FProgramId::FromName("Water.Fragment"), EShaderStageType::Fragment),
				EShaderPlatformType::Vulkan11).size()
			: 0u;
		Expect(WaterVariants == 4u,
			"M4.B5: Water.Fragment enumerates exactly FOUR (ShoreSdf, SkyCube) variants from its own domain");

		const std::size_t FoliageVariants = Registry->Find(FProgramId::FromName("Foliage.BladeVertex"),
			EShaderStageType::Vertex) != nullptr
			? CollectProgramVariantDefines(
				*Registry->Find(FProgramId::FromName("Foliage.BladeVertex"), EShaderStageType::Vertex),
				EShaderPlatformType::Vulkan11).size()
			: 0u;
		Expect(FoliageVariants == 2u,
			"M4.B5: Foliage.BladeVertex enumerates exactly TWO (GroundColor) variants");

		std::size_t TotalVariants = 0;
		for (const FProgramView& Program : Programs)
		{
			TotalVariants += CollectProgramVariantDefines(Program, EShaderPlatformType::Vulkan11).size();
		}
		Expect(TotalVariants >= 21u,
			"M4.B5: the catalog reports at least 21 variants (17 programs, four of them +Ground / +optics)");
		std::printf("[M4]   variants=%zu (Water.Fragment=%zu, Foliage.BladeVertex=%zu)\n", TotalVariants,
			WaterVariants, FoliageVariants);
		std::fflush(stdout);
	}

	// ── B5: bake the WHOLE catalog twice; the two images must be byte-identical ──────────────────
	const FBakeResult FirstBake = BakeCatalog(*Library, *Registry, *Compiler, EShaderPlatformType::Vulkan11);
	if (!FirstBake.bOk)
	{
		std::printf("[M4] bake failed: %s\n", FirstBake.Error.c_str());
	}
	Expect(FirstBake.bOk, "M4.B6: every registered engine program compiled into ONE MHSL image");
	Expect(FirstBake.Units.size() >= 21u,
		"M4.B6: the image holds one unit per program variant (Water / Foliage variants included)");
	Expect(FirstBake.Bytes.size() > Maho::KShaderLibraryHeaderBytes
			&& Maho::ShaderLibraryDetail::ReadU32(
				std::span<const std::byte>(FirstBake.Bytes.data(), FirstBake.Bytes.size()), 0u)
				== Maho::KShaderLibraryMagic,
		"M4.B6: the image starts with the 'MHSL' magic and is larger than its 64-byte header");
	if (!FirstBake.bOk)
	{
		Modules.UninstallAll();
		return;
	}
	std::printf("[M4]   baked %zu unit(s) -> %zu byte(s), sha256=%s\n", FirstBake.Units.size(),
		FirstBake.Bytes.size(), FirstBake.BytesSha256.c_str());
	std::fflush(stdout);

	const FBakeResult SecondBake = BakeCatalog(*Library, *Registry, *Compiler, EShaderPlatformType::Vulkan11);
	Expect(SecondBake.bOk && SecondBake.Bytes.size() == FirstBake.Bytes.size(),
		"M4.B7: the second bake produced an image of the same size");
	Expect(SecondBake.BytesSha256 == FirstBake.BytesSha256,
		"M4.B7: HARD: two cooks of the same sources are BYTE-IDENTICAL (no timestamp, no path, no unordered "
		"iteration, no thread-order dependence)");

	// Every unit is a real SPIR-V module (the `0x07230203` magic), not an empty blob.
	{
		bool bAllRealSpirv = true;
		for (const FBakedUnit& Unit : FirstBake.Units)
		{
			if (Unit.Words.size() < 5u || Unit.Words.front() != 0x07230203u)
			{
				bAllRealSpirv = false;
				break;
			}
		}
		Expect(bAllRealSpirv,
			"M4.B8: every baked unit is a real SPIR-V module (magic 0x07230203), not a placeholder");
	}

	// ── C1: uninstall the compiler -- the process now owns ZERO compiler ────────────────────────
	//
	// `Programs` (and `Registry` / `Compiler` with it) point INTO the compiler module, so the enumeration
	// is dropped BEFORE the uninstall: a later edit that reached through one of those pointers would
	// otherwise read freed memory instead of failing an assertion.
	Programs.clear();
	Expect(Modules.Uninstall("ShaderProgramCompiler") && !Modules.IsInstalled("ShaderProgramCompiler"),
		"M4.C1: ShaderProgramCompiler.dll was uninstalled");
	Expect(Maho::GetShaderProgramCompiler() == nullptr,
		"M4.C1: its service is gone (no compiler type is reachable from this process any more)");
	Expect(!Library->HasFallbackCompiler(),
		"M4.C1: its Shutdown() unregistered the fallback (no dangling callback)");

	// ── C2: the revision is a HARD gate on load ─────────────────────────────────────────────────
	{
		std::string LoadError;
		Expect(!Library->LoadLibraryFromBytes(std::span<const std::byte>(FirstBake.Bytes.data(),
					FirstBake.Bytes.size()), Maho::KShaderRevision ^ 1ull, &LoadError),
			"M4.C2: a library stamped with another revision is REFUSED (`KShaderRevision ^ 1`)");
		Expect(!LoadError.empty(),
			"M4.C2: the refusal names its reason (the reader's precise error, not silence)");
		Expect(!Library->IsLibraryLoaded(),
			"M4.C2: a refused load leaves the process with NO library (it cannot half-install one)");
	}

	// ── C3: the same bytes load, and every unit resolves + acquires EXACTLY ─────────────────────
	{
		std::string LoadError;
		Expect(Library->LoadLibraryFromBytes(
				std::span<const std::byte>(FirstBake.Bytes.data(), FirstBake.Bytes.size()),
				Maho::KShaderRevision, &LoadError),
			"M4.C3: the image loads in a process that has NO compiler at all");
		Expect(LoadError.empty(), "M4.C3: a successful load reports no error");
		Expect(Library->IsLibraryLoaded(), "M4.C3: IsLibraryLoaded() reports the installed library");
	}

	std::size_t ResolveMisses = 0;
	std::size_t AcquireMisses = 0;
	std::size_t ByteMismatches = 0;
	for (const FBakedUnit& Unit : FirstBake.Units)
	{
		FProgramKey Resolved{};
		if (!Library->Resolve(Unit.Id, Unit.Stage, Unit.Defines, Unit.Platform, Resolved)
			|| Resolved != Unit.Key)
		{
			++ResolveMisses;
			std::printf("[M4]   Resolve miss: %s (%s)\n", Unit.Name.c_str(),
				Maho::ToString(Unit.Stage));
			continue;
		}

		std::span<const std::uint32_t> Words;
		if (!Library->Acquire(Resolved, Unit.Platform, Words) || Words.empty())
		{
			++AcquireMisses;
			std::printf("[M4]   Acquire miss: %s key=%s\n", Unit.Name.c_str(), Unit.Key.ToHexString().c_str());
			continue;
		}
		if (!WordsEqual(Words, std::span<const std::uint32_t>(Unit.Words.data(), Unit.Words.size())))
		{
			++ByteMismatches;
			std::printf("[M4]   byte mismatch: %s key=%s\n", Unit.Name.c_str(), Unit.Key.ToHexString().c_str());
		}
	}
	Expect(ResolveMisses == 0u,
		"M4.C4: every baked program variant Resolves to EXACTLY the key the compile produced");
	Expect(AcquireMisses == 0u, "M4.C4: every resolved key Acquires its blob from the library");
	Expect(ByteMismatches == 0u,
		"M4.C4: HARD: the SPIR-V the library hands out is BYTE-IDENTICAL to what the compiler produced (a "
		"shipped build runs the dev build's modules, so no PSO key can drift)");

	// `AcquireProgram` -- the ONE entry a Runtime system calls -- answers from the library with no compiler.
	{
		std::size_t ProgramMisses = 0;
		for (const FBakedUnit& Unit : FirstBake.Units)
		{
			std::vector<std::uint32_t> Words;
			FProgramKey                Key{};
			std::string                Diagnostic;
			if (!Library->AcquireProgram(Unit.Id, Unit.Stage, Unit.Defines, Unit.Platform, Words, Key,
					&Diagnostic)
				|| Key != Unit.Key
				|| !WordsEqual(std::span<const std::uint32_t>(Words.data(), Words.size()),
					std::span<const std::uint32_t>(Unit.Words.data(), Unit.Words.size())))
			{
				++ProgramMisses;
				std::printf("[M4]   AcquireProgram miss: %s (%s)\n", Unit.Name.c_str(),
					Diagnostic.c_str());
			}
		}
		Expect(ProgramMisses == 0u,
			"M4.C5: AcquireProgram answers every baked program from the library ALONE (compiler-free ship "
			"path)");
	}

	// ── C6: one catalog row dropped == that unit is a MISS, not a hole ─────────────────────────
	//
	// Guarded, not merely asserted: `Expect` records a failure and CONTINUES, so the index arithmetic below
	// must not run on an (impossible, but reported) empty unit list.
	if (FirstBake.Units.size() >= 2u)
	{
		const std::size_t OmitIndex = FirstBake.Units.size() - 1u;
		const FBakedUnit  Omitted   = FirstBake.Units[OmitIndex];

		std::vector<std::byte> ReducedBytes;
		std::string            RewriteError;
		Expect(RewriteUnits(FirstBake, OmitIndex, ReducedBytes, RewriteError),
			"M4.C6: a library with ONE catalog row omitted was re-serialized from the baked words");
		if (!RewriteError.empty())
		{
			std::printf("[M4]   rewrite error: %s\n", RewriteError.c_str());
		}

		const bool bReduced = Library->LoadLibraryFromBytes(
			std::span<const std::byte>(ReducedBytes.data(), ReducedBytes.size()), Maho::KShaderRevision);
		Expect(bReduced, "M4.C6: the reduced library loads (it is a legal MHSL image)");
		if (bReduced)
		{
			FProgramKey       MissingKey{};
			const std::size_t Before = Library->GetStats().ResolveMisses;
			Expect(!Library->Resolve(Omitted.Id, Omitted.Stage, Omitted.Defines, Omitted.Platform,
					MissingKey),
				"M4.C6: the omitted program variant RESOLVES TO A MISS (no key was invented for it)");
			Expect(Library->GetStats().ResolveMisses == Before + 1u,
				"M4.C6: the miss was counted (ResolveMisses + 1), so a ship audit can see it");

			// The other units are still there: dropping one row must not have invalidated the table.
			const FBakedUnit& Control = FirstBake.Units.front();
			FProgramKey       ControlKey{};
			std::span<const std::uint32_t> ControlWords;
			Expect(Library->Resolve(Control.Id, Control.Stage, Control.Defines, Control.Platform,
					ControlKey)
					&& ControlKey == Control.Key
					&& Library->Acquire(ControlKey, Control.Platform, ControlWords) && !ControlWords.empty(),
				"M4.C6: the remaining catalog rows still resolve and acquire (one dropped row is a miss, not a "
				"corrupt table)");
		}
	}
	else
	{
		Expect(false, "M4.C6: the bake produced at least two units, so one can be dropped");
	}
	Library->UnloadLibrary();
	Expect(!Library->IsLibraryLoaded(), "M4.C6: UnloadLibrary drops the image");

	// ── D: zero residue ────────────────────────────────────────────────────────────────────────
	Modules.UninstallAll();
	Expect(Maho::GetShaderProgramLibrary() == nullptr,
		"M4.D1: ShaderProgram.dll uninstalled cleanly (0 leaked services)");
	Expect(Maho::GetShaderProgramCompiler() == nullptr,
		"M4.D1: no compiler survived the teardown");

	std::printf("[M4] catalog + cook loop done\n");
	std::fflush(stdout);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunM4M5CookAndShipTests()
{
	std::printf("[M4] F3-F7 M4: KShaderRevision / the 17-program engine ShaderCatalog / offline MHSL cook / "
		"compiler-free load\n");
	std::fflush(stdout);

	RunShaderRevisionTests();
	RunCatalogAndCookLoopTests();

	std::printf("[M4] M4 done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxM4M5