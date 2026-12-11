/// @file
/// @brief Anonymous `DataTable.dll`: the typed tabular data mechanism behind `IDataTableService`
///        (row tables, sampled curves and generic key/value data assets).
///
/// Structure (why it is shaped this way):
///   - **Ordered storage, canonical output.** Tables / curves / assets live in `std::map` keyed by name
///     with a transparent comparator, so a lookup never allocates a temporary `std::string` and every
///     export walks a deterministic order instead of a hash bucket order.
///   - **Validation before mutation.** `RegisterTable` / `RegisterCurve` / `RegisterDataAsset` build a
///     fully validated copy first and swap it in under one exclusive lock, so a rejected hot-swap can
///     never leave a half-updated table behind.
///   - **A real JSON reader, no third-party.** `FJsonParser` is a strict recursive-descent reader (depth
///     capped) with exact integer tokens: an `Int64` cell is parsed through `std::from_chars` on the raw
///     token text, never through a `double`, so a 64-bit identity round-trips bit-exactly.
///   - **Numbers are emitted with `std::to_chars`.** The shortest round-trip spelling is deterministic
///     for a given value, and non-finite values are rejected at registration, so an exporter can never
///     emit `inf` / `nan` (which JSON cannot represent).
///   - **One lock, one granularity.** `std::shared_mutex`: mutations take the exclusive lock, every query
///     takes the shared lock ONCE and then calls helpers that never re-acquire it.
#include <Core/Module/Module.h>
#include <DataTable/IDataTable.h>
#include <Log/ILog.h>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <map>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

using Maho::ECurveInterpType;
using Maho::EDataColumnType;
using Maho::EExtrapolationType;
using Maho::FCurveDesc;
using Maho::FCurveKey;
using Maho::FDataAssetRecord;
using Maho::FDataCellValue;
using Maho::FDataFieldEntry;
using Maho::FDataGuid;
using Maho::FDataTableColumnDesc;
using Maho::FDataTableDesc;
using Maho::FDataTableRow;
using Maho::FVec3;
using Maho::IDataTableService;

/// @brief The only JSON format this build reads and writes (a mismatch is a refused import).
inline constexpr std::int64_t KDataJsonFormatVersion = 1;

/// @brief Deepest object/array nesting the reader walks before it refuses the document.
inline constexpr int KJsonMaxDepth = 64;

/// @brief Hex digits shared by every 64-bit hex emitter and parser in this file.
inline constexpr char KHexDigits[] = "0123456789abcdef";

// ── small numeric predicates ─────────────────────────────────────────────────────────────────────

[[nodiscard]] bool IsFiniteFloat(float Value) noexcept
{
	return std::isfinite(Value);
}

[[nodiscard]] bool IsFiniteDouble(double Value) noexcept
{
	return std::isfinite(Value);
}

[[nodiscard]] bool IsFiniteVec3(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

// ── JSON value model ─────────────────────────────────────────────────────────────────────────────

/// @brief The JSON node types this reader distinguishes (there is no "unknown" node: unparsable is a
///        hard failure, so a consumer never has to defend against a partially filled node).
enum class EJsonValueType : std::uint8_t
{
	Null   = 0,
	Bool   = 1,
	Number = 2,
	String = 3,
	Array  = 4,
	Object = 5,
};

/// @brief One parsed JSON value.
///
/// `NumberText` keeps the exact source token: integer payloads are re-parsed from it with
/// `std::from_chars`, which is what makes a 64-bit `Int64` / `TagId` exact instead of a rounded double.
struct FJsonValue
{
	EJsonValueType                                  Type       = EJsonValueType::Null;
	bool                                            BoolValue  = false;
	double                                          Number     = 0.0;
	std::string                                     NumberText;
	std::string                                     StringValue;
	std::vector<FJsonValue>                         Items;
	std::vector<std::pair<std::string, FJsonValue>> Members;

	/// @brief First member with this key, or `nullptr` (a duplicate key answers the first one).
	[[nodiscard]] const FJsonValue* FindMember(std::string_view Key) const noexcept
	{
		for (const auto& Member : Members)
		{
			if (std::string_view(Member.first) == Key)
			{
				return &Member.second;
			}
		}
		return nullptr;
	}
};

/// @brief Strict recursive-descent JSON reader (RFC 8259 subset: object / array / string / number /
///        true / false / null), depth capped and hostile-input safe.
class FJsonParser
{
public:
	explicit FJsonParser(std::string_view InText) noexcept
		: Text(InText)
	{
	}

	/// @brief Parses exactly one document and rejects trailing garbage.
	[[nodiscard]] bool ParseDocument(FJsonValue& OutValue)
	{
		if (!ParseValue(OutValue, 0))
		{
			return false;
		}
		SkipWhitespace();
		return AtEnd();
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
			const char Digit  = Text[Cursor++];
			unsigned   Nibble = 0;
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

	void AppendUtf8(std::string& Out, unsigned CodePoint) const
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
			case '"':
				Out.push_back('"');
				break;
			case '\\':
				Out.push_back('\\');
				break;
			case '/':
				Out.push_back('/');
				break;
			case 'b':
				Out.push_back('\b');
				break;
			case 'f':
				Out.push_back('\f');
				break;
			case 'n':
				Out.push_back('\n');
				break;
			case 'r':
				Out.push_back('\r');
				break;
			case 't':
				Out.push_back('\t');
				break;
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
							CodePoint = 0x10000u + ((HighSurrogate - 0xD800u) << 10)
								+ (LowSurrogate - 0xDC00u);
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

	[[nodiscard]] bool ParseNumber(double& OutValue, std::string& OutText)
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
		OutText.assign(Token);
		return true;
	}

	[[nodiscard]] bool ParseObject(FJsonValue& OutValue, int Depth)
	{
		OutValue.Type = EJsonValueType::Object;
		if (!Consume('{'))
		{
			return false;
		}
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

			FJsonValue Member;
			if (!ParseValue(Member, Depth + 1))
			{
				return false;
			}
			OutValue.Members.emplace_back(std::move(Key), std::move(Member));

			SkipWhitespace();
			if (Consume(','))
			{
				continue;
			}
			return Consume('}');
		}
	}

	[[nodiscard]] bool ParseArray(FJsonValue& OutValue, int Depth)
	{
		OutValue.Type = EJsonValueType::Array;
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
			FJsonValue Item;
			if (!ParseValue(Item, Depth + 1))
			{
				return false;
			}
			OutValue.Items.push_back(std::move(Item));

			SkipWhitespace();
			if (Consume(','))
			{
				continue;
			}
			return Consume(']');
		}
	}

	[[nodiscard]] bool ParseValue(FJsonValue& OutValue, int Depth)
	{
		if (Depth > KJsonMaxDepth)
		{
			return false;
		}
		SkipWhitespace();
		if (AtEnd())
		{
			return false;
		}

		const char Head = Text[Cursor];
		if (Head == '{')
		{
			return ParseObject(OutValue, Depth);
		}
		if (Head == '[')
		{
			return ParseArray(OutValue, Depth);
		}
		if (Head == '"')
		{
			OutValue.Type = EJsonValueType::String;
			return ParseString(OutValue.StringValue);
		}
		if (Head == 't')
		{
			if (!ConsumeLiteral("true"))
			{
				return false;
			}
			OutValue.Type      = EJsonValueType::Bool;
			OutValue.BoolValue = true;
			return true;
		}
		if (Head == 'f')
		{
			if (!ConsumeLiteral("false"))
			{
				return false;
			}
			OutValue.Type      = EJsonValueType::Bool;
			OutValue.BoolValue = false;
			return true;
		}
		if (Head == 'n')
		{
			if (!ConsumeLiteral("null"))
			{
				return false;
			}
			OutValue.Type = EJsonValueType::Null;
			return true;
		}

		OutValue.Type = EJsonValueType::Number;
		return ParseNumber(OutValue.Number, OutValue.NumberText);
	}

	std::string_view Text;
	std::size_t      Cursor = 0;
};

