/// @file
/// @brief Pure interface for the HIERARCHICAL GAMEPLAY TAG mechanism (`IGameplayTagService`):
///        dot-path tags with a deterministic 64-bit identity, parent-chain matching, ordered
///        containers, declarative queries and a byte-exact JSON round trip.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO third-party.** No UE header, no ICU, no regex: one FNV-1a 64-bit hash and a
///     `std::vector` behind a value ABI. `GameplayTags.dll` imports nothing but MahoCore + CRT.
///   - **ZERO app assumption.** The header never mentions a world, an actor, an ability or a renderer,
///     so the service installs in a CLI / server / cook process exactly like it does in a game.
///   - **Identity is computed, never assigned.** `FGameplayTag::Id` is the FNV-1a 64-bit hash of the
///     full dot path, so two processes that register the same path agree on the same ID with no
///     serialized table, no registry file and no insertion-order dependency.
///   - **The container is a sorted, unique, allocation-stable value.** `AddTag` inserts in order and
///     deduplicates, so iteration order is a pure function of the tag set (never of hash order), which
///     is what makes two runs byte-identical.
///   - **Matching is a parent-chain walk, not a string prefix test.** `MatchesTag(Child, Parent)` is
///     true when `Child == Parent` or `Parent` is any ancestor of `Child` (`State.Combat.Stunned`
///     matches `State`, `State.Combat` and itself), which is exactly the UE GameplayTag contract.
///
/// @note Tag paths are restricted to printable ASCII (no space, quote or backslash) so that a path is
///       always JSON-safe, log-safe and dump-safe. A path that violates that is REJECTED (returns an
///       invalid tag) instead of being silently sanitized.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief Longest dot path the service accepts (a deeper path is rejected, never truncated).
inline constexpr std::size_t KGameplayTagMaxPathLength = 256;

/// @brief Deepest parent chain `MatchesTag` walks before it answers `false` (runaway guard).
inline constexpr std::size_t KGameplayTagMaxChainDepth = 64;

/// @brief One gameplay tag: an 8-byte deterministic identity (0 is the invalid tag).
///
/// The identity is `MakeGameplayTagId(DotPath)`, so it is stable across processes, platforms and
/// rebuilds -- it is the only thing a save file, a network message or an asset reference has to store.
struct FGameplayTag
{
	std::uint64_t Id = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Id != 0; }

	[[nodiscard]] constexpr bool operator==(const FGameplayTag&) const noexcept = default;
	[[nodiscard]] constexpr auto operator<=>(const FGameplayTag&) const noexcept = default;
};

/// @brief Deterministic FNV-1a 64-bit identity of a dot path (0 for an empty path).
///
/// FNV-1a is used on purpose instead of a C++ standard hash: `std::hash<std::string>` is
/// implementation-defined and would make two builds of the engine disagree on every stored tag ID.
///
/// @param DotPath A dot-separated path such as `State.Combat.Stunned`.
/// @return The stable 64-bit ID, or 0 when `DotPath` is empty. A hash that lands on 0 is remapped to 1
///         so that "valid tag" and "FNV produced zero" can never be confused.
[[nodiscard]] inline std::uint64_t MakeGameplayTagId(std::string_view DotPath) noexcept
{
	constexpr std::uint64_t KFnvOffsetBasis = 14695981039346656037ull;
	constexpr std::uint64_t KFnvPrime       = 1099511628211ull;

	if (DotPath.empty())
	{
		return 0;
	}

	std::uint64_t Hash = KFnvOffsetBasis;
	for (const char Character : DotPath)
	{
		Hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(Character));
		Hash *= KFnvPrime;
	}
	return Hash == 0 ? 1ull : Hash;
}

/// @brief An ordered, unique tag set (`AddTag` keeps it sorted, so iteration is deterministic).
///
/// Pure value type: every operation is inline C++20 in this header, so a consumer may build and query a
/// container even when `GameplayTags.dll` is not installed.
struct FGameplayTagContainer
{
	/// @brief Inserts one tag in sorted position; an already present tag (or an invalid one) is ignored.
	void AddTag(FGameplayTag Tag);

