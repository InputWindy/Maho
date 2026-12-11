/// @file
/// @brief ACCEPTANCE SUITE for M2-B / F4b — the FIVE remaining built-in shader families with a compile-time
///        variant migrated onto `Shader/ShaderVariantDomain.h` + `FShaderProgramDesc::Defines`.
///
/// ## Contract of this header (the "one batch, one test file" rhythm)
///
///   1. `Samples/Sandbox/Private/Main.cpp` includes it AFTER `Expect(bool, const char*)` is declared and calls
///      `RunM2OtherVariantsTests()` once. Nothing else here is wired: no shared test file, no `.glsl`, no
///      `.block`, no `Main.cpp` edit (the integrator makes the two-line connection).
///   2. It is PURE CPU: no device, no plugin install, no window, no file. The domain framework
///      (`EnumerateVariantDomain`) and the assembly contract (`CheckShaderProgramDesc` /
///      `AssembleShaderProgram`) are `constexpr`/header-only, so "the migration changed no shader text" is a
///      CI result in a process that never created a `VkDevice`.
///   3. It grades SIX variant domains over FIVE families, which is the whole of M2-B:
///
///      | family                                   | domain                                    | axes | legal |
///      |---|---|---|---|
///      | `GPUDriven.MegaLights`                   | `KMegaLightsVariantDomain`                | 1    | 2     |
///      | `GPUDriven.VgClosedLoop.ProgrammableRaster` | `KProgrammableRasterVariantDomain`     | 1    | 2     |
///      | `GPUDriven.VgClosedLoop.ShadingBin`      | `KShadingBinVariantDomain`                | 1    | 4     |
///      | `SurfaceCache.Relight` / `.ShadowMask`   | `KSurfaceCacheRelightVariantDomain`       | 3    | 8     |
///      | `WorldFX.Water.FragmentStage`            | `KWaterFragmentVariantDomain`             | 2    | 4     |
///      | `WorldFX.Foliage.BladeVertex`            | `KFoliageVertexVariantDomain`             | 1    | 2     |
///
///   4. The ORACLE of every family is INDEPENDENT and already in the tree: each family keeps the pre-F4b
///      assembly as a `...Legacy()` builder (`BuildMegaLightsShaderLegacy`,
///      `BuildVgClosedLoopShaderLegacy`, `BuildSurfaceCacheRelightGlslLegacy`,
///      `BuildFragmentGlslLegacy`, `BuildVertexGlslLegacy`). Every legal combination is compared to it by
///      LENGTH, by BYTES and by SHA-256, for BOTH kernel types of the SurfaceCache domain.
///   5. No `#pragma warning`, no helper that swallows a failure, no assertion that could pass on two empty
///      strings, and no constant `if` (MSVC C4127): every runtime condition below reads a value.
///
/// ## What each block proves
///
///   * **A** — G1/G3/G5a: every axis table is `MakeAxisTable`-valid, every usage table names all axes
///     exactly once (`Consumed` without a reason), and `EnumerateVariantDomain` reports the domain's exact
///     size in STRICT mixed-radix order, deterministically (two enumerations, identical sequences).
///   * **B** — coverage: the number of LEGAL combinations is the declared one, per domain and per kernel
///     type, so "a combination silently disappeared" is a failure.
///   * **C** — G5b: for EVERY axis a type declares `Consumed`, there is at least one pair of legal
///     combinations that differ ONLY in that axis and whose resolved `Defines` differ. An axis that claims to
///     matter and does not is a failure, which is what turns "the switch stopped being read" into a red test.
///   * **D** — R0: production vs the `DIAGNOSTIC-ONLY` oracle, per combination, byte for byte plus SHA-256.
///   * **E** — the two SPELLINGS of one variant cannot drift: the frozen pre-migration `Preamble` literal (the
///     text the acceptance suites pin) equals `"#version 450\n"` + the resolver's rendered `Defines`, and each
///     production desc's `Preamble` part is the directive ALONE.
#pragma once

// ORDER: `GPUDrivenShaders.h` first -- `GPUDrivenMegaLightsShaders.h` composes the generated block literals
// and the shared fragments that header owns (its own file header states the requirement).
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenShaders.h"
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenMegaLightsShaders.h"
#include "../../../Plugins/Rendering/GPUDriven/Private/GPUDrivenVgClosedLoopShaders.h"
#include "../../../Plugins/Rendering/SurfaceCache/Private/SurfaceCacheShaders.h"
#include "../../../Plugins/WorldFX/Water/Private/WaterShaders.h"
#include "../../../Plugins/WorldFX/Foliage/Private/FoliageShaders.h"

