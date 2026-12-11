/// @file
/// @brief The ENGINE-LEVEL declarative variant framework: an axis table, a mandatory usage table, a
///        legality verdict and a mixed-radix enumerator that every shader family in the engine reuses.
///
/// ## The problem this replaces
///
/// Every shader family in the engine (`GPUDriven` draw, `VSM` allocator, `WorldFX` water / foliage /
/// terrain, `SurfaceCache` relight, `GPUDriven.Decal`, ...) had its own way of saying "this program has
/// N compile-time switches": a `#define` here, a hand-written `switch` there, a `bool` parameter that
/// silently stopped being read. Nothing could ANSWER "which variants exist?" -- so a cook could not
/// enumerate them, and a test could not prove that a switch that claims to matter actually does.
///
/// `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §3.1 makes that answer a first-class,
/// header-only, Runtime-compilable mechanism (this file). It has four parts, in the order they are
/// checked:
///
///   1. `FAxisDesc` + `MakeAxisTable` -- the AXES: an ordered, complete, gap-free list of
///      `(AxisIndex, Name, ValueCount, bInterface)`.
///   2. `FAxisUsageEntry` + `MakeAxisUsageTable` -- the USAGE: a shader type declares, for EVERY axis,
///      either `Consumed` or `NotApplicable(Why)`. Forgetting an axis is a COMPILE ERROR, which is what
///      turns "new axis added, one of the 40 families silently ignored it" into a build failure (G4).
///   3. `EVariantLegalityType` -- the VERDICT: `Legal` / `IllegalByDesign` / `IllegalOnPlatform` plus a
///      static reason, so an enumeration can explain itself.
///   4. `EnumerateVariantDomain` -- the ENUMERATOR: strict mixed-radix order, axis 0 most significant,
///      so two calls (and two machines) produce the identical sequence (G5a / G8).
///
/// ## What it deliberately does NOT do
///
/// It knows nothing about GLSL, `FShaderProgramDesc`, `#define` text or a compiler: the axis values are
/// plain `uint32` indices and the enumerator only calls back. That is what lets `MahoShaderCook`,
/// a Sandbox coverage test and a family's own `#define` emitter share ONE enumerator without any of
/// them knowing about the others.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The axes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief ONE compile-time axis of a shader family (`DrawVertex` with 4 values, `bSkinning` with 2, ...).
struct FAxisDesc
{
	/// @brief The axis's position in the family's axis table. MUST equal its index in the table.
	///
	/// Spelled out (instead of being implied by the array position) so a table that reorders two entries
	/// while leaving their indices alone is a detected contract violation, not a silent permuting of
	/// every key that family ever produced.
	std::uint32_t AxisIndex = 0;

	/// @brief The axis name (`"DrawVertex"`), for diagnostics, the manifest and a Python audit script.
	std::string_view Name{};

	/// @brief How many values the axis has (`>= 1`; `1` is a "pinned" axis, which is still an axis).
	std::uint32_t ValueCount = 0;

	/// @brief `true` when the axis participates in the program's INTERFACE (a vertex layout or a
	///        binding-set shape), i.e. when changing it changes the pipeline as well as the code.
	bool bInterface = false;
};

