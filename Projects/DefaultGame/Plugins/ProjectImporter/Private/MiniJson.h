/// @file
/// @brief A zero-dependency, allocation-bounded JSON reader used by the ProjectImporter's world loader.
///
/// Why this exists: `ProjectImporter.dll` must read two things the engine plugins will not hand it in
/// the shape it needs -- the converted world's `world_scene_manifest.json` (whose `glbPath` /
/// `pngPath` / `materialIds` / `textureId` cross-references are the whole point of the file) and the
/// glTF JSON chunk inside every `.glb`. Both are plain JSON, both are read ONCE at load time, and
/// neither may pull a third-party parser into this module (it imports nothing but `MahoCore.dll`, the
/// CRT and `KERNEL32`, and it may not assume `Archive.dll` is installed).
///
/// What it deliberately is NOT: a general-purpose JSON library. There is no serializer, no mutation,
/// no number formatting and no `std::map` (an object keeps its members in DOCUMENT ORDER and looks
/// them up linearly, which is faster than a hash for the 5-20 key objects this reader sees). The
/// parser is recursive-descent with an explicit depth ceiling and it validates every escape, every
/// index and every terminator, so a truncated or hostile document returns `false` instead of
/// overrunning a buffer.
///
/// Naming: the value's classification field is spelled `Type`, matching the engine-wide rule.
#pragma once

