/// @file
/// @brief Wave 2C.1 -- PURE-MECHANISM MSDF vector font machinery: UTF-8 decoding, grapheme clusters,
///        a multi-level fallback chain, a 3-channel signed-distance glyph atlas with an exact reference
///        rasterizer, a `median(r, g, b)` / `fwidth` sampling core, and UAX#14-lite line breaking.
/// @note This header is deliberately ZERO third-party: no `<imgui.h>`, no FreeType, no stb_truetype and
///       no font file parser. `UI.dll` compiles it into a DLL whose PE import table contains nothing but
///       `MahoCore.dll`, the CRT and `KERNEL32.dll`, and the same header is what a headless acceptance
///       suite can drive with NO device, NO window and NO plugin at all.
/// @note The BUILT-IN faces are PROCEDURAL reference faces, and that is the honest description of them:
///       `ProceduralLatin` is a 16 x 16 ink box baked from a compact embedded bitmap (a real 5 x 7
///       pixel-font lineage, packed as base64 so the table stays readable), `ProceduralCjk` synthesizes
///       a deterministic ideograph skeleton from the codepoint itself, and `ProceduralSymbol` emits
///       analytic geometry. They exist so the WHOLE chain -- encode -> decode -> outline -> 3-channel
///       distance field -> median sample -> line break -- is real, tested machinery rather than a stub.
///       A project that wants real typefaces swaps a face PROVIDER in; not one line of the mechanism
///       above changes, because a face is only ever "(codepoint -> closed contours + advance)".
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 1. Codepoints, UTF-8 and grapheme clusters
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The one codepoint a decoder substitutes for a malformed sequence (Unicode's REPLACEMENT CHAR).
inline constexpr std::uint32_t KUIFontReplacementCodepoint = 0xFFFDu;

/// @brief The em box the built-in faces describe, in font units (a glyph cell is `16 x 16` units).
inline constexpr std::uint32_t KUIFontEmUnits = 16u;

/// @brief Distance from the em-box top to the baseline, in font units (the other 4 units are descender).
inline constexpr std::uint32_t KUIFontBaselineUnits = 12u;

/// @brief One decoded codepoint plus the exact number of bytes it occupied.
struct FUIUtf8Codepoint
{
	std::uint32_t Codepoint  = 0u;
	std::uint32_t ByteLength = 0u;
	/// @brief `false` = a malformed sequence was replaced by `KUIFontReplacementCodepoint`.
	bool          bValid     = false;
};

/// @brief Decodes ONE UTF-8 sequence starting at `Offset`.
///
/// Overlong forms, surrogates and values above U+10FFFF are rejected (one replacement char, one byte
/// consumed), so a decoder can never emit a codepoint that is not encodable again.
[[nodiscard]] inline FUIUtf8Codepoint UIDecodeUtf8(std::string_view Text, std::size_t Offset) noexcept
{
	FUIUtf8Codepoint Result;
	if (Offset >= Text.size())
	{
		return Result; // `ByteLength == 0` = "past the end", not a malformed sequence
	}

	const std::uint32_t Lead = static_cast<std::uint8_t>(Text[Offset]);
	if (Lead < 0x80u)
	{
		Result.Codepoint  = Lead;
		Result.ByteLength = 1u;
		Result.bValid     = true;
		return Result;
	}

	std::uint32_t Needed = 0u;
	std::uint32_t Value  = 0u;
	std::uint32_t Lowest = 0u;
	if ((Lead & 0xE0u) == 0xC0u)
	{
		Needed = 1u;
		Value  = Lead & 0x1Fu;
		Lowest = 0x80u;
	}
	else if ((Lead & 0xF0u) == 0xE0u)
	{
		Needed = 2u;
		Value  = Lead & 0x0Fu;
		Lowest = 0x800u;
	}
	else if ((Lead & 0xF8u) == 0xF0u)
	{
		Needed = 3u;
		Value  = Lead & 0x07u;
		Lowest = 0x10000u;
	}
	else
	{
		Result.Codepoint  = KUIFontReplacementCodepoint;
		Result.ByteLength = 1u;
		return Result;
	}

	if (Offset + Needed >= Text.size())
	{
		// Not enough continuation bytes left: consume what is there, one byte at a time, so a truncated
		// sequence can never make a decoder and an encoder disagree about how long it was.
		Result.Codepoint  = KUIFontReplacementCodepoint;
		Result.ByteLength = 1u;
		return Result;
	}

	for (std::uint32_t Index = 1u; Index <= Needed; ++Index)
	{
		const std::uint32_t Trail = static_cast<std::uint8_t>(Text[Offset + Index]);
		if ((Trail & 0xC0u) != 0x80u)
		{
			Result.Codepoint  = KUIFontReplacementCodepoint;
			Result.ByteLength = 1u;
			return Result;
		}
		Value = (Value << 6u) | (Trail & 0x3Fu);
	}

	if (Value < Lowest || Value > 0x10FFFFu || (Value >= 0xD800u && Value <= 0xDFFFu))
	{
		Result.Codepoint  = KUIFontReplacementCodepoint;
		Result.ByteLength = 1u;
		return Result;
	}

	Result.Codepoint  = Value;
	Result.ByteLength = Needed + 1u;
	Result.bValid     = true;
	return Result;
}

/// @brief Appends `Codepoint` as UTF-8 (a value above U+10FFFF encodes as the replacement char).
inline void UIAppendUtf8(std::string& Out, std::uint32_t Codepoint)
{
	if (Codepoint > 0x10FFFFu || (Codepoint >= 0xD800u && Codepoint <= 0xDFFFu))
	{
		Codepoint = KUIFontReplacementCodepoint;
	}

	if (Codepoint < 0x80u)
	{
		Out.push_back(static_cast<char>(Codepoint));
	}
	else if (Codepoint < 0x800u)
	{
		Out.push_back(static_cast<char>(0xC0u | (Codepoint >> 6u)));
		Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
	}
	else if (Codepoint < 0x10000u)
	{
		Out.push_back(static_cast<char>(0xE0u | (Codepoint >> 12u)));
		Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 6u) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
	}
	else
	{
		Out.push_back(static_cast<char>(0xF0u | (Codepoint >> 18u)));
		Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 12u) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 6u) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
	}
}

/// @brief `true` = a combining mark / variation selector / ZWJ / emoji modifier (a grapheme extender).
///
/// This is the property that makes "a grapheme cluster is never split by a line break" implementable
/// without a full UAX#29 table: `e` + U+0301 and `👨` + ZWJ + `👩` must stay indivisible.
[[nodiscard]] inline bool UIIsGraphemeExtender(std::uint32_t Codepoint) noexcept
{
	return (Codepoint >= 0x0300u && Codepoint <= 0x036Fu)   // combining diacritical marks
		|| (Codepoint >= 0x0483u && Codepoint <= 0x0489u)
		|| (Codepoint >= 0x0591u && Codepoint <= 0x05BDu)
		|| (Codepoint >= 0x0610u && Codepoint <= 0x061Au)
		|| (Codepoint >= 0x064Bu && Codepoint <= 0x065Fu)
		|| (Codepoint >= 0x0670u && Codepoint <= 0x0670u)
		|| (Codepoint >= 0x06D6u && Codepoint <= 0x06DCu)
		|| (Codepoint >= 0x0900u && Codepoint <= 0x0903u)
		|| (Codepoint >= 0x093Au && Codepoint <= 0x094Fu)
		|| (Codepoint >= 0x1AB0u && Codepoint <= 0x1AFFu)   // combining diacritical marks extended
		|| (Codepoint >= 0x1DC0u && Codepoint <= 0x1DFFu)   // combining diacritical marks supplement
		|| (Codepoint >= 0x200Du && Codepoint <= 0x200Du)   // zero-width joiner
		|| (Codepoint >= 0x20D0u && Codepoint <= 0x20FFu)   // combining marks for symbols
		|| (Codepoint >= 0xFE00u && Codepoint <= 0xFE0Fu)   // variation selectors
		|| (Codepoint >= 0xFE20u && Codepoint <= 0xFE2Fu)   // combining half marks
		|| (Codepoint >= 0x1F3FBu && Codepoint <= 0x1F3FFu) // emoji skin-tone modifiers
		|| (Codepoint >= 0xE0100u && Codepoint <= 0xE01EFu); // variation selectors supplement
}

/// @brief Number of BYTES the grapheme cluster starting at `Offset` occupies (0 past the end).
///
/// A cluster is one base codepoint plus every trailing extender, plus the codepoint AFTER a ZWJ (an
/// emoji family sequence), which is exactly the unit a line breaker and a cursor must never split.
[[nodiscard]] inline std::uint32_t UIGetGraphemeClusterBytes(std::string_view Text,
	std::size_t Offset) noexcept
{
	const FUIUtf8Codepoint First = UIDecodeUtf8(Text, Offset);
	if (First.ByteLength == 0u)
	{
		return 0u;
	}

	std::uint32_t Total    = First.ByteLength;
	std::size_t   Cursor   = Offset + First.ByteLength;
	bool          bJoinNext = false;

	while (Cursor < Text.size())
	{
		const FUIUtf8Codepoint Next = UIDecodeUtf8(Text, Cursor);
		if (Next.ByteLength == 0u)
		{
			break;
		}
		if (UIIsGraphemeExtender(Next.Codepoint))
		{
			bJoinNext = (Next.Codepoint == 0x200Du);
			Total += Next.ByteLength;
			Cursor += Next.ByteLength;
			continue;
		}
		if (bJoinNext)
		{
			// The codepoint right after a ZWJ belongs to the same cluster (one emoji, one grapheme).
			bJoinNext = false;
			Total += Next.ByteLength;
			Cursor += Next.ByteLength;
			continue;
		}
		break;
	}
	return Total;
}

/// @brief The UAX#14-lite break class of one codepoint (enough of #14 to break real UI text).
enum class EUILineBreakClassType : std::uint8_t
{
	/// @brief Hard line feed (`\n`, `\r`, U+2028 / U+2029): unconditionally a new line.
	Mandatory = 0,
	/// @brief A space that is a break OPPORTUNITY and is swallowed at the end of a line.
	Space,
	/// @brief An ideograph / kana: breaks are allowed on BOTH sides (no spaces in CJK text).
	Ideograph,
	/// @brief An opening bracket / quote: never leave it dangling at the end of a line.
	OpenPunctuation,
	/// @brief A closing bracket / comma / period: never let it start a line.
	ClosePunctuation,
	/// @brief A word character: breaks are only allowed at a space or an ideograph boundary.
	Word,
	/// @brief A zero-width joiner / combining mark: transparent, inherits its neighbour's decision.
	Transparent,
};