	/// @brief Removes one tag. @return `true` when the tag was present and removed.
	[[nodiscard]] bool RemoveTag(FGameplayTag Tag) noexcept;

	/// @brief Exact membership test (no parent-chain matching -- see `IGameplayTagService`).
	[[nodiscard]] bool HasTagExact(FGameplayTag Tag) const noexcept;

	/// @brief Removes every tag, keeping the capacity.
	void Clear() noexcept;

	[[nodiscard]] std::size_t Count() const noexcept { return SortedTags.size(); }
	[[nodiscard]] bool        IsEmpty() const noexcept { return SortedTags.empty(); }

	/// @brief The sorted, unique tag list (`const` reference: no copy on the query path).
	[[nodiscard]] const std::vector<FGameplayTag>& GetTags() const noexcept { return SortedTags; }

	[[nodiscard]] bool operator==(const FGameplayTagContainer&) const = default;

private:
	std::vector<FGameplayTag> SortedTags;
};

inline void FGameplayTagContainer::AddTag(FGameplayTag Tag)
{
	if (!Tag.IsValid())
	{
		return;
	}
	const auto Position = std::lower_bound(SortedTags.begin(), SortedTags.end(), Tag);
	if (Position != SortedTags.end() && *Position == Tag)
	{
		return;
	}
	SortedTags.insert(Position, Tag);
}

inline bool FGameplayTagContainer::RemoveTag(FGameplayTag Tag) noexcept
{
	const auto Position = std::lower_bound(SortedTags.begin(), SortedTags.end(), Tag);
	if (Position == SortedTags.end() || !(*Position == Tag))
	{
		return false;
	}
	SortedTags.erase(Position);
	return true;
}

inline bool FGameplayTagContainer::HasTagExact(FGameplayTag Tag) const noexcept
{
	return std::binary_search(SortedTags.begin(), SortedTags.end(), Tag);
}

inline void FGameplayTagContainer::Clear() noexcept
{
	SortedTags.clear();
}

/// @brief How a `FGameplayTagQuery` combines its own tag list against a container.
///
/// The `Type` suffix names the classification, and the ordinal order is frozen because a script binding
/// may pack it into a number.
enum class EGameplayTagQueryExprType : std::uint8_t
{
	AnyTagsMatch = 0, ///< at least one query tag is matched by the container
	AllTagsMatch = 1, ///< every query tag is matched by the container (an empty query matches)
	NoTagsMatch  = 2, ///< no query tag is matched by the container (an empty query matches)
};

/// @brief One declarative tag query: an expression type plus the tags to test against a container.
///
/// Matching is hierarchical on the QUERY side (see `IGameplayTagService::EvaluateQuery`): a container
/// holding `State.Combat.Stunned` satisfies the query tag `State.Combat`.
struct FGameplayTagQuery
{
	EGameplayTagQueryExprType ExprType = EGameplayTagQueryExprType::AnyTagsMatch;
	FGameplayTagContainer     Tags;
};

/// @brief The hierarchical gameplay-tag service (implemented by the anonymous `GameplayTags.dll`).
///
/// Thread model: mutations take an exclusive lock and every query takes the shared lock exactly ONCE
/// (no helper ever re-acquires it), so any number of threads may query while a registration waits.
///
/// Determinism contract: the registered set is a *set* keyed by the FNV-1a ID, so registration order,
/// insertion history and container iteration order never leak into `ExportTagsJson()` -- the same set
/// always exports the same bytes.
class IGameplayTagService
{
public:
	virtual ~IGameplayTagService() = default;

	// ── Registration ───────────────────────────────────────────────────────────────────────────