/// @brief `true` when `Axes` is a legal table: indices are `0..N-1` in order, every `ValueCount >= 1`,
///        every name is non-empty and no name repeats.
[[nodiscard]] constexpr bool IsAxisTableValid(std::span<const FAxisDesc> Axes) noexcept
{
	for (std::size_t Index = 0; Index < Axes.size(); ++Index)
	{
		if (Axes[Index].AxisIndex != static_cast<std::uint32_t>(Index))
		{
			return false;
		}
		if (Axes[Index].ValueCount == 0u)
		{
			return false;
		}
		if (Axes[Index].Name.empty())
		{
			return false;
		}
		for (std::size_t Earlier = 0; Earlier < Index; ++Earlier)
		{
			if (Axes[Earlier].Name == Axes[Index].Name)
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief Reports a build-time contract violation from a `consteval` factory.
///
/// Reaching this during constant evaluation makes the call a non-constant expression, i.e. a COMPILE
/// ERROR at the offending table declaration -- which is the whole point of the `consteval` factories
/// below: a malformed axis / usage table must break the build of the family that declares it, not the
/// first frame that enumerates it.
[[noreturn]] inline void RejectShaderVariantTable(const char* Reason)
{
	throw Reason;
}

/// @brief Validates and returns `Axes`; a malformed table does not compile.
template <std::size_t N>
[[nodiscard]] consteval std::array<FAxisDesc, N> MakeAxisTable(std::array<FAxisDesc, N> Axes)
{
	if (!IsAxisTableValid(std::span<const FAxisDesc>(Axes.data(), Axes.size())))
	{
		RejectShaderVariantTable(
			"MakeAxisTable: the axis table is malformed (AxisIndex must equal the array index, "
			"ValueCount must be >= 1, and every Name must be non-empty and unique)");
	}
	return Axes;
}

/// @brief The product of `Axes`' value counts -- how many assignments the domain has in total.
[[nodiscard]] constexpr std::uint64_t GetVariantDomainSize(std::span<const FAxisDesc> Axes) noexcept
{
	std::uint64_t Size = 1u;
	for (const FAxisDesc& Axis : Axes)
	{
		Size *= static_cast<std::uint64_t>(Axis.ValueCount);
	}
	return Size;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The usage table (G4: a new axis cannot be forgotten)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What ONE shader type does with ONE axis.
enum class EAxisUsageType : std::uint8_t
{
	/// @brief The type READS the axis: changing its value changes this type's output. Testable by the
	///        single-axis sensitivity gate (G5b) -- "declared Consumed but never read" is a test failure.
	Consumed = 0,

	/// @brief The type is not built for this axis, with a REQUIRED static reason (`"Depth only: no WPO"`).
	NotApplicable = 1,
};

/// @brief One row of a usage table.
struct FAxisUsageEntry
{
	std::uint32_t  AxisIndex = 0;
	EAxisUsageType Usage     = EAxisUsageType::NotApplicable;

	/// @brief Why this axis does not apply. REQUIRED (non-empty) for `NotApplicable`, FORBIDDEN for
	///        `Consumed` -- there is nothing to explain when the axis is genuinely read.
	std::string_view Reason{};
};

/// @brief `true` when `Entries` covers every axis of a `AxisCount`-axis family exactly once.
[[nodiscard]] constexpr bool IsAxisUsageTableValid(std::span<const FAxisUsageEntry> Entries,
	std::uint32_t AxisCount) noexcept
{
	if (Entries.size() != static_cast<std::size_t>(AxisCount))
	{
		return false;
	}
	for (std::uint32_t Axis = 0; Axis < AxisCount; ++Axis)
	{
		std::uint32_t Occurrences = 0;
		for (const FAxisUsageEntry& Entry : Entries)
		{
			if (Entry.AxisIndex != Axis)
			{
				continue;
			}
			++Occurrences;
			if (Entry.Usage == EAxisUsageType::Consumed)
			{
				if (!Entry.Reason.empty())
				{
					return false;
				}
			}
			else if (Entry.Usage == EAxisUsageType::NotApplicable)
			{
				if (Entry.Reason.empty())
				{
					return false;
				}
			}
			else
			{
				return false;
			}
		}
		if (Occurrences != 1u)
		{
			return false;
		}
	}
	return true;
}

/// @brief Validates and returns a usage table; an axis that is missing, duplicated, or
///        `NotApplicable` without a reason does not compile.
template <std::uint32_t AxisCount, std::size_t N>
[[nodiscard]] consteval std::array<FAxisUsageEntry, N> MakeAxisUsageTable(
	std::array<FAxisUsageEntry, N> Entries)
{
	if (!IsAxisUsageTableValid(std::span<const FAxisUsageEntry>(Entries.data(), Entries.size()),
			AxisCount))
	{
		RejectShaderVariantTable(
			"MakeAxisUsageTable: every axis must appear exactly once, `Consumed` must carry no reason "
			"and `NotApplicable` must carry one");
	}
	return Entries;
}

/// @brief `true` when `Table` declares `AxisIndex` as `Consumed` (the G5b sensitivity gate's input).
[[nodiscard]] constexpr bool IsAxisConsumed(std::span<const FAxisUsageEntry> Table,
	std::uint32_t AxisIndex) noexcept
{
	for (const FAxisUsageEntry& Entry : Table)
	{
		if (Entry.AxisIndex == AxisIndex)
		{
			return Entry.Usage == EAxisUsageType::Consumed;
		}
	}
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The legality verdict
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The verdict for ONE assignment of the domain's axes.
enum class EVariantLegalityType : std::uint8_t
{
	/// @brief This combination is compiled and shipped.
	Legal = 0,

	/// @brief Structurally impossible in the family's own terms (e.g. WPO on a depth-only stage).
	IllegalByDesign = 1,

	/// @brief Impossible on the target platform's capability set (e.g. bindless on `Vulkan11`).
	IllegalOnPlatform = 2,
};

/// @brief Human-readable legality name (`"Legal"` / `"IllegalByDesign"` / `"IllegalOnPlatform"`).
[[nodiscard]] constexpr const char* ToString(EVariantLegalityType Legality) noexcept
{
	switch (Legality)
	{
	case EVariantLegalityType::Legal:             return "Legal";
	case EVariantLegalityType::IllegalByDesign:   return "IllegalByDesign";
	case EVariantLegalityType::IllegalOnPlatform: return "IllegalOnPlatform";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The domain and its enumerator
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One shader family's enumerable variant domain: its axes plus the one function that decides a
///        combination's legality.
///
/// `Classify` is a plain function pointer on purpose. A `std::function` would allocate, and this struct
/// is meant to be a `static constexpr` declaration next to the family's axis table.
struct FVariantDomain
{
	/// @brief The family's name (`"GPUDriven.Draw"`), for diagnostics and the manifest.
	std::string_view Name{};

	/// @brief The axes, in `AxisIndex` order (`MakeAxisTable`'s output).
	std::span<const FAxisDesc> Axes{};

	/// @brief The family's legality function. `nullptr` means "every combination is `Legal`".
	///
	/// `Values[i]` is the chosen value of axis `i`, so the function reads the domain it was written for.
	EVariantLegalityType (*Classify)(std::span<const std::uint32_t> Values,
		std::string_view& OutReason) noexcept = nullptr;

	/// @brief The family's static combination upper bound (G8). `0` means "not declared".
	std::uint64_t MaxCandidates = 0;
};

/// @brief Enumerates `Domain` in strict mixed-radix order and reports every assignment.
///
/// Order (frozen, and the reason two runs are comparable): axis 0 is the MOST significant digit, the
/// last axis is the fastest-moving one, so the sequence is the lexicographic order of the value vector.
/// A combination the family refuses is still REPORTED (with its `EVariantLegalityType` and reason):
/// "how many variants are illegal by design" is a fact a coverage test needs, not a filtered detail.
///
/// @tparam FOnCandidate `void(std::span<const std::uint32_t> Values, EVariantLegalityType Legality,
///         std::string_view Reason)`.
/// @return how many assignments were reported (`== GetVariantDomainSize(Domain.Axes)`).
template <typename FOnCandidate>
constexpr std::uint64_t EnumerateVariantDomain(const FVariantDomain& Domain, FOnCandidate&& OnCandidate)
{
	const std::span<const FAxisDesc> Axes = Domain.Axes;
	const std::uint64_t Total = GetVariantDomainSize(Axes);

	// `Values` is reused across candidates (the enumerator allocates nothing); it is the declaration
	// order vector, axis 0 first.
	std::uint64_t Reported = 0;

	if (Axes.empty())
	{
		std::string_view Reason{};
		const EVariantLegalityType Legality = (Domain.Classify != nullptr)
			? Domain.Classify(std::span<const std::uint32_t>(), Reason)
			: EVariantLegalityType::Legal;
		OnCandidate(std::span<const std::uint32_t>(), Legality, Reason);
		return 1u;
	}

	std::array<std::uint32_t, 32> Values{};
	if (Axes.size() > Values.size())
	{
		// A family with more than 32 axes is not a variant domain, it is a bug: report nothing rather
		// than run off a fixed buffer.
		return 0u;
	}

	for (std::uint64_t Index = 0; Index < Total; ++Index)
	{
		// Decode `Index` into the mixed-radix digit vector, axis 0 most significant.
		std::uint64_t Remaining = Index;
		for (std::size_t Axis = Axes.size(); Axis-- > 0u;)
		{
			const std::uint64_t Radix = static_cast<std::uint64_t>(Axes[Axis].ValueCount);
			Values[Axis] = static_cast<std::uint32_t>(Remaining % Radix);
			Remaining /= Radix;
		}

		const std::span<const std::uint32_t> ValueSpan(Values.data(), Axes.size());
		std::string_view Reason{};
		const EVariantLegalityType Legality = (Domain.Classify != nullptr)
			? Domain.Classify(ValueSpan, Reason)
			: EVariantLegalityType::Legal;
		OnCandidate(ValueSpan, Legality, Reason);
		++Reported;
	}
	return Reported;
}

} // namespace Maho