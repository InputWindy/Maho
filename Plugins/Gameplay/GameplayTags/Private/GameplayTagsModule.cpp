/// @file
/// @brief Anonymous `GameplayTags.dll`: the hierarchical gameplay-tag mechanism behind
///        `IGameplayTagService`.
///
/// Structure (why it is shaped this way):
///   - **One table, two indexes are unnecessary.** A tag's identity IS the FNV-1a 64-bit hash of its
///     dot path, so `FindTag` hashes the incoming path and does a single hash-map lookup; no
///     `name -> id` map and no `id -> name` map can ever disagree.
///   - **Registration is a prefix walk.** `RegisterTag("A.B.C")` walks the segments once, registering
///     every missing prefix and chaining each prefix to the one before it, so the parent chain used by
///     `MatchesTag` is complete even when a caller only ever names leaf tags.
///   - **One lock, one granularity.** `std::shared_mutex`: mutations take the exclusive lock, every
///     query takes the shared lock ONCE and then calls the `...Unlocked` helpers. No helper ever
///     re-acquires the lock (a recursive `shared_lock` can deadlock against a queued writer).
///   - **The exporter sorts, the importer validates first.** `ExportTagsJson` copies the names out
///     under the lock, releases it, sorts and formats; `ImportTagsJson` parses and validates the whole
///     document before it takes the exclusive lock, so a bad document is a clean `false` with the
///     current set untouched.
///   - **Character rules are enforced, not sanitized.** A path is printable ASCII with dots as
///     separators; anything else is rejected. That is what keeps every exported name JSON-safe and
///     every logged name readable without an escape table.
#include <Core/Module/Module.h>
#include <GameplayTags/IGameplayTags.h>
#include <Log/ILog.h>

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

using Maho::EGameplayTagQueryExprType;
using Maho::FGameplayTag;
using Maho::FGameplayTagContainer;
using Maho::FGameplayTagQuery;
using Maho::IGameplayTagService;

/// @brief The only JSON format this build reads and writes (a mismatch is a refused import).
inline constexpr int KTagJsonFormatVersion = 1;

/// @brief Deepest object/array nesting the reader walks before it refuses the document.
inline constexpr int KTagJsonMaxDepth = 32;

/// @brief One registered tag: its canonical dot path and its immediate parent (0 for a root).
struct FTagRecord
{
	std::string   Name;
	std::uint64_t ParentId = 0;
};

/// @brief Printable-ASCII / separator / length validation of one dot path.
///
/// Rules: non-empty, at most `Maho::KGameplayTagMaxPathLength` characters, no leading / trailing dot, no
/// empty segment (`A..B`), every other character in `0x21..0x7E` except `"` and `\` (so the name is
/// always JSON-safe without escaping).
[[nodiscard]] bool IsValidTagPath(std::string_view Path) noexcept
{
	if (Path.empty() || Path.size() > Maho::KGameplayTagMaxPathLength)
	{
		return false;
	}
	if (Path.front() == '.' || Path.back() == '.')
	{
		return false;
	}

	bool bPreviousWasDot = false;
	for (const char Character : Path)
	{
		if (Character == '.')
		{
			if (bPreviousWasDot)
			{
				return false;
			}
			bPreviousWasDot = true;
			continue;
		}

		bPreviousWasDot                    = false;
		const int CharacterCode            = static_cast<unsigned char>(Character);
		const bool bPrintable              = CharacterCode >= 0x21 && CharacterCode <= 0x7E;
		if (!bPrintable || Character == '"' || Character == '\\')
		{
			return false;
		}
	}
	return true;
}