// ── typed readers over a parsed node ─────────────────────────────────────────────────────────────

[[nodiscard]] bool ReadString(const FJsonValue& Value, std::string& OutText)
{
	if (Value.Type != EJsonValueType::String)
	{
		return false;
	}
	OutText = Value.StringValue;
	return true;
}

[[nodiscard]] bool ReadBool(const FJsonValue& Value, bool& OutBool)
{
	if (Value.Type != EJsonValueType::Bool)
	{
		return false;
	}
	OutBool = Value.BoolValue;
	return true;
}

[[nodiscard]] bool ReadDouble(const FJsonValue& Value, double& OutValue)
{
	if (Value.Type != EJsonValueType::Number || !IsFiniteDouble(Value.Number))
	{
		return false;
	}
	OutValue = Value.Number;
	return true;
}

[[nodiscard]] bool ReadFloat(const FJsonValue& Value, float& OutValue)
{
	double Number = 0.0;
	if (!ReadDouble(Value, Number))
	{
		return false;
	}
	const float Narrowed = static_cast<float>(Number);
	if (!IsFiniteFloat(Narrowed))
	{
		return false; // a double outside the float range is rejected, never silently inf
	}
	OutValue = Narrowed;
	return true;
}

/// @brief Exact integer read: the token text is re-parsed, so the value never passes through a `double`.
[[nodiscard]] bool ReadInt64(const FJsonValue& Value, std::int64_t& OutValue)
{
	if (Value.Type != EJsonValueType::Number)
	{
		return false;
	}
	const std::string& Token  = Value.NumberText;
	const auto         Result = std::from_chars(Token.data(), Token.data() + Token.size(), OutValue);
	return Result.ec == std::errc{} && Result.ptr == Token.data() + Token.size();
}

/// @brief Parses a `"0x0123456789abcdef"` string (exactly 16 hex digits; the 0x prefix is required).
[[nodiscard]] bool ReadHex64(const std::string& Text, std::uint64_t& OutValue)
{
	if (Text.size() != 18 || Text[0] != '0' || (Text[1] != 'x' && Text[1] != 'X'))
	{
		return false;
	}

	std::uint64_t Value = 0;
	for (std::size_t Index = 2; Index < Text.size(); ++Index)
	{
		const char Digit  = Text[Index];
		unsigned   Nibble = 0;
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
		Value = (Value << 4) | Nibble;
	}

	OutValue = Value;
	return true;
}

// ── JSON emitters ────────────────────────────────────────────────────────────────────────────────