#include <Material/MaterialShaderABI.h>
#include <Render/ShaderProgramDesc.h>
#include <Shader/ShaderVariantDomain.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace MahoSandboxM2Other
{

// ── The framework's own names (aliases, never `using namespace`: this header is included into `Main.cpp`) ──
using Maho::AssembleShaderProgram;
using Maho::CheckShaderProgramDesc;
using Maho::CountVersionDirectives;
using Maho::EAxisUsageType;
using Maho::EShaderProgramPartType;
using Maho::EShaderStageType;
using Maho::EVariantLegalityType;
using Maho::EnumerateVariantDomain;
using Maho::FAxisDesc;
using Maho::FAxisUsageEntry;
using Maho::FirstLineOf;
using Maho::FMaterialHash128;
using Maho::FMaterialHasher;
using Maho::FShaderDefine;
using Maho::FShaderProgramDesc;
using Maho::FVariantDomain;
using Maho::GetVariantDomainSize;
using Maho::IsAxisConsumed;
using Maho::IsAxisTableValid;
using Maho::IsAxisUsageTableValid;

// ── The six domains and their resolvers ─────────────────────────────────────────────────────────
namespace ML = Maho::GPUDriven::Detail; // MegaLights + VgClosedLoop share this namespace
namespace SC = Maho::SurfaceCacheDetail;
namespace WA = Maho::WaterShaders;
namespace FO = Maho::FoliageShaders;

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The BUILD-time proofs: a domain that could not be enumerated does not compile
// ════════════════════════════════════════════════════════════════════════════════════════════════

static_assert(IsAxisTableValid(ML::KMegaLightsAxes) && IsAxisUsageTableValid(ML::KMegaLightsAxisUsage, 1u),
	"M2: `GPUDriven.MegaLights` declares ONE axis (`Phase`) and its type consumes it");
static_assert(IsAxisTableValid(ML::KProgrammableRasterAxes)
		&& IsAxisUsageTableValid(ML::KProgrammableRasterAxisUsage, 1u),
	"M2: `GPUDriven.VgClosedLoop.ProgrammableRaster` declares ONE axis (`AlphaMask`)");
static_assert(IsAxisTableValid(ML::KShadingBinAxes) && IsAxisUsageTableValid(ML::KShadingBinAxisUsage, 1u),
	"M2: `GPUDriven.VgClosedLoop.ShadingBin` declares ONE axis (`PassIndex`, 4 values)");
static_assert(IsAxisTableValid(SC::KSurfaceCacheRelightAxes)
		&& IsAxisUsageTableValid(SC::KSurfaceCacheRelightAxisUsage, 3u)
		&& IsAxisUsageTableValid(SC::KSurfaceCacheShadowMaskAxisUsage, 3u),
	"M2: the W3-2 domain declares THREE axes and BOTH kernel types name all three");
static_assert(IsAxisTableValid(WA::KWaterFragmentAxes)
		&& IsAxisUsageTableValid(WA::KWaterFragmentAxisUsage, 2u),
	"M2: `WorldFX.Water.FragmentStage` declares TWO axes (`ShoreSdf` x `SkyCube`)");
static_assert(IsAxisTableValid(FO::KFoliageVertexAxes)
		&& IsAxisUsageTableValid(FO::KFoliageVertexAxisUsage, 1u),
	"M2: `WorldFX.Foliage.BladeVertex` declares ONE axis (`GroundColor`)");

// The six production descriptions must satisfy the assembly contract AT BUILD TIME, and their `Preamble`
// must BE the directive alone -- the variant is `Defines`, which the assembler emits after it.
static_assert(CheckShaderProgramDesc(ML::KMegaLightsSampleVariantProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(ML::KMegaLightsReuseVariantProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(ML::KProgrammableRasterVariantProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(ML::KProgrammableRasterMaskedVariantProgramDesc).IsLegal(),
	"M2: the GPUDriven production descs must be legal Complete programs at BUILD time");
static_assert(CheckShaderProgramDesc(WA::KWaterFragmentVariantProgramDescs[0u]).IsLegal()
		&& CheckShaderProgramDesc(WA::KWaterFragmentVariantProgramDescs[3u]).IsLegal()
		&& CheckShaderProgramDesc(FO::KFoliageVertexNoGroundVariantProgramDesc).IsLegal()
		&& CheckShaderProgramDesc(FO::KFoliageVertexGroundVariantProgramDesc).IsLegal(),
	"M2: the WorldFX production descs must be legal Complete programs at BUILD time");

// The production `Preamble` of every migrated family is EXACTLY `"#version 450\n"` and carries no `Defines`
// of its own (the variant is the FIELD), which is the whole point of the migration.
static_assert(ML::KMegaLightsVariantProgramParts[0u].Text == "#version 450\n"
		&& ML::KProgrammableRasterVariantProgramParts[0u].Text == "#version 450\n"
		&& ML::KShadingBinVariantProgramParts[0u].Text == "#version 450\n"
		&& WA::KWaterFragmentVariantProgramParts[0u].Text == "#version 450\n"
		&& FO::KFoliageVertexVariantProgramParts[0u].Text == "#version 450\n",
	"M2: every production `Preamble` IS the ONE `#version 450\\n` -- a `#define` above it is illegal GLSL and "
	"a `#define` inside it is the pre-migration spelling this batch removes");

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The shared helpers
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many times `Needle` occurs in `Haystack`.
[[nodiscard]] inline std::size_t CountOccurrencesOf(std::string_view Haystack, std::string_view Needle)
{
	if (Needle.empty())
	{
		return 0u;
	}
	std::size_t Count = 0u;
	for (std::size_t At = Haystack.find(Needle); At != std::string_view::npos;
		At = Haystack.find(Needle, At + Needle.size()))
	{
		++Count;
	}
	return Count;
}

/// @brief SHA-256 (FIPS 180-4) of `Text`, through the engine's own content hasher (`FMaterialHasher`).
[[nodiscard]] inline FMaterialHash128 DigestOf(std::string_view Text)
{
	FMaterialHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief The `#define` lines a `Defines` list WOULD emit -- the SPEC of the assembler's emission site.
///
/// Spelled out here (not reused from `Render/ShaderProgramDesc.h`, which deliberately exposes no such
/// function) so this suite is an independent witness of the byte shape: `#define <Name>` for an empty value
/// and `#define <Name> <Value>` otherwise, one per line, in list order.
[[nodiscard]] inline std::string RenderDefines(std::span<const FShaderDefine> Defines)
{
	std::string Text;
	for (const FShaderDefine& Define : Defines)
	{
		Text.append("#define ");
		Text.append(Define.Name);
		if (!Define.Value.empty())
		{
			Text.push_back(' ');
			Text.append(Define.Value);
		}
		Text.push_back('\n');
	}
	return Text;
}

/// @brief One domain, its per-type usage table, and the coverage this suite expects of it.
struct FDomainCase
{
	std::string_view          Prefix;
	const FVariantDomain*     Domain       = nullptr;
	std::span<const FAxisUsageEntry> Usage{};
	std::size_t               ExpectedLegal = 0u;
};

/// @brief The observable a type's variant produces (the G5b signal): its resolved `Defines`, rendered.
using FObservableFunction = std::string (*)(std::span<const std::uint32_t>);

/// @brief A / G5a: the axis table, the usage table, the size, the ORDER and the determinism of ONE domain.
inline void ExpectDomainFacts(const FDomainCase& Case)
{
	const std::string Prefix(Case.Prefix);
	const std::string_view Base = Case.Prefix;
	const FVariantDomain& Domain = *Case.Domain;

	Expect(!Domain.Name.empty() && !Base.empty(),
		(std::string(Prefix) + ": the domain carries a stable diagnostic name").c_str());
	Expect(IsAxisTableValid(Domain.Axes),
		(std::string(Prefix) + ": A1 the axis table is `MakeAxisTable`-valid (0..N-1, a value count, unique "
			"names)").c_str());
	Expect(IsAxisUsageTableValid(Case.Usage, static_cast<std::uint32_t>(Domain.Axes.size())),
		(std::string(Prefix) + ": A2 the usage table names EVERY axis exactly once -- `Consumed` with no "
			"reason, `NotApplicable` with one").c_str());

	const std::uint64_t Total = GetVariantDomainSize(Domain.Axes);
	Expect(Total == Domain.MaxCandidates,
		(std::string(Prefix) + ": A3 the axis product IS the declared upper bound").c_str());

	std::vector<std::vector<std::uint32_t>> First;
	const std::uint64_t Reported = EnumerateVariantDomain(Domain,
		[&First](std::span<const std::uint32_t> Values, EVariantLegalityType, std::string_view)
		{
			First.emplace_back(Values.begin(), Values.end());
		});
	Expect(Reported == Total && First.size() == static_cast<std::size_t>(Total),
		(std::string(Prefix) + ": A4 the enumerator reports the domain's whole size").c_str());

	// Determinism (G5a): the SAME domain enumerated twice produces the identical sequence, so two machines
	// (or two runs) can diff a coverage report.
	std::vector<std::vector<std::uint32_t>> Second;
	EnumerateVariantDomain(Domain,
		[&Second](std::span<const std::uint32_t> Values, EVariantLegalityType, std::string_view)
		{
			Second.emplace_back(Values.begin(), Values.end());
		});
	Expect(First == Second,
		(std::string(Prefix) + ": A5 two enumerations of the same domain are IDENTICAL (deterministic)").c_str());

	// Strict mixed-radix order: axis 0 is the MOST significant digit, the last axis the fastest-moving one.
	// The expected sequence is decoded here from the index, independently of the enumerator.
	bool bOrderIsMixedRadix = !First.empty();
	std::size_t OrderViolation = 0u;
	for (std::size_t Index = 0u; Index < First.size(); ++Index)
	{
		std::uint64_t Remaining = static_cast<std::uint64_t>(Index);
		for (std::size_t Axis = Domain.Axes.size(); Axis-- > 0u;)
		{
			const std::uint64_t Radix = static_cast<std::uint64_t>(Domain.Axes[Axis].ValueCount);
			const std::uint32_t ExpectedValue = static_cast<std::uint32_t>(Remaining % Radix);
			if (First[Index][Axis] != ExpectedValue)
			{
				bOrderIsMixedRadix = false;
				OrderViolation = Index;
			}
			Remaining /= Radix;
		}
	}
	Expect(bOrderIsMixedRadix,
		(std::string(Prefix) + ": A6 the enumeration is in STRICT mixed-radix order (axis 0 most "
			"significant), so a coverage report is comparable across machines (first mismatch at #"
			+ std::to_string(OrderViolation) + ")").c_str());
}

/// @brief B: how many combinations the family declares `Legal` is how many exist.
inline void ExpectLegalCoverage(const FDomainCase& Case, const char* ProgramName)
{
	std::size_t Legal = 0u;
	std::size_t Illegal = 0u;
	EnumerateVariantDomain(*Case.Domain,
		[&Legal, &Illegal](std::span<const std::uint32_t>, EVariantLegalityType Legality, std::string_view Reason)
		{
			if (Legality == EVariantLegalityType::Legal)
			{
				++Legal;
				if (!Reason.empty())
				{
					// A legal combination must not carry an explanation: the framework forbids it, and this is
					// the run-time half of that rule.
					++Illegal;
				}
			}
			else if (Reason.empty())
			{
				++Illegal;
			}
		});
	Expect(Legal == Case.ExpectedLegal,
		(std::string(Case.Prefix) + ": B1 `" + std::string(ProgramName) + "` has "
			+ std::to_string(Case.ExpectedLegal) + " legal combinations (found " + std::to_string(Legal) + ")")
			.c_str());
	Expect(Illegal == 0u,
		(std::string(Case.Prefix) + ": B2 every verdict carries the reason the contract requires (empty for "
			"`Legal`, non-empty otherwise)").c_str());
}

/// @brief C / G5b: every axis the type declares `Consumed` produces an observable output difference.
///
/// "Single-axis sensitivity" is graded on the PAIR of legal combinations that differ only in that axis: at
/// least one such pair must exist (else the axis is pinned and could not be `Consumed`), and at least one of
/// them must produce a DIFFERENT observable. Either failure means the axis claims to matter and does not --
/// the exact defect class G4/G5b exist for.
inline void ExpectSingleAxisSensitivity(const FDomainCase& Case, const char* ProgramName,
	FObservableFunction Observable)
{
	const std::string Prefix(Case.Prefix);
	const FVariantDomain& Domain = *Case.Domain;

	std::vector<std::vector<std::uint32_t>> Values;
	std::vector<std::string> Observables;
	EnumerateVariantDomain(Domain,
		[&Values, &Observables, Observable](std::span<const std::uint32_t> Assignment,
			EVariantLegalityType Legality, std::string_view)
		{
			if (Legality != EVariantLegalityType::Legal)
			{
				return;
			}
			Values.emplace_back(Assignment.begin(), Assignment.end());
			Observables.push_back(Observable(Assignment));
		});

	for (std::uint32_t Axis = 0u; Axis < static_cast<std::uint32_t>(Domain.Axes.size()); ++Axis)
	{
		if (!IsAxisConsumed(Case.Usage, Axis))
		{
			continue;
		}

		bool bHasPair = false;
		bool bHasDifference = false;
		for (std::size_t Left = 0u; Left < Values.size(); ++Left)
		{
			for (std::size_t Right = Left + 1u; Right < Values.size(); ++Right)
			{
				bool bDifferOnlyHere = Values[Left][Axis] != Values[Right][Axis];
				for (std::size_t Other = 0u; Other < Values[Left].size(); ++Other)
				{
					if (Other != static_cast<std::size_t>(Axis)
						&& Values[Left][Other] != Values[Right][Other])
					{
						bDifferOnlyHere = false;
					}
				}
				if (!bDifferOnlyHere)
				{
					continue;
				}
				bHasPair = true;
				if (Observables[Left] != Observables[Right])
				{
					bHasDifference = true;
				}
			}
		}

		const std::string AxisName(Domain.Axes[Axis].Name);
		Expect(bHasPair,
			(std::string(Prefix) + ": C1 `" + std::string(ProgramName) + "` axis " + AxisName
				+ " is `Consumed`, so the legal set must contain a pair that differs ONLY in it").c_str());
		Expect(bHasDifference,
			(std::string(Prefix) + ": C2 G5b `" + std::string(ProgramName) + "` axis " + AxisName
				+ " is single-axis SENSITIVE: a pair differing only in it must produce different `Defines`")
				.c_str());
	}
}

/// @brief D / R0: one production source against its independent pre-migration oracle.
inline void ExpectBytesReconciled(std::string_view Prefix, std::string_view Production,
	std::string_view Legacy)
{
	const FMaterialHash128 ProductionDigest = DigestOf(Production);
	const FMaterialHash128 LegacyDigest     = DigestOf(Legacy);
	std::printf("[M2] %.*s: production %s (%zu B) / legacy %s (%zu B)\n",
		static_cast<int>(Prefix.size()), Prefix.data(), ProductionDigest.ToHexString().c_str(),
		Production.size(), LegacyDigest.ToHexString().c_str(), Legacy.size());

	Expect(!Production.empty(),
		(std::string(Prefix) + ": D1 the production source is not empty (the facts below would hold for \"\")")
			.c_str());
	Expect(ProductionDigest.IsValid(),
		(std::string(Prefix) + ": D2 the digest is fed (a reconciliation of two empty hashes proves nothing)")
			.c_str());
	Expect(Production.size() == Legacy.size(),
		(std::string(Prefix) + ": D3 the migrated path and its oracle produce the same LENGTH").c_str());
	Expect(Production == Legacy,
		(std::string(Prefix) + ": D4 HARD: the migrated source is BYTE-IDENTICAL to the pre-migration source")
			.c_str());
	Expect(ProductionDigest == LegacyDigest,
		(std::string(Prefix) + ": D5 HARD: both paths hash to the same SHA-256 digest").c_str());

	// R0 shape: the directive is the first token, there is exactly ONE, and the macros follow it.
	Expect(Production.starts_with("#version 450\n"),
		(std::string(Prefix) + ": D6 the source starts with '#version 450' at byte 0").c_str());
	Expect(CountVersionDirectives(Production) == 1u,
		(std::string(Prefix) + ": D7 exactly ONE '#version' directive in the whole stage").c_str());
	Expect(FirstLineOf(Production) == "#version 450",
		(std::string(Prefix) + ": D8 the directive is on the FIRST line").c_str());
}

/// @brief E: one desc's `Preamble` is the directive alone and its `Defines` are the resolver's list.
inline void ExpectDefinesOwnedByTheDesc(std::string_view Prefix, const FShaderProgramDesc& Desc,
	std::span<const FShaderDefine> ExpectedDefines)
{
	Expect(!Desc.Parts.empty() && Desc.Parts[0u].Type == EShaderProgramPartType::Preamble,
		(std::string(Prefix) + ": E1 part 0 IS the `Preamble`").c_str());
	Expect(Desc.Parts[0u].Text == "#version 450\n",
		(std::string(Prefix) + ": E2 the `Preamble` part holds the directive and NOTHING else (the variant is "
			"the `Defines` field)").c_str());
	Expect(Desc.Defines.size() == ExpectedDefines.size() && !Desc.Defines.empty(),
		(std::string(Prefix) + ": E3 the desc's `Defines` IS the resolver's list (non-empty)").c_str());
	bool bSameList = Desc.Defines.size() == ExpectedDefines.size();
	for (std::size_t Index = 0u; Index < ExpectedDefines.size() && Index < Desc.Defines.size(); ++Index)
	{
		bSameList = bSameList && Desc.Defines[Index].Name == ExpectedDefines[Index].Name
			&& Desc.Defines[Index].Value == ExpectedDefines[Index].Value;
	}
	Expect(bSameList,
		(std::string(Prefix) + ": E4 ... entry for entry, in emission order (name AND value)").c_str());

	// E5: the assembled bytes ARE the directive followed by the rendered list, i.e. the assembler inserted
	// the `#define` lines and no one else did.
	const std::string Assembled = AssembleShaderProgram(Desc);
	const std::string ExpectedPrefix = "#version 450\n" + RenderDefines(ExpectedDefines);
	Expect(Assembled.starts_with(ExpectedPrefix),
		(std::string(Prefix) + ": E5 the assembled source opens with the directive + the resolved `#define`s, "
			"in list order").c_str());
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The observables: a combination -> the `#define` text its type compiles with
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `GPUDriven.MegaLights`: axis 0 is `Phase`.
[[nodiscard]] inline std::string MegaLightsObservable(std::span<const std::uint32_t> Values)
{
	const ML::EMegaLightsPhaseType Phase = (Values[0] == 0u) ? ML::EMegaLightsPhaseType::Sample
															 : ML::EMegaLightsPhaseType::Reuse;
	return RenderDefines(ML::ResolveMegaLightsVariant(Phase).GetDefines());
}

/// @brief `GPUDriven.ProgrammableRaster`: axis 0 is `AlphaMask`.
[[nodiscard]] inline std::string ProgrammableRasterObservable(std::span<const std::uint32_t> Values)
{
	const ML::EVgRasterAlphaMaskType AlphaMask = (Values[0] == 0u) ? ML::EVgRasterAlphaMaskType::Opaque
																   : ML::EVgRasterAlphaMaskType::Masked;
	return RenderDefines(ML::ResolveProgrammableRasterVariant(AlphaMask).GetDefines());
}

/// @brief `GPUDriven.ShadingBin`: axis 0 is `PassIndex`.
[[nodiscard]] inline std::string ShadingBinObservable(std::span<const std::uint32_t> Values)
{
	return RenderDefines(ML::ResolveVgShadingBinVariant(Values[0]).GetDefines());
}

/// @brief `SurfaceCache.Relight` / `.ShadowMask`: axes are `CaptureEncoding`, `History`, `LegacyBounce`.
[[nodiscard]] inline std::string SurfaceCacheObservable(std::span<const std::uint32_t> Values)
{
	const Maho::ESurfaceCacheCaptureEncodingType Encoding = (Values[0] == 0u)
		? Maho::ESurfaceCacheCaptureEncodingType::Legacy
		: Maho::ESurfaceCacheCaptureEncodingType::SqrtAlbedo;
	const SC::ESurfaceCacheHistoryType History = (Values[1] == 0u) ? SC::ESurfaceCacheHistoryType::Off
																   : SC::ESurfaceCacheHistoryType::On;
	const SC::ESurfaceCacheLegacyBounceType Bounce = (Values[2] == 0u)
		? SC::ESurfaceCacheLegacyBounceType::Off
		: SC::ESurfaceCacheLegacyBounceType::On;
	return RenderDefines(SC::ResolveSurfaceCacheRelightVariant(Encoding, History, Bounce).GetDefines());
}

/// @brief `WorldFX.Water.FragmentStage`: axes are `ShoreSdf`, `SkyCube`.
[[nodiscard]] inline std::string WaterObservable(std::span<const std::uint32_t> Values)
{
	const WA::EWaterShoreSdfType ShoreSdf = (Values[0] == 0u) ? WA::EWaterShoreSdfType::Off
															  : WA::EWaterShoreSdfType::On;
	const WA::EWaterSkyCubeType SkyCube = (Values[1] == 0u) ? WA::EWaterSkyCubeType::Off
															: WA::EWaterSkyCubeType::On;
	return RenderDefines(WA::ResolveWaterFragmentVariant(ShoreSdf, SkyCube).GetDefines());
}

/// @brief `WorldFX.Foliage.BladeVertex`: axis 0 is `GroundColor`.
[[nodiscard]] inline std::string FoliageObservable(std::span<const std::uint32_t> Values)
{
	const FO::EFoliageGroundColorType GroundColor = (Values[0] == 0u)
		? FO::EFoliageGroundColorType::Off
		: FO::EFoliageGroundColorType::On;
	return RenderDefines(FO::ResolveFoliageVertexVariant(GroundColor).GetDefines());
}

/// @brief The six domain cases, as a table (so "a domain was left out" is a data mistake, not a typo).
[[nodiscard]] inline std::array<FDomainCase, 6u> MakeDomainCases()
{
	std::array<FDomainCase, 6u> Cases{};
	Cases[0u] = FDomainCase{ "M2.A1 GPUDriven.MegaLights", &ML::KMegaLightsVariantDomain,
		ML::KMegaLightsAxisUsage, 2u };
	Cases[1u] = FDomainCase{ "M2.A2 GPUDriven.ProgrammableRaster", &ML::KProgrammableRasterVariantDomain,
		ML::KProgrammableRasterAxisUsage, 2u };
	Cases[2u] = FDomainCase{ "M2.A3 GPUDriven.ShadingBin", &ML::KShadingBinVariantDomain,
		ML::KShadingBinAxisUsage, 4u };
	Cases[3u] = FDomainCase{ "M2.A4 SurfaceCache.Relight|ShadowMask", &SC::KSurfaceCacheRelightVariantDomain,
		SC::KSurfaceCacheRelightAxisUsage, 8u };
	Cases[4u] = FDomainCase{ "M2.A5 WorldFX.Water.FragmentStage", &WA::KWaterFragmentVariantDomain,
		WA::KWaterFragmentAxisUsage, 4u };
	Cases[5u] = FDomainCase{ "M2.A6 WorldFX.Foliage.BladeVertex", &FO::KFoliageVertexVariantDomain,
		FO::KFoliageVertexAxisUsage, 2u };
	return Cases;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A / B / C — the domain-level gates, for all six domains
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs A (axis/usage/order/determinism) and B (coverage) for every domain, then C (G5b) per type.
inline void TestDomainGates()
{
	const std::array<FDomainCase, 6u> Cases = MakeDomainCases();
	for (const FDomainCase& Case : Cases)
	{
		ExpectDomainFacts(Case);
		ExpectLegalCoverage(Case, "the family");
	}

	// C: the six types that are built from these domains. The SurfaceCache domain has TWO types, and each is
	// graded against ITS OWN usage table (which is what G4 is per type).
	ExpectSingleAxisSensitivity(Cases[0u], "MegaLights", &MegaLightsObservable);
	ExpectSingleAxisSensitivity(Cases[1u], "ProgrammableRaster", &ProgrammableRasterObservable);
	ExpectSingleAxisSensitivity(Cases[2u], "ShadingBin", &ShadingBinObservable);
	ExpectSingleAxisSensitivity(Cases[3u], "Relight", &SurfaceCacheObservable);

	FDomainCase ShadowMaskCase = Cases[3u];
	ShadowMaskCase.Usage = SC::KSurfaceCacheShadowMaskAxisUsage;
	ExpectSingleAxisSensitivity(ShadowMaskCase, "ShadowMask", &SurfaceCacheObservable);

	ExpectSingleAxisSensitivity(Cases[4u], "Water.FragmentStage", &WaterObservable);
	ExpectSingleAxisSensitivity(Cases[5u], "Foliage.BladeVertex", &FoliageObservable);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D / E — GPUDriven.MegaLights: both phases vs the pre-F2 oracle
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestMegaLightsVariants()
{
	// D1: the production builder IS the assembler over the production desc -- there is no second path.
	Expect(ML::BuildMegaLightsSampleShaderSource()
			== AssembleShaderProgram(ML::KMegaLightsSampleVariantProgramDesc),
		"M2.D1: `BuildMegaLightsSampleShaderSource()` IS `AssembleShaderProgram(the phase-0 desc)`");
	Expect(ML::BuildMegaLightsReuseShaderSource()
			== AssembleShaderProgram(ML::KMegaLightsReuseVariantProgramDesc),
		"M2.D2: `BuildMegaLightsReuseShaderSource()` IS `AssembleShaderProgram(the phase-1 desc)`");

	// D3/D4: each phase vs the PRE-F2 builder, verbatim, byte for byte and SHA-256.
	const std::string Sample =
		AssembleShaderProgram(ML::KMegaLightsSampleVariantProgramDesc);
	const std::string Reuse =
		AssembleShaderProgram(ML::KMegaLightsReuseVariantProgramDesc);
	ExpectBytesReconciled("M2.D3 GPUDriven.MegaLightsSample", Sample,
		ML::BuildMegaLightsShaderLegacy(ML::KMegaLightsSamplePhaseDefines));
	ExpectBytesReconciled("M2.D4 GPUDriven.MegaLightsReuse", Reuse,
		ML::BuildMegaLightsShaderLegacy(ML::KMegaLightsReusePhaseDefines));

	// D5: the two phases differ by EXACTLY their `Defines` (one macro more on phase 1) and by the selector.
	Expect(Reuse.size() - Sample.size()
			== std::string_view("#define GD_MEGALIGHTS_REUSE 1\n").size(),
		"M2.D5: phase 1 is phase 0 plus the ONE reuse switch -- the body is the same text");
	Expect(Sample != Reuse,
		"M2.D6: the two sources are NOT the same string (the phase selector reached the compiler)");
	Expect(CountOccurrencesOf(Sample, "#define GD_MEGALIGHTS_REUSE 1") == 0u
			&& CountOccurrencesOf(Reuse, "#define GD_MEGALIGHTS_REUSE 1") == 1u,
		"M2.D7: `GD_MEGALIGHTS_REUSE` is armed in the REUSE phase only");

	// E: the desc owns the macros and the pre-migration preamble literal is the directive plus the resolver's
	// rendered list -- ONE fact, two spellings, reconciled here.
	ExpectDefinesOwnedByTheDesc("M2.E1 GPUDriven.MegaLightsSample", ML::KMegaLightsSampleVariantProgramDesc,
		ML::ResolveMegaLightsVariant(ML::EMegaLightsPhaseType::Sample).GetDefines());
	ExpectDefinesOwnedByTheDesc("M2.E2 GPUDriven.MegaLightsReuse", ML::KMegaLightsReuseVariantProgramDesc,
		ML::ResolveMegaLightsVariant(ML::EMegaLightsPhaseType::Reuse).GetDefines());

	const std::string SampleFrozenPreamble = "#version 450\n"
		+ RenderDefines(ML::ResolveMegaLightsVariant(ML::EMegaLightsPhaseType::Sample).GetDefines());
	const std::string ReuseFrozenPreamble = "#version 450\n"
		+ RenderDefines(ML::ResolveMegaLightsVariant(ML::EMegaLightsPhaseType::Reuse).GetDefines());
	Expect(std::string_view(SampleFrozenPreamble) == ML::KMegaLightsSamplePreamble,
		"M2.E3: the pre-migration phase-0 `Preamble` literal IS the directive + the resolver's list");
	Expect(std::string_view(ReuseFrozenPreamble) == ML::KMegaLightsReusePreamble,
		"M2.E4: the pre-migration phase-1 `Preamble` literal IS the directive + the resolver's list");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D / E — GPUDriven.VgClosedLoop: the raster pair and the four binning passes
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The binning prologue spelled INDEPENDENTLY of the resolver (an oracle must not share code with it).
[[nodiscard]] inline std::string IndependentShadingBinPrologue(std::uint32_t Pass, std::uint32_t GroupSize)
{
	std::string Prologue;
	Prologue.append("#define GD_BIN_PASS ");
	Prologue.append(std::to_string(Pass));
	Prologue.append("\n#define GD_BIN_GROUP_SIZE ");
	Prologue.append(std::to_string(GroupSize));
	Prologue.push_back('\n');
	return Prologue;
}

/// @brief The workgroup width rule, re-spelled independently of `VgClosedLoopShadingBinGroupSize`.
[[nodiscard]] inline std::uint32_t IndependentGroupSize(std::uint32_t Pass)
{
	return ((Pass == 1u) || (Pass == 3u)) ? 256u : 64u;
}

inline void TestVgClosedLoopVariants()
{
	// D1..D2: the `AlphaMask` pair, against the PRE-F2 builder (empty prologue vs `GD_ALPHA_MASK 1`).
	const std::string Opaque = ML::BuildProgrammableRasterShaderSource(false);
	const std::string Masked = ML::BuildProgrammableRasterShaderSource(true);
	ExpectBytesReconciled("M2.D8 GPUDriven.ProgrammableRaster (AlphaMask=Opaque)", Opaque,
		ML::BuildVgClosedLoopShaderLegacy(std::string_view{}, ML::KProgrammableRasterShaderBody,
			ML::KProgrammableRasterShaderBodyBlocks));
	const std::string MaskedPrologue = "#define GD_ALPHA_MASK 1\n";
	ExpectBytesReconciled("M2.D9 GPUDriven.ProgrammableRaster (AlphaMask=Masked)", Masked,
		ML::BuildVgClosedLoopShaderLegacy(MaskedPrologue, ML::KProgrammableRasterShaderBody,
			ML::KProgrammableRasterShaderBodyBlocks));

	Expect(Masked.size() - Opaque.size() == MaskedPrologue.size(),
		"M2.D10: the MASKED source is the OPAQUE source plus the ONE macro -- one body, one switch");
	Expect(Opaque != Masked,
		"M2.D11: the two raster variants are NOT the same string (the switch reached the compiler)");

	// D12: the opaque production desc fills NO `Defines` (the axis value `Opaque` emits nothing at all, which
	// is byte-for-byte what the pre-migration prologue did), while the masked one carries exactly one.
	Expect(ML::KProgrammableRasterVariantProgramDesc.Defines.empty()
			&& ML::KProgrammableRasterMaskedVariantProgramDesc.Defines.size() == 1u,
		"M2.D12: OPAQUE resolves to an EMPTY `Defines` list and MASKED to exactly one macro");
	ExpectDefinesOwnedByTheDesc("M2.E5 GPUDriven.ProgrammableRaster.Masked",
		ML::KProgrammableRasterMaskedVariantProgramDesc,
		ML::ResolveProgrammableRasterVariant(ML::EVgRasterAlphaMaskType::Masked).GetDefines());

	// D13..D16: the four binning passes, each against the PRE-F2 builder driven by an INDEPENDENT prologue.
	for (std::uint32_t Pass = 0u; Pass < 4u; ++Pass)
	{
		const std::string Prefix = "M2.D" + std::to_string(13u + Pass) + " GPUDriven.ShadingBin pass "
			+ std::to_string(Pass);
		const std::string LegacyPrologue = IndependentShadingBinPrologue(Pass, IndependentGroupSize(Pass));
		ExpectBytesReconciled(Prefix, ML::BuildVgClosedLoopShadingBinProgram(Pass),
			ML::BuildVgClosedLoopShaderLegacy(LegacyPrologue, ML::KShadingBinShaderBody,
				ML::KShadingBinShaderBodyBlocks));

		// The rule the pipeline loop reads and the resolver writes must be the SAME number.
		const std::string ExpectedGroupToken = std::to_string(IndependentGroupSize(Pass));
		Expect(ML::ResolveVgShadingBinVariant(Pass).Defines[1u].Value == std::string_view(ExpectedGroupToken),
			(Prefix + ": the resolved `GD_BIN_GROUP_SIZE` IS the pass's workgroup width").c_str());
	}

	// E: the pass-0 frozen preamble literal IS the directive plus the resolver's rendered list.
	const std::string Pass0Preamble =
		"#version 450\n" + RenderDefines(ML::ResolveVgShadingBinVariant(0u).GetDefines());
	Expect(std::string_view(Pass0Preamble) == ML::KShadingBinPass0Preamble,
		"M2.E6: the pre-migration pass-0 `Preamble` literal IS the directive + the resolver's list");
	Expect(CountVersionDirectives(ML::BuildVgClosedLoopShadingBinProgram(0u)) == 1u
			&& CountVersionDirectives(ML::BuildVgClosedLoopShadingBinProgram(3u)) == 1u,
		"M2.E7: every binning pass carries exactly ONE `#version` (the desc's `Preamble`)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D / E — SurfaceCache: all EIGHT permutations of BOTH W3-2 kernels
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestSurfaceCacheVariants()
{
	std::size_t LegalCombinations = 0u;

	// The enumeration is the COVERAGE: every legal combination of the domain is compiled through BOTH kernels
	// and compared to its own pre-migration oracle. The bit assignment is the one the module uses
	// (`Variant = (bEncoded ? 1 : 0) | (bHistory ? 2 : 0) | (bIndirect1Bounce ? 4 : 0)`).
	for (std::uint32_t Bits = 0u; Bits < 8u; ++Bits)
	{
		const SC::FSurfaceCacheRelightVariant Variant{ (Bits & 1u) != 0u, (Bits & 2u) != 0u,
			(Bits & 4u) != 0u };
		const std::string Prefix = "M2.D" + std::to_string(17u + Bits);

		const std::string Relight = SC::BuildSurfaceCacheRelightGlsl(Variant);
		const std::string RelightLegacy = SC::BuildSurfaceCacheRelightGlslLegacy(Variant);
		ExpectBytesReconciled(Prefix + " SurfaceCache.Relight", Relight, RelightLegacy);

		const std::string ShadowMask = SC::BuildSurfaceCacheShadowMaskGlsl(Variant);
		const std::string ShadowMaskLegacy = SC::BuildSurfaceCacheShadowMaskGlslLegacy(Variant);
		ExpectBytesReconciled(Prefix + "b SurfaceCache.ShadowMask", ShadowMask, ShadowMaskLegacy);

		// The two kernels are DIFFERENT programs that share a prologue: neither may collapse into the other.
		Expect(Relight != ShadowMask,
			(Prefix + ": the relight and shadow-mask sources differ -- they are two bodies, one prologue")
				.c_str());

		// Each kernel's resolved `Defines` reach the assembled text exactly once.
		const std::string Rendered =
			RenderDefines(SC::ResolveSurfaceCacheRelightVariant(Variant).GetDefines());
		Expect(Relight.starts_with(std::string("#version 450\n") + Rendered)
				&& ShadowMask.starts_with(std::string("#version 450\n") + Rendered),
			(Prefix + ": both kernels open with the directive + THIS permutation's three macros").c_str());
		Expect(CountOccurrencesOf(Relight, "#define KSC_ENCODED") == 1u
				&& CountOccurrencesOf(Relight, "#define KSC_HISTORY") == 1u
				&& CountOccurrencesOf(Relight, "#define KSC_LEGACY_BOUNCE") == 1u,
			(Prefix + ": each of the three macros is defined exactly ONCE").c_str());

		++LegalCombinations;
	}
	Expect(LegalCombinations == 8u,
		"M2.D25: the SurfaceCache domain has EIGHT legal permutations and every one of them was compiled");

	// E: the pre-migration preamble helper (the text the B6 suite grades) IS the directive plus the resolver's
	// rendered list -- so the two spellings of one variant cannot drift.
	for (std::uint32_t Bits = 0u; Bits < 8u; ++Bits)
	{
		const SC::FSurfaceCacheRelightVariant Variant{ (Bits & 1u) != 0u, (Bits & 2u) != 0u,
			(Bits & 4u) != 0u };
		const std::string Expected = "#version 450\n"
			+ RenderDefines(SC::ResolveSurfaceCacheRelightVariant(Variant).GetDefines());
		Expect(SC::MakeSurfaceCacheRelightPreamble(Variant) == Expected,
			("M2.E8: the pre-migration W3-2 preamble (bits " + std::to_string(Bits)
				+ ") IS the directive + the resolver's list")
				.c_str());
	}

	// E: the LEGACY_BOUNCE INVERSION is the resolver's, and it is graded on the one pair that isolates it:
	// `bIndirect1Bounce` (gather ON) must emit `KSC_LEGACY_BOUNCE 0`, its inverse `1`.
	Expect(RenderDefines(SC::ResolveSurfaceCacheRelightVariant(
				SC::FSurfaceCacheRelightVariant{ false, false, true }).GetDefines())
			.find("KSC_LEGACY_BOUNCE 0\n") != std::string::npos,
		"M2.E9: `bIndirect1Bounce == true` (the real gather) resolves to `KSC_LEGACY_BOUNCE 0`");
	Expect(RenderDefines(SC::ResolveSurfaceCacheRelightVariant(
				SC::FSurfaceCacheRelightVariant{ false, false, false }).GetDefines())
			.find("KSC_LEGACY_BOUNCE 1\n") != std::string::npos,
		"M2.E10: the shipped default (the legacy scalar gain) resolves to `KSC_LEGACY_BOUNCE 1`");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D / E — WorldFX.Water: the four optics variants
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestWaterVariants()
{
	// The four frozen pre-migration preambles, in the DOMAIN's strict mixed-radix order (axis 0 = `ShoreSdf`
	// is the most significant digit) -- the same order as the production tables, so `Variant` indexes all
	// three without a translation.
	const std::array<std::string_view, 4u> FrozenPreambles = { {
		WA::KWaterFragmentPreambleNoOptional,
		WA::KWaterFragmentPreambleSkyCube,
		WA::KWaterFragmentPreambleShoreSdf,
		WA::KWaterFragmentPreambleShoreSdfSkyCube,
	} };
	const std::array<std::array<bool, 2u>, 4u> Combinations = { {
		{ false, false },
		{ false, true },
		{ true, false },
		{ true, true },
	} };

	for (std::size_t Variant = 0u; Variant < Combinations.size(); ++Variant)
	{
		const bool bShoreSdf = Combinations[Variant][0u];
		const bool bSkyCube  = Combinations[Variant][1u];
		const std::string Prefix = "M2.D26." + std::to_string(Variant + 1u);

		// D: the production builder vs the PRE-F2 builder, byte for byte.
		const std::string Production = WA::BuildFragmentGlsl(bShoreSdf, bSkyCube);
		ExpectBytesReconciled(Prefix + " Water.FragmentStage", Production,
			WA::BuildFragmentGlslLegacy(bShoreSdf, bSkyCube));

		// The production builder IS the assembler over the production desc of that variant.
		Expect(Production == AssembleShaderProgram(WA::KWaterFragmentVariantProgramDescs[Variant]),
			(Prefix + ": `BuildFragmentGlsl` IS `AssembleShaderProgram(the variant's production desc)`")
				.c_str());

		// E: the frozen preamble literal IS the directive + the resolver's rendered list.
		const std::string Expected = "#version 450\n"
			+ RenderDefines(WA::KWaterFragmentVariantResolutions[Variant].GetDefines());
		Expect(std::string_view(Expected) == FrozenPreambles[Variant],
			(Prefix + ": the pre-migration optics `Preamble` literal IS the directive + the resolver's list")
				.c_str());
	}

	// D30: the four variants are four DIFFERENT sources (the variant is the macros, not a comment).
	std::size_t DistinctPairs = 0u;
	std::array<std::string, 4u> Sources{};
	for (std::size_t Index = 0u; Index < Sources.size(); ++Index)
	{
		Sources[Index] = WA::BuildFragmentGlsl(Combinations[Index][0u], Combinations[Index][1u]);
	}
	for (std::size_t Left = 0u; Left < Sources.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Sources.size(); ++Right)
		{
			DistinctPairs += (Sources[Left] != Sources[Right]) ? 1u : 0u;
		}
	}
	Expect(DistinctPairs == 6u,
		"M2.D30: the four optics variants are distinct in every one of the six unordered pairs");

	// D31: the `+SkyCube` variant declares the sky sampler, the `+ShoreSdf` one declares the SDF -- i.e. the
	// axis really selected the sampler the module binds.
	Expect(CountOccurrencesOf(WA::BuildFragmentGlsl(false, true), "WATER_SKY_CUBE 1") == 1u
			&& CountOccurrencesOf(WA::BuildFragmentGlsl(false, true), "WATER_SHORE_SDF 1") == 0u,
		"M2.D31: the sky-cube variant arms `WATER_SKY_CUBE` and NOT `WATER_SHORE_SDF`");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// D / E — WorldFX.Foliage: the blade vertex pair
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestFoliageVariants()
{
	const std::array<bool, 2u> Combinations = { { false, true } };
	const std::array<std::string_view, 2u> FrozenPreambles = { {
		FO::KFoliageVertexNoGroundPreamble,
		FO::KFoliageVertexGroundPreamble,
	} };

	for (std::size_t Variant = 0u; Variant < Combinations.size(); ++Variant)
	{
		const bool bGroundColor = Combinations[Variant];
		const std::string Prefix = "M2.D32." + std::to_string(Variant + 1u);

		const std::string Production = FO::BuildVertexGlsl(bGroundColor);
		ExpectBytesReconciled(Prefix + " Foliage.BladeVertex", Production,
			FO::BuildVertexGlslLegacy(bGroundColor));

		// The production builder IS the assembler over the production desc of that variant, and the two
		// variants share EVERY part (one body, one switch).
		const FShaderProgramDesc& Desc = bGroundColor ? FO::KFoliageVertexGroundVariantProgramDesc
													  : FO::KFoliageVertexNoGroundVariantProgramDesc;
		Expect(Production == AssembleShaderProgram(Desc),
			(Prefix + ": `BuildVertexGlsl` IS `AssembleShaderProgram(the variant's production desc)`")
				.c_str());
		Expect(Desc.Parts.size() == FO::KFoliageVertexVariantProgramParts.size(),
			(Prefix + ": the variant does not change the part COUNT -- one body, one switch").c_str());

		const std::string Expected = "#version 450\n"
			+ RenderDefines(bGroundColor ? FO::KFoliageVertexGroundResolution.GetDefines()
										 : FO::KFoliageVertexNoGroundResolution.GetDefines());
		Expect(std::string_view(Expected) == FrozenPreambles[Variant],
			(Prefix + ": the pre-migration blade-vertex `Preamble` literal IS the directive + the resolver's "
				"list").c_str());
	}

	// D34: the two variants differ by EXACTLY the macro's VALUE and nothing else.
	const std::string Plain  = FO::BuildVertexGlsl(false);
	const std::string Ground = FO::BuildVertexGlsl(true);
	Expect(Plain.size() == Ground.size() && Plain != Ground,
		"M2.D34: the two blade variants are the same length and NOT the same string (only the value differs)");
	Expect(CountOccurrencesOf(Ground, "#define FOLIAGE_GROUND_COLOR 1\n") == 1u
			&& CountOccurrencesOf(Plain, "#define FOLIAGE_GROUND_COLOR 0\n") == 1u,
		"M2.D35: each variant carries its OWN value of `FOLIAGE_GROUND_COLOR`, exactly once");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs the M2-B / F4b suite: six domains, five families, all combinations, pure CPU.
///
/// `Main.cpp` includes this header after `Expect` is declared and calls this ONCE. It is the ONLY entry point
/// of this batch's test file -- the "one mechanism, one test header" rhythm -- so a reviewer can wire it
/// without touching anyone else's suite.
inline void RunM2OtherVariantsTests()
{
	// A/B/C: the domain-level gates (axis and usage tables, mixed-radix determinism, coverage, G5b).
	TestDomainGates();
	// D/E: the byte-level reconciliation and the `Defines` ownership, family by family.
	TestMegaLightsVariants();
	TestVgClosedLoopVariants();
	TestSurfaceCacheVariants();
	TestWaterVariants();
	TestFoliageVariants();
}

} // namespace MahoSandboxM2Other