/// @brief Appends `Text` as a JSON string literal (quotes, backslashes and controls escaped).
void AppendJsonString(std::string& Out, std::string_view Text)
{
	constexpr char KHexDigits[] = "0123456789abcdef";

	Out.push_back('"');
	for (const char Character : Text)
	{
		const int CharacterCode = static_cast<unsigned char>(Character);
		if (Character == '"')
		{
			Out.append("\\\"");
		}
		else if (Character == '\\')
		{
			Out.append("\\\\");
		}
		else if (CharacterCode < 0x20)
		{
			Out.append("\\u00");
			Out.push_back(KHexDigits[CharacterCode >> 4]);
			Out.push_back(KHexDigits[CharacterCode & 0x0F]);
		}
		else
		{
			Out.push_back(Character);
		}
	}
	Out.push_back('"');
}

/// @brief Appends one code point as UTF-8 (used only by the `\uXXXX` escape path of the reader).
void AppendUtf8(std::string& Out, unsigned CodePoint)
{
	if (CodePoint <= 0x7Fu)
	{
		Out.push_back(static_cast<char>(CodePoint));
		return;
	}
	if (CodePoint <= 0x7FFu)
	{
		Out.push_back(static_cast<char>(0xC0u | (CodePoint >> 6)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
		return;
	}
	if (CodePoint <= 0xFFFFu)
	{
		Out.push_back(static_cast<char>(0xE0u | (CodePoint >> 12)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
		return;
	}
	Out.push_back(static_cast<char>(0xF0u | (CodePoint >> 18)));
	Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 12) & 0x3Fu)));
	Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
	Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
}

/// @brief A strict, allocation-light reader for the `.mtags` document shape.
///
/// The document is `{ "FormatVersion": 1, "Tags": [ "A", "A.B", ... ] }`. Unknown keys are skipped
/// (forward compatibility), but everything else is validated: a trailing comma, a truncated escape, a
/// duplicate object key position or trailing garbage all make the import fail.
class FTagJsonReader
{
public:
	explicit FTagJsonReader(std::string_view InText) noexcept
		: Text(InText)
	{
	}

	/// @brief Parses the whole document into `OutNames` (not deduplicated: the caller registers).
	[[nodiscard]] bool Parse(std::vector<std::string>& OutNames)
	{
		SkipWhitespace();
		if (!Consume('{'))
		{
			return false;
		}

		bool bFoundTagArray = false;
		SkipWhitespace();
		if (!Consume('}'))
		{
			for (;;)
			{
				std::string Key;
				if (!ParseString(Key))
				{
					return false;
				}
				if (!Consume(':'))
				{
					return false;
				}

				if (Key == "FormatVersion")
				{
					double Version = 0.0;
					if (!ParseNumber(Version) || Version != static_cast<double>(KTagJsonFormatVersion))
					{
						return false;
					}
				}
				else if (Key == "Tags")
				{
					if (!ParseStringArray(OutNames))
					{
						return false;
					}
					bFoundTagArray = true;
				}
				else if (!SkipValue(0))
				{
					return false;
				}

				SkipWhitespace();
				if (Consume(','))
				{
					continue;
				}
				if (Consume('}'))
				{
					break;
				}
				return false;
			}
		}

		SkipWhitespace();
		return bFoundTagArray && AtEnd();
	}

private:
	[[nodiscard]] bool AtEnd() const noexcept { return Cursor >= Text.size(); }

	void SkipWhitespace() noexcept
	{
		while (!AtEnd())
		{
			const char Character = Text[Cursor];
			if (Character != ' ' && Character != '\t' && Character != '\n' && Character != '\r')
			{
				break;
			}
			++Cursor;
		}
	}

	[[nodiscard]] bool Consume(char Expected) noexcept
	{
		SkipWhitespace();
		if (AtEnd() || Text[Cursor] != Expected)
		{
			return false;
		}
		++Cursor;
		return true;
	}

	[[nodiscard]] bool ConsumeLiteral(std::string_view Literal) noexcept
	{
		if (Text.size() - Cursor < Literal.size())
		{
			return false;
		}
		if (Text.compare(Cursor, Literal.size(), Literal) != 0)
		{
			return false;
		}
		Cursor += Literal.size();
		return true;
	}