/// @brief Classifies one codepoint for line breaking.
[[nodiscard]] inline EUILineBreakClassType UIGetLineBreakClass(std::uint32_t Codepoint) noexcept
{
	if (Codepoint == 0x0Au || Codepoint == 0x0Du || Codepoint == 0x2028u || Codepoint == 0x2029u)
	{
		return EUILineBreakClassType::Mandatory;
	}
	if (Codepoint == 0x20u || Codepoint == 0x09u || Codepoint == 0x1680u
		|| (Codepoint >= 0x2000u && Codepoint <= 0x200Au) || Codepoint == 0x205Fu
		|| Codepoint == 0x3000u || Codepoint == 0x00A0u)
	{
		return EUILineBreakClassType::Space;
	}
	if (UIIsGraphemeExtender(Codepoint))
	{
		return EUILineBreakClassType::Transparent;
	}
	// Opening brackets & quotes: never end a line with one of these.
	if (Codepoint == 0x28u || Codepoint == 0x5Bu || Codepoint == 0x7Bu || Codepoint == 0xABu
		|| Codepoint == 0x2018u || Codepoint == 0x201Cu || Codepoint == 0x3008u
		|| Codepoint == 0x300Cu || Codepoint == 0x300Eu || Codepoint == 0x3010u
		|| Codepoint == 0x3014u || Codepoint == 0xFF08u || Codepoint == 0xFF3Bu || Codepoint == 0xFF5Bu)
	{
		return EUILineBreakClassType::OpenPunctuation;
	}
	// Closing brackets, CJK punctuation and the ASCII comma / period: never start a line with one.
	if (Codepoint == 0x29u || Codepoint == 0x5Du || Codepoint == 0x7Du || Codepoint == 0x2Cu
		|| Codepoint == 0x2Eu || Codepoint == 0x3Bu || Codepoint == 0x3Au || Codepoint == 0x21u
		|| Codepoint == 0x3Fu || Codepoint == 0xBBu || Codepoint == 0x2019u || Codepoint == 0x201Du
		|| Codepoint == 0x3001u || Codepoint == 0x3002u || Codepoint == 0x3009u
		|| Codepoint == 0x300Bu || Codepoint == 0x300Du || Codepoint == 0x300Fu
		|| Codepoint == 0x3011u || Codepoint == 0x3015u || Codepoint == 0xFF09u
		|| Codepoint == 0xFF0Cu || Codepoint == 0xFF0Eu || Codepoint == 0xFF1Au || Codepoint == 0xFF1Bu
		|| Codepoint == 0xFF1Fu || Codepoint == 0xFF3Du || Codepoint == 0xFF5Du || Codepoint == 0xFF61u)
	{
		return EUILineBreakClassType::ClosePunctuation;
	}
	// CJK ideographs, kana, fullwidth forms and hangul: break on both sides.
	if ((Codepoint >= 0x2E80u && Codepoint <= 0x303Eu) || (Codepoint >= 0x3041u && Codepoint <= 0x33FFu)
		|| (Codepoint >= 0x3400u && Codepoint <= 0x4DBFu) || (Codepoint >= 0x4E00u && Codepoint <= 0x9FFFu)
		|| (Codepoint >= 0xA000u && Codepoint <= 0xA4CFu) || (Codepoint >= 0xAC00u && Codepoint <= 0xD7A3u)
		|| (Codepoint >= 0xF900u && Codepoint <= 0xFAFFu) || (Codepoint >= 0xFE30u && Codepoint <= 0xFE4Fu)
		|| (Codepoint >= 0xFF01u && Codepoint <= 0xFF60u) || (Codepoint >= 0xFFE0u && Codepoint <= 0xFFE6u)
		|| (Codepoint >= 0x20000u && Codepoint <= 0x2FA1Fu))
	{
		return EUILineBreakClassType::Ideograph;
	}
	return EUILineBreakClassType::Word;
}

/// @brief `true` = a line may be broken BETWEEN `Previous` and `Next`.
///
/// The four rules that matter for real UI text: a break is allowed after a space, on either side of an
/// ideograph, and NEVER before a closing punctuation or after an opening one; a transparent cluster
/// (combining mark / ZWJ) forbids the break entirely.
[[nodiscard]] inline bool UIIsLineBreakAllowed(std::uint32_t Previous, std::uint32_t Next) noexcept
{
	const EUILineBreakClassType Left  = UIGetLineBreakClass(Previous);
	const EUILineBreakClassType Right = UIGetLineBreakClass(Next);

	if (Left == EUILineBreakClassType::Mandatory || Right == EUILineBreakClassType::Mandatory)
	{
		return true;
	}
	if (Left == EUILineBreakClassType::Transparent || Right == EUILineBreakClassType::Transparent)
	{
		return false;
	}
	if (Right == EUILineBreakClassType::ClosePunctuation
		|| Right == EUILineBreakClassType::OpenPunctuation)
	{
		return false;
	}
	if (Left == EUILineBreakClassType::OpenPunctuation)
	{
		return false;
	}
	if (Left == EUILineBreakClassType::Space)
	{
		return true;
	}
	if (Left == EUILineBreakClassType::Ideograph || Right == EUILineBreakClassType::Ideograph)
	{
		return true;
	}
	return false; // two word characters: a break here would split a word
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 2. Faces -- the multi-level fallback chain
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which PROCEDURAL provider draws a face's outlines (`Type`: which type of face this is).
enum class EUIFontFaceType : std::uint8_t
{
	/// @brief The embedded 16 x 16 ink face covering printable ASCII (U+0020..U+007E).
	ProceduralLatin = 0,
	/// @brief A deterministic ideograph skeleton synthesized from the codepoint (full-width advance).
	ProceduralCjk   = 1,
	/// @brief Analytic geometry (circle / diamond / box / arrow) for symbols and punctuation.
	ProceduralSymbol = 2,
};

/// @brief Which pixel encoding a renderer's font texture carries.
enum class EUIFontRasterType : std::uint8_t
{
	/// @brief The classic single-channel coverage atlas (what ImGui's own builder produces).
	Alpha8 = 0,
	/// @brief The 3-channel signed distance field atlas (`median(r, g, b)` + `fwidth` in the shader).
	Msdf   = 1,
};

/// @brief One inclusive codepoint range a face covers.
struct FUIUnicodeRange
{
	std::uint32_t First = 0u;
	std::uint32_t Last  = 0u;

	[[nodiscard]] constexpr bool Contains(std::uint32_t Codepoint) const noexcept
	{
		return Codepoint >= First && Codepoint <= Last;
	}
};

/// @brief One face of the fallback chain: its provider, its coverage and its own metrics.
struct FUIFontFaceDesc
{
	std::string                  Name;
	EUIFontFaceType              FaceType = EUIFontFaceType::ProceduralLatin;
	std::vector<FUIUnicodeRange> Coverage;
	/// @brief Font-unit advance of a full-width glyph (ideographs / symbols); Latin uses the table.
	std::uint32_t                FullWidthUnits = KUIFontEmUnits;
	/// @brief `true` = the glyphs of this face sit on the baseline like Latin (kana, symbols, digits).
	bool                         bAlignedToBaseline = true;
};

/// @brief The DEFAULT three-level chain: Latin -> CJK -> symbol/arrow/punctuation.
///
/// Level order IS priority: the first face whose coverage contains a codepoint wins, so a producer that
/// wants its own title face prepends it (or calls `SetFontFallbackFaces`) and nothing else changes.
[[nodiscard]] inline std::vector<FUIFontFaceDesc> UIMakeDefaultFontFallbackChain()
{
	std::vector<FUIFontFaceDesc> Faces;

	FUIFontFaceDesc Latin;
	Latin.Name       = "Maho.Latin16";
	Latin.FaceType   = EUIFontFaceType::ProceduralLatin;
	Latin.Coverage.push_back(FUIUnicodeRange{ 0x0020u, 0x007Eu });
	Faces.push_back(std::move(Latin));

	FUIFontFaceDesc Cjk;
	Cjk.Name       = "Maho.Cjk16";
	Cjk.FaceType   = EUIFontFaceType::ProceduralCjk;
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0x3000u, 0x303Fu }); // CJK punctuation
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0x3040u, 0x30FFu }); // hiragana + katakana
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0x3400u, 0x4DBFu }); // CJK extension A
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0x4E00u, 0x9FFFu }); // CJK unified ideographs
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0xF900u, 0xFAFFu }); // CJK compatibility ideographs
	Cjk.Coverage.push_back(FUIUnicodeRange{ 0xFF01u, 0xFF60u }); // full-width forms
	Faces.push_back(std::move(Cjk));

	FUIFontFaceDesc Symbol;
	Symbol.Name     = "Maho.Symbol16";
	Symbol.FaceType = EUIFontFaceType::ProceduralSymbol;
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x00A1u, 0x00FFu }); // Latin-1 punctuation / accents
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x2000u, 0x206Fu }); // general punctuation
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x2190u, 0x21FFu }); // arrows
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x2200u, 0x22FFu }); // mathematical operators
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x25A0u, 0x25FFu }); // geometric shapes
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0x2600u, 0x26FFu }); // miscellaneous symbols
	Symbol.Coverage.push_back(FUIUnicodeRange{ 0xFFE0u, 0xFFE6u }); // full-width signs
	Faces.push_back(std::move(Symbol));

	return Faces;
}

/// @brief Index of the FIRST face in the chain that covers `Codepoint` (`-1` when the chain misses it).
[[nodiscard]] inline std::int32_t UIFindFaceIndex(const std::vector<FUIFontFaceDesc>& Faces,
	std::uint32_t Codepoint) noexcept
{
	for (std::size_t Index = 0; Index < Faces.size(); ++Index)
	{
		for (const FUIUnicodeRange& Range : Faces[Index].Coverage)
		{
			if (Range.Contains(Codepoint))
			{
				return static_cast<std::int32_t>(Index);
			}
		}
	}
	return -1;
}

// ── The embedded ASCII ink table (`ProceduralLatin`) ────────────────────────────────────────────────