#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <initializer_list>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MahoProjectImportJson
{

/// @brief The classification of one JSON value.
enum class EJsonValueType : std::uint8_t
{
	Null = 0,
	Bool,
	Number,
	String,
	Array,
	Object,
};

/// @brief One immutable JSON value (a small DOM built once and read many times).
struct FJsonValue
{
	EJsonValueType Type = EJsonValueType::Null;

	/// @brief The value of a `Bool` / `Number` node (`true` is `1.0` / `false` is `0.0`).
	double Number = 0.0;

	/// @brief The decoded UTF-8 text of a `String` node (with every escape already resolved).
	std::string String;

	/// @brief The items of an `Array` node, in document order.
	std::vector<FJsonValue> Items;

	/// @brief The members of an `Object` node, in document order (duplicates are NOT collapsed).
	std::vector<std::pair<std::string, FJsonValue>> Members;

	[[nodiscard]] bool IsNull() const noexcept { return Type == EJsonValueType::Null; }
	[[nodiscard]] bool IsBool() const noexcept { return Type == EJsonValueType::Bool; }
	[[nodiscard]] bool IsNumber() const noexcept { return Type == EJsonValueType::Number; }
	[[nodiscard]] bool IsString() const noexcept { return Type == EJsonValueType::String; }
	[[nodiscard]] bool IsArray() const noexcept { return Type == EJsonValueType::Array; }
	[[nodiscard]] bool IsObject() const noexcept { return Type == EJsonValueType::Object; }

	/// @brief Whether a `Number` node holds a whole value (`1.0` yes, `1.5` no).
	[[nodiscard]] bool IsIntegral() const noexcept
	{
		if (Type != EJsonValueType::Number)
		{
			return false;
		}
		const double Rounded = static_cast<double>(static_cast<std::int64_t>(Number));
		return Rounded == Number;
	}

	/// @brief The first member named `Name` (`nullptr` for a missing key OR a non-object node).
	[[nodiscard]] const FJsonValue* Find(std::string_view Name) const noexcept
	{
		if (Type != EJsonValueType::Object)
		{
			return nullptr;
		}
		for (const auto& Member : Members)
		{
			if (Member.first.size() == Name.size() && Member.first == Name)
			{
				return &Member.second;
			}
		}
		return nullptr;
	}

	/// @brief The first member named by ANY of `Names` (the loader's alias tolerance lives here).
	[[nodiscard]] const FJsonValue* FindAny(std::initializer_list<std::string_view> Names) const noexcept
	{
		for (const std::string_view Name : Names)
		{
			if (const FJsonValue* Hit = Find(Name); Hit != nullptr)
			{
				return Hit;
			}
		}
		return nullptr;
	}

	/// @brief Reads a string member (`false` when the key is missing or not a string).
	[[nodiscard]] bool GetString(std::string_view Name, std::string& Out) const
	{
		const FJsonValue* Node = Find(Name);
		if (Node == nullptr || !Node->IsString())
		{
			return false;
		}
		Out = Node->String;
		return true;
	}

	/// @brief Reads the FIRST string among `Names` (`false` when none of them is a string).
	[[nodiscard]] bool GetStringAny(std::initializer_list<std::string_view> Names, std::string& Out) const
	{
		for (const std::string_view Name : Names)
		{
			if (GetString(Name, Out))
			{
				return true;
			}
		}
		return false;
	}

	/// @brief Reads a numeric member into a `double` (`false` when it is missing / not a number).
	[[nodiscard]] bool GetNumber(std::string_view Name, double& Out) const
	{
		const FJsonValue* Node = Find(Name);
		if (Node == nullptr || !Node->IsNumber())
		{
			return false;
		}
		Out = Node->Number;
		return true;
	}

	/// @brief Reads a numeric member into a `float` (an explicit narrowing cast, never an implicit one).
	[[nodiscard]] bool GetFloat(std::string_view Name, float& Out) const
	{
		double Value = 0.0;
		if (!GetNumber(Name, Value))
		{
			return false;
		}
		Out = static_cast<float>(Value);
		return true;
	}

	/// @brief Reads a boolean member (`false` when missing / not a bool).
	[[nodiscard]] bool GetBool(std::string_view Name, bool& Out) const
	{
		const FJsonValue* Node = Find(Name);
		if (Node == nullptr || !Node->IsBool())
		{
			return false;
		}
		Out = Node->Number != 0.0;
		return true;
	}

	/// @brief Reads a `[x, y, z]` / `[x, y]` array member into three floats (`Z` defaults to 0).
	[[nodiscard]] bool GetVector3(std::string_view Name, float& OutX, float& OutY, float& OutZ) const
	{
		const FJsonValue* Node = Find(Name);
		if (Node == nullptr || !Node->IsArray() || Node->Items.empty())
		{
			return false;
		}
		if (!Node->Items[0].IsNumber())
		{
			return false;
		}
		OutX = static_cast<float>(Node->Items[0].Number);
		OutY = (Node->Items.size() > 1 && Node->Items[1].IsNumber())
			? static_cast<float>(Node->Items[1].Number)
			: 0.0f;
		OutZ = (Node->Items.size() > 2 && Node->Items[2].IsNumber())
			? static_cast<float>(Node->Items[2].Number)
			: 0.0f;
		return true;
	}

	/// @brief Reads a `[x, y, z, w]` array member into four floats (`W` defaults to `1`).
	[[nodiscard]] bool GetVector4(std::string_view Name, float& OutX, float& OutY, float& OutZ,
		float& OutW) const
	{
		if (!GetVector3(Name, OutX, OutY, OutZ))
		{
			return false;
		}
		const FJsonValue* Node = Find(Name);
		OutW = (Node != nullptr && Node->Items.size() > 3 && Node->Items[3].IsNumber())
			? static_cast<float>(Node->Items[3].Number)
			: 1.0f;
		return true;
	}
};

namespace Detail
{

/// @brief The recursive-descent cursor. One instance walks one document, front to back.
class CParser
{
public:
	CParser(std::string_view InText, std::string* InError, bool bInStrict) noexcept
		: Text(InText)
		, Error(InError)
		, bStrict(bInStrict)
	{
	}

	[[nodiscard]] bool ParseDocument(FJsonValue& Out)
	{
		SkipWhitespace();
		if (!ParseValue(Out, 0))
		{
			return false;
		}
		SkipWhitespace();
		if (Cursor != Text.size())
		{
			return Fail("trailing characters after the top-level value");
		}
		return true;
	}

private:
	/// @brief The nesting ceiling: deep enough for any converter output, shallow enough to be safe.
	static constexpr int KMaxDepth = 64;

	[[nodiscard]] bool AtEnd() const noexcept { return Cursor >= Text.size(); }
	[[nodiscard]] char Peek() const noexcept { return AtEnd() ? '\0' : Text[Cursor]; }

	[[nodiscard]] bool Fail(const char* Reason)
	{
		if (Error != nullptr && Error->empty())
		{
			*Error = std::string(Reason) + " (offset " + std::to_string(Cursor) + ")";
		}
		return false;
	}

	void SkipWhitespace() noexcept
	{
		while (!AtEnd())
		{
			const char C = Text[Cursor];
			if (C == ' ' || C == '\t' || C == '\n' || C == '\r')
			{
				++Cursor;
				continue;
			}
			break;
		}
	}

	[[nodiscard]] bool ConsumeLiteral(std::string_view Literal)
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

	[[nodiscard]] bool ParseValue(FJsonValue& Out, int Depth)
	{
		if (Depth > KMaxDepth)
		{
			return Fail("nesting depth exceeded");
		}
		SkipWhitespace();
		if (AtEnd())
		{
			return Fail("unexpected end of document");
		}

		switch (Peek())
		{
		case '{':
			return ParseObject(Out, Depth);
		case '[':
			return ParseArray(Out, Depth);
		case '"':
			Out.Type = EJsonValueType::String;
			return ParseString(Out.String);
		case 't':
			if (!ConsumeLiteral("true"))
			{
				return Fail("invalid literal (expected 'true')");
			}
			Out.Type   = EJsonValueType::Bool;
			Out.Number = 1.0;
			return true;
		case 'f':
			if (!ConsumeLiteral("false"))
			{
				return Fail("invalid literal (expected 'false')");
			}
			Out.Type   = EJsonValueType::Bool;
			Out.Number = 0.0;
			return true;
		case 'n':
			if (!ConsumeLiteral("null"))
			{
				return Fail("invalid literal (expected 'null')");
			}
			Out.Type = EJsonValueType::Null;
			return true;
		default:
			return ParseNumber(Out);
		}
	}

	[[nodiscard]] bool ParseObject(FJsonValue& Out, int Depth)
	{
		++Cursor; // '{'
		Out.Type = EJsonValueType::Object;
		std::unordered_set<std::string> Names;
		SkipWhitespace();
		if (!AtEnd() && Peek() == '}')
		{
			++Cursor;
			return true;
		}
		for (;;)
		{
			SkipWhitespace();
			if (AtEnd() || Peek() != '"')
			{
				return Fail("expected a member name");
			}
			std::string Name;
			if (!ParseString(Name))
			{
				return false;
			}
			if (bStrict && !Names.insert(Name).second) return Fail("duplicate member name");
			SkipWhitespace();
			if (AtEnd() || Peek() != ':')
			{
				return Fail("expected ':' after a member name");
			}
			++Cursor;
			FJsonValue Value;
			if (!ParseValue(Value, Depth + 1))
			{
				return false;
			}
			Out.Members.emplace_back(std::move(Name), std::move(Value));
			SkipWhitespace();
			if (AtEnd())
			{
				return Fail("unterminated object");
			}
			if (Peek() == ',')
			{
				++Cursor;
				continue;
			}
			if (Peek() == '}')
			{
				++Cursor;
				return true;
			}
			return Fail("expected ',' or '}' in an object");
		}
	}

	[[nodiscard]] bool ParseArray(FJsonValue& Out, int Depth)
	{
		++Cursor; // '['
		Out.Type = EJsonValueType::Array;
		SkipWhitespace();
		if (!AtEnd() && Peek() == ']')
		{
			++Cursor;
			return true;
		}
		for (;;)
		{
			FJsonValue Value;
			if (!ParseValue(Value, Depth + 1))
			{
				return false;
			}
			Out.Items.push_back(std::move(Value));
			SkipWhitespace();
			if (AtEnd())
			{
				return Fail("unterminated array");
			}
			if (Peek() == ',')
			{
				++Cursor;
				continue;
			}
			if (Peek() == ']')
			{
				++Cursor;
				return true;
			}
			return Fail("expected ',' or ']' in an array");
		}
	}

	/// @brief Appends one UTF-8 code point (the JSON text is UTF-8, so a raw byte is already UTF-8).
	static void AppendUtf8(std::string& Out, std::uint32_t Codepoint)
	{
		if (Codepoint < 0x80u)
		{
			Out.push_back(static_cast<char>(Codepoint));
		}
		else if (Codepoint < 0x800u)
		{
			Out.push_back(static_cast<char>(0xC0u | (Codepoint >> 6)));
			Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
		}
		else if (Codepoint < 0x10000u)
		{
			Out.push_back(static_cast<char>(0xE0u | (Codepoint >> 12)));
			Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 6) & 0x3Fu)));
			Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
		}
		else
		{
			Out.push_back(static_cast<char>(0xF0u | (Codepoint >> 18)));
			Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 12) & 0x3Fu)));
			Out.push_back(static_cast<char>(0x80u | ((Codepoint >> 6) & 0x3Fu)));
			Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
		}
	}

	[[nodiscard]] bool ParseHex4(std::uint32_t& Out)
	{
		if (Text.size() - Cursor < 4u)
		{
			return Fail("truncated \\u escape");
		}
		std::uint32_t Value = 0;
		for (int Index = 0; Index < 4; ++Index)
		{
			const char C = Text[Cursor + static_cast<std::size_t>(Index)];
			std::uint32_t Digit = 0;
			if (C >= '0' && C <= '9')
			{
				Digit = static_cast<std::uint32_t>(C - '0');
			}
			else if (C >= 'a' && C <= 'f')
			{
				Digit = static_cast<std::uint32_t>(C - 'a') + 10u;
			}
			else if (C >= 'A' && C <= 'F')
			{
				Digit = static_cast<std::uint32_t>(C - 'A') + 10u;
			}
			else
			{
				return Fail("invalid hex digit in a \\u escape");
			}
			Value = (Value << 4u) | Digit;
		}
		Cursor += 4;
		Out = Value;
		return true;
	}

	[[nodiscard]] bool ParseString(std::string& Out)
	{
		Out.clear();
		++Cursor; // opening quote
		for (;;)
		{
			if (AtEnd())
			{
				return Fail("unterminated string");
			}
			const char C = Text[Cursor++];
			if (C == '"')
			{
				return true;
			}
			if (C != '\\')
			{
				// A raw byte: control characters are illegal in JSON, so reject them instead of
				// silently producing a string no consumer can compare against.
				if (static_cast<unsigned char>(C) < 0x20u)
				{
					return Fail("raw control character inside a string");
				}
				Out.push_back(C);
				continue;
			}
			if (AtEnd())
			{
				return Fail("truncated escape sequence");
			}
			const char Escape = Text[Cursor++];
			switch (Escape)
			{
			case '"': Out.push_back('"'); break;
			case '\\': Out.push_back('\\'); break;
			case '/': Out.push_back('/'); break;
			case 'b': Out.push_back('\b'); break;
			case 'f': Out.push_back('\f'); break;
			case 'n': Out.push_back('\n'); break;
			case 'r': Out.push_back('\r'); break;
			case 't': Out.push_back('\t'); break;
			case 'u':
			{
				std::uint32_t Codepoint = 0;
				if (!ParseHex4(Codepoint))
				{
					return false;
				}
				// A high surrogate is only legal when a low surrogate follows it.
				if (Codepoint >= 0xD800u && Codepoint <= 0xDBFFu)
				{
					if (Text.size() - Cursor < 6u || Text[Cursor] != '\\' || Text[Cursor + 1] != 'u')
					{
						return Fail("lone high surrogate in a \\u escape");
					}
					Cursor += 2;
					std::uint32_t Low = 0;
					if (!ParseHex4(Low))
					{
						return false;
					}
					if (Low < 0xDC00u || Low > 0xDFFFu)
					{
						return Fail("invalid low surrogate in a \\u escape");
					}
					Codepoint = 0x10000u + ((Codepoint - 0xD800u) << 10u) + (Low - 0xDC00u);
				}
				AppendUtf8(Out, Codepoint);
				break;
			}
			default:
				return Fail("unknown escape sequence");
			}
		}
	}

	[[nodiscard]] bool ParseNumber(FJsonValue& Out)
	{
		const std::size_t Begin = Cursor;
		if (!AtEnd() && (Peek() == '-' || Peek() == '+'))
		{
			++Cursor;
		}
		bool bAnyDigit = false;
		while (!AtEnd())
		{
			const char C = Peek();
			if ((C >= '0' && C <= '9') || C == '.' || C == 'e' || C == 'E' || C == '+' || C == '-')
			{
				if (C >= '0' && C <= '9')
				{
					bAnyDigit = true;
				}
				++Cursor;
				continue;
			}
			break;
		}
		if (!bAnyDigit)
		{
			return Fail("expected a value");
		}
		const std::size_t Length = Cursor - Begin;
		if (bStrict)
		{
			// Reject malformed numbers before a permissive parser can turn "1e"
			// into a valid slot. from_chars also avoids the process decimal locale.
			const auto Literal = Text.substr(Begin, Length);
			const auto First = Literal.front() == '-' ? 1u : 0u;
			const auto Dot = Literal.find('.');
			const auto Digit = [Literal](std::size_t I)
			{
				return I < Literal.size() && Literal[I] >= '0' && Literal[I] <= '9';
			};
			double Value{};
			const auto Parsed = std::from_chars(Literal.data(), Literal.data() + Length, Value);
			if (!Digit(First) || (Literal[First] == '0' && Digit(First + 1))
				|| (Dot != Literal.npos && !Digit(Dot + 1)) || Parsed.ec != std::errc{}
				|| Parsed.ptr != Literal.data() + Length || !std::isfinite(Value))
				return Fail("malformed or out-of-range numeric literal");
			Out.Type = EJsonValueType::Number;
			Out.Number = Value;
			return true;
		}
		if (Length >= 63u)
		{
			return Fail("numeric literal too long");
		}
		// `strtod` needs a terminator; the token was validated to be at most 62 bytes above.
		char Buffer[64] = {};
		Text.copy(Buffer, Length, Begin);
		char*       End   = nullptr;
		const double Value = std::strtod(Buffer, &End);
		if (End == Buffer)
		{
			return Fail("malformed numeric literal");
		}
		Out.Type   = EJsonValueType::Number;
		Out.Number = Value;
		return true;
	}

	std::string_view Text;
	std::string*     Error = nullptr;
	bool             bStrict = false;
	std::size_t      Cursor = 0;
};

} // namespace Detail

/// @brief Parses one complete JSON document.
/// @return `false` (with `OutError` filled) on any syntax error; `Out` is then left in a "cleared" state.
[[nodiscard]] inline bool Parse(std::string_view Text, FJsonValue& Out, std::string* OutError = nullptr,
	bool bStrict = false)
{
	Out = FJsonValue{};
	if (OutError != nullptr)
	{
		OutError->clear();
	}
	Detail::CParser Parser(Text, OutError, bStrict);
	if (!Parser.ParseDocument(Out))
	{
		Out = FJsonValue{};
		if (OutError != nullptr && OutError->empty())
		{
			*OutError = "malformed JSON";
		}
		return false;
	}
	return true;
}

} // namespace MahoProjectImportJson