	void SkipDigits() noexcept
	{
		while (!AtEnd())
		{
			const char Character = Text[Cursor];
			if (Character < '0' || Character > '9')
			{
				break;
			}
			++Cursor;
		}
	}

	[[nodiscard]] bool ReadHex4(unsigned& OutCodePoint) noexcept
	{
		if (Text.size() - Cursor < 4)
		{
			return false;
		}

		unsigned CodePoint = 0;
		for (int Index = 0; Index < 4; ++Index)
		{
			const char Digit   = Text[Cursor++];
			unsigned   Nibble  = 0;
			if (Digit >= '0' && Digit <= '9')
			{
				Nibble = static_cast<unsigned>(Digit - '0');
			}
			else if (Digit >= 'a' && Digit <= 'f')
			{
				Nibble = static_cast<unsigned>(Digit - 'a') + 10u;
			}
			else if (Digit >= 'A' && Digit <= 'F')
			{
				Nibble = static_cast<unsigned>(Digit - 'A') + 10u;
			}
			else
			{
				return false;
			}
			CodePoint = (CodePoint << 4) | Nibble;
		}

		OutCodePoint = CodePoint;
		return true;
	}

	[[nodiscard]] bool ParseString(std::string& Out)
	{
		SkipWhitespace();
		if (AtEnd() || Text[Cursor] != '"')
		{
			return false;
		}
		++Cursor;

		Out.clear();
		while (!AtEnd())
		{
			const char Character = Text[Cursor++];
			if (Character == '"')
			{
				return true;
			}
			if (static_cast<int>(static_cast<unsigned char>(Character)) < 0x20)
			{
				return false; // a raw control character never appears inside a JSON string
			}
			if (Character != '\\')
			{
				Out.push_back(Character);
				continue;
			}
			if (AtEnd())
			{
				return false;
			}

			const char Escape = Text[Cursor++];
			switch (Escape)
			{
			case '"':  Out.push_back('"');  break;
			case '\\': Out.push_back('\\'); break;
			case '/':  Out.push_back('/');  break;
			case 'b':  Out.push_back('\b'); break;
			case 'f':  Out.push_back('\f'); break;
			case 'n':  Out.push_back('\n'); break;
			case 'r':  Out.push_back('\r'); break;
			case 't':  Out.push_back('\t'); break;
			case 'u':
			{
				unsigned CodePoint = 0;
				if (!ReadHex4(CodePoint))
				{
					return false;
				}
				if (CodePoint >= 0xD800u && CodePoint <= 0xDBFFu)
				{
					const unsigned HighSurrogate = CodePoint;
					const bool     bHasLowSurrogate =
						Text.size() - Cursor >= 6 && Text[Cursor] == '\\' && Text[Cursor + 1] == 'u';
					CodePoint = 0xFFFDu; // a lone high surrogate is replaced, never emitted raw
					if (bHasLowSurrogate)
					{
						Cursor += 2;
						unsigned LowSurrogate = 0;
						if (!ReadHex4(LowSurrogate))
						{
							return false;
						}
						if (LowSurrogate >= 0xDC00u && LowSurrogate <= 0xDFFFu)
						{
							CodePoint = 0x10000u + ((HighSurrogate - 0xD800u) << 10) + (LowSurrogate - 0xDC00u);
						}
					}
				}
				else if (CodePoint >= 0xDC00u && CodePoint <= 0xDFFFu)
				{
					CodePoint = 0xFFFDu; // a lone low surrogate is replaced
				}
				AppendUtf8(Out, CodePoint);
				break;
			}
			default:
				return false;
			}
		}
		return false;
	}