namespace UIFontDetail
{

/// @brief One embedded ASCII glyph: a 16 x 16 ink box packed as base64 plus its advance in font units.
///
/// 256 bits (16 rows, MSB = leftmost column) pack into 43 base64 characters, which keeps the whole
/// printable-ASCII table readable in source while every bit is data, not a comment.
struct FUIBuiltinLatinGlyph
{
	const char*   Packed       = nullptr;
	std::uint8_t  AdvanceUnits = 0u;
};

/// @brief The 43-character base64 alphabet the glyph table uses (standard, with `+/`).
inline constexpr const char* KUIBuiltinGlyphAlphabet =
	"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

/// @brief Index of one base64 digit (`-1` for anything else, which the table never contains).
[[nodiscard]] inline int DecodeBuiltinGlyphDigit(char Character) noexcept
{
	for (int Index = 0; Index < 64; ++Index)
	{
		if (KUIBuiltinGlyphAlphabet[Index] == Character)
		{
			return Index;
		}
	}
	return -1;
}

// clang-format off
/// @brief U+0020 .. U+007E, one entry per printable ASCII codepoint (index = codepoint - 0x20).
inline constexpr FUIBuiltinLatinGlyph KUIBuiltinLatinGlyphs[95] = {
	{ "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",  4u }, // U+0020 SPACE
	{ "AABgAGAAYABgAGAAYABgAGAAAABgAGAAAAAAAAAAAAA",  4u }, // U+0021 EXCLAMATION
	{ "aABoAGgAaAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",  6u }, // U+0022 QUOTATION
	{ "AAAKABoAGgA/AD8AFAB+AH4ALAAoACgAAAAAAAAAAAA",  9u }, // U+0023 HASH
	{ "DAA+AGsAaQBoADwAHgAPAAmAaYBrAD8ADAAIAAAAAAA",  9u }, // U+0024 DOLLAR
	{ "AAB4wEyATYBrAHsABgAN4A9gGyAzIDHgAAAAAAAAAAA", 12u }, // U+0025 PERCENT
	{ "AAA+ADAAYABhgDGAH8BxgGGAYYBhgD+AAAAAAAAAAAA", 10u }, // U+0026 AMPERSAND
	{ "QABAAEAAQAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",  3u }, // U+0027 APOSTROPHE
	{ "EAAwACAAIABgAGAAYABgAGAAIAAgADAAEAAAAAAAAAA",  5u }, // U+0028 LEFT PAREN
	{ "QABgACAAIAAgACAAIAAgACAAIABgAEAAQAAAAAAAAAA",  5u }, // U+0029 RIGHT PAREN
	{ "AAAAAAAAAAAIAAgAagA+ABwANgAAAAAAAAAAAAAAAAA",  9u }, // U+002A ASTERISK
	{ "AAAAAAAACAAIAAgAfwB/AAgACAAIAAAAAAAAAAAAAAA",  9u }, // U+002B PLUS
	{ "AAAAAAAAAAAAAAAAAAAAAAAAAABAAMAAwACAAAAAAAA",  4u }, // U+002C COMMA
	{ "AAAAAAAAAAAAAAAAAADwAAAAAAAAAAAAAAAAAAAAAAA",  4u }, // U+002D HYPHEN
	{ "AAAAAAAAAAAAAAAAAAAAAAAAAABAAOAAAAAAAAAAAAA",  4u }, // U+002E FULL STOP
	{ "CAAYABAAEAAwACAAIABgAEAAQADAAIAAgAAAAAAAAAA",  5u }, // U+002F SOLIDUS
	{ "AAA+AGMAYYBhgEGAQYBBgGGAYYBjAD4AAAAAAAAAAAA",  9u }, // U+0030 0
	{ "AAAOAD4ANgAGAAYABgAGAAYABgAGAAYAAAAAAAAAAAA",  9u }, // U+0031 1
	{ "AAA/ADMAYYABgAMABwAOABwAGAAwAH+AAAAAAAAAAAA",  9u }, // U+0032 2
	{ "AAA/AGMAYQADAAcADgADAAGAQYBjAD4AAAAAAAAAAAA",  9u }, // U+0033 3
	{ "AAAHAAcADwAbABMAMwBjAP+AAwADAAMAAAAAAAAAAAA",  9u }, // U+0034 4
	{ "AAA/AGAAYABgAH4AYwBBgAGAYYBjAD4AAAAAAAAAAAA",  9u }, // U+0035 5
	{ "AAA/ACMAYQBsAH8AYwBhgEGAYYBjAD4AAAAAAAAAAAA",  9u }, // U+0036 6
	{ "AAB/gAMAAwAGAAYADAAMABgAGAAwACAAAAAAAAAAAAA",  9u }, // U+0037 7
	{ "AAA+AGMAYQBjADcAPgBjAGGAYYBjAD8AAAAAAAAAAAA",  9u }, // U+0038 8
	{ "AAA+AGMAYQBBgGGAY4A/gAEAYwBjAD4AAAAAAAAAAAA",  9u }, // U+0039 9
	{ "AAAAAAAAQADgAAAAAAAAAAAAAABAAOAAAAAAAAAAAAA",  4u }, // U+003A COLON
	{ "AAAAAAAAQADgAAAAAAAAAAAAAADAAMAAwACAAAAAAAA",  4u }, // U+003B SEMICOLON
	{ "AAAAAAAAAAABAAcAHAAwADgADgADAAAAAAAAAAAAAAA",  9u }, // U+003C LESS THAN
	{ "AAAAAAAAAAAAAH8AAAAAAH8AAAAAAAAAAAAAAAAAAAA",  9u }, // U+003D EQUALS
	{ "AAAAAAAAAABAAHAAHAADAAYAOABgAAAAAAAAAAAAAAA",  9u }, // U+003E GREATER THAN
	{ "AAB+AGYAwwADAAYADAAYABgAAAAYABgAAAAAAAAAAAA",  8u }, // U+003F QUESTION
	{ "AAAHwB7gMDBnUE/YTNhY2FiQXbBu4GAAP8APgAAAAAA", 14u }, // U+0040 COMMERCIAL AT
	{ "AAAOAA4AGgAbABMAMQA/gGGAYIBgwMDAAAAAAAAAAAA", 10u }, // U+0041 A
	{ "AAB/AGGAYYBhgH8AfwBhgGCAYYBhgH8AAAAAAAAAAAA", 10u }, // U+0042 B
	{ "AAAfgDDAYEBgQGAAQABgAGBAYMAwwB+AAAAAAAAAAAA", 11u }, // U+0043 C
	{ "AAB/AGHAYMBgYGBgYGBgYGBgYMBhgH8AAAAAAAAAAAA", 11u }, // U+0044 D
	{ "AAB/gGAAYABgAGAAfwBgAGAAYABgAH+AAAAAAAAAAAA",  9u }, // U+0045 E
	{ "AAB/gGAAYABgAGAAfwBgAGAAYABgAGAAAAAAAAAAAAA",  9u }, // U+0046 F
	{ "AAAfgDDAYMBgQGAAQcBjwGBAYMAxwB9AAAAAAAAAAAA", 11u }, // U+0047 G
	{ "AABgYGBgYGBgYGBgf+BgYGBgYGBgYGBgAAAAAAAAAAA", 12u }, // U+0048 H
	{ "AABgAGAAYABgAGAAYABgAGAAYABgAGAAAAAAAAAAAAA",  4u }, // U+0049 I
	{ "AAADAAMAAwADAAMAAwADAGMAYwBjAD4AAAAAAAAAAAA",  9u }, // U+004A J
	{ "AABgwGGAYwBmAGwAeAB8AGYAYwBjgGHAAAAAAAAAAAA", 10u }, // U+004B K
	{ "AABgAGAAYABgAGAAYABgAGAAYABgAH+AAAAAAAAAAAA",  9u }, // U+004C L
	{ "AABwOHh4eHh4eGxYbNhs2GSYZ5hnmGMYAAAAAAAAAAA", 14u }, // U+004D M
	{ "AABwQHhAeEBsQGxAZkBmQGNAY8BhwGDAAAAAAAAAAAA", 11u }, // U+004E N
	{ "AAAfgDDAYGBgYGBgQCBgYGBgYGAwwB+AAAAAAAAAAAA", 12u }, // U+004F O
	{ "AAB/AGGAYYBggGGAf4B+AGAAYABgAGAAAAAAAAAAAAA", 10u }, // U+0050 P
	{ "AAAfgDDAYGBgYGBgQCBgYGBgYGAwwB/gAGAAAAAAAAA", 12u }, // U+0051 Q
	{ "AAB/AGGAYYBggGGAfwBjAGGAYYBhgGCAAAAAAAAAAAA", 10u }, // U+0052 R
	{ "AAA/AGMAYYBgADwAHwADgAGAYYBhgD8AAAAAAAAAAAA",  9u }, // U+0053 S
	{ "AAD/wAwADAAMAAwADAAMAAwADAAMAAwAAAAAAAAAAAA", 10u }, // U+0054 T
	{ "AABgwGDAYMBgwGDAYMBgwGDAYMAxgB+AAAAAAAAAAAA", 11u }, // U+0055 U
	{ "AABAwGDAYIAhgDGAMQATABsAGgAOAA4AAAAAAAAAAAA", 10u }, // U+0056 V
	{ "AADBhmOGY8ZixGbMNkw2aDRoPHgcOBgwAAAAAAAAAAA", 15u }, // U+0057 W
	{ "AABgwGGAMwAbAB4ADAAeABsAMwBhgGDAAAAAAAAAAAA", 10u }, // U+0058 X
	{ "AABAgGGAMwAzAB4AHgAMAAwADAAMAAwAAAAAAAAAAAA", 10u }, // U+0059 Y
	{ "AAB/gAGAAwAGAAYADAAYADAAMABgAH+AAAAAAAAAAAA",  9u }, // U+005A Z
	{ "YABgAGAAYABgAGAAYABgAGAAYABgAGAAcAAAAAAAAAA",  5u }, // U+005B LEFT BRACKET
	{ "gACAAMAAQABAAGAAIAAgADAAEAAQABgACAAAAAAAAAA",  5u }, // U+005C REVERSE SOLIDUS
	{ "IAAgACAAIAAgACAAIAAgACAAIAAgACAAYAAAAAAAAAA",  5u }, // U+005D RIGHT BRACKET
	{ "AAAAAAwAHAAUADIAIgAjAEEAAAAAAAAAAAAAAAAAAAA",  9u }, // U+005E CIRCUMFLEX
	{ "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAfgB+AAAAAAA",  8u }, // U+005F LOW LINE
	{ "AABAACAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA",  5u }, // U+0060 GRAVE
	{ "AAAAAAAAPAB+AGYABgA+AGIAxgDGAH8AAAAAAAAAAAA",  8u }, // U+0061 a
	{ "YABgAGAAbgB/AGGAYYBggGGAYYBxgH8AAAAAAAAAAAA", 10u }, // U+0062 b
	{ "AAAAAAAAHAB+AGMAwQDAAMAAQwBjAD4AAAAAAAAAAAA",  8u }, // U+0063 c
	{ "AYABgAGAHYB/gGGAwYDBgMGAYYBjgD+AAAAAAAAAAAA", 10u }, // U+0064 d
	{ "AAAAAAAAHAB+AGMAwwD/AMAAQwBjAD4AAAAAAAAAAAA",  9u }, // U+0065 e
	{ "eABgAGAA8ADwAGAAYABgAGAAYABgAGAAAAAAAAAAAAA",  4u }, // U+0066 f
	{ "AAAAAAAAHAA/gGOAwYDBgMGAwYBjgD+AQYBhgH8AHAA", 10u }, // U+0067 g
	{ "YABgAGAAbgB/AGGAYYBhgGGAYYBhgGGAAAAAAAAAAAA", 10u }, // U+0068 h
	{ "AABgAEAAYABgAGAAYABgAGAAYABgAGAAAAAAAAAAAAA",  4u }, // U+0069 i
	{ "AABgAEAAYABgAGAAYABgAGAAYABgAGAAYABgAOAAgAA",  4u }, // U+006A j
	{ "YABgAGAAYQBjAGYAbAB4AHwAbgBmAGMAAAAAAAAAAAA",  8u }, // U+006B k
	{ "YABgAGAAYABgAGAAYABgAGAAYABgAHAAAAAAAAAAAAA",  4u }, // U+006C l
	{ "AAAAAAAAfvB/+GMYYxhjGGMYYxhjGGMYAAAAAAAAAAA", 14u }, // U+006D m
	{ "AAAAAAAAbgB/AGGAYYBhgGGAYYBhgGGAAAAAAAAAAAA", 10u }, // U+006E n
	{ "AAAAAAAAHgB/AGGAwYDBgMGAYYBjAD8AAAAAAAAAAAA", 10u }, // U+006F o
	{ "AAAAAAAAbgB/AGGAYYBggGGAYYBxgH8AYABgAGAAAAA", 10u }, // U+0070 p
	{ "AAAAAAAAHYB/gGGAwYDBgMGAYYBjgD+AAYABgAGAAAA", 10u }, // U+0071 q
	{ "AAAAAAAAeAB4AGAAYABgAGAAYABgAGAAAAAAAAAAAAA",  5u }, // U+0072 r
	{ "AAAAAAAAPAB+AEYAYAB8AB4ARgBmAHwAAAAAAAAAAAA",  8u }, // U+0073 s
	{ "AABgAGAA8ADwAGAAYABgAGAAYABgAHAAAAAAAAAAAAA",  5u }, // U+0074 t
	{ "AAAAAAAAQQBhAGEAYQBhAGMAYwBjAD8AAAAAAAAAAAA", 10u }, // U+0075 u
	{ "AAAAAAAAwQDDAEMAZgBmACQAPAA8ABgAAAAAAAAAAAA",  8u }, // U+0076 v
	{ "AAAAAAAAxhDHEMcwbzBtIGngOeA4wDjAAAAAAAAAAAA", 12u }, // U+0077 w
	{ "AAAAAAAAwgBGAGwAPAAYADgAbABmAMYAAAAAAAAAAAA",  8u }, // U+0078 x
	{ "AAAAAAAAgQDDAEMAYgBmACYANAA8ABgAGAAYAHAAYAA",  8u }, // U+0079 y
	{ "AAAAAAAAfgB+AAwAGAAYADAAYADAAP4AAAAAAAAAAAA",  7u }, // U+007A z
	{ "MAAgACAAIAAgAGAAYAAgACAAIAAgACAAMAAAAAAAAAA",  5u }, // U+007B LEFT BRACE
	{ "YABgAGAAYABgAGAAYABgAGAAYABgAGAAYABgAGAAAAA",  4u }, // U+007C VERTICAL LINE
	{ "YAAgAGAAYABgACAAMABgAGAAYABgACAA4AAAAAAAAAA",  5u }, // U+007D RIGHT BRACE
	{ "AAAAAAAAAAAAAAAAMQB/AEYAAAAAAAAAAAAAAAAAAAA",  9u }, // U+007E TILDE
};
// clang-format on

} // namespace UIFontDetail

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 3. Contours and the reference MSDF rasterizer
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One contour vertex, in TEXELS of the glyph image being generated (0,0 = top-left).
struct FUIPathPoint
{
	float X = 0.0f;
	float Y = 0.0f;
};