	/// @brief Registers `DotPath` and every missing ancestor (`A.B.C` registers `A`, `A.B`, `A.B.C`).
	/// @return The tag of the full path, or an invalid tag for a path that violates the character /
	///         length / empty-segment rules (see the file header).
	[[nodiscard]] virtual FGameplayTag RegisterTag(std::string_view DotPath) = 0;

	/// @brief Looks up an already registered path, without registering anything.
	[[nodiscard]] virtual FGameplayTag FindTag(std::string_view DotPath) const = 0;

	// ── Introspection ──────────────────────────────────────────────────────────────────────────

	/// @brief The full dot path of a tag, or an empty string for an unregistered / invalid tag.
	[[nodiscard]] virtual std::string GetTagName(FGameplayTag Tag) const = 0;

	/// @brief The immediate parent of a tag (`A.B.C` -> `A.B`), or an invalid tag for a root / unknown.
	[[nodiscard]] virtual FGameplayTag GetParentTag(FGameplayTag Tag) const = 0;

	[[nodiscard]] virtual std::size_t GetRegisteredTagCount() const = 0;

	// ── Matching ───────────────────────────────────────────────────────────────────────────────

	/// @brief Parent-chain match: `true` when `Child == Parent` or `Parent` is any ancestor of `Child`.
	///
	/// Both tags must be registered; an unregistered tag answers `false` rather than being matched by
	/// its hash alone, which keeps a typo from silently matching a real gameplay condition.
	[[nodiscard]] virtual bool MatchesTag(FGameplayTag Child, FGameplayTag Parent) const = 0;

	/// @brief `true` when ANY tag of `Container` hierarchically matches ANY tag of `Other`.
	[[nodiscard]] virtual bool ContainerMatchesAny(const FGameplayTagContainer& Container,
		const FGameplayTagContainer& Other) const = 0;

	/// @brief `true` when EVERY tag of `Other` is matched by at least one tag of `Container`.
	///
	/// This is the "does the owner satisfy all requirements" direction: an empty `Other` answers `true`.
	[[nodiscard]] virtual bool ContainerMatchesAll(const FGameplayTagContainer& Container,
		const FGameplayTagContainer& Other) const = 0;

	/// @brief Evaluates a declarative query against a container (hierarchical on the query side).
	[[nodiscard]] virtual bool EvaluateQuery(const FGameplayTagContainer& Container,
		const FGameplayTagQuery& Query) const = 0;

	// ── Persistence ────────────────────────────────────────────────────────────────────────────

	/// @brief Deterministic dictionary-ordered JSON of every registered tag (`.mtags` body).
	///
	/// The text is a pure function of the registered set: names are sorted byte-wise, two-space
	/// indented, and a trailing newline ends the document, so `export -> import -> export` is
	/// byte-identical.
	[[nodiscard]] virtual std::string ExportTagsJson() const = 0;

	/// @brief Replaces the whole registered set with the tags of a JSON document.
	///
	/// The document is parsed and fully validated BEFORE anything is mutated: a malformed document
	/// leaves the current set untouched and answers `false`.
	[[nodiscard]] virtual bool ImportTagsJson(std::string_view Json) = 0;

	/// @brief Drops every registered tag (the service stays installed).
	virtual void Clear() = 0;
};

/// @brief Anonymous cross-DLL lookup of the tag service (`nullptr` when `GameplayTags` is absent).
[[nodiscard]] inline IGameplayTagService* GetGameplayTagService() noexcept
{
	return GetService<IGameplayTagService>();
}

static_assert(sizeof(FGameplayTag) == 8,
	"FGameplayTag must stay an 8-byte {Id} value (memcpy-safe across the ABI)");
static_assert(std::is_trivially_copyable_v<FGameplayTag>,
	"FGameplayTag crosses the DLL boundary by value, so it must stay trivially copyable");
static_assert(std::is_same_v<decltype(FGameplayTag{} <=> FGameplayTag{}), std::strong_ordering>,
	"FGameplayTag must stay strongly ordered: the container's sorted set depends on it");

} // namespace Maho