	[[nodiscard]] bool ParseNumber(double& OutValue)
	{
		SkipWhitespace();
		const std::size_t Start = Cursor;

		if (!AtEnd() && Text[Cursor] == '-')
		{
			++Cursor;
		}
		const std::size_t IntegerStart = Cursor;
		SkipDigits();
		if (Cursor == IntegerStart)
		{
			return false;
		}

		if (!AtEnd() && Text[Cursor] == '.')
		{
			++Cursor;
			const std::size_t FractionStart = Cursor;
			SkipDigits();
			if (Cursor == FractionStart)
			{
				return false;
			}
		}

		if (!AtEnd() && (Text[Cursor] == 'e' || Text[Cursor] == 'E'))
		{
			++Cursor;
			if (!AtEnd() && (Text[Cursor] == '+' || Text[Cursor] == '-'))
			{
				++Cursor;
			}
			const std::size_t ExponentStart = Cursor;
			SkipDigits();
			if (Cursor == ExponentStart)
			{
				return false;
			}
		}

		const std::string_view Token = Text.substr(Start, Cursor - Start);
		double                 Parsed = 0.0;
		const auto Result = std::from_chars(Token.data(), Token.data() + Token.size(), Parsed);
		if (Result.ec != std::errc{} || Result.ptr != Token.data() + Token.size())
		{
			return false;
		}
		OutValue = Parsed;
		return true;
	}

	[[nodiscard]] bool SkipValue(int Depth)
	{
		if (Depth > KTagJsonMaxDepth)
		{
			return false;
		}
		SkipWhitespace();
		if (AtEnd())
		{
			return false;
		}

		const char Head = Text[Cursor];
		if (Head == '"')
		{
			std::string Scratch;
			return ParseString(Scratch);
		}
		if (Head == '{')
		{
			++Cursor;
			SkipWhitespace();
			if (Consume('}'))
			{
				return true;
			}
			for (;;)
			{
				std::string Key;
				if (!ParseString(Key))
				{
					return false;
				}
				if (!Consume(':'))
				{
					return false;
				}
				if (!SkipValue(Depth + 1))
				{
					return false;
				}
				SkipWhitespace();
				if (Consume(','))
				{
					continue;
				}
				return Consume('}');
			}
		}
		if (Head == '[')
		{
			++Cursor;
			SkipWhitespace();
			if (Consume(']'))
			{
				return true;
			}
			for (;;)
			{
				if (!SkipValue(Depth + 1))
				{
					return false;
				}
				SkipWhitespace();
				if (Consume(','))
				{
					continue;
				}
				return Consume(']');
			}
		}
		if (Head == 't')
		{
			return ConsumeLiteral("true");
		}
		if (Head == 'f')
		{
			return ConsumeLiteral("false");
		}
		if (Head == 'n')
		{
			return ConsumeLiteral("null");
		}

		double Scratch = 0.0;
		return ParseNumber(Scratch);
	}

	[[nodiscard]] bool ParseStringArray(std::vector<std::string>& OutNames)
	{
		if (!Consume('['))
		{
			return false;
		}
		SkipWhitespace();
		if (Consume(']'))
		{
			return true;
		}
		for (;;)
		{
			std::string Name;
			if (!ParseString(Name))
			{
				return false;
			}
			OutNames.push_back(std::move(Name));

			SkipWhitespace();
			if (Consume(','))
			{
				continue;
			}
			return Consume(']');
		}
	}

	std::string_view Text;
	std::size_t      Cursor = 0;
};