/// @brief One CLOSED contour (the last point joins the first implicitly).
///
/// Closed, non-overlapping contours are what a signed distance field is defined on; the reference
/// tracer below produces exactly that from an ink bitmap, and an analytic shape (a rect, a disc) does
/// by construction. Filled `true` means "this region is ink" -- a hole is a separate contour and the
/// even-odd parity rule of `UIGenerateMsdfGlyph` treats it as one.
struct FUIGlyphContour
{
	std::vector<FUIPathPoint> Points;
};

/// @brief A glyph as the whole pipeline downstream of a face needs it.
using FUIGlyphContourSet = std::vector<FUIGlyphContour>;

/// @brief Which of the three MSDF channels a contour edge belongs to.
///
/// `EdgeIndex % 3` is the canonical edge colouring: neighbouring edges land in different channels, which
/// is exactly what lets `median(r, g, b)` reconstruct a SHARP corner (a single-channel SDF cannot).
[[nodiscard]] constexpr std::uint32_t UIMsdfChannelOfEdge(std::size_t EdgeIndex) noexcept
{
	return static_cast<std::uint32_t>(EdgeIndex % 3u);
}

/// @brief The median of three channel values (the `median(r, g, b)` the fragment shader performs).
[[nodiscard]] inline float UIMsdfMedian3(float A, float B, float C) noexcept
{
	return (std::max)((std::min)(A, B), (std::min)((std::max)(A, B), C));
}

/// @brief Signed distance from `Point` to the segment `A`-`B`, unsigned (the caller supplies the sign).
[[nodiscard]] inline float UIDistanceToSegment(const FUIPathPoint& Point, const FUIPathPoint& A,
	const FUIPathPoint& B) noexcept
{
	const float EdgeX = B.X - A.X;
	const float EdgeY = B.Y - A.Y;
	const float LengthSq = (EdgeX * EdgeX) + (EdgeY * EdgeY);
	if (!(LengthSq > 1.0e-12f))
	{
		const float Dx = Point.X - A.X;
		const float Dy = Point.Y - A.Y;
		return std::sqrt((Dx * Dx) + (Dy * Dy));
	}

	float T = (((Point.X - A.X) * EdgeX) + ((Point.Y - A.Y) * EdgeY)) / LengthSq;
	T = (std::max)(0.0f, (std::min)(1.0f, T));

	const float ClosestX = A.X + (T * EdgeX);
	const float ClosestY = A.Y + (T * EdgeY);
	const float Dx       = Point.X - ClosestX;
	const float Dy       = Point.Y - ClosestY;
	return std::sqrt((Dx * Dx) + (Dy * Dy));
}

/// @brief Even-odd point-in-contours test (the parity rule the reference rasterizer uses for the sign).
[[nodiscard]] inline bool UIIsPointInsideContours(const FUIGlyphContourSet& Contours, float X,
	float Y) noexcept
{
	bool bInside = false;
	for (const FUIGlyphContour& Contour : Contours)
	{
		const std::size_t Count = Contour.Points.size();
		if (Count < 3u)
		{
			continue;
		}
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const FUIPathPoint& A = Contour.Points[Index];
			const FUIPathPoint& B = Contour.Points[(Index + 1u) % Count];
			if ((A.Y > Y) == (B.Y > Y))
			{
				continue;
			}
			const float CrossX = A.X + (((Y - A.Y) / (B.Y - A.Y)) * (B.X - A.X));
			if (X < CrossX)
			{
				bInside = !bInside;
			}
		}
	}
	return bInside;
}

/// @brief Rasterizes one glyph into a 3-channel signed distance field (`RGB8`).
///
/// This is the REFERENCE generator (the one a headless test grades, and the one the CPU path bakes with):
///   - every contour edge is assigned to one of the three channels by `UIMsdfChannelOfEdge`;
///   - the value stored per channel is `0.5 + 0.5 * sign(distance) / PixelRange`, i.e. an unsigned
///     distance with the even-odd parity sign folded in, which is precisely the quantity a
///     `median(r, g, b)` shader inverts;
///   - a pixel more than `PixelRange` texels away from every edge clamps to 0 or 1, so a magnified glyph
///     never shows a distance field's outward bleed.
/// @param Width / Height The glyph image size in texels (the contour coordinates live in that space).
/// @param PixelRange    Half-width of the encoded band, in texels (`4` is the usual value).
[[nodiscard]] inline bool UIGenerateMsdfGlyph(std::uint32_t Width, std::uint32_t Height,
	const FUIGlyphContourSet& Contours, float PixelRange, std::vector<std::uint8_t>& OutRgb)
{
	OutRgb.clear();
	if (Width == 0u || Height == 0u || !(PixelRange > 0.0f))
	{
		return false;
	}

	// One flat edge list: (start, end, channel). Deterministic order = contour order + point order.
	struct FLatEdge
	{
		FUIPathPoint A;
		FUIPathPoint B;
		std::uint32_t Channel = 0u;
	};

	std::vector<FLatEdge> Edges;
	for (const FUIGlyphContour& Contour : Contours)
	{
		const std::size_t Count = Contour.Points.size();
		if (Count < 2u)
		{
			continue;
		}
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			FLatEdge Edge;
			Edge.A       = Contour.Points[Index];
			Edge.B       = Contour.Points[(Index + 1u) % Count];
			Edge.Channel = UIMsdfChannelOfEdge(Edges.size());
			Edges.push_back(Edge);
		}
	}

	OutRgb.assign(static_cast<std::size_t>(Width) * static_cast<std::size_t>(Height) * 3u, 0u);
	if (Edges.empty())
	{
		// No ink at all: a fully-outside field (every channel 0) -- a valid, sampleable glyph.
		std::fill(OutRgb.begin(), OutRgb.end(), static_cast<std::uint8_t>(0u));
		return true;
	}

	const float InvRange = 0.5f / PixelRange;

	for (std::uint32_t Y = 0u; Y < Height; ++Y)
	{
		const float SampleY = static_cast<float>(Y) + 0.5f;
		for (std::uint32_t X = 0u; X < Width; ++X)
		{
			const float SampleX = static_cast<float>(X) + 0.5f;

			float Nearest[3] = { 1.0e30f, 1.0e30f, 1.0e30f };
			for (const FLatEdge& Edge : Edges)
			{
				const float Distance = UIDistanceToSegment(FUIPathPoint{ SampleX, SampleY }, Edge.A, Edge.B);
				if (Distance < Nearest[Edge.Channel])
				{
					Nearest[Edge.Channel] = Distance;
				}
			}

			const float Sign = UIIsPointInsideContours(Contours, SampleX, SampleY) ? 1.0f : -1.0f;
			const std::size_t Base = ((static_cast<std::size_t>(Y) * Width) + X) * 3u;
			for (std::uint32_t Channel = 0u; Channel < 3u; ++Channel)
			{
				const float Raw     = 0.5f + (Sign * Nearest[Channel] * InvRange);
				const float Clamped = (std::max)(0.0f, (std::min)(1.0f, Raw));
				OutRgb[Base + Channel] = static_cast<std::uint8_t>((Clamped * 255.0f) + 0.5f);
			}
		}
	}

	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 4. Procedural outlines: ink bitmap -> closed contours
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One face's ink bitmap: `Height` rows of `Width` bits, MSB = leftmost column.
struct FUIGlyphBitmap
{
	std::uint32_t             Width  = 0u;
	std::uint32_t             Height = 0u;
	std::array<std::uint16_t, KUIFontEmUnits> Rows{};

	[[nodiscard]] bool Test(std::uint32_t Column, std::uint32_t Row) const noexcept
	{
		if (Column >= Width || Row >= Height)
		{
			return false;
		}
		const std::uint32_t Shift = Width - 1u - Column;
		return ((Rows[Row] >> Shift) & 1u) != 0u;
	}
};