void AppendJsonString(std::string& Out, std::string_view Text)
{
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

/// @brief Appends `Value` in its shortest round-trip spelling (deterministic for a given value).
void AppendDouble(std::string& Out, double Value)
{
	char       Buffer[64];
	const auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
	if (Result.ec != std::errc{})
	{
		Out.push_back('0');
		return;
	}
	Out.append(Buffer, Result.ptr);
}

/// @brief Appends a float in its shortest round-trip spelling (a value read back as float is identical).
void AppendFloat(std::string& Out, float Value)
{
	char       Buffer[64];
	const auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
	if (Result.ec != std::errc{})
	{
		Out.push_back('0');
		return;
	}
	Out.append(Buffer, Result.ptr);
}

void AppendInt64(std::string& Out, std::int64_t Value)
{
	char       Buffer[32];
	const auto Result = std::to_chars(Buffer, Buffer + sizeof(Buffer), Value);
	if (Result.ec != std::errc{})
	{
		Out.push_back('0');
		return;
	}
	Out.append(Buffer, Result.ptr);
}

/// @brief Appends `"0x0123456789abcdef"` (a 64-bit identity always keeps all 16 digits).
void AppendQuotedHex64(std::string& Out, std::uint64_t Value)
{
	char Buffer[16];
	for (int Index = 0; Index < 16; ++Index)
	{
		const unsigned Shift = 60u - 4u * static_cast<unsigned>(Index);
		Buffer[Index] = KHexDigits[static_cast<std::size_t>((Value >> Shift) & 0x0Fu)];
	}

	Out.append("\"0x");
	Out.append(Buffer, Buffer + 16);
	Out.push_back('"');
}

// ── type <-> text mapping ────────────────────────────────────────────────────────────────────────

[[nodiscard]] std::string_view ToColumnTypeName(EDataColumnType Type) noexcept
{
	std::string_view Result = "Int64";
	switch (Type)
	{
	case EDataColumnType::Int64:
		Result = "Int64";
		break;
	case EDataColumnType::Float:
		Result = "Float";
		break;
	case EDataColumnType::Double:
		Result = "Double";
		break;
	case EDataColumnType::Bool:
		Result = "Bool";
		break;
	case EDataColumnType::String:
		Result = "String";
		break;
	case EDataColumnType::Vec3:
		Result = "Vec3";
		break;
	case EDataColumnType::TagId:
		Result = "TagId";
		break;
	case EDataColumnType::Guid:
		Result = "Guid";
		break;
	}
	return Result;
}

[[nodiscard]] bool ParseColumnType(std::string_view Name, EDataColumnType& OutType) noexcept
{
	if (Name == "Int64")
	{
		OutType = EDataColumnType::Int64;
		return true;
	}
	if (Name == "Float")
	{
		OutType = EDataColumnType::Float;
		return true;
	}
	if (Name == "Double")
	{
		OutType = EDataColumnType::Double;
		return true;
	}
	if (Name == "Bool")
	{
		OutType = EDataColumnType::Bool;
		return true;
	}
	if (Name == "String")
	{
		OutType = EDataColumnType::String;
		return true;
	}
	if (Name == "Vec3")
	{
		OutType = EDataColumnType::Vec3;
		return true;
	}
	if (Name == "TagId")
	{
		OutType = EDataColumnType::TagId;
		return true;
	}
	if (Name == "Guid")
	{
		OutType = EDataColumnType::Guid;
		return true;
	}
	return false;
}

[[nodiscard]] std::string_view ToInterpTypeName(ECurveInterpType Type) noexcept
{
	std::string_view Result = "Linear";
	switch (Type)
	{
	case ECurveInterpType::Constant:
		Result = "Constant";
		break;
	case ECurveInterpType::Linear:
		Result = "Linear";
		break;
	case ECurveInterpType::CubicHermite:
		Result = "CubicHermite";
		break;
	}
	return Result;
}

[[nodiscard]] bool ParseInterpType(std::string_view Name, ECurveInterpType& OutType) noexcept
{
	if (Name == "Constant")
	{
		OutType = ECurveInterpType::Constant;
		return true;
	}
	if (Name == "Linear")
	{
		OutType = ECurveInterpType::Linear;
		return true;
	}
	if (Name == "CubicHermite")
	{
		OutType = ECurveInterpType::CubicHermite;
		return true;
	}
	return false;
}

[[nodiscard]] std::string_view ToExtrapolationTypeName(EExtrapolationType Type) noexcept
{
	std::string_view Result = "Clamp";
	switch (Type)
	{
	case EExtrapolationType::Clamp:
		Result = "Clamp";
		break;
	case EExtrapolationType::Cycle:
		Result = "Cycle";
		break;
	case EExtrapolationType::Linear:
		Result = "Linear";
		break;
	}
	return Result;
}

[[nodiscard]] bool ParseExtrapolationType(std::string_view Name, EExtrapolationType& OutType) noexcept
{
	if (Name == "Clamp")
	{
		OutType = EExtrapolationType::Clamp;
		return true;
	}
	if (Name == "Cycle")
	{
		OutType = EExtrapolationType::Cycle;
		return true;
	}
	if (Name == "Linear")
	{
		OutType = EExtrapolationType::Linear;
		return true;
	}
	return false;
}

// ── cell validation / emit / parse ───────────────────────────────────────────────────────────────

/// @brief `true` when the payload selected by `Type` is a value this build can serialize exactly.
[[nodiscard]] bool IsCellWellFormed(const FDataCellValue& Cell) noexcept
{
	bool bWellFormed = false;
	switch (Cell.Type)
	{
	case EDataColumnType::Int64:
	case EDataColumnType::Bool:
	case EDataColumnType::String:
	case EDataColumnType::TagId:
	case EDataColumnType::Guid:
		bWellFormed = true;
		break;
	case EDataColumnType::Float:
		bWellFormed = IsFiniteFloat(Cell.FloatValue);
		break;
	case EDataColumnType::Double:
		bWellFormed = IsFiniteDouble(Cell.DoubleValue);
		break;
	case EDataColumnType::Vec3:
		bWellFormed = IsFiniteVec3(Cell.VecValue);
		break;
	}
	return bWellFormed;
}

void AppendCell(std::string& Out, const FDataCellValue& Cell)
{
	Out.append("{ \"Type\": ");
	AppendJsonString(Out, ToColumnTypeName(Cell.Type));
	Out.append(", \"Value\": ");

	if (Cell.Type == EDataColumnType::Int64)
	{
		AppendInt64(Out, Cell.Int64Value);
	}
	else if (Cell.Type == EDataColumnType::Float)
	{
		AppendFloat(Out, Cell.FloatValue);
	}
	else if (Cell.Type == EDataColumnType::Double)
	{
		AppendDouble(Out, Cell.DoubleValue);
	}
	else if (Cell.Type == EDataColumnType::Bool)
	{
		Out.append(Cell.BoolValue ? "true" : "false");
	}
	else if (Cell.Type == EDataColumnType::String)
	{
		AppendJsonString(Out, Cell.StringValue);
	}
	else if (Cell.Type == EDataColumnType::Vec3)
	{
		Out.push_back('[');
		AppendFloat(Out, Cell.VecValue.X);
		Out.append(", ");
		AppendFloat(Out, Cell.VecValue.Y);
		Out.append(", ");
		AppendFloat(Out, Cell.VecValue.Z);
		Out.push_back(']');
	}
	else if (Cell.Type == EDataColumnType::TagId)
	{
		AppendQuotedHex64(Out, Cell.TagValue);
	}
	else
	{
		Out.push_back('[');
		AppendQuotedHex64(Out, Cell.GuidValue.High);
		Out.append(", ");
		AppendQuotedHex64(Out, Cell.GuidValue.Low);
		Out.push_back(']');
	}

	Out.append(" }");
}

[[nodiscard]] bool ParseCell(const FJsonValue& Value, FDataCellValue& OutCell)
{
	if (Value.Type != EJsonValueType::Object)
	{
		return false;
	}

	const FJsonValue* TypeField = Value.FindMember("Type");
	const FJsonValue* Payload   = Value.FindMember("Value");
	if (TypeField == nullptr || Payload == nullptr)
	{
		return false;
	}

	std::string TypeName;
	if (!ReadString(*TypeField, TypeName))
	{
		return false;
	}

	EDataColumnType ColumnType = EDataColumnType::Int64;
	if (!ParseColumnType(TypeName, ColumnType))
	{
		return false;
	}

	FDataCellValue Cell;
	Cell.Type = ColumnType;

	bool bParsed = false;
	if (ColumnType == EDataColumnType::Int64)
	{
		bParsed = ReadInt64(*Payload, Cell.Int64Value);
	}
	else if (ColumnType == EDataColumnType::Float)
	{
		bParsed = ReadFloat(*Payload, Cell.FloatValue);
	}
	else if (ColumnType == EDataColumnType::Double)
	{
		bParsed = ReadDouble(*Payload, Cell.DoubleValue);
	}
	else if (ColumnType == EDataColumnType::Bool)
	{
		bParsed = ReadBool(*Payload, Cell.BoolValue);
	}
	else if (ColumnType == EDataColumnType::String)
	{
		bParsed = ReadString(*Payload, Cell.StringValue);
	}
	else if (ColumnType == EDataColumnType::Vec3)
	{
		if (Payload->Type == EJsonValueType::Array && Payload->Items.size() == 3)
		{
			bParsed = ReadFloat(Payload->Items[0], Cell.VecValue.X)
				&& ReadFloat(Payload->Items[1], Cell.VecValue.Y)
				&& ReadFloat(Payload->Items[2], Cell.VecValue.Z);
		}
	}
	else if (ColumnType == EDataColumnType::TagId)
	{
		std::string Hex;
		if (ReadString(*Payload, Hex))
		{
			bParsed = ReadHex64(Hex, Cell.TagValue);
		}
	}
	else if (ColumnType == EDataColumnType::Guid)
	{
		if (Payload->Type == EJsonValueType::Array && Payload->Items.size() == 2)
		{
			std::string HighHex;
			std::string LowHex;
			if (ReadString(Payload->Items[0], HighHex) && ReadString(Payload->Items[1], LowHex))
			{
				bParsed = ReadHex64(HighHex, Cell.GuidValue.High)
					&& ReadHex64(LowHex, Cell.GuidValue.Low);
			}
		}
	}

	if (!bParsed || !IsCellWellFormed(Cell))
	{
		return false;
	}

	OutCell = std::move(Cell);
	return true;
}

// ── curve evaluation ─────────────────────────────────────────────────────────────────────────────

/// @brief Samples the interior of the key span (`Time` is assumed to lie inside it).
[[nodiscard]] double EvaluateCurveSpan(const std::vector<FCurveKey>& Keys, double Time) noexcept
{
	if (Time <= Keys.front().Time)
	{
		return Keys.front().Value;
	}
	if (Time >= Keys.back().Time)
	{
		return Keys.back().Value;
	}

	// Locate the segment [Low, Low + 1] with a half-open binary search (no comparator lambda).
	std::size_t Low  = 0;
	std::size_t High = Keys.size() - 1;
	while (High - Low > 1)
	{
		const std::size_t Middle = Low + (High - Low) / 2;
		if (Keys[Middle].Time <= Time)
		{
			Low = Middle;
		}
		else
		{
			High = Middle;
		}
	}

	const FCurveKey& Arrive = Keys[Low];
	const FCurveKey& Leave  = Keys[Low + 1];
	const double     Span   = Leave.Time - Arrive.Time;
	if (!(Span > 0.0))
	{
		return Leave.Value;
	}

	const double U = (Time - Arrive.Time) / Span;
	if (Arrive.InterpType == ECurveInterpType::Constant)
	{
		return Arrive.Value;
	}
	if (Arrive.InterpType == ECurveInterpType::CubicHermite)
	{
		const double U2  = U * U;
		const double U3  = U2 * U;
		const double H00 = 2.0 * U3 - 3.0 * U2 + 1.0;
		const double H10 = U3 - 2.0 * U2 + U;
		const double H01 = -2.0 * U3 + 3.0 * U2;
		const double H11 = U3 - U2;
		return H00 * Arrive.Value + H10 * Span * Arrive.LeaveTangent + H01 * Leave.Value
			+ H11 * Span * Leave.ArriveTangent;
	}
	return Arrive.Value + (Leave.Value - Arrive.Value) * U;
}

/// @brief Samples a whole curve, including both extrapolation regions.
[[nodiscard]] double EvaluateCurveAt(const FCurveDesc& Curve, double Time) noexcept
{
	if (Curve.Keys.empty())
	{
		return Curve.DefaultValue;
	}
	if (Curve.Keys.size() == 1 || !IsFiniteDouble(Time))
	{
		// A single key has no slope to continue and a non-finite query time has no meaningful wrap.
		return Curve.Keys.front().Value;
	}

	const double FirstTime = Curve.Keys.front().Time;
	const double LastTime  = Curve.Keys.back().Time;

	if (Time >= FirstTime && Time <= LastTime)
	{
		return EvaluateCurveSpan(Curve.Keys, Time);
	}

	if (Curve.ExtrapolationType == EExtrapolationType::Cycle)
	{
		const double Period = Curve.CyclePeriod > 0.0 ? Curve.CyclePeriod : (LastTime - FirstTime);
		if (!(Period > 0.0))
		{
			return Curve.Keys.front().Value;
		}
		double Wrapped = FirstTime + std::fmod(Time - FirstTime, Period);
		if (Wrapped < FirstTime)
		{
			Wrapped += Period;
		}
		// A period longer than the key span leaves a gap between the last key and the wrap point: the
		// span sampler holds the boundary value there instead of inventing a slope.
		return EvaluateCurveSpan(Curve.Keys, Wrapped);
	}

	if (Curve.ExtrapolationType == EExtrapolationType::Linear)
	{
		if (Time < FirstTime)
		{
			return Curve.Keys.front().Value + (Time - FirstTime) * Curve.Keys.front().LeaveTangent;
		}
		return Curve.Keys.back().Value + (Time - LastTime) * Curve.Keys.back().ArriveTangent;
	}

	return Time < FirstTime ? Curve.Keys.front().Value : Curve.Keys.back().Value;
}

// ── storage + validated construction ─────────────────────────────────────────────────────────────

/// @brief One registered table: its schema plus its rows keyed by row name (canonical order).
struct FTableStorage
{
	std::string                                       TableName;
	std::vector<FDataTableColumnDesc>                  Columns;
	std::map<std::string, FDataTableRow, std::less<>> Rows;
};

/// @brief Builds a validated table copy (schema, row/cell counts, cell types, finite payloads).
[[nodiscard]] bool BuildTableStorage(const FDataTableDesc& Desc, FTableStorage& OutTable)
{
	if (Desc.TableName.empty() || Desc.Columns.empty())
	{
		return false;
	}

	FTableStorage Built;
	Built.TableName = Desc.TableName;
	Built.Columns.reserve(Desc.Columns.size());

	for (const FDataTableColumnDesc& Column : Desc.Columns)
	{
		if (Column.ColumnName.empty())
		{
			return false;
		}
		for (const FDataTableColumnDesc& Existing : Built.Columns)
		{
			if (Existing.ColumnName == Column.ColumnName)
			{
				return false;
			}
		}
		Built.Columns.push_back(Column);
	}

	for (const FDataTableRow& Row : Desc.Rows)
	{
		if (Row.RowName.empty() || Row.Cells.size() != Built.Columns.size())
		{
			return false;
		}
		for (std::size_t Index = 0; Index < Row.Cells.size(); ++Index)
		{
			if (Row.Cells[Index].Type != Built.Columns[Index].Type
				|| !IsCellWellFormed(Row.Cells[Index]))
			{
				return false;
			}
		}

		const std::string Key = Row.RowName;
		FDataTableRow    Stored = Row;
		if (!Built.Rows.emplace(Key, std::move(Stored)).second)
		{
			return false; // a duplicate row name
		}
	}

	OutTable = std::move(Built);
	return true;
}

/// @brief Builds a validated curve copy (finite keys, strictly increasing times).
[[nodiscard]] bool BuildCurveStorage(const FCurveDesc& Desc, FCurveDesc& OutCurve)
{
	if (Desc.CurveName.empty())
	{
		return false;
	}
	if (!IsFiniteDouble(Desc.CyclePeriod) || Desc.CyclePeriod < 0.0 || !IsFiniteDouble(Desc.DefaultValue))
	{
		return false;
	}
	for (const FCurveKey& Key : Desc.Keys)
	{
		if (!IsFiniteDouble(Key.Time) || !IsFiniteDouble(Key.Value)
			|| !IsFiniteDouble(Key.ArriveTangent) || !IsFiniteDouble(Key.LeaveTangent))
		{
			return false;
		}
	}

	FCurveDesc Sorted = Desc;
	std::stable_sort(Sorted.Keys.begin(), Sorted.Keys.end(),
		[](const FCurveKey& Left, const FCurveKey& Right) noexcept { return Left.Time < Right.Time; });
	for (std::size_t Index = 1; Index < Sorted.Keys.size(); ++Index)
	{
		if (!(Sorted.Keys[Index - 1].Time < Sorted.Keys[Index].Time))
		{
			return false; // two keys at the same time: the segment length would be zero
		}
	}

	OutCurve = std::move(Sorted);
	return true;
}

// ── document parsing ─────────────────────────────────────────────────────────────────────────────

/// @brief The optional top-level `"FormatVersion"`; absent means "current", a mismatch is refused.
[[nodiscard]] bool CheckFormatVersion(const FJsonValue& Root)
{
	const FJsonValue* VersionField = Root.FindMember("FormatVersion");
	if (VersionField == nullptr)
	{
		return true;
	}
	std::int64_t Version = 0;
	if (!ReadInt64(*VersionField, Version))
	{
		return false;
	}
	return Version == KDataJsonFormatVersion;
}

[[nodiscard]] bool ParseTableDocument(const FJsonValue& Root, FDataTableDesc& OutDesc)
{
	if (!CheckFormatVersion(Root))
	{
		return false;
	}

	const FJsonValue* TableField = Root.FindMember("Table");
	if (TableField == nullptr || TableField->Type != EJsonValueType::Object)
	{
		return false;
	}

	const FJsonValue* NameField = TableField->FindMember("Name");
	if (NameField == nullptr || !ReadString(*NameField, OutDesc.TableName))
	{
		return false;
	}

	const FJsonValue* ColumnsField = TableField->FindMember("Columns");
	if (ColumnsField == nullptr || ColumnsField->Type != EJsonValueType::Array)
	{
		return false;
	}
	for (const FJsonValue& ColumnValue : ColumnsField->Items)
	{
		if (ColumnValue.Type != EJsonValueType::Object)
		{
			return false;
		}
		const FJsonValue* ColumnNameField = ColumnValue.FindMember("Name");
		const FJsonValue* ColumnTypeField = ColumnValue.FindMember("Type");
		if (ColumnNameField == nullptr || ColumnTypeField == nullptr)
		{
			return false;
		}

		FDataTableColumnDesc Column;
		std::string          TypeName;
		if (!ReadString(*ColumnNameField, Column.ColumnName) || !ReadString(*ColumnTypeField, TypeName))
		{
			return false;
		}
		if (!ParseColumnType(TypeName, Column.Type))
		{
			return false;
		}
		OutDesc.Columns.push_back(std::move(Column));
	}

	const FJsonValue* RowsField = TableField->FindMember("Rows");
	if (RowsField == nullptr || RowsField->Type != EJsonValueType::Array)
	{
		return false;
	}
	for (const FJsonValue& RowValue : RowsField->Items)
	{
		if (RowValue.Type != EJsonValueType::Object)
		{
			return false;
		}
		const FJsonValue* RowNameField = RowValue.FindMember("Name");
		const FJsonValue* CellsField   = RowValue.FindMember("Cells");
		if (RowNameField == nullptr || CellsField == nullptr
			|| CellsField->Type != EJsonValueType::Array)
		{
			return false;
		}

		FDataTableRow Row;
		if (!ReadString(*RowNameField, Row.RowName))
		{
			return false;
		}
		for (const FJsonValue& CellValue : CellsField->Items)
		{
			FDataCellValue Cell;
			if (!ParseCell(CellValue, Cell))
			{
				return false;
			}
			Row.Cells.push_back(std::move(Cell));
		}
		OutDesc.Rows.push_back(std::move(Row));
	}

	return true;
}

[[nodiscard]] bool ParseCurveDocument(const FJsonValue& Root, FCurveDesc& OutDesc)
{
	if (!CheckFormatVersion(Root))
	{
		return false;
	}

	const FJsonValue* CurveField = Root.FindMember("Curve");
	if (CurveField == nullptr || CurveField->Type != EJsonValueType::Object)
	{
		return false;
	}

	const FJsonValue* NameField = CurveField->FindMember("Name");
	if (NameField == nullptr || !ReadString(*NameField, OutDesc.CurveName))
	{
		return false;
	}

	const FJsonValue* ExtrapolationField = CurveField->FindMember("ExtrapolationType");
	if (ExtrapolationField != nullptr)
	{
		std::string ExtrapolationName;
		if (!ReadString(*ExtrapolationField, ExtrapolationName)
			|| !ParseExtrapolationType(ExtrapolationName, OutDesc.ExtrapolationType))
		{
			return false;
		}
	}

	const FJsonValue* CyclePeriodField = CurveField->FindMember("CyclePeriod");
	if (CyclePeriodField != nullptr && !ReadDouble(*CyclePeriodField, OutDesc.CyclePeriod))
	{
		return false;
	}

	const FJsonValue* DefaultValueField = CurveField->FindMember("DefaultValue");
	if (DefaultValueField != nullptr && !ReadDouble(*DefaultValueField, OutDesc.DefaultValue))
	{
		return false;
	}

	const FJsonValue* KeysField = CurveField->FindMember("Keys");
	if (KeysField == nullptr || KeysField->Type != EJsonValueType::Array)
	{
		return false;
	}
	for (const FJsonValue& KeyValue : KeysField->Items)
	{
		if (KeyValue.Type != EJsonValueType::Object)
		{
			return false;
		}

		FCurveKey Key;
		const FJsonValue* TimeField = KeyValue.FindMember("Time");
		const FJsonValue* ValueField = KeyValue.FindMember("Value");
		if (TimeField == nullptr || ValueField == nullptr
			|| !ReadDouble(*TimeField, Key.Time) || !ReadDouble(*ValueField, Key.Value))
		{
			return false;
		}

		const FJsonValue* ArriveField = KeyValue.FindMember("ArriveTangent");
		if (ArriveField != nullptr && !ReadDouble(*ArriveField, Key.ArriveTangent))
		{
			return false;
		}
		const FJsonValue* LeaveField = KeyValue.FindMember("LeaveTangent");
		if (LeaveField != nullptr && !ReadDouble(*LeaveField, Key.LeaveTangent))
		{
			return false;
		}

		const FJsonValue* InterpField = KeyValue.FindMember("InterpType");
		if (InterpField != nullptr)
		{
			std::string InterpName;
			if (!ReadString(*InterpField, InterpName) || !ParseInterpType(InterpName, Key.InterpType))
			{
				return false;
			}
		}

		OutDesc.Keys.push_back(Key);
	}

	return true;
}

// ── document emission ────────────────────────────────────────────────────────────────────────────

void AppendTableJson(std::string& Out, const FTableStorage& Table)
{
	Out.append("{\n  \"FormatVersion\": ");
	AppendInt64(Out, KDataJsonFormatVersion);
	Out.append(",\n  \"Table\": {\n    \"Name\": ");
	AppendJsonString(Out, Table.TableName);
	Out.append(",\n    \"Columns\": [");

	if (!Table.Columns.empty())
	{
		Out.push_back('\n');
		for (std::size_t Index = 0; Index < Table.Columns.size(); ++Index)
		{
			Out.append("      { \"Name\": ");
			AppendJsonString(Out, Table.Columns[Index].ColumnName);
			Out.append(", \"Type\": ");
			AppendJsonString(Out, ToColumnTypeName(Table.Columns[Index].Type));
			Out.append(" }");
			if (Index + 1 < Table.Columns.size())
			{
				Out.push_back(',');
			}
			Out.push_back('\n');
		}
		Out.append("    ");
	}

	Out.append("],\n    \"Rows\": [");

	if (!Table.Rows.empty())
	{
		Out.push_back('\n');
		std::size_t Emitted = 0;
		for (const auto& RowPair : Table.Rows)
		{
			Out.append("      {\n        \"Name\": ");
			AppendJsonString(Out, RowPair.first);
			Out.append(",\n        \"Cells\": [");

			const std::vector<FDataCellValue>& Cells = RowPair.second.Cells;
			if (!Cells.empty())
			{
				Out.push_back('\n');
				for (std::size_t Index = 0; Index < Cells.size(); ++Index)
				{
					Out.append("          ");
					AppendCell(Out, Cells[Index]);
					if (Index + 1 < Cells.size())
					{
						Out.push_back(',');
					}
					Out.push_back('\n');
				}
				Out.append("        ");
			}

			Out.append("]\n      }");
			++Emitted;
			if (Emitted < Table.Rows.size())
			{
				Out.push_back(',');
			}
			Out.push_back('\n');
		}
		Out.append("    ");
	}

	Out.append("]\n  }\n}\n");
}

void AppendCurveJson(std::string& Out, const FCurveDesc& Curve)
{
	Out.append("{\n  \"FormatVersion\": ");
	AppendInt64(Out, KDataJsonFormatVersion);
	Out.append(",\n  \"Curve\": {\n    \"Name\": ");
	AppendJsonString(Out, Curve.CurveName);
	Out.append(",\n    \"ExtrapolationType\": ");
	AppendJsonString(Out, ToExtrapolationTypeName(Curve.ExtrapolationType));
	Out.append(",\n    \"CyclePeriod\": ");
	AppendDouble(Out, Curve.CyclePeriod);
	Out.append(",\n    \"DefaultValue\": ");
	AppendDouble(Out, Curve.DefaultValue);
	Out.append(",\n    \"Keys\": [");

	if (!Curve.Keys.empty())
	{
		Out.push_back('\n');
		for (std::size_t Index = 0; Index < Curve.Keys.size(); ++Index)
		{
			const FCurveKey& Key = Curve.Keys[Index];
			Out.append("      { \"Time\": ");
			AppendDouble(Out, Key.Time);
			Out.append(", \"Value\": ");
			AppendDouble(Out, Key.Value);
			Out.append(", \"ArriveTangent\": ");
			AppendDouble(Out, Key.ArriveTangent);
			Out.append(", \"LeaveTangent\": ");
			AppendDouble(Out, Key.LeaveTangent);
			Out.append(", \"InterpType\": ");
			AppendJsonString(Out, ToInterpTypeName(Key.InterpType));
			Out.append(" }");
			if (Index + 1 < Curve.Keys.size())
			{
				Out.push_back(',');
			}
			Out.push_back('\n');
		}
		Out.append("    ");
	}

	Out.append("]\n  }\n}\n");
}

/// @brief The anonymous `DataTable` module: `IModule` + `IDataTableService`.
class FDataTableModule final
	: public Maho::IModule
	, public Maho::IDataTableService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IDataTableService / row tables ────────────────────────────────────────────────────────
	[[nodiscard]] bool RegisterTable(const FDataTableDesc& Desc) override;
	[[nodiscard]] bool FindRow(std::string_view TableName, std::string_view RowName,
		FDataTableRow& OutRow) const override;
	[[nodiscard]] std::size_t GetRowCount(std::string_view TableName) const override;
	[[nodiscard]] bool        HasTable(std::string_view TableName) const override;
	bool                      RemoveTable(std::string_view TableName) override;
	[[nodiscard]] std::string ExportTableJson(std::string_view TableName) const override;
	[[nodiscard]] bool        ImportTableJson(std::string_view Json) override;

	// ── IDataTableService / curves ────────────────────────────────────────────────────────────
	[[nodiscard]] bool   RegisterCurve(const FCurveDesc& Desc) override;
	[[nodiscard]] double EvaluateCurve(std::string_view CurveName, double Time) const override;
	[[nodiscard]] bool   HasCurve(std::string_view CurveName) const override;
	bool                 RemoveCurve(std::string_view CurveName) override;
	[[nodiscard]] std::string ExportCurveJson(std::string_view CurveName) const override;
	[[nodiscard]] bool        ImportCurveJson(std::string_view Json) override;

	// ── IDataTableService / data assets ───────────────────────────────────────────────────────
	[[nodiscard]] bool RegisterDataAsset(const FDataAssetRecord& Record) override;
	[[nodiscard]] bool FindDataAsset(std::string_view AssetName,
		FDataAssetRecord& OutRecord) const override;
	bool RemoveDataAsset(std::string_view AssetName) override;

	// ── IDataTableService / lifecycle ─────────────────────────────────────────────────────────
	void Clear() override;

private:
	mutable std::shared_mutex                            Mutex;
	std::map<std::string, FTableStorage, std::less<>>    Tables;
	std::map<std::string, FCurveDesc, std::less<>>       Curves;
	std::map<std::string, FDataAssetRecord, std::less<>> DataAssets;
};