/// @brief The anonymous `GameplayTags` module: `IModule` + `IGameplayTagService`.
class FGameplayTagsModule final
	: public Maho::IModule
	, public Maho::IGameplayTagService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IGameplayTagService ───────────────────────────────────────────────────────────────────
	[[nodiscard]] FGameplayTag RegisterTag(std::string_view DotPath) override;
	[[nodiscard]] FGameplayTag FindTag(std::string_view DotPath) const override;
	[[nodiscard]] std::string   GetTagName(FGameplayTag Tag) const override;
	[[nodiscard]] FGameplayTag  GetParentTag(FGameplayTag Tag) const override;
	[[nodiscard]] std::size_t   GetRegisteredTagCount() const override;

	[[nodiscard]] bool MatchesTag(FGameplayTag Child, FGameplayTag Parent) const override;
	[[nodiscard]] bool ContainerMatchesAny(const FGameplayTagContainer& Container,
		const FGameplayTagContainer& Other) const override;
	[[nodiscard]] bool ContainerMatchesAll(const FGameplayTagContainer& Container,
		const FGameplayTagContainer& Other) const override;
	[[nodiscard]] bool EvaluateQuery(const FGameplayTagContainer& Container,
		const FGameplayTagQuery& Query) const override;

	[[nodiscard]] std::string ExportTagsJson() const override;
	[[nodiscard]] bool        ImportTagsJson(std::string_view Json) override;
	void                      Clear() override;