/// @brief Traces the BOUNDARY of an ink bitmap into closed, non-overlapping contours.
///
/// The trace walks grid edges rather than emitting one rectangle per ink cell: adjacent cells share an
/// edge and are merged into a single loop, which is what makes the resulting contours legal input for a
/// signed distance field (overlapping rectangles would produce a wrong field at every seam).
[[nodiscard]] inline bool UITraceBitmapContours(const FUIGlyphBitmap& Bitmap,
	FUIGlyphContourSet& OutContours)
{
	OutContours.clear();
	if (Bitmap.Width == 0u || Bitmap.Height == 0u || Bitmap.Width > KUIFontEmUnits
		|| Bitmap.Height > KUIFontEmUnits)
	{
		return false;
	}

	// Directed boundary edges in a Y-DOWN grid, wound consistently (ink on the left of every edge).
	struct FEdge
	{
		std::uint32_t StartVertex = 0u;
		std::uint32_t EndVertex   = 0u;
	};

	const std::uint32_t Stride  = Bitmap.Width + 1u;
	const std::uint32_t VertexCount = Stride * (Bitmap.Height + 1u);
	std::vector<FEdge>  Edges;
	std::vector<bool>   Used;

	const auto VertexOf = [Stride](std::uint32_t Column, std::uint32_t Row) noexcept
	{
		return (Row * Stride) + Column;
	};

	for (std::uint32_t Row = 0u; Row < Bitmap.Height; ++Row)
	{
		for (std::uint32_t Column = 0u; Column < Bitmap.Width; ++Column)
		{
			if (!Bitmap.Test(Column, Row))
			{
				continue;
			}
			// Top edge (`Row - 1` is outside) runs left -> right.
			if (Row == 0u || !Bitmap.Test(Column, Row - 1u))
			{
				Edges.push_back(FEdge{ VertexOf(Column, Row), VertexOf(Column + 1u, Row) });
			}
			// Right edge runs top -> bottom.
			if (Column + 1u >= Bitmap.Width || !Bitmap.Test(Column + 1u, Row))
			{
				Edges.push_back(FEdge{ VertexOf(Column + 1u, Row), VertexOf(Column + 1u, Row + 1u) });
			}
			// Bottom edge runs right -> left.
			if (Row + 1u >= Bitmap.Height || !Bitmap.Test(Column, Row + 1u))
			{
				Edges.push_back(FEdge{ VertexOf(Column + 1u, Row + 1u), VertexOf(Column, Row + 1u) });
			}
			// Left edge runs bottom -> top.
			if (Column == 0u || !Bitmap.Test(Column - 1u, Row))
			{
				Edges.push_back(FEdge{ VertexOf(Column, Row + 1u), VertexOf(Column, Row) });
			}
		}
	}

	if (Edges.empty())
	{
		return true; // a blank glyph (a space) has no contours, and that is a legal glyph
	}

	// Chain the edges: every vertex has as many outgoing as incoming edges, so a greedy walk over the
	// edges that leave a vertex always closes a loop. Insertion order is the tie-break, so the trace is
	// deterministic even at a pinch point where two loops touch.
	std::vector<std::vector<std::uint32_t>> Outgoing(VertexCount);
	for (std::uint32_t EdgeIndex = 0u; EdgeIndex < static_cast<std::uint32_t>(Edges.size()); ++EdgeIndex)
	{
		Outgoing[Edges[EdgeIndex].StartVertex].push_back(EdgeIndex);
	}
	Used.assign(Edges.size(), false);

	for (std::uint32_t Seed = 0u; Seed < static_cast<std::uint32_t>(Edges.size()); ++Seed)
	{
		if (Used[Seed])
		{
			continue;
		}

		FUIGlyphContour Contour;
		std::uint32_t    Cursor = Seed;
		const std::uint32_t LoopStart = Edges[Seed].StartVertex;
		std::uint32_t    Guard = 0u;
		bool             bClosed = false;

		while (Guard++ <= static_cast<std::uint32_t>(Edges.size()) + 1u)
		{
			Used[Cursor] = true;
			const std::uint32_t Start = Edges[Cursor].StartVertex;
			const std::uint32_t End   = Edges[Cursor].EndVertex;

			Contour.Points.push_back(FUIPathPoint{
				static_cast<float>(Start % Stride), static_cast<float>(Start / Stride) });

			if (End == LoopStart)
			{
				bClosed = true;
				break;
			}

			std::uint32_t Next = UINT32_MAX;
			for (const std::uint32_t Candidate : Outgoing[End])
			{
				if (!Used[Candidate])
				{
					Next = Candidate;
					break;
				}
			}
			if (Next == UINT32_MAX)
			{
				break; // a malformed trace: drop this loop rather than emit an open contour
			}
			Cursor = Next;
		}

		if (bClosed && Contour.Points.size() >= 3u)
		{
			OutContours.push_back(std::move(Contour));
		}
	}

	return true;
}

/// @brief Builds the ink bitmap of one built-in Latin codepoint (`false` = outside the table).
[[nodiscard]] inline bool UIBuildBuiltinLatinBitmap(std::uint32_t Codepoint, FUIGlyphBitmap& OutBitmap)
{
	if (Codepoint < 0x20u || Codepoint > 0x7Eu)
	{
		return false;
	}

	const UIFontDetail::FUIBuiltinLatinGlyph& Entry = UIFontDetail::KUIBuiltinLatinGlyphs[Codepoint - 0x20u];
	OutBitmap = FUIGlyphBitmap{};
	OutBitmap.Width  = KUIFontEmUnits;
	OutBitmap.Height = KUIFontEmUnits;

	const char* Packed = Entry.Packed;
	if (Packed == nullptr)
	{
		return false;
	}

	std::uint32_t Bit = 0u;
	std::uint32_t Accumulator = 0u;
	std::uint32_t Accumulated = 0u;
	for (std::size_t Index = 0u; Packed[Index] != '\0' && Bit < (KUIFontEmUnits * KUIFontEmUnits); ++Index)
	{
		const int Digit = UIFontDetail::DecodeBuiltinGlyphDigit(Packed[Index]);
		if (Digit < 0)
		{
			return false;
		}
		Accumulator = (Accumulator << 6u) | static_cast<std::uint32_t>(Digit);
		Accumulated += 6u;
		while (Accumulated >= 1u && Bit < (KUIFontEmUnits * KUIFontEmUnits))
		{
			--Accumulated;
			const std::uint32_t Value = (Accumulator >> Accumulated) & 1u;
			const std::uint32_t Row   = Bit / KUIFontEmUnits;
			const std::uint32_t Column = Bit % KUIFontEmUnits;
			if (Value != 0u)
			{
				OutBitmap.Rows[Row] |= static_cast<std::uint16_t>(1u << (KUIFontEmUnits - 1u - Column));
			}
			++Bit;
		}
	}

	return Bit >= (KUIFontEmUnits * KUIFontEmUnits);
}

/// @brief Synthesizes the deterministic ideograph skeleton of one CJK codepoint.
///
/// The point is NOT to draw a real `世`: it is to give the fallback chain a face whose coverage,
/// advance (full width), baseline behaviour and per-codepoint ink are all real and reproducible, so a
/// mixed Latin/CJK run measures and breaks exactly like it would with a licensed CJK face.
[[nodiscard]] inline void UIBuildProceduralCjkBitmap(std::uint32_t Codepoint, FUIGlyphBitmap& OutBitmap)
{
	OutBitmap = FUIGlyphBitmap{};
	OutBitmap.Width  = KUIFontEmUnits;
	OutBitmap.Height = KUIFontEmUnits;

	std::uint32_t Seed = (Codepoint * 2654435761u) ^ 0x9E3779B9u;
	Seed ^= Seed >> 13u;
	Seed *= 2246822519u;

	const auto SetRow = [&OutBitmap](std::uint32_t Row, std::uint32_t Column, std::uint32_t Length) noexcept
	{
		for (std::uint32_t Offset = 0u; Offset < Length; ++Offset)
		{
			const std::uint32_t Target = Column + Offset;
			if (Target < KUIFontEmUnits)
			{
				OutBitmap.Rows[Row] |= static_cast<std::uint16_t>(1u << (KUIFontEmUnits - 1u - Target));
			}
		}
	};

	// One outer frame plus three horizontal and two vertical strokes, all derived from the codepoint.
	// Every stroke is at least TWO texels thick: a one-texel stroke in a 4-texel distance band never
	// reaches the "fully inside" end of the field, which would make a real HUD glyph look washed out.
	if ((Seed & 0x100u) != 0u)
	{
		SetRow(1u, 1u, 14u);
		SetRow(2u, 1u, 13u);
		SetRow(13u, 1u, 13u);
		SetRow(14u, 1u, 14u);
		for (std::uint32_t Row = 3u; Row < 13u; ++Row)
		{
			SetRow(Row, 1u, 2u);
			SetRow(Row, 13u, 2u);
		}
	}

	for (std::uint32_t Bar = 0u; Bar < 3u; ++Bar)
	{
		const std::uint32_t Row    = 3u + (Bar * 4u);
		const std::uint32_t BitA   = (Seed >> (Bar * 5u)) & 0x7u;
		const std::uint32_t Length = 4u + ((Seed >> ((Bar * 5u) + 3u)) & 0x7u);
		SetRow(Row, 2u + BitA, Length);
		SetRow(Row + 1u, 2u + BitA, Length);
	}

	for (std::uint32_t Bar = 0u; Bar < 2u; ++Bar)
	{
		const std::uint32_t Column = 3u + (Bar * 6u) + ((Seed >> (16u + Bar)) & 0x1u);
		const std::uint32_t From   = 2u + ((Seed >> (18u + (Bar * 2u))) & 0x3u);
		const std::uint32_t To     = 12u - ((Seed >> (22u + (Bar * 2u))) & 0x3u);
		for (std::uint32_t Row = From; Row < To; ++Row)
		{
			SetRow(Row, Column, 1u);
			SetRow(Row, Column + 1u, 1u);
		}
	}
}

/// @brief Builds an analytic SHAPE contour set (a box frame, a disc or a diamond) for a symbol face.
///
/// Analytic outlines matter beyond decoration: they are the shapes whose signed distance is known in
/// closed form, which is what an acceptance suite grades the reference rasterizer against.
enum class EUIGlyphShapeType : std::uint8_t
{
	BoxFrame = 0,
	Disc,
	Diamond,
	ArrowRight,
	ChevronUp,
};

/// @brief Emits one analytic shape into a square glyph image of `Size` texels.
[[nodiscard]] inline bool UIBuildAnalyticShape(EUIGlyphShapeType Shape, float Size, float Margin,
	FUIGlyphContourSet& OutContours)
{
	OutContours.clear();
	if (!(Size > 0.0f))
	{
		return false;
	}

	const float Low  = Margin;
	const float High = Size - Margin;
	if (!(High > Low))
	{
		return false;
	}

	const float Mid  = (Low + High) * 0.5f;
	const float Half = (High - Low) * 0.5f;

	switch (Shape)
	{
	case EUIGlyphShapeType::BoxFrame:
	{
		// Outer ring CCW, inner ring CW: the even-odd rule turns the inner ring into a hole.
		FUIGlyphContour Outer;
		Outer.Points = { { Low, Low }, { High, Low }, { High, High }, { Low, High } };
		FUIGlyphContour Inner;
		const float Thick = (std::max)(1.0f, Half * 0.25f);
		Inner.Points = { { Low + Thick, Low + Thick }, { Low + Thick, High - Thick },
			{ High - Thick, High - Thick }, { High - Thick, Low + Thick } };
		OutContours.push_back(std::move(Outer));
		OutContours.push_back(std::move(Inner));
		return true;
	}
	case EUIGlyphShapeType::Disc:
	{
		FUIGlyphContour Contour;
		constexpr std::uint32_t KSegments = 64u;
		for (std::uint32_t Index = 0u; Index < KSegments; ++Index)
		{
			const float Angle = (6.28318530718f * static_cast<float>(Index)) / static_cast<float>(KSegments);
			Contour.Points.push_back(FUIPathPoint{ Mid + (Half * std::cos(Angle)),
				Mid + (Half * std::sin(Angle)) });
		}
		OutContours.push_back(std::move(Contour));
		return true;
	}
	case EUIGlyphShapeType::Diamond:
	{
		FUIGlyphContour Contour;
		Contour.Points = { { Mid, Low }, { High, Mid }, { Mid, High }, { Low, Mid } };
		OutContours.push_back(std::move(Contour));
		return true;
	}
	case EUIGlyphShapeType::ArrowRight:
	{
		FUIGlyphContour Contour;
		Contour.Points = { { Low, Mid - (Half * 0.35f) }, { Mid, Mid - (Half * 0.35f) },
			{ Mid, Low }, { High, Mid }, { Mid, High }, { Mid, Mid + (Half * 0.35f) },
			{ Low, Mid + (Half * 0.35f) } };
		OutContours.push_back(std::move(Contour));
		return true;
	}
	case EUIGlyphShapeType::ChevronUp:
	{
		FUIGlyphContour Contour;
		const float Thick = (std::max)(1.0f, Half * 0.35f);
		Contour.Points = { { Low, High }, { Mid, Mid - (Half * 0.2f) }, { High, High },
			{ High, High - Thick }, { Mid, Mid - (Half * 0.2f) - Thick }, { Low, High - Thick } };
		OutContours.push_back(std::move(Contour));
		return true;
	}
	default:
		return false;
	}
}