// ── IModule ──────────────────────────────────────────────────────────────────────────────────────

bool FDataTableModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetDataTableService() != nullptr)
	{
		MAHO_LOG_ERROR("DataTable", "an IDataTableService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IDataTableService>(this))
	{
		MAHO_LOG_ERROR("DataTable", "the IDataTableService slot was rejected by the service registry");
		return false;
	}
	MAHO_LOG_INFO("DataTable", "typed tabular data service installed (row tables + curves + data assets)");
	return true;
}

void FDataTableModule::Shutdown(Maho::FModuleContext& Context)
{
	(void)Context.Services.Unregister<Maho::IDataTableService>(this);

	const std::unique_lock Lock(Mutex);
	Tables.clear();
	Curves.clear();
	DataAssets.clear();

	MAHO_LOG_INFO("DataTable", "tabular data service shut down (every table / curve / asset released)");
}

// ── row tables ───────────────────────────────────────────────────────────────────────────────────

bool FDataTableModule::RegisterTable(const FDataTableDesc& Desc)
{
	FTableStorage Built;
	if (!BuildTableStorage(Desc, Built))
	{
		MAHO_LOG_ERROR("DataTable", "the table registration was rejected: schema, row or cell validation failed");
		return false;
	}

	const std::string  TableName = Built.TableName;
	const std::unique_lock Lock(Mutex);
	Tables.insert_or_assign(TableName, std::move(Built));
	return true;
}

bool FDataTableModule::FindRow(std::string_view TableName, std::string_view RowName,
	FDataTableRow& OutRow) const
{
	const std::shared_lock Lock(Mutex);

	const auto TableIterator = Tables.find(TableName);
	if (TableIterator == Tables.end())
	{
		return false;
	}
	const auto RowIterator = TableIterator->second.Rows.find(RowName);
	if (RowIterator == TableIterator->second.Rows.end())
	{
		return false;
	}

	OutRow = RowIterator->second;
	return true;
}

std::size_t FDataTableModule::GetRowCount(std::string_view TableName) const
{
	const std::shared_lock Lock(Mutex);

	const auto TableIterator = Tables.find(TableName);
	return TableIterator == Tables.end() ? std::size_t{ 0 } : TableIterator->second.Rows.size();
}

bool FDataTableModule::HasTable(std::string_view TableName) const
{
	const std::shared_lock Lock(Mutex);
	return Tables.find(TableName) != Tables.end();
}

bool FDataTableModule::RemoveTable(std::string_view TableName)
{
	const std::unique_lock Lock(Mutex);

	const auto TableIterator = Tables.find(TableName);
	if (TableIterator == Tables.end())
	{
		return false;
	}
	Tables.erase(TableIterator);
	return true;
}

std::string FDataTableModule::ExportTableJson(std::string_view TableName) const
{
	const std::shared_lock Lock(Mutex);

	const auto TableIterator = Tables.find(TableName);
	if (TableIterator == Tables.end())
	{
		return std::string();
	}

	std::string Json;
	AppendTableJson(Json, TableIterator->second);
	return Json;
}

bool FDataTableModule::ImportTableJson(std::string_view Json)
{
	FJsonValue Value;
	FJsonParser Parser(Json);
	if (!Parser.ParseDocument(Value))
	{
		MAHO_LOG_ERROR("DataTable", "the table document was rejected: malformed JSON");
		return false;
	}

	FDataTableDesc Desc;
	if (!ParseTableDocument(Value, Desc))
	{
		MAHO_LOG_ERROR("DataTable", "the table document was rejected: unexpected schema");
		return false;
	}
	return RegisterTable(Desc);
}

// ── curves ───────────────────────────────────────────────────────────────────────────────────────

bool FDataTableModule::RegisterCurve(const FCurveDesc& Desc)
{
	FCurveDesc Built;
	if (!BuildCurveStorage(Desc, Built))
	{
		MAHO_LOG_ERROR("DataTable", "the curve registration was rejected: name, key or tangent validation failed");
		return false;
	}

	const std::string  CurveName = Built.CurveName;
	const std::unique_lock Lock(Mutex);
	Curves.insert_or_assign(CurveName, std::move(Built));
	return true;
}

double FDataTableModule::EvaluateCurve(std::string_view CurveName, double Time) const
{
	const std::shared_lock Lock(Mutex);

	const auto CurveIterator = Curves.find(CurveName);
	if (CurveIterator == Curves.end())
	{
		return 0.0;
	}
	return EvaluateCurveAt(CurveIterator->second, Time);
}

bool FDataTableModule::HasCurve(std::string_view CurveName) const
{
	const std::shared_lock Lock(Mutex);
	return Curves.find(CurveName) != Curves.end();
}

bool FDataTableModule::RemoveCurve(std::string_view CurveName)
{
	const std::unique_lock Lock(Mutex);

	const auto CurveIterator = Curves.find(CurveName);
	if (CurveIterator == Curves.end())
	{
		return false;
	}
	Curves.erase(CurveIterator);
	return true;
}

std::string FDataTableModule::ExportCurveJson(std::string_view CurveName) const
{
	const std::shared_lock Lock(Mutex);

	const auto CurveIterator = Curves.find(CurveName);
	if (CurveIterator == Curves.end())
	{
		return std::string();
	}

	std::string Json;
	AppendCurveJson(Json, CurveIterator->second);
	return Json;
}

bool FDataTableModule::ImportCurveJson(std::string_view Json)
{
	FJsonValue Value;
	FJsonParser Parser(Json);
	if (!Parser.ParseDocument(Value))
	{
		MAHO_LOG_ERROR("DataTable", "the curve document was rejected: malformed JSON");
		return false;
	}

	FCurveDesc Desc;
	if (!ParseCurveDocument(Value, Desc))
	{
		MAHO_LOG_ERROR("DataTable", "the curve document was rejected: unexpected schema");
		return false;
	}
	return RegisterCurve(Desc);
}

// ── data assets ──────────────────────────────────────────────────────────────────────────────────

bool FDataTableModule::RegisterDataAsset(const FDataAssetRecord& Record)
{
	if (Record.Name.empty())
	{
		MAHO_LOG_ERROR("DataTable", "the data asset registration was rejected: empty asset name");
		return false;
	}

	FDataAssetRecord Built = Record;
	std::stable_sort(Built.Fields.begin(), Built.Fields.end(),
		[](const FDataFieldEntry& Left, const FDataFieldEntry& Right) noexcept
		{ return Left.FieldName < Right.FieldName; });

	for (std::size_t Index = 0; Index < Built.Fields.size(); ++Index)
	{
		if (Built.Fields[Index].FieldName.empty() || !IsCellWellFormed(Built.Fields[Index].Value))
		{
			MAHO_LOG_ERROR("DataTable", "the data asset registration was rejected: a field is invalid");
			return false;
		}
		if (Index > 0 && Built.Fields[Index - 1].FieldName == Built.Fields[Index].FieldName)
		{
			MAHO_LOG_ERROR("DataTable", "the data asset registration was rejected: duplicate field name");
			return false;
		}
	}

	const std::string  AssetName = Built.Name;
	const std::unique_lock Lock(Mutex);
	DataAssets.insert_or_assign(AssetName, std::move(Built));
	return true;
}

bool FDataTableModule::FindDataAsset(std::string_view AssetName,
	FDataAssetRecord& OutRecord) const
{
	const std::shared_lock Lock(Mutex);

	const auto AssetIterator = DataAssets.find(AssetName);
	if (AssetIterator == DataAssets.end())
	{
		return false;
	}

	OutRecord = AssetIterator->second;
	return true;
}

bool FDataTableModule::RemoveDataAsset(std::string_view AssetName)
{
	const std::unique_lock Lock(Mutex);

	const auto AssetIterator = DataAssets.find(AssetName);
	if (AssetIterator == DataAssets.end())
	{
		return false;
	}
	DataAssets.erase(AssetIterator);
	return true;
}

// ── lifecycle ────────────────────────────────────────────────────────────────────────────────────

void FDataTableModule::Clear()
{
	const std::unique_lock Lock(Mutex);
	Tables.clear();
	Curves.clear();
	DataAssets.clear();
}

} // namespace

// No runtime dependency: the service is ordered maps plus pure value logic, so it installs FIRST in any
// batch and works in a process that never installed Log (the log macros are null-service safe).
static constexpr const char* KDataTableDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FDataTableModule, "DataTable", KDataTableDependencies)