private:
	/// @brief Registers one path plus every missing ancestor; the caller holds the exclusive lock.
	[[nodiscard]] FGameplayTag RegisterTagUnlocked(std::string_view DotPath);

	/// @brief Parent-chain walk by raw IDs; the caller holds the shared lock.
	[[nodiscard]] bool MatchesTagUnlocked(std::uint64_t ChildId, std::uint64_t ParentId) const;

	/// @brief "Is any owned tag a descendant (or equal) of `RequiredId`?"; the caller holds the lock.
	[[nodiscard]] bool HasTagInContainerUnlocked(const FGameplayTagContainer& Container,
		std::uint64_t RequiredId) const;

	/// @brief Query evaluation without locking; the caller holds the shared lock.
	[[nodiscard]] bool EvaluateQueryUnlocked(const FGameplayTagContainer& Container,
		const FGameplayTagQuery& Query) const;

	mutable std::shared_mutex                     Mutex;
	std::unordered_map<std::uint64_t, FTagRecord> Tags;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FGameplayTagsModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetGameplayTagService() != nullptr)
	{
		MAHO_LOG_ERROR("GameplayTags", "an IGameplayTagService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IGameplayTagService>(this))
	{
		MAHO_LOG_ERROR("GameplayTags", "the IGameplayTagService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("GameplayTags", "hierarchical gameplay tag service installed (dot paths + parent chains)");
	return true;
}

void FGameplayTagsModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IGameplayTagService>(this);

	const std::unique_lock Lock(Mutex);
	Tags.clear();

	MAHO_LOG_INFO("GameplayTags", "gameplay tag service shut down (every registered path released)");
}

// ── registration ─────────────────────────────────────────────────────────────────────────────────

FGameplayTag FGameplayTagsModule::RegisterTagUnlocked(std::string_view DotPath)
{
	if (!IsValidTagPath(DotPath))
	{
		return FGameplayTag{};
	}

	std::uint64_t ParentId = 0;
	std::string   Prefix;
	Prefix.reserve(DotPath.size());

	std::size_t SegmentStart = 0;
	while (SegmentStart < DotPath.size())
	{
		const std::size_t DotIndex   = DotPath.find('.', SegmentStart);
		const std::size_t SegmentEnd = (DotIndex == std::string_view::npos) ? DotPath.size() : DotIndex;

		Prefix.assign(DotPath.substr(0, SegmentEnd));
		const std::uint64_t Id = Maho::MakeGameplayTagId(Prefix);
		if (Tags.find(Id) == Tags.end())
		{
			Tags.emplace(Id, FTagRecord{ Prefix, ParentId });
		}
		ParentId = Id;

		if (SegmentEnd >= DotPath.size())
		{
			break;
		}
		SegmentStart = SegmentEnd + 1;
	}

	return FGameplayTag{ ParentId };
}

FGameplayTag FGameplayTagsModule::RegisterTag(std::string_view DotPath)
{
	const std::unique_lock Lock(Mutex);
	return RegisterTagUnlocked(DotPath);
}

FGameplayTag FGameplayTagsModule::FindTag(std::string_view DotPath) const
{
	if (!IsValidTagPath(DotPath))
	{
		return FGameplayTag{};
	}

	const std::uint64_t Id = Maho::MakeGameplayTagId(DotPath);
	const std::shared_lock Lock(Mutex);
	return Tags.find(Id) == Tags.end() ? FGameplayTag{} : FGameplayTag{ Id };
}

// ── introspection ────────────────────────────────────────────────────────────────────────────────

std::string FGameplayTagsModule::GetTagName(FGameplayTag Tag) const
{
	if (!Tag.IsValid())
	{
		return std::string();
	}

	const std::shared_lock Lock(Mutex);
	const auto             Iterator = Tags.find(Tag.Id);
	return Iterator == Tags.end() ? std::string() : Iterator->second.Name;
}

FGameplayTag FGameplayTagsModule::GetParentTag(FGameplayTag Tag) const
{
	if (!Tag.IsValid())
	{
		return FGameplayTag{};
	}

	const std::shared_lock Lock(Mutex);
	const auto             Iterator = Tags.find(Tag.Id);
	if (Iterator == Tags.end())
	{
		return FGameplayTag{};
	}
	return FGameplayTag{ Iterator->second.ParentId };
}

std::size_t FGameplayTagsModule::GetRegisteredTagCount() const
{
	const std::shared_lock Lock(Mutex);
	return Tags.size();
}

// ── matching ─────────────────────────────────────────────────────────────────────────────────────

bool FGameplayTagsModule::MatchesTagUnlocked(std::uint64_t ChildId, std::uint64_t ParentId) const
{
	if (ChildId == 0 || ParentId == 0)
	{
		return false;
	}

	std::uint64_t CurrentId = ChildId;
	for (std::size_t Depth = 0; Depth < Maho::KGameplayTagMaxChainDepth; ++Depth)
	{
		if (CurrentId == ParentId)
		{
			return true;
		}

		const auto Iterator = Tags.find(CurrentId);
		if (Iterator == Tags.end() || Iterator->second.ParentId == 0)
		{
			return false;
		}
		CurrentId = Iterator->second.ParentId;
	}
	return false;
}

bool FGameplayTagsModule::HasTagInContainerUnlocked(const FGameplayTagContainer& Container,
	std::uint64_t RequiredId) const
{
	for (const FGameplayTag Owned : Container.GetTags())
	{
		if (MatchesTagUnlocked(Owned.Id, RequiredId))
		{
			return true;
		}
	}
	return false;
}

bool FGameplayTagsModule::MatchesTag(FGameplayTag Child, FGameplayTag Parent) const
{
	const std::shared_lock Lock(Mutex);
	return MatchesTagUnlocked(Child.Id, Parent.Id);
}

bool FGameplayTagsModule::ContainerMatchesAny(const FGameplayTagContainer& Container,
	const FGameplayTagContainer& Other) const
{
	const std::shared_lock Lock(Mutex);
	for (const FGameplayTag Child : Container.GetTags())
	{
		for (const FGameplayTag Parent : Other.GetTags())
		{
			if (MatchesTagUnlocked(Child.Id, Parent.Id))
			{
				return true;
			}
		}
	}
	return false;
}

bool FGameplayTagsModule::ContainerMatchesAll(const FGameplayTagContainer& Container,
	const FGameplayTagContainer& Other) const
{
	const std::shared_lock Lock(Mutex);
	for (const FGameplayTag Required : Other.GetTags())
	{
		if (!HasTagInContainerUnlocked(Container, Required.Id))
		{
			return false;
		}
	}
	return true;
}

bool FGameplayTagsModule::EvaluateQueryUnlocked(const FGameplayTagContainer& Container,
	const FGameplayTagQuery& Query) const
{
	// A closed-form reduction instead of three near-identical loops: `Any` is "not none", `All` is "no
	// missing", and `No` is "none", so the three share the per-required-tag predicate.
	bool bResult = false;
	switch (Query.ExprType)
	{
	case EGameplayTagQueryExprType::AnyTagsMatch:
	{
		bool bAnyMatched = false;
		for (const FGameplayTag Required : Query.Tags.GetTags())
		{
			if (HasTagInContainerUnlocked(Container, Required.Id))
			{
				bAnyMatched = true;
				break;
			}
		}
		bResult = bAnyMatched;
		break;
	}
	case EGameplayTagQueryExprType::AllTagsMatch:
	{
		bool bAllMatched = true;
		for (const FGameplayTag Required : Query.Tags.GetTags())
		{
			if (!HasTagInContainerUnlocked(Container, Required.Id))
			{
				bAllMatched = false;
				break;
			}
		}
		bResult = bAllMatched;
		break;
	}
	case EGameplayTagQueryExprType::NoTagsMatch:
	{
		bool bNoneMatched = true;
		for (const FGameplayTag Required : Query.Tags.GetTags())
		{
			if (HasTagInContainerUnlocked(Container, Required.Id))
			{
				bNoneMatched = false;
				break;
			}
		}
		bResult = bNoneMatched;
		break;
	}
	}
	return bResult;
}

bool FGameplayTagsModule::EvaluateQuery(const FGameplayTagContainer& Container,
	const FGameplayTagQuery& Query) const
{
	const std::shared_lock Lock(Mutex);
	return EvaluateQueryUnlocked(Container, Query);
}

// ── persistence ──────────────────────────────────────────────────────────────────────────────────

std::string FGameplayTagsModule::ExportTagsJson() const
{
	std::vector<std::string> Names;
	{
		const std::shared_lock Lock(Mutex);
		Names.reserve(Tags.size());
		for (const auto& Pair : Tags)
		{
			Names.push_back(Pair.second.Name);
		}
	}
	// Sorted OUTSIDE the lock: byte-wise order is the only iteration order that is guaranteed to be a
	// pure function of the tag set, and sorting a copy keeps the lock hold time O(n) with no I/O.
	std::sort(Names.begin(), Names.end());

	std::string Json;
	Json.append("{\n  \"FormatVersion\": ");
	Json.append(std::to_string(KTagJsonFormatVersion));
	Json.append(",\n  \"Tags\": [");

	if (!Names.empty())
	{
		Json.push_back('\n');
		for (std::size_t Index = 0; Index < Names.size(); ++Index)
		{
			Json.append("    ");
			AppendJsonString(Json, Names[Index]);
			if (Index + 1 < Names.size())
			{
				Json.push_back(',');
			}
			Json.push_back('\n');
		}
		Json.append("  ");
	}

	Json.append("]\n}\n");
	return Json;
}

bool FGameplayTagsModule::ImportTagsJson(std::string_view Json)
{
	std::vector<std::string> Names;
	FTagJsonReader           Reader(Json);
	if (!Reader.Parse(Names))
	{
		MAHO_LOG_ERROR("GameplayTags", "the tag document was rejected: malformed or unsupported JSON");
		return false;
	}
	for (const std::string& Name : Names)
	{
		if (!IsValidTagPath(Name))
		{
			MAHO_LOG_ERROR("GameplayTags", "the tag document was rejected: a path violates the character rules");
			return false;
		}
	}

	const std::unique_lock Lock(Mutex);
	Tags.clear();
	for (const std::string& Name : Names)
	{
		(void)RegisterTagUnlocked(Name);
	}
	return true;
}

void FGameplayTagsModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Tags.clear();
}

} // namespace

// No runtime dependency: the service is a hash map plus pure value logic, so it installs FIRST in any
// batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KGameplayTagsDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FGameplayTagsModule, "GameplayTags", KGameplayTagsDependencies)