/// @brief Advance of one codepoint in font units (`0` = the chain misses it entirely).
///
/// Pure, allocation-free and atlas-independent: this is what layout measures text with, so laying out a
/// HUD never has to bake a single glyph.
[[nodiscard]] inline std::uint32_t UIGetGlyphAdvanceUnits(const std::vector<FUIFontFaceDesc>& Faces,
	std::uint32_t Codepoint) noexcept
{
	const std::int32_t FaceIndex = UIFindFaceIndex(Faces, Codepoint);
	if (FaceIndex < 0)
	{
		return KUIFontEmUnits; // the notdef box is full width, so a missing glyph cannot hide
	}

	const FUIFontFaceDesc& Face = Faces[static_cast<std::size_t>(FaceIndex)];
	if (Face.FaceType == EUIFontFaceType::ProceduralLatin && Codepoint >= 0x20u && Codepoint <= 0x7Eu)
	{
		return UIFontDetail::KUIBuiltinLatinGlyphs[Codepoint - 0x20u].AdvanceUnits;
	}
	return Face.FullWidthUnits;
}

/// @brief Builds ONE glyph's closed contours for a face provider (`false` = the face cannot draw it).
[[nodiscard]] inline bool UIBuildGlyphContours(const FUIFontFaceDesc& Face, std::uint32_t Codepoint,
	float GlyphSize, FUIGlyphContourSet& OutContours)
{
	OutContours.clear();
	if (!(GlyphSize > 0.0f))
	{
		return false;
	}

	// The ink faces describe a `KUIFontEmUnits`-unit em grid, while the atlas cell is `GlyphSize`
	// texels: the trace is performed on the GRID (integer coordinates, exactly reproducible) and then
	// scaled into texel space. Forgetting this scale is the difference between a glyph filling its cell
	// and a glyph occupying its top-left quadrant.
	const auto ScaleToCell = [GlyphSize](FUIGlyphContourSet& Contours) noexcept
	{
		const float Scale = GlyphSize / static_cast<float>(KUIFontEmUnits);
		for (FUIGlyphContour& Contour : Contours)
		{
			for (FUIPathPoint& Point : Contour.Points)
			{
				Point.X *= Scale;
				Point.Y *= Scale;
			}
		}
	};

	switch (Face.FaceType)
	{
	case EUIFontFaceType::ProceduralLatin:
	{
		FUIGlyphBitmap Bitmap;
		if (!UIBuildBuiltinLatinBitmap(Codepoint, Bitmap))
		{
			return false;
		}
		if (!UITraceBitmapContours(Bitmap, OutContours))
		{
			return false;
		}
		ScaleToCell(OutContours);
		return true;
	}
	case EUIFontFaceType::ProceduralCjk:
	{
		FUIGlyphBitmap Bitmap;
		UIBuildProceduralCjkBitmap(Codepoint, Bitmap);
		if (!UITraceBitmapContours(Bitmap, OutContours))
		{
			return false;
		}
		ScaleToCell(OutContours);
		return true;
	}
	case EUIFontFaceType::ProceduralSymbol:
	{
		// Rotate the four analytic shapes off the codepoint so every symbol is distinct but stable.
		const std::uint32_t Choice = Codepoint % 5u;
		const EUIGlyphShapeType Shape = (Choice == 0u) ? EUIGlyphShapeType::BoxFrame
			: (Choice == 1u)                         ? EUIGlyphShapeType::Disc
			: (Choice == 2u)                         ? EUIGlyphShapeType::Diamond
			: (Choice == 3u)                         ? EUIGlyphShapeType::ArrowRight
													 : EUIGlyphShapeType::ChevronUp;
		return UIBuildAnalyticShape(Shape, GlyphSize, GlyphSize * 0.12f, OutContours);
	}
	default:
		return false;
	}
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 5. Text measurement and the MSDF sampling core
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Width of a UTF-8 run in PIXELS at `FontPixelSize` (one em = `KUIFontEmUnits` font units).
///
/// Advances are integer font units, so the result is an exact multiple of `FontPixelSize / 16`: that is
/// what makes layout and rendering agree to the bit instead of drifting by a sub-pixel per glyph.
[[nodiscard]] inline float UIMeasureTextWidth(const std::vector<FUIFontFaceDesc>& Faces,
	std::string_view Utf8, float FontPixelSize) noexcept
{
	if (Faces.empty() || Utf8.empty() || !(FontPixelSize > 0.0f))
	{
		return 0.0f;
	}

	const float UnitsToPixels = FontPixelSize / static_cast<float>(KUIFontEmUnits);
	float       Width         = 0.0f;
	std::size_t Cursor        = 0u;
	while (Cursor < Utf8.size())
	{
		const FUIUtf8Codepoint Decoded = UIDecodeUtf8(Utf8, Cursor);
		if (Decoded.ByteLength == 0u)
		{
			break;
		}
		Width += static_cast<float>(UIGetGlyphAdvanceUnits(Faces, Decoded.Codepoint)) * UnitsToPixels;
		Cursor += Decoded.ByteLength;
	}
	return Width;
}

/// @brief Line height the built-in faces imply at `FontPixelSize` (`ascender + descender`, no leading).
[[nodiscard]] inline float UIGetDefaultLineHeight(float FontPixelSize) noexcept
{
	return (FontPixelSize > 0.0f) ? (FontPixelSize * 1.25f) : 0.0f;
}

/// @brief The screen-space distance range a fragment shader must use for a glyph drawn at `FontPixelSize`.
///
/// This is the "sharpness is preserved under scaling" quantity: the atlas encodes a band of
/// `AtlasPixelRange` texels, and drawing the `AtlasPixelSize`-texel cell at `FontPixelSize` pixels scales
/// that band by the same ratio, so the shader divides by it and the edge stays one pixel wide at ANY
/// magnification.
[[nodiscard]] inline float UIGetScreenPxRange(float FontPixelSize, float AtlasPixelSize,
	float AtlasPixelRange) noexcept
{
	if (!(FontPixelSize > 0.0f) || !(AtlasPixelSize > 0.0f))
	{
		return 0.0f;
	}
	return (FontPixelSize / AtlasPixelSize) * AtlasPixelRange;
}

/// @brief The `median(r, g, b)` coverage the shader computes, CPU side.
///
/// `ScreenPxRange` is the value `UIGetScreenPxRange` returns, `Fwidth` the screen-space derivative of the
/// sampled median (GLSL `fwidth`) when the caller has it. With `Fwidth == 0` this degenerates to the
/// classic `clamp(PxRange * (Median - 0.5) + 0.5, 0, 1)`, which is the same expression the shader uses
/// once its derivative is sub-texel.
[[nodiscard]] inline float UIMsdfCoverage(float Median, float ScreenPxRange, float Fwidth = 0.0f) noexcept
{
	const float PixelDistance = ScreenPxRange * (Median - 0.5f);
	const float EdgeWidth     = (Fwidth > 1.0e-6f) ? (Fwidth * ScreenPxRange) : 1.0f;
	const float Raw           = (PixelDistance / (std::max)(EdgeWidth, 1.0e-6f)) + 0.5f;
	return (std::max)(0.0f, (std::min)(1.0f, Raw));
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 6. The glyph atlas
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Build parameters of one MSDF atlas.
struct FUIFontAtlasConfig
{
	/// @brief Pixel size one em is baked at (the atlas' resolution, NOT the on-screen size).
	float         GlyphPixelSize = 32.0f;
	/// @brief Half-width of the encoded distance band, in atlas texels.
	float         PixelRange     = 4.0f;
	/// @brief Cells per atlas row (the atlas width is `AtlasWidthCells * cell`).
	std::uint32_t AtlasWidthCells = 16u;
	/// @brief Hard ceiling on baked glyphs; the atlas is a cache, not a font file.
	std::uint32_t MaxGlyphs       = 256u;
};

/// @brief Live metrics of one built atlas.
struct FUIFontAtlasMetrics
{
	std::uint32_t Width          = 0u;
	std::uint32_t Height         = 0u;
	std::uint32_t CellPixelSize  = 0u;
	std::uint32_t GlyphCount     = 0u;
	std::uint32_t MaxGlyphs      = 0u;
	std::uint32_t FaceCount      = 0u;
	float         PixelRange     = 0.0f;
	bool          bBuilt         = false;
};

/// @brief One baked glyph: its face, its metrics and where its MSDF cell lives.
struct FUIGlyphMetrics
{
	std::uint32_t Codepoint    = 0u;
	std::uint32_t FaceIndex    = 0u;
	/// @brief Advance in FONT UNITS (`KUIFontEmUnits` per em), the same unit layout measures with.
	std::uint32_t AdvanceUnits = 0u;
	std::uint32_t AtlasX       = 0u;
	std::uint32_t AtlasY       = 0u;
	std::uint32_t AtlasWidth   = 0u;
	std::uint32_t AtlasHeight  = 0u;

	/// @brief The cell's UV rectangle in the atlas.
	[[nodiscard]] bool GetUvRect(float AtlasWidthPx, float AtlasHeightPx, FVec4& OutUv) const noexcept
	{
		if (!(AtlasWidthPx > 0.0f) || !(AtlasHeightPx > 0.0f) || AtlasWidth == 0u || AtlasHeight == 0u)
		{
			return false;
		}
		OutUv = FVec4{ static_cast<float>(AtlasX) / AtlasWidthPx,
			static_cast<float>(AtlasY) / AtlasHeightPx,
			static_cast<float>(AtlasX + AtlasWidth) / AtlasWidthPx,
			static_cast<float>(AtlasY + AtlasHeight) / AtlasHeightPx };
		return true;
	}
};

/// @brief The CPU-side MSDF atlas: a bounded glyph cache plus the RGB8 distance-field texture.
///
/// Threading: this is a value OWNED by whoever builds it (the `UI` registry per view, the renderer per
/// context, or a test). It has no global state, no lock and no allocation outside `Build` / `EnsureGlyph`.
class FUIFontAtlas
{
public:
	FUIFontAtlas()  = default;
	~FUIFontAtlas() = default;

	FUIFontAtlas(const FUIFontAtlas&)            = default;
	FUIFontAtlas& operator=(const FUIFontAtlas&) = default;

	/// @brief Builds the atlas and eagerly bakes the whole printable ASCII range.
	///
	/// Eager baking is what makes the atlas layout DETERMINISTIC: the first 95 cells are always ASCII in
	/// codepoint order, whatever order a caller later asks for CJK or symbol glyphs in.
	/// @return `false` for an empty chain / a degenerate configuration (the atlas stays unbuilt).
	[[nodiscard]] bool Build(const FUIFontAtlasConfig& Config, const std::vector<FUIFontFaceDesc>& Faces);

	/// @brief Drops every baked glyph and the pixel buffer (the atlas is reusable after this).
	void Reset();

	[[nodiscard]] bool                       IsBuilt() const noexcept { return Metrics.bBuilt; }
	[[nodiscard]] const FUIFontAtlasMetrics& GetMetrics() const noexcept { return Metrics; }
	[[nodiscard]] const std::vector<std::uint8_t>& GetMsdfPixels() const noexcept { return Pixels; }
	[[nodiscard]] const std::vector<FUIFontFaceDesc>& GetFaces() const noexcept { return Faces; }
	[[nodiscard]] const std::vector<FUIGlyphMetrics>& GetGlyphs() const noexcept { return Glyphs; }

	/// @brief `true` = the atlas is a 3-channel distance field (`false` = never, this type IS MSDF).
	[[nodiscard]] bool IsMsdf() const noexcept { return Metrics.bBuilt; }

	/// @brief Finds an ALREADY baked glyph (`nullptr` when it is not in the cache yet).
	[[nodiscard]] const FUIGlyphMetrics* FindGlyph(std::uint32_t Codepoint) const noexcept;

	/// @brief Bakes `Codepoint` if the cache has room (`nullptr` when it is full or not covered).
	[[nodiscard]] const FUIGlyphMetrics* EnsureGlyph(std::uint32_t Codepoint);

	/// @brief Width in pixels of a UTF-8 run at `FontPixelSize` (delegates to `UIMeasureTextWidth`).
	[[nodiscard]] float MeasureText(std::string_view Utf8, float FontPixelSize) const noexcept;

	/// @brief The screen-space distance range for a glyph drawn at `FontPixelSize`.
	[[nodiscard]] float GetScreenPxRange(float FontPixelSize) const noexcept;

	/// @brief Bilinear sample of ONE channel pair: the atlas median at normalized UV (`0..1`).
	///
	/// Out-of-range UVs clamp (a UI never wraps a font atlas), and the three channels are combined with
	/// `median` exactly like the fragment shader does -- this is the CPU oracle the GPU branch mirrors.
	[[nodiscard]] float SampleMsdfMedian(float U, float V) const noexcept;

	/// @brief Bilinear sample of the three channels INDIVIDUALLY (a precision suite needs the raw data).
	[[nodiscard]] bool SampleMsdfChannels(float U, float V, float& OutR, float& OutG,
		float& OutB) const noexcept;

	/// @brief Samples one glyph at a glyph-local coordinate in `0..1` (`0.5, 0.5` = the cell centre).
	[[nodiscard]] float SampleGlyphMedian(const FUIGlyphMetrics& Glyph, float LocalX,
		float LocalY) const noexcept;

	/// @brief Coverage of one glyph sample at a given on-screen size (the shader's own arithmetic).
	[[nodiscard]] float SampleGlyphCoverage(const FUIGlyphMetrics& Glyph, float LocalX, float LocalY,
		float FontPixelSize, float Fwidth = 0.0f) const noexcept;

private:
	[[nodiscard]] bool BakeGlyph(std::uint32_t Codepoint, std::uint32_t FaceIndex,
		FUIGlyphMetrics& OutGlyph);

	std::vector<FUIFontFaceDesc>  Faces;
	std::vector<FUIGlyphMetrics>  Glyphs;
	std::vector<std::uint8_t>     Pixels;
	FUIFontAtlasConfig            Config;
	FUIFontAtlasMetrics           Metrics;
	/// @brief Glyph cells per row (fixed at build time, so a cell address is pure arithmetic).
	std::uint32_t                 CellsPerRow = 0u;
	/// @brief Baked glyph indices sorted by codepoint (`FindGlyph` binary-searches this, no hashing).
	std::vector<std::uint32_t>    SortedGlyphIndices;
};

inline void FUIFontAtlas::Reset()
{
	Faces.clear();
	Glyphs.clear();
	SortedGlyphIndices.clear();
	Pixels.clear();
	Metrics        = FUIFontAtlasMetrics{};
	Config         = FUIFontAtlasConfig{};
	CellsPerRow    = 0u;
}

inline bool FUIFontAtlas::Build(const FUIFontAtlasConfig& InConfig,
	const std::vector<FUIFontFaceDesc>& InFaces)
{
	Reset();
	if (InFaces.empty())
	{
		return false;
	}

	Config = InConfig;
	Faces  = InFaces;

	const auto CellSize = static_cast<std::uint32_t>((std::max)(8.0f, (std::min)(128.0f,
		std::round(Config.GlyphPixelSize))));
	const std::uint32_t Cells    = (std::max)(1u, (std::min)(Config.MaxGlyphs, 4096u));
	const std::uint32_t PerRow   = (std::max)(1u, (std::min)(Config.AtlasWidthCells, Cells));
	const std::uint32_t RowCount = (Cells + PerRow - 1u) / PerRow;

	CellsPerRow         = PerRow;
	Metrics.CellPixelSize = CellSize;
	Metrics.Width         = PerRow * CellSize;
	Metrics.Height        = RowCount * CellSize;
	Metrics.MaxGlyphs     = Cells;
	Metrics.FaceCount     = static_cast<std::uint32_t>(Faces.size());
	Metrics.PixelRange    = (std::max)(0.5f, Config.PixelRange);
	Metrics.bBuilt        = true;
	Metrics.GlyphCount    = 0u;

	Pixels.assign(static_cast<std::size_t>(Metrics.Width) * Metrics.Height * 3u,
		static_cast<std::uint8_t>(0u));

	// Eager ASCII: a stable cell order is a test-visible part of the contract.
	for (std::uint32_t Codepoint = 0x20u; Codepoint <= 0x7Eu; ++Codepoint)
	{
		FUIGlyphMetrics Baked;
		const std::int32_t FaceIndex = UIFindFaceIndex(Faces, Codepoint);
		if (FaceIndex >= 0 && BakeGlyph(Codepoint, static_cast<std::uint32_t>(FaceIndex), Baked))
		{
			Glyphs.push_back(Baked);
		}
	}

	Metrics.GlyphCount = static_cast<std::uint32_t>(Glyphs.size());
	return true;
}

inline bool FUIFontAtlas::BakeGlyph(std::uint32_t Codepoint, std::uint32_t FaceIndex,
	FUIGlyphMetrics& OutGlyph)
{
	if (!Metrics.bBuilt || Glyphs.size() >= Metrics.MaxGlyphs || FaceIndex >= Faces.size()
		|| CellsPerRow == 0u)
	{
		return false;
	}

	const std::uint32_t Cell    = static_cast<std::uint32_t>(Glyphs.size());
	const std::uint32_t Column  = Cell % CellsPerRow;
	const std::uint32_t Row     = Cell / CellsPerRow;
	const std::uint32_t CellPx  = Metrics.CellPixelSize;
	const float         CellF   = static_cast<float>(CellPx);

	FUIGlyphContourSet Contours;
	if (!UIBuildGlyphContours(Faces[FaceIndex], Codepoint, CellF, Contours))
	{
		return false;
	}

	std::vector<std::uint8_t> CellPixels;
	if (!UIGenerateMsdfGlyph(CellPx, CellPx, Contours, Metrics.PixelRange, CellPixels))
	{
		return false;
	}

	const std::uint32_t OriginX = Column * CellPx;
	const std::uint32_t OriginY = Row * CellPx;
	for (std::uint32_t Y = 0u; Y < CellPx; ++Y)
	{
		for (std::uint32_t X = 0u; X < CellPx; ++X)
		{
			const std::size_t Source = ((static_cast<std::size_t>(Y) * CellPx) + X) * 3u;
			const std::size_t Target = ((static_cast<std::size_t>(OriginY + Y) * Metrics.Width)
										   + OriginX + X)
				* 3u;
			Pixels[Target]     = CellPixels[Source];
			Pixels[Target + 1] = CellPixels[Source + 1];
			Pixels[Target + 2] = CellPixels[Source + 2];
		}
	}

	OutGlyph.Codepoint    = Codepoint;
	OutGlyph.FaceIndex    = FaceIndex;
	OutGlyph.AdvanceUnits = UIGetGlyphAdvanceUnits(Faces, Codepoint);
	OutGlyph.AtlasX       = OriginX;
	OutGlyph.AtlasY       = OriginY;
	OutGlyph.AtlasWidth   = CellPx;
	OutGlyph.AtlasHeight  = CellPx;

	// Keep the codepoint-sorted index list valid (insertion sort: the cache is small and appends are the
	// common case, so this never costs more than one shift).
	std::size_t Insert = 0u;
	while (Insert < SortedGlyphIndices.size()
		&& Glyphs[SortedGlyphIndices[Insert]].Codepoint < Codepoint)
	{
		++Insert;
	}
	SortedGlyphIndices.insert(SortedGlyphIndices.begin() + static_cast<std::ptrdiff_t>(Insert), Cell);
	return true;
}

inline const FUIGlyphMetrics* FUIFontAtlas::FindGlyph(std::uint32_t Codepoint) const noexcept
{
	std::size_t Low  = 0u;
	std::size_t High = SortedGlyphIndices.size();
	while (Low < High)
	{
		const std::size_t Mid = (Low + High) / 2u;
		const FUIGlyphMetrics& Candidate = Glyphs[SortedGlyphIndices[Mid]];
		if (Candidate.Codepoint == Codepoint)
		{
			return &Candidate;
		}
		if (Candidate.Codepoint < Codepoint)
		{
			Low = Mid + 1u;
		}
		else
		{
			High = Mid;
		}
	}
	return nullptr;
}

inline const FUIGlyphMetrics* FUIFontAtlas::EnsureGlyph(std::uint32_t Codepoint)
{
	if (const FUIGlyphMetrics* Existing = FindGlyph(Codepoint))
	{
		return Existing;
	}
	if (!Metrics.bBuilt || Glyphs.size() >= Metrics.MaxGlyphs)
	{
		return nullptr;
	}

	const std::int32_t FaceIndex = UIFindFaceIndex(Faces, Codepoint);
	if (FaceIndex < 0)
	{
		return nullptr;
	}

	FUIGlyphMetrics Baked;
	if (!BakeGlyph(Codepoint, static_cast<std::uint32_t>(FaceIndex), Baked))
	{
		return nullptr;
	}
	Glyphs.push_back(Baked);
	Metrics.GlyphCount = static_cast<std::uint32_t>(Glyphs.size());
	return FindGlyph(Codepoint);
}

inline float FUIFontAtlas::MeasureText(std::string_view Utf8, float FontPixelSize) const noexcept
{
	return UIMeasureTextWidth(Faces, Utf8, FontPixelSize);
}

inline float FUIFontAtlas::GetScreenPxRange(float FontPixelSize) const noexcept
{
	return UIGetScreenPxRange(FontPixelSize, static_cast<float>(Metrics.CellPixelSize),
		Metrics.PixelRange);
}

inline bool FUIFontAtlas::SampleMsdfChannels(float U, float V, float& OutR, float& OutG,
	float& OutB) const noexcept
{
	OutR = 0.0f;
	OutG = 0.0f;
	OutB = 0.0f;
	if (!Metrics.bBuilt || Metrics.Width == 0u || Metrics.Height == 0u || Pixels.empty())
	{
		return false;
	}

	// Texel-space coordinates: a UV of 0.5 lands on the texel CENTRE, and the sample is clamped so an
	// edge texel never reads outside the atlas (a font atlas never wraps).
	const float TexelX = (U * static_cast<float>(Metrics.Width)) - 0.5f;
	const float TexelY = (V * static_cast<float>(Metrics.Height)) - 0.5f;
	const float ClampedX = (std::max)(0.0f, (std::min)(static_cast<float>(Metrics.Width - 1u), TexelX));
	const float ClampedY = (std::max)(0.0f, (std::min)(static_cast<float>(Metrics.Height - 1u), TexelY));

	const std::uint32_t X0 = static_cast<std::uint32_t>(ClampedX);
	const std::uint32_t Y0 = static_cast<std::uint32_t>(ClampedY);
	const std::uint32_t X1 = (std::min)(X0 + 1u, Metrics.Width - 1u);
	const std::uint32_t Y1 = (std::min)(Y0 + 1u, Metrics.Height - 1u);
	const float FracX = ClampedX - static_cast<float>(X0);
	const float FracY = ClampedY - static_cast<float>(Y0);

	const auto Fetch = [this](std::uint32_t X, std::uint32_t Y, std::uint32_t Channel) noexcept
	{
		const std::size_t Index = ((static_cast<std::size_t>(Y) * Metrics.Width) + X) * 3u + Channel;
		return static_cast<float>(Pixels[Index]) / 255.0f;
	};

	for (std::uint32_t Channel = 0u; Channel < 3u; ++Channel)
	{
		const float Top    = (Fetch(X0, Y0, Channel) * (1.0f - FracX)) + (Fetch(X1, Y0, Channel) * FracX);
		const float Bottom = (Fetch(X0, Y1, Channel) * (1.0f - FracX)) + (Fetch(X1, Y1, Channel) * FracX);
		const float Value  = (Top * (1.0f - FracY)) + (Bottom * FracY);
		switch (Channel)
		{
		case 0u: OutR = Value; break;
		case 1u: OutG = Value; break;
		default: OutB = Value; break;
		}
	}
	return true;
}

inline float FUIFontAtlas::SampleMsdfMedian(float U, float V) const noexcept
{
	float R = 0.0f;
	float G = 0.0f;
	float B = 0.0f;
	if (!SampleMsdfChannels(U, V, R, G, B))
	{
		return 0.0f;
	}
	return UIMsdfMedian3(R, G, B);
}

inline float FUIFontAtlas::SampleGlyphMedian(const FUIGlyphMetrics& Glyph, float LocalX,
	float LocalY) const noexcept
{
	if (!Metrics.bBuilt || Glyph.AtlasWidth == 0u || Glyph.AtlasHeight == 0u)
	{
		return 0.0f;
	}
	// Glyph-local `0..1` maps onto the cell's first..last texel CENTRE and is clamped INSIDE the cell: a
	// sample at the edge of one glyph must never bilinearly read its neighbour's cell. In a packed atlas
	// the neighbour is exactly one texel away at all times, so this clamp is what keeps the CPU sampler
	// agreeing with a shader that samples with a `uv0..uv1` glyph rect.
	const float ClampedX = (std::max)(0.0f, (std::min)(1.0f, LocalX));
	const float ClampedY = (std::max)(0.0f, (std::min)(1.0f, LocalY));
	const float TexelX   = static_cast<float>(Glyph.AtlasX)
		+ (ClampedX * static_cast<float>(Glyph.AtlasWidth - 1u));
	const float TexelY = static_cast<float>(Glyph.AtlasY)
		+ (ClampedY * static_cast<float>(Glyph.AtlasHeight - 1u));

	const float U = (TexelX + 0.5f) / static_cast<float>(Metrics.Width);
	const float V = (TexelY + 0.5f) / static_cast<float>(Metrics.Height);
	return SampleMsdfMedian(U, V);
}

inline float FUIFontAtlas::SampleGlyphCoverage(const FUIGlyphMetrics& Glyph, float LocalX,
	float LocalY, float FontPixelSize, float Fwidth) const noexcept
{
	return UIMsdfCoverage(SampleGlyphMedian(Glyph, LocalX, LocalY),
		GetScreenPxRange(FontPixelSize), Fwidth);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 7. Line breaking (UAX#14-lite, grapheme-safe)
// ════════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One laid-out line: where it starts in the source, how wide it is and why it ended.
struct FUIBreakLine
{
	/// @brief Byte offset of the first cluster of the line.
	std::size_t   ByteOffset      = 0u;
	/// @brief Byte length, EXCLUDING the trailing space that ended the line.
	std::size_t   ByteLength      = 0u;
	/// @brief Width in pixels at the requested font size.
	float         Width           = 0.0f;
	/// @brief Number of grapheme clusters on the line.
	std::uint32_t ClusterCount    = 0u;
	/// @brief `true` = the line ended on a hard (`\n`) break rather than a soft wrap.
	bool          bMandatoryBreak = false;
};

/// @brief The result of breaking one UTF-8 run.
struct FUILineBreakResult
{
	std::vector<FUIBreakLine> Lines;
	/// @brief The widest line (`<= MaxWidth` unless a single cluster is wider than the limit).
	float                     WidestLine = 0.0f;
	/// @brief `true` = at least one cluster did not fit on its own (an unavoidable overflow).
	bool                      bOverflowed = false;
};

/// @brief Breaks a UTF-8 run into lines no wider than `MaxWidth`.
///
/// The unit is the GRAPHEME CLUSTER, never the byte and never the codepoint: `e` + U+0301 stays one
/// cluster, an emoji ZWJ family stays one cluster, and a CJK ideograph is one full-width cluster that can
/// break on either side. A cluster that is wider than `MaxWidth` on its own is emitted alone (and flags
/// `bOverflowed`) instead of being dropped or splitting a byte sequence.
[[nodiscard]] inline FUILineBreakResult UIBreakTextLines(const std::vector<FUIFontFaceDesc>& Faces,
	std::string_view Utf8, float FontPixelSize, float MaxWidth, std::uint32_t MaxLines = 0u)
{
	FUILineBreakResult Result;
	if (Faces.empty() || Utf8.empty() || !(FontPixelSize > 0.0f) || !(MaxWidth > 0.0f))
	{
		return Result;
	}

	const float UnitsToPixels = FontPixelSize / static_cast<float>(KUIFontEmUnits);

	// Exact cluster count of one byte range (a line's own count, not the running total).
	const auto CountClusters = [&Utf8](std::size_t Offset, std::size_t Length) noexcept
	{
		std::uint32_t     Count  = 0u;
		std::size_t       Cursor = Offset;
		const std::size_t End    = Offset + Length;
		while (Cursor < End)
		{
			const std::uint32_t Bytes = UIGetGraphemeClusterBytes(Utf8, Cursor);
			if (Bytes == 0u || Cursor + Bytes > End)
			{
				break;
			}
			++Count;
			Cursor += Bytes;
		}
		return Count;
	};

	std::size_t LineStart     = 0u;
	std::size_t LineEnd       = 0u; // exclusive, WITHOUT a trailing space
	std::size_t LastBreak     = 0u; // byte offset of the last legal break opportunity
	bool        bHasBreak     = false;
	float       LineWidth     = 0.0f;
	std::uint32_t ClusterCount = 0u;
	std::uint32_t PreviousCp  = 0u;
	bool          bHasPrevious = false;

	std::size_t Cursor = 0u;
	while (Cursor < Utf8.size())
	{
		const FUIUtf8Codepoint Decoded = UIDecodeUtf8(Utf8, Cursor);
		if (Decoded.ByteLength == 0u)
		{
			break;
		}
		const std::uint32_t ClusterBytes = UIGetGraphemeClusterBytes(Utf8, Cursor);
		if (ClusterBytes == 0u)
		{
			break;
		}

		if (Decoded.Codepoint == 0x0Au || Decoded.Codepoint == 0x0Du)
		{
			// Hard break: the line ends BEFORE the newline and the newline is consumed.
			FUIBreakLine Line;
			Line.ByteOffset      = LineStart;
			Line.ByteLength      = LineEnd - LineStart;
			Line.Width           = UIMeasureTextWidth(Faces,
				Utf8.substr(LineStart, Line.ByteLength), FontPixelSize);
			Line.ClusterCount    = CountClusters(LineStart, Line.ByteLength);
			Line.bMandatoryBreak = true;
			Result.Lines.push_back(Line);
			Result.WidestLine = (std::max)(Result.WidestLine, Line.Width);
			if (MaxLines != 0u && Result.Lines.size() >= MaxLines)
			{
				return Result;
			}
			Cursor = Cursor + ClusterBytes;
			LineStart      = Cursor;
			LineEnd        = Cursor;
			LineWidth      = 0.0f;
			ClusterCount   = 0u;
			LastBreak      = Cursor;
			bHasBreak      = false;
			PreviousCp     = 0u;
			bHasPrevious   = false;
			continue;
		}

		const std::uint32_t AdvanceUnits = UIGetGlyphAdvanceUnits(Faces, Decoded.Codepoint);
		const float         Advance      = static_cast<float>(AdvanceUnits) * UnitsToPixels;
		const bool          bIsSpace     = UIGetLineBreakClass(Decoded.Codepoint)
			== EUILineBreakClassType::Space;

		// A break opportunity sits BEFORE this cluster (legal only between two clusters).
		if (bHasPrevious && UIIsLineBreakAllowed(PreviousCp, Decoded.Codepoint))
		{
			LastBreak = Cursor;
			bHasBreak = true;
		}

		const float Candidate = LineWidth + Advance;
		if (Candidate > MaxWidth && ClusterCount > 0u)
		{
			// Wrap. Prefer the last legal opportunity; otherwise break right here (a long word).
			std::size_t BreakAt = bHasBreak ? LastBreak : Cursor;
			if (BreakAt <= LineStart)
			{
				BreakAt = Cursor;
			}

			FUIBreakLine Line;
			Line.ByteOffset = LineStart;
			// Trailing spaces belong to the line that ends, but not to its WIDTH. The trim is decided on
			// CLUSTER boundaries only: `LineEnd` already tracks the end of the last non-space cluster, so
			// it is the correct emitted end whenever it lies inside this break. (Trimming raw BYTES would
			// be a real bug: a UTF-8 continuation byte can equal 0xA0, which is NBSP's codepoint.)
			const std::size_t EmitEnd =
				(LineEnd >= LineStart && LineEnd <= BreakAt) ? LineEnd : BreakAt;
			Line.ByteLength      = (EmitEnd >= LineStart) ? (EmitEnd - LineStart) : 0u;
			Line.Width           = UIMeasureTextWidth(Faces,
				Utf8.substr(LineStart, Line.ByteLength), FontPixelSize);
			Line.ClusterCount    = CountClusters(LineStart, Line.ByteLength);
			Line.bMandatoryBreak = false;
			Result.WidestLine    = (std::max)(Result.WidestLine, Line.Width);
			Result.Lines.push_back(Line);
			if (MaxLines != 0u && Result.Lines.size() >= MaxLines)
			{
				return Result;
			}

			// Skip the spaces that were consumed as the break.
			std::size_t Resume = BreakAt;
			while (Resume < Utf8.size())
			{
				const FUIUtf8Codepoint Skipped = UIDecodeUtf8(Utf8, Resume);
				if (Skipped.ByteLength == 0u
					|| UIGetLineBreakClass(Skipped.Codepoint) != EUILineBreakClassType::Space)
				{
					break;
				}
				Resume += Skipped.ByteLength;
			}

			LineStart    = Resume;
			LineEnd      = Resume;
			LineWidth    = 0.0f;
			ClusterCount = 0u;
			LastBreak    = Resume;
			bHasBreak    = false;
			PreviousCp   = 0u;
			bHasPrevious = false;
			Cursor       = Resume;
			continue;
		}

		LineWidth += Advance;
		if (!bIsSpace)
		{
			LineEnd = Cursor + ClusterBytes;
		}
		++ClusterCount;
		PreviousCp   = Decoded.Codepoint;
		bHasPrevious = true;
		Cursor += ClusterBytes;

		if (LineWidth > MaxWidth && ClusterCount == 1u)
		{
			Result.bOverflowed = true; // a single cluster wider than the limit: keep it, flag it
		}
	}

	if (Cursor > LineStart || Result.Lines.empty())
	{
		FUIBreakLine Line;
		Line.ByteOffset   = LineStart;
		Line.ByteLength   = (LineEnd > LineStart) ? (LineEnd - LineStart) : (Cursor - LineStart);
		Line.Width        = UIMeasureTextWidth(Faces, Utf8.substr(LineStart, Line.ByteLength),
			FontPixelSize);
		Line.ClusterCount = CountClusters(LineStart, Line.ByteLength);
		Result.WidestLine = (std::max)(Result.WidestLine, Line.Width);
		Result.Lines.push_back(Line);
	}

	return Result;
}

} // namespace Maho
