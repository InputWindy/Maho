/// @file
/// @brief Hand-written RFC-8259 JSON DOM for `MahoMCP.dll`: a strict parser and an escaping serializer
///        with ZERO third-party dependency (no `nlohmann/json`, no `rapidjson`, no `jsoncpp`).
///
/// Why hand-written: the whole point of the MCP plugin is a dependency-free bridge, and the engine
/// already refuses third-party code in its public surface. The format set is exactly the one MCP
/// needs -- `null` / `true` / `false` / int64 / double / string / array / object -- with the two
/// properties a protocol codec cannot fake:
///   - **Strict input.** A malformed frame must be answerable with JSON-RPC `-32700`, never with a
///     silent "half a document": trailing garbage, an unterminated string, a lone `\uD800`, a
///     duplicate key or 200-level nesting are all REJECTED (the depth limit is what keeps a hostile
///     frame from overflowing the stack).
///   - **Total output.** Every string is escaped (`"` `\` and every control byte; UTF-8 passes
///     through), every number round-trips (`%.17g` for doubles, `int64` printed exactly), and a
///     non-finite double is emitted as `null` because JSON cannot spell `NaN` / `inf`.
///
/// The parser is a single-pass recursive-descent reader over a `std::string_view`; it never throws,
/// never allocates on failure and reports one human-readable reason.
#pragma once

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MCPDetail
{

/// @brief The seven value types of RFC-8259 (int64 and double are distinguished so a caller can
///        answer "is this an index?" without guessing).
enum class EJsonValueType : std::uint8_t
{
	Null = 0,
	Bool,
	Int64,
	Double,
	String,
	Array,
	Object,
};

/// @brief One JSON value: a tagged union spelled as a plain aggregate (move-only members are avoided
///        on purpose -- every value here is copyable, which makes building a response trivial).
class FJsonValue
{
public:
	FJsonValue() = default;

	EJsonValueType Type    = EJsonValueType::Null;
	bool           bBool   = false;
	std::int64_t   Int     = 0;
	double         Real    = 0.0;
	std::string    Text;                              ///< `String` payload
	std::vector<FJsonValue> Items;                    ///< `Array` payload
	std::vector<std::pair<std::string, FJsonValue>> Members; ///< `Object` payload, in insertion order

	// ── Factories (the only way the tool code builds a value) ──────────────────────────────

	[[nodiscard]] static FJsonValue Null()
	{
		return FJsonValue{};
	}

	[[nodiscard]] static FJsonValue Bool(bool Value)
	{
		FJsonValue Out;
		Out.Type  = EJsonValueType::Bool;
		Out.bBool = Value;
		return Out;
	}

	[[nodiscard]] static FJsonValue Integer(std::int64_t Value)
	{
		FJsonValue Out;
		Out.Type = EJsonValueType::Int64;
		Out.Int  = Value;
		return Out;
	}

	[[nodiscard]] static FJsonValue Number(double Value)
	{
		FJsonValue Out;
		Out.Type = EJsonValueType::Double;
		Out.Real = Value;
		return Out;
	}

	[[nodiscard]] static FJsonValue String(std::string_view Value)
	{
		FJsonValue Out;
		Out.Type = EJsonValueType::String;
		Out.Text = std::string(Value);
		return Out;
	}

	[[nodiscard]] static FJsonValue Array()
	{
		FJsonValue Out;
		Out.Type = EJsonValueType::Array;
		return Out;
	}

	[[nodiscard]] static FJsonValue Object()
	{
		FJsonValue Out;
		Out.Type = EJsonValueType::Object;
		return Out;
	}

	// ── Inspection ─────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool IsNull() const noexcept { return Type == EJsonValueType::Null; }
	[[nodiscard]] bool IsBool() const noexcept { return Type == EJsonValueType::Bool; }
	[[nodiscard]] bool IsString() const noexcept { return Type == EJsonValueType::String; }
	[[nodiscard]] bool IsArray() const noexcept { return Type == EJsonValueType::Array; }
	[[nodiscard]] bool IsObject() const noexcept { return Type == EJsonValueType::Object; }
	[[nodiscard]] bool IsNumber() const noexcept
	{
		return Type == EJsonValueType::Int64 || Type == EJsonValueType::Double;
	}

	/// @brief Number of array items or object members (`0` for a scalar).
	[[nodiscard]] std::size_t GetSize() const noexcept
	{
		if (Type == EJsonValueType::Array)
		{
			return Items.size();
		}
		return Type == EJsonValueType::Object ? Members.size() : 0u;
	}

	/// @brief The member named `Key` (`nullptr` when this is not an object or the key is absent).
	[[nodiscard]] const FJsonValue* Find(std::string_view Key) const noexcept
	{
		if (Type != EJsonValueType::Object)
		{
			return nullptr;
		}
		for (const std::pair<std::string, FJsonValue>& Member : Members)
		{
			if (Member.first == Key)
			{
				return &Member.second;
			}
		}
		return nullptr;
	}

	/// @brief The array item at `Index` (`nullptr` when out of range or not an array).
	[[nodiscard]] const FJsonValue* At(std::size_t Index) const noexcept
	{
		if (Type != EJsonValueType::Array || Index >= Items.size())
		{
			return nullptr;
		}
		return &Items[Index];
	}

	/// @brief Sets (or replaces) one object member; converts this value to `Object` when it is `Null`.
	/// @return `*this`, so a caller can chain the build-up.
	FJsonValue& Set(std::string_view Key, FJsonValue Value)
	{
		if (Type != EJsonValueType::Object)
		{
			Type = EJsonValueType::Object;
			Items.clear();
			Members.clear();
		}
		for (std::pair<std::string, FJsonValue>& Member : Members)
		{
			if (Member.first == Key)
			{
				Member.second = std::move(Value);
				return *this;
			}
		}
		Members.emplace_back(std::string(Key), std::move(Value));
		return *this;
	}

	/// @brief Appends one array item; converts this value to `Array` when it is `Null`.
	FJsonValue& Push(FJsonValue Value)
	{
		if (Type != EJsonValueType::Array)
		{
			Type = EJsonValueType::Array;
			Members.clear();
			Items.clear();
		}
		Items.push_back(std::move(Value));
		return *this;
	}

	// ── Accessors with defaults (never throw, never assert) ────────────────────────────────

	[[nodiscard]] std::string_view AsString(std::string_view Default = {}) const noexcept
	{
		return Type == EJsonValueType::String ? std::string_view(Text) : Default;
	}

	[[nodiscard]] std::int64_t AsInt(std::int64_t Default = 0) const noexcept
	{
		switch (Type)
		{
		case EJsonValueType::Int64:  return Int;
		case EJsonValueType::Double: return static_cast<std::int64_t>(Real);
		case EJsonValueType::Bool:   return bBool ? 1 : 0;
		default:                     return Default;
		}
	}

	[[nodiscard]] double AsNumber(double Default = 0.0) const noexcept
	{
		switch (Type)
		{
		case EJsonValueType::Int64:  return static_cast<double>(Int);
		case EJsonValueType::Double: return Real;
		case EJsonValueType::Bool:   return bBool ? 1.0 : 0.0;
		default:                     return Default;
		}
	}

	[[nodiscard]] bool AsBool(bool Default = false) const noexcept
	{
		switch (Type)
		{
		case EJsonValueType::Bool:   return bBool;
		case EJsonValueType::Int64:  return Int != 0;
		case EJsonValueType::Double: return Real != 0.0;
		default:                     return Default;
		}
	}

	/// @brief Serializes to UTF-8 JSON. `Indent == 0` is the compact wire form, `> 0` is the
	///        human/agent readable form used by the `resources/read` payloads.
	[[nodiscard]] std::string Serialize(int Indent = 0) const
	{
		std::string Out;
		Out.reserve(256);
		Write(Out, Indent, 0);
		return Out;
	}

private:
	void Write(std::string& Out, int Indent, int Depth) const
	{
		const bool bPretty = Indent > 0;
		switch (Type)
		{
		case EJsonValueType::Null:
			Out += "null";
			return;

		case EJsonValueType::Bool:
			Out += bBool ? "true" : "false";
			return;

		case EJsonValueType::Int64:
			Out += std::to_string(Int);
			return;

		case EJsonValueType::Double:
		{
			// JSON has no spelling for NaN / infinity: the honest projection is `null`.
			if (!std::isfinite(Real))
			{
				Out += "null";
				return;
			}
			char Buffer[48] = {};
			std::snprintf(Buffer, sizeof(Buffer), "%.17g", Real);
			Out += Buffer;
			// Keep the value's TYPE from collapsing into an integer on the wire.
			bool bLooksIntegral = true;
			for (const char* Scan = Buffer; *Scan != '\0'; ++Scan)
			{
				if (*Scan == '.' || *Scan == 'e' || *Scan == 'E')
				{
					bLooksIntegral = false;
					break;
				}
			}
			if (bLooksIntegral)
			{
				Out += ".0";
			}
			return;
		}

		case EJsonValueType::String:
			AppendEscaped(Out, Text);
			return;

		case EJsonValueType::Array:
		{
			Out.push_back('[');
			for (std::size_t Index = 0; Index < Items.size(); ++Index)
			{
				if (Index != 0)
				{
					Out.push_back(',');
				}
				if (bPretty)
				{
					Out.push_back('\n');
					Out.append(static_cast<std::size_t>(Indent) * static_cast<std::size_t>(Depth + 1), ' ');
				}
				Items[Index].Write(Out, Indent, Depth + 1);
			}
			if (bPretty && !Items.empty())
			{
				Out.push_back('\n');
				Out.append(static_cast<std::size_t>(Indent) * static_cast<std::size_t>(Depth), ' ');
			}
			Out.push_back(']');
			return;
		}

		case EJsonValueType::Object:
		{
			Out.push_back('{');
			for (std::size_t Index = 0; Index < Members.size(); ++Index)
			{
				if (Index != 0)
				{
					Out.push_back(',');
				}
				if (bPretty)
				{
					Out.push_back('\n');
					Out.append(static_cast<std::size_t>(Indent) * static_cast<std::size_t>(Depth + 1), ' ');
				}
				AppendEscaped(Out, Members[Index].first);
				Out.push_back(':');
				if (bPretty)
				{
					Out.push_back(' ');
				}
				Members[Index].second.Write(Out, Indent, Depth + 1);
			}
			if (bPretty && !Members.empty())
			{
				Out.push_back('\n');
				Out.append(static_cast<std::size_t>(Indent) * static_cast<std::size_t>(Depth), ' ');
			}
			Out.push_back('}');
			return;
		}
		}
	}

	/// @brief Appends `Text` as a quoted JSON string with every mandatory escape applied.
	static void AppendEscaped(std::string& Out, std::string_view Text)
	{
		static constexpr char KHex[] = "0123456789abcdef";

		Out.push_back('"');
		for (const char Character : Text)
		{
			const auto Byte = static_cast<unsigned char>(Character);
			switch (Character)
			{
			case '"':  Out += "\\\""; continue;
			case '\\': Out += "\\\\"; continue;
			case '\b': Out += "\\b"; continue;
			case '\f': Out += "\\f"; continue;
			case '\n': Out += "\\n"; continue;
			case '\r': Out += "\\r"; continue;
			case '\t': Out += "\\t"; continue;
			default: break;
			}
			if (Byte < 0x20u)
			{
				Out += "\\u00";
				Out.push_back(KHex[(Byte >> 4) & 0x0Fu]);
				Out.push_back(KHex[Byte & 0x0Fu]);
			}
			else
			{
				Out.push_back(Character);
			}
		}
		Out.push_back('"');
	}
};

/// @brief Strict RFC-8259 recursive-descent parser over one immutable frame.
///
/// Rejections that matter in a protocol server (each one is a `-32700` answer, never a crash):
/// trailing bytes after the document, an unterminated / over-escaped string, a lone surrogate, a
/// number that is neither int64 nor finite double, duplicated object keys, and nesting deeper than
/// `KMaxDepth` (which is what keeps a hostile frame from exhausting the stack).
class FJsonParser
{
public:
	/// @brief Nesting bound: deep enough for any real MCP payload, shallow enough to be stack safe.
	static constexpr int KMaxDepth = 64;

	explicit FJsonParser(std::string_view InText) noexcept : Text(InText) {}

	/// @brief Parses the document. On failure `Out` is reset to `Null` and `OutError` explains why.
	[[nodiscard]] bool Parse(FJsonValue& Out, std::string& OutError)
	{
		Out = FJsonValue{};
		Cursor = 0;
		SkipWhitespace();
		if (!ParseValue(Out, 0, OutError))
		{
			Out = FJsonValue{};
			return false;
		}
		SkipWhitespace();
		if (Cursor != Text.size())
		{
			OutError = "trailing bytes after the JSON document";
			Out      = FJsonValue{};
			return false;
		}
		return true;
	}

private:
	[[nodiscard]] bool AtEnd() const noexcept { return Cursor >= Text.size(); }
	[[nodiscard]] char Peek() const noexcept { return AtEnd() ? '\0' : Text[Cursor]; }

	void SkipWhitespace() noexcept
	{
		while (!AtEnd())
		{
			const char Character = Text[Cursor];
			if (Character != ' ' && Character != '\t' && Character != '\n' && Character != '\r')
			{
				return;
			}
			++Cursor;
		}
	}

	[[nodiscard]] bool Fail(std::string& OutError, std::string_view Reason) const
	{
		OutError = "json: ";
		OutError += Reason;
		OutError += " at byte ";
		OutError += std::to_string(Cursor);
		return false;
	}

	[[nodiscard]] bool ParseValue(FJsonValue& Out, int Depth, std::string& OutError)
	{
		if (Depth > KMaxDepth)
		{
			return Fail(OutError, "nesting is too deep");
		}
		if (AtEnd())
		{
			return Fail(OutError, "unexpected end of input");
		}

		switch (Peek())
		{
		case '{': return ParseObject(Out, Depth, OutError);
		case '[': return ParseArray(Out, Depth, OutError);
		case '"':
		{
			Out.Type = EJsonValueType::String;
			return ParseString(Out.Text, OutError);
		}
		case 't': return ParseLiteral("true", FJsonValue::Bool(true), Out, OutError);
		case 'f': return ParseLiteral("false", FJsonValue::Bool(false), Out, OutError);
		case 'n': return ParseLiteral("null", FJsonValue::Null(), Out, OutError);
		default:  return ParseNumber(Out, OutError);
		}
	}

	[[nodiscard]] bool ParseLiteral(std::string_view Literal, FJsonValue Value, FJsonValue& Out,
		std::string& OutError)
	{
		if (Text.compare(Cursor, Literal.size(), Literal) != 0)
		{
			return Fail(OutError, "unknown literal");
		}
		Cursor += Literal.size();
		Out = std::move(Value);
		return true;
	}

	[[nodiscard]] bool ParseObject(FJsonValue& Out, int Depth, std::string& OutError)
	{
		++Cursor; // '{'
		Out = FJsonValue::Object();
		SkipWhitespace();
		if (Peek() == '}')
		{
			++Cursor;
			return true;
		}
		for (;;)
		{
			SkipWhitespace();
			if (Peek() != '"')
			{
				return Fail(OutError, "an object key must be a string");
			}
			std::string Key;
			if (!ParseString(Key, OutError))
			{
				return false;
			}
			SkipWhitespace();
			if (Peek() != ':')
			{
				return Fail(OutError, "expected ':' after an object key");
			}
			++Cursor;
			SkipWhitespace();

			FJsonValue Member;
			if (!ParseValue(Member, Depth + 1, OutError))
			{
				return false;
			}
			if (Out.Find(Key) != nullptr)
			{
				return Fail(OutError, "duplicate object key");
			}
			Out.Members.emplace_back(std::move(Key), std::move(Member));

			SkipWhitespace();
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
			return Fail(OutError, "expected ',' or '}' inside an object");
		}
	}

	[[nodiscard]] bool ParseArray(FJsonValue& Out, int Depth, std::string& OutError)
	{
		++Cursor; // '['
		Out = FJsonValue::Array();
		SkipWhitespace();
		if (Peek() == ']')
		{
			++Cursor;
			return true;
		}
		for (;;)
		{
			SkipWhitespace();
			FJsonValue Item;
			if (!ParseValue(Item, Depth + 1, OutError))
			{
				return false;
			}
			Out.Items.push_back(std::move(Item));

			SkipWhitespace();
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
			return Fail(OutError, "expected ',' or ']' inside an array");
		}
	}

	/// @brief Parses a quoted string, decoding every escape (including a surrogate PAIR into UTF-8).
	[[nodiscard]] bool ParseString(std::string& Out, std::string& OutError)
	{
		++Cursor; // opening quote
		Out.clear();
		for (;;)
		{
			if (AtEnd())
			{
				return Fail(OutError, "unterminated string");
			}
			const auto Byte = static_cast<unsigned char>(Text[Cursor]);
			if (Byte == '"')
			{
				++Cursor;
				return true;
			}
			if (Byte < 0x20u)
			{
				return Fail(OutError, "a raw control byte inside a string");
			}
			if (Byte != '\\')
			{
				Out.push_back(Text[Cursor]);
				++Cursor;
				continue;
			}

			++Cursor; // backslash
			if (AtEnd())
			{
				return Fail(OutError, "unterminated escape sequence");
			}
			const char Escape = Text[Cursor];
			++Cursor;
			switch (Escape)
			{
			case '"':  Out.push_back('"'); break;
			case '\\': Out.push_back('\\'); break;
			case '/':  Out.push_back('/'); break;
			case 'b':  Out.push_back('\b'); break;
			case 'f':  Out.push_back('\f'); break;
			case 'n':  Out.push_back('\n'); break;
			case 'r':  Out.push_back('\r'); break;
			case 't':  Out.push_back('\t'); break;
			case 'u':
			{
				std::uint32_t Codepoint = 0;
				if (!ReadHexQuad(Codepoint, OutError))
				{
					return false;
				}
				if (Codepoint >= 0xD800u && Codepoint <= 0xDBFFu)
				{
					// A high surrogate must be followed by `\uDC00..\uDFFF`; anything else is invalid.
					if (Text.compare(Cursor, 2, "\\u") != 0)
					{
						return Fail(OutError, "a lone high surrogate");
					}
					Cursor += 2;
					std::uint32_t Low = 0;
					if (!ReadHexQuad(Low, OutError))
					{
						return false;
					}
					if (Low < 0xDC00u || Low > 0xDFFFu)
					{
						return Fail(OutError, "a high surrogate without its pair");
					}
					Codepoint = 0x10000u + ((Codepoint - 0xD800u) << 10) + (Low - 0xDC00u);
				}
				else if (Codepoint >= 0xDC00u && Codepoint <= 0xDFFFu)
				{
					return Fail(OutError, "a lone low surrogate");
				}
				AppendUtf8(Out, Codepoint);
				break;
			}
			default:
				return Fail(OutError, "an unknown escape sequence");
			}
		}
	}

	[[nodiscard]] bool ReadHexQuad(std::uint32_t& Out, std::string& OutError)
	{
		if (Cursor + 4 > Text.size())
		{
			return Fail(OutError, "a truncated \\u escape");
		}
		Out = 0;
		for (int Index = 0; Index < 4; ++Index)
		{
			const char Character = Text[Cursor + static_cast<std::size_t>(Index)];
			std::uint32_t Nibble = 0;
			if (Character >= '0' && Character <= '9')
			{
				Nibble = static_cast<std::uint32_t>(Character - '0');
			}
			else if (Character >= 'a' && Character <= 'f')
			{
				Nibble = static_cast<std::uint32_t>(Character - 'a') + 10u;
			}
			else if (Character >= 'A' && Character <= 'F')
			{
				Nibble = static_cast<std::uint32_t>(Character - 'A') + 10u;
			}
			else
			{
				Cursor += static_cast<std::size_t>(Index);
				return Fail(OutError, "a non-hex digit inside \\u");
			}
			Out = (Out << 4) | Nibble;
		}
		Cursor += 4;
		return true;
	}

	static void AppendUtf8(std::string& Out, std::uint32_t Codepoint)
	{
		if (Codepoint <= 0x7Fu)
		{
			Out.push_back(static_cast<char>(Codepoint));
		}
		else if (Codepoint <= 0x7FFu)
		{
			Out.push_back(static_cast<char>(0xC0u | (Codepoint >> 6)));
			Out.push_back(static_cast<char>(0x80u | (Codepoint & 0x3Fu)));
		}
		else if (Codepoint <= 0xFFFFu)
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

	/// @brief Parses one number: an integral form becomes `Int64` (when it fits) and anything with a
	///        fraction / exponent becomes `Double`.
	[[nodiscard]] bool ParseNumber(FJsonValue& Out, std::string& OutError)
	{
		const std::size_t Start = Cursor;
		bool              bNegative = false;
		if (Peek() == '-')
		{
			bNegative = true;
			++Cursor;
		}

		std::uint64_t Magnitude = 0;
		bool          bOverflow = false;
		if (Peek() == '0')
		{
			++Cursor;
		}
		else if (Peek() >= '1' && Peek() <= '9')
		{
			while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
			{
				const auto Digit = static_cast<std::uint64_t>(Peek() - '0');
				if (Magnitude > (0x7FFFFFFFFFFFFFFFull - Digit) / 10ull)
				{
					bOverflow = true;
				}
				else if (!bOverflow)
				{
					Magnitude = Magnitude * 10ull + Digit;
				}
				++Cursor;
			}
		}
		else
		{
			Cursor = Start;
			return Fail(OutError, "a number must start with a digit");
		}

		bool bFractional = false;
		if (Peek() == '.')
		{
			bFractional = true;
			++Cursor;
			if (Peek() < '0' || Peek() > '9')
			{
				return Fail(OutError, "a decimal point without a digit");
			}
			while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
			{
				++Cursor;
			}
		}

		if (Peek() == 'e' || Peek() == 'E')
		{
			bFractional = true;
			++Cursor;
			if (Peek() == '+' || Peek() == '-')
			{
				++Cursor;
			}
			if (Peek() < '0' || Peek() > '9')
			{
				return Fail(OutError, "an exponent without a digit");
			}
			while (!AtEnd() && Peek() >= '0' && Peek() <= '9')
			{
				++Cursor;
			}
		}

		if (!bFractional && !bOverflow)
		{
			Out.Type = EJsonValueType::Int64;
			if (bNegative)
			{
				Out.Int = (Magnitude == 0x8000000000000000ull)
					? static_cast<std::int64_t>(-9223372036854775807ll - 1)
					: -static_cast<std::int64_t>(Magnitude);
			}
			else
			{
				Out.Int = static_cast<std::int64_t>(Magnitude);
			}
			return true;
		}

		const double Value = ParseDouble(Text.substr(Start, Cursor - Start));
		if (!std::isfinite(Value))
		{
			return Fail(OutError, "a number that is not finite");
		}
		Out.Type = EJsonValueType::Double;
		Out.Real = Value;
		return true;
	}

	/// @brief Converts a validated numeric token to `double` WITHOUT `strtod` (which reads the C
	///        locale's decimal point -- a silent corruption if the host ever calls `setlocale`).
	[[nodiscard]] static double ParseDouble(std::string_view Token) noexcept
	{
		std::size_t Cursor = 0;
		bool        bNegative = false;
		if (Cursor < Token.size() && Token[Cursor] == '-')
		{
			bNegative = true;
			++Cursor;
		}

		double Mantissa = 0.0;
		int    Exponent = 0;
		bool   bFractional = false;
		int    SignificantDigits = 0;

		for (; Cursor < Token.size(); ++Cursor)
		{
			const char Character = Token[Cursor];
			if (Character == '.')
			{
				bFractional = true;
				continue;
			}
			if (Character == 'e' || Character == 'E')
			{
				break;
			}
			const int Digit = Character - '0';
			if (SignificantDigits < 19)
			{
				Mantissa = Mantissa * 10.0 + static_cast<double>(Digit);
				++SignificantDigits;
				if (bFractional)
				{
					--Exponent;
				}
			}
			else if (!bFractional)
			{
				// Far beyond double precision: keep the magnitude, count the scale.
				++Exponent;
			}
		}

		if (Cursor < Token.size() && (Token[Cursor] == 'e' || Token[Cursor] == 'E'))
		{
			++Cursor;
			bool bNegativeExponent = false;
			if (Cursor < Token.size() && (Token[Cursor] == '+' || Token[Cursor] == '-'))
			{
				bNegativeExponent = Token[Cursor] == '-';
				++Cursor;
			}
			int Explicit = 0;
			for (; Cursor < Token.size(); ++Cursor)
			{
				const int Digit = Token[Cursor] - '0';
				if (Explicit < 100000)
				{
					Explicit = (Explicit * 10) + Digit;
				}
			}
			Exponent += bNegativeExponent ? -Explicit : Explicit;
		}

		double Value = Mantissa;
		if (Exponent != 0)
		{
			Value *= std::pow(10.0, static_cast<double>(Exponent));
		}
		return bNegative ? -Value : Value;
	}

	std::string_view Text;
	std::size_t      Cursor = 0;
};

/// @brief Convenience wrapper: parse `Text` into `Out` (`false` + one reason on failure).
[[nodiscard]] inline bool ParseJson(std::string_view Text, FJsonValue& Out, std::string& OutError)
{
	FJsonParser Parser(Text);
	return Parser.Parse(Out, OutError);
}

} // namespace Maho::MCPDetail