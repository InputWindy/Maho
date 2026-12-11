/// @file
/// @brief 一个洁净、零依赖、只读的 JSON 解析器（RFC 8259 子集：完整数字 / 字符串 / 转义 / 数组 / 对象）。
///
/// 为什么自己写而不是拉第三方：`GameWorld.dll` 的构建红线是"只链接 header-only 的 `*.Interfaces`
/// 目标"，引入任何 JSON 库都会立刻变成一条跨插件 `.lib` 导入。为什么不用 `Archive`：`Archive.dll` 是
/// **可选**服务（一个 CLI 进程可以完全没装它），而 `.mworld` / `world_scene_manifest.json` 的加载
/// 必须在这个前提下依然工作 —— 这正是本节"CPU 半边零依赖"的要求。
///
/// 契约：
///   - **不抛异常**：任何畸形输入都返回 `false` 并给出行列位置；
///   - **边界安全**：递归深度有上限（`KMaxJsonDepth`），字符串 / 数组长度只受输入大小约束；
///   - **确定性**：对象成员保留输入顺序，重复键取**第一个**（与"未知字段跳过"的宽松语义一致）；
///   - **不做单位换算**：数字原样返回 `double`，语义归调用方。
#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Maho::GameWorldJson
{

/// @brief JSON 值分类。
enum class EJsonValueType : std::uint8_t
{
	Null = 0,
	Bool,
	Number,
	String,
	Array,
	Object,
};

struct FJsonValue;

/// @brief 一个对象成员（保留输入顺序）。
///
/// @note 与 `FJsonValue` 是互相包含的关系，因此先**前置声明**、在 `FJsonValue` 之后才给出定义：
///       `std::vector<不完整类型>` 自 C++17 起是合法的，而任何真正触碰 `FJsonMember` 成员的函数
///       （`Find` / `GetArraySize`）都在两个定义之后才内联展开。
struct FJsonMember;

/// @brief 一棵 JSON 值树。
struct FJsonValue
{
	EJsonValueType Type = EJsonValueType::Null;

	bool        BoolValue   = false;
	double      NumberValue = 0.0;
	std::string StringValue;

	std::vector<FJsonValue>  ArrayValues;
	std::vector<FJsonMember> ObjectMembers;

	[[nodiscard]] bool IsNull() const noexcept { return Type == EJsonValueType::Null; }
	[[nodiscard]] bool IsObject() const noexcept { return Type == EJsonValueType::Object; }
	[[nodiscard]] bool IsArray() const noexcept { return Type == EJsonValueType::Array; }
	[[nodiscard]] bool IsString() const noexcept { return Type == EJsonValueType::String; }
	[[nodiscard]] bool IsNumber() const noexcept { return Type == EJsonValueType::Number; }
	[[nodiscard]] bool IsBool() const noexcept { return Type == EJsonValueType::Bool; }

	/// @brief 查找成员（重复键取第一个）。非对象 / 找不到返回 `nullptr`。
	[[nodiscard]] const FJsonValue* Find(std::string_view Name) const noexcept;

	/// @brief 数组长度（非数组为 0）。
	[[nodiscard]] std::size_t GetArraySize() const noexcept;
};

/// @brief 一个对象成员（保留输入顺序；`FJsonValue` 完整定义之后才可实例化）。
struct FJsonMember
{
	std::string Name;
	FJsonValue  Value;
};

inline const FJsonValue* FJsonValue::Find(std::string_view Name) const noexcept
{
	if (Type != EJsonValueType::Object)
	{
		return nullptr;
	}
	for (const FJsonMember& Member : ObjectMembers)
	{
		if (Member.Name == Name)
		{
			return &Member.Value;
		}
	}
	return nullptr;
}

inline std::size_t FJsonValue::GetArraySize() const noexcept
{
	return (Type == EJsonValueType::Array) ? ArrayValues.size() : std::size_t{ 0 };
}

/// @brief 递归深度上限：一个恶意的 `[[[[...` 输入不能让解析器爆栈。
inline constexpr int KMaxJsonDepth = 96;

namespace Detail
{

/// @brief 手写 UTF-8 编码（避免 `<codecvt>` 这类已弃用的设施）。
inline void AppendUtf8(std::string& Out, std::uint32_t CodePoint)
{
	if (CodePoint <= 0x7Fu)
	{
		Out.push_back(static_cast<char>(CodePoint));
	}
	else if (CodePoint <= 0x7FFu)
	{
		Out.push_back(static_cast<char>(0xC0u | (CodePoint >> 6)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
	else if (CodePoint <= 0xFFFFu)
	{
		Out.push_back(static_cast<char>(0xE0u | (CodePoint >> 12)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
	else
	{
		Out.push_back(static_cast<char>(0xF0u | (CodePoint >> 18)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 12) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | ((CodePoint >> 6) & 0x3Fu)));
		Out.push_back(static_cast<char>(0x80u | (CodePoint & 0x3Fu)));
	}
}

[[nodiscard]] inline bool IsHexDigit(char Character) noexcept
{
	return (Character >= '0' && Character <= '9') || (Character >= 'a' && Character <= 'f')
		|| (Character >= 'A' && Character <= 'F');
}

[[nodiscard]] inline std::uint32_t HexValue(char Character) noexcept
{
	if (Character >= '0' && Character <= '9')
	{
		return static_cast<std::uint32_t>(Character - '0');
	}
	if (Character >= 'a' && Character <= 'f')
	{
		return static_cast<std::uint32_t>(Character - 'a') + 10u;
	}
	return static_cast<std::uint32_t>(Character - 'A') + 10u;
}

/// @brief 递归下降解析器。
class CParser
{
public:
	explicit CParser(std::string_view InText) noexcept
		: Text(InText)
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

	[[nodiscard]] const std::string& GetError() const noexcept { return Error; }

private:
	[[nodiscard]] bool Fail(const char* Message)
	{
		if (Error.empty())
		{
			Error = Message;
			Error += " (offset ";
			Error += std::to_string(Cursor);
			Error += ")";
		}
		return false;
	}

	void SkipWhitespace() noexcept
	{
		while (Cursor < Text.size())
		{
			const char Character = Text[Cursor];
			if (Character == ' ' || Character == '\t' || Character == '\n' || Character == '\r')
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
			return Fail("truncated literal");
		}
		if (Text.compare(Cursor, Literal.size(), Literal) != 0)
		{
			return Fail("unexpected literal");
		}
		Cursor += Literal.size();
		return true;
	}

	[[nodiscard]] bool ParseValue(FJsonValue& Out, int Depth)
	{
		if (Depth > KMaxJsonDepth)
		{
			return Fail("maximum nesting depth exceeded");
		}
		if (Cursor >= Text.size())
		{
			return Fail("unexpected end of input");
		}

		switch (Text[Cursor])
		{
		case '{':
			return ParseObject(Out, Depth);
		case '[':
			return ParseArray(Out, Depth);
		case '"':
			Out.Type = EJsonValueType::String;
			return ParseString(Out.StringValue);
		case 't':
			Out.Type      = EJsonValueType::Bool;
			Out.BoolValue = true;
			return ConsumeLiteral("true");
		case 'f':
			Out.Type      = EJsonValueType::Bool;
			Out.BoolValue = false;
			return ConsumeLiteral("false");
		case 'n':
			Out.Type = EJsonValueType::Null;
			return ConsumeLiteral("null");
		default:
			Out.Type = EJsonValueType::Number;
			return ParseNumber(Out.NumberValue);
		}
	}

	[[nodiscard]] bool ParseObject(FJsonValue& Out, int Depth)
	{
		++Cursor; // '{'
		Out.Type = EJsonValueType::Object;
		Out.ObjectMembers.clear();

		SkipWhitespace();
		if (Cursor < Text.size() && Text[Cursor] == '}')
		{
			++Cursor;
			return true;
		}

		while (true)
		{
			SkipWhitespace();
			if (Cursor >= Text.size() || Text[Cursor] != '"')
			{
				return Fail("expected a member name");
			}

			FJsonMember Member;
			if (!ParseString(Member.Name))
			{
				return false;
			}
			SkipWhitespace();
			if (Cursor >= Text.size() || Text[Cursor] != ':')
			{
				return Fail("expected ':' after a member name");
			}
			++Cursor;
			SkipWhitespace();
			if (!ParseValue(Member.Value, Depth + 1))
			{
				return false;
			}
			Out.ObjectMembers.push_back(std::move(Member));

			SkipWhitespace();
			if (Cursor >= Text.size())
			{
				return Fail("unterminated object");
			}
			if (Text[Cursor] == ',')
			{
				++Cursor;
				continue;
			}
			if (Text[Cursor] == '}')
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
		Out.ArrayValues.clear();

		SkipWhitespace();
		if (Cursor < Text.size() && Text[Cursor] == ']')
		{
			++Cursor;
			return true;
		}

		while (true)
		{
			SkipWhitespace();
			FJsonValue Element;
			if (!ParseValue(Element, Depth + 1))
			{
				return false;
			}
			Out.ArrayValues.push_back(std::move(Element));

			SkipWhitespace();
			if (Cursor >= Text.size())
			{
				return Fail("unterminated array");
			}
			if (Text[Cursor] == ',')
			{
				++Cursor;
				continue;
			}
			if (Text[Cursor] == ']')
			{
				++Cursor;
				return true;
			}
			return Fail("expected ',' or ']' in an array");
		}
	}

	[[nodiscard]] bool ParseUnicodeEscape(std::string& Out)
	{
		if (Text.size() - Cursor < 4)
		{
			return Fail("truncated \\u escape");
		}
		std::uint32_t CodePoint = 0;
		for (int Index = 0; Index < 4; ++Index)
		{
			const char Digit = Text[Cursor + static_cast<std::size_t>(Index)];
			if (!IsHexDigit(Digit))
			{
				return Fail("non-hex digit in a \\u escape");
			}
			CodePoint = (CodePoint << 4) | HexValue(Digit);
		}
		Cursor += 4;

		// 代理对：高代理必须紧跟 `\uDC00..\uDFFF`，否则写替换字符（宽松但绝不越界）。
		if (CodePoint >= 0xD800u && CodePoint <= 0xDBFFu)
		{
			if (Text.size() - Cursor >= 6 && Text[Cursor] == '\\' && Text[Cursor + 1] == 'u')
			{
				std::uint32_t LowSurrogate = 0;
				bool          bValid       = true;
				for (int Index = 0; Index < 4; ++Index)
				{
					const char Digit = Text[Cursor + 2 + static_cast<std::size_t>(Index)];
					if (!IsHexDigit(Digit))
					{
						bValid = false;
						break;
					}
					LowSurrogate = (LowSurrogate << 4) | HexValue(Digit);
				}
				if (bValid && LowSurrogate >= 0xDC00u && LowSurrogate <= 0xDFFFu)
				{
					Cursor += 6;
					const std::uint32_t Combined = 0x10000u
						+ ((CodePoint - 0xD800u) << 10) + (LowSurrogate - 0xDC00u);
					AppendUtf8(Out, Combined);
					return true;
				}
			}
			AppendUtf8(Out, 0xFFFDu);
			return true;
		}
		if (CodePoint >= 0xDC00u && CodePoint <= 0xDFFFu)
		{
			AppendUtf8(Out, 0xFFFDu);
			return true;
		}

		AppendUtf8(Out, CodePoint);
		return true;
	}

	[[nodiscard]] bool ParseString(std::string& Out)
	{
		++Cursor; // '"'
		Out.clear();

		while (true)
		{
			if (Cursor >= Text.size())
			{
				return Fail("unterminated string");
			}
			const char Character = Text[Cursor];
			if (Character == '"')
			{
				++Cursor;
				return true;
			}
			if (Character == '\\')
			{
				++Cursor;
				if (Cursor >= Text.size())
				{
					return Fail("unterminated escape");
				}
				const char Escape = Text[Cursor];
				++Cursor;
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
					if (!ParseUnicodeEscape(Out))
					{
						return false;
					}
					break;
				default:
					return Fail("unknown escape character");
				}
				continue;
			}
			// RFC 8259：未转义的控制字符（< 0x20）非法。
			if (static_cast<unsigned char>(Character) < 0x20u)
			{
				return Fail("unescaped control character in a string");
			}
			Out.push_back(Character);
			++Cursor;
		}
	}

	[[nodiscard]] bool ParseNumber(double& Out)
	{
		const std::size_t Begin = Cursor;

		if (Cursor < Text.size() && Text[Cursor] == '-')
		{
			++Cursor;
		}
		// 整数部分：`0` 或非零开头的数字串。
		while (Cursor < Text.size() && Text[Cursor] >= '0' && Text[Cursor] <= '9')
		{
			++Cursor;
		}
		if (Cursor < Text.size() && Text[Cursor] == '.')
		{
			++Cursor;
			while (Cursor < Text.size() && Text[Cursor] >= '0' && Text[Cursor] <= '9')
			{
				++Cursor;
			}
		}
		if (Cursor < Text.size() && (Text[Cursor] == 'e' || Text[Cursor] == 'E'))
		{
			++Cursor;
			if (Cursor < Text.size() && (Text[Cursor] == '+' || Text[Cursor] == '-'))
			{
				++Cursor;
			}
			while (Cursor < Text.size() && Text[Cursor] >= '0' && Text[Cursor] <= '9')
			{
				++Cursor;
			}
		}
		if (Cursor == Begin)
		{
			return Fail("expected a number");
		}

		// `from_chars` 是 locale 无关的：同一个文本在任何区域设置下都给出同一个 double。
		const char* First = Text.data() + Begin;
		const char* Last  = Text.data() + Cursor;
		double      Value = 0.0;
		const auto  Result = std::from_chars(First, Last, Value);
		if (Result.ec != std::errc{} || Result.ptr != Last)
		{
			return Fail("malformed number");
		}
		Out = Value;
		return true;
	}

	std::string_view Text;
	std::size_t      Cursor = 0;
	std::string      Error;
};

} // namespace Detail

/// @brief 解析一份 JSON 文本。失败时 `Out` 是未定义的，`OutError`（非空时）写入原因 + 字节偏移。
[[nodiscard]] inline bool ParseJson(std::string_view Text, FJsonValue& Out,
	std::string* OutError = nullptr)
{
	Detail::CParser Parser(Text);
	if (Parser.ParseDocument(Out))
	{
		return true;
	}
	if (OutError != nullptr)
	{
		*OutError = Parser.GetError();
	}
	return false;
}

// ── 取值助手（全部"找不到就用缺省值"，避免每个调用点写一遍类型判断）────────────────────────────

/// @brief 取一个数字成员。
[[nodiscard]] inline bool JsonGetNumber(const FJsonValue& Object, std::string_view Name, double& Out)
{
	const FJsonValue* Value = Object.Find(Name);
	if (Value == nullptr || !Value->IsNumber())
	{
		return false;
	}
	Out = Value->NumberValue;
	return true;
}

/// @brief 取一个整型成员（`double` 截断，按 `long long` 中转以避免溢出）。
[[nodiscard]] inline bool JsonGetInt64(const FJsonValue& Object, std::string_view Name,
	std::int64_t& Out)
{
	double Raw = 0.0;
	if (!JsonGetNumber(Object, Name, Raw))
	{
		return false;
	}
	if (!(Raw >= -9.2e18 && Raw <= 9.2e18))
	{
		return false;
	}
	Out = static_cast<std::int64_t>(Raw);
	return true;
}

/// @brief 取一个 `uint32` 成员。
[[nodiscard]] inline bool JsonGetUInt32(const FJsonValue& Object, std::string_view Name,
	std::uint32_t& Out)
{
	double Raw = 0.0;
	if (!JsonGetNumber(Object, Name, Raw))
	{
		return false;
	}
	if (!(Raw >= 0.0 && Raw <= 4294967295.0))
	{
		return false;
	}
	Out = static_cast<std::uint32_t>(Raw);
	return true;
}

/// @brief 取一个布尔成员（同时接受 `0/1`，UE 导出的布尔偶尔会写成数字）。
[[nodiscard]] inline bool JsonGetBool(const FJsonValue& Object, std::string_view Name, bool& Out)
{
	const FJsonValue* Value = Object.Find(Name);
	if (Value == nullptr)
	{
		return false;
	}
	if (Value->IsBool())
	{
		Out = Value->BoolValue;
		return true;
	}
	if (Value->IsNumber())
	{
		Out = Value->NumberValue != 0.0;
		return true;
	}
	return false;
}

/// @brief 取一个字符串成员。
[[nodiscard]] inline bool JsonGetString(const FJsonValue& Object, std::string_view Name,
	std::string& Out)
{
	const FJsonValue* Value = Object.Find(Name);
	if (Value == nullptr || !Value->IsString())
	{
		return false;
	}
	Out = Value->StringValue;
	return true;
}

/// @brief 取第一个命中的别名成员（UE / 转换器各版本字段名不完全一致的容错层）。
[[nodiscard]] inline const FJsonValue* JsonFindFirst(const FJsonValue& Object,
	std::initializer_list<std::string_view> Names)
{
	for (const std::string_view Name : Names)
	{
		if (const FJsonValue* Value = Object.Find(Name); Value != nullptr)
		{
			return Value;
		}
	}
	return nullptr;
}

/// @brief 读取一个 `[x, y, z]` / `[x, y]` 数组（缺的 Z 取 `DefaultZ`）。
[[nodiscard]] inline bool JsonReadVector3(const FJsonValue* Value, double Out[3], double DefaultZ = 0.0)
{
	if (Value == nullptr || !Value->IsArray())
	{
		return false;
	}
	const std::vector<FJsonValue>& Elements = Value->ArrayValues;
	if (Elements.size() < 2 || !Elements[0].IsNumber() || !Elements[1].IsNumber())
	{
		return false;
	}
	Out[0] = Elements[0].NumberValue;
	Out[1] = Elements[1].NumberValue;
	Out[2] = (Elements.size() >= 3 && Elements[2].IsNumber()) ? Elements[2].NumberValue : DefaultZ;
	return true;
}

/// @brief 读取 `{ "x": .., "y": .., "z": .. }` 形式的向量。
[[nodiscard]] inline bool JsonReadObjectVector3(const FJsonValue& Object, double Out[3],
	double DefaultZ = 0.0)
{
	double X = 0.0;
	double Y = 0.0;
	double Z = DefaultZ;
	const bool bX = JsonGetNumber(Object, "x", X) || JsonGetNumber(Object, "X", X);
	const bool bY = JsonGetNumber(Object, "y", Y) || JsonGetNumber(Object, "Y", Y);
	(void)JsonGetNumber(Object, "z", Z);
	if (!bX || !bY)
	{
		return false;
	}
	Out[0] = X;
	Out[1] = Y;
	Out[2] = Z;
	return true;
}

/// @brief 读取字符串数组。
inline void JsonReadStringArray(const FJsonValue* Value, std::vector<std::string>& Out)
{
	Out.clear();
	if (Value == nullptr || !Value->IsArray())
	{
		if (Value != nullptr && Value->IsString() && !Value->StringValue.empty())
		{
			Out.push_back(Value->StringValue);
		}
		return;
	}
	for (const FJsonValue& Element : Value->ArrayValues)
	{
		if (Element.IsString() && !Element.StringValue.empty())
		{
			Out.push_back(Element.StringValue);
		}
	}
}

} // namespace Maho::GameWorldJson
