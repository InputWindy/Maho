/// @file
/// @brief Implementation of the named template engine and the `#line` -> `(Section, Line)` mapper.
#include "MaterialTemplate.h"

#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief `true` when `Text` starts with `Prefix` at `Offset`.
[[nodiscard]] bool MatchesAt(std::string_view Text, std::size_t Offset, std::string_view Prefix) noexcept
{
	if (Offset + Prefix.size() > Text.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Prefix.size(); ++Index)
	{
		if (Text[Offset + Index] != Prefix[Index])
		{
			return false;
		}
	}
	return true;
}

/// @brief Signs of a `bool` -> non-negative for the digit scanner.
[[nodiscard]] bool IsDigit(char Character) noexcept
{
	return Character >= '0' && Character <= '9';
}

} // namespace

bool IsAuthorBlockLine(std::uint32_t Base, std::uint32_t Line) noexcept
{
	return Line >= Base && Line < (Base + KMaterialMaxBlockLines);
}

bool ApplyNamedTemplate(std::string_view TemplateValue,
	const std::vector<std::pair<std::string, std::string>>& Params, std::string& OutText,
	std::string& OutError)
{
	OutText.clear();
	OutError.clear();
	OutText.reserve(TemplateValue.size() + 256u);

	std::size_t Cursor = 0;
	while (Cursor < TemplateValue.size())
	{
		const char Character = TemplateValue[Cursor];
		if (Character != '%')
		{
			OutText.push_back(Character);
			++Cursor;
			continue;
		}

		// `%%` is a literal percent.
		if (MatchesAt(TemplateValue, Cursor, "%%"))
		{
			OutText.push_back('%');
			Cursor += 2u;
			continue;
		}

		// `%{name}` is a named parameter.
		if (MatchesAt(TemplateValue, Cursor, "%{"))
		{
			const std::size_t NameBegin = Cursor + 2u;
			const std::size_t NameEnd   = TemplateValue.find('}', NameBegin);
			if (NameEnd == std::string_view::npos)
			{
				OutError = "unterminated %{ placeholder";
				return false;
			}

			const std::string_view Name = TemplateValue.substr(NameBegin, NameEnd - NameBegin);
			const std::string* Replacement = nullptr;
			for (const std::pair<std::string, std::string>& Entry : Params)
			{
				if (Entry.first == Name)
				{
					Replacement = &Entry.second;
					break;
				}
			}
			if (Replacement == nullptr)
			{
				OutError = "unknown template placeholder %{" + std::string(Name) + "}";
				return false;
			}
			OutText.append(*Replacement);
			Cursor = NameEnd + 1u;
			continue;
		}

		// Any other `%` is a literal (an inline `%` in a GLSL modulo expression must survive).
		OutText.push_back('%');
		++Cursor;
	}
	return true;
}

void MapCompilerDiagnostics(std::string_view RawLog, std::string_view ShaderName,
	FMaterialCompileDiagnostic& OutDiag)
{
	OutDiag.bSuccess     = false;
	OutDiag.Section      = KTemplateSection;
	OutDiag.Line         = 0;
	OutDiag.Column       = 0;
	OutDiag.Message.clear();
	OutDiag.RawCompilerLog.assign(RawLog.data(), RawLog.size());

	// Walk the log line by line; the FIRST attributable diagnostic wins (the cascade after it is noise).
	std::size_t LineBegin = 0;
	while (LineBegin <= RawLog.size())
	{
		std::size_t LineEnd = RawLog.find('\n', LineBegin);
		if (LineEnd == std::string_view::npos)
		{
			LineEnd = RawLog.size();
		}
		std::string_view LogLine = RawLog.substr(LineBegin,
			(LineEnd > LineBegin) ? (LineEnd - LineBegin) : 0u);
		// Strip a trailing CR (the compiler may emit CRLF).
		while (!LogLine.empty() && (LogLine.back() == '\r' || LogLine.back() == '\n'))
		{
			LogLine.remove_suffix(1u);
		}

		if (!LogLine.empty())
		{
			// Find `<name>:<line>:<column>:` — the shader name is matched literally so a message that
			// happens to contain a colon-number-colon sequence cannot be mistaken for an attribution.
			std::size_t SearchFrom = 0;
			while (SearchFrom < LogLine.size())
			{
				const std::size_t NamePos = LogLine.find(ShaderName, SearchFrom);
				if (NamePos == std::string_view::npos || ShaderName.empty())
				{
					break;
				}
				std::size_t Cursor = NamePos + ShaderName.size();
				if (Cursor >= LogLine.size() || LogLine[Cursor] != ':')
				{
					SearchFrom = NamePos + 1u;
					continue;
				}
				++Cursor;

				std::uint32_t Number = 0;
				bool          bHasDigits = false;
				while (Cursor < LogLine.size() && IsDigit(LogLine[Cursor]))
				{
					Number = Number * 10u + static_cast<std::uint32_t>(LogLine[Cursor] - '0');
					++Cursor;
					bHasDigits = true;
				}
				if (!bHasDigits)
				{
					SearchFrom = NamePos + 1u;
					continue;
				}

				// `:<column>:` is optional.
				std::size_t ColumnBegin = Cursor;
				std::uint32_t Column = 0;
				bool bHasColumn = false;
				if (Cursor < LogLine.size() && LogLine[Cursor] == ':')
				{
					std::size_t ColumnCursor = Cursor + 1u;
					while (ColumnCursor < LogLine.size() && IsDigit(LogLine[ColumnCursor]))
					{
						Column = Column * 10u + static_cast<std::uint32_t>(LogLine[ColumnCursor] - '0');
						++ColumnCursor;
						bHasColumn = true;
					}
					if (bHasColumn)
					{
						ColumnBegin = ColumnCursor;
					}
				}
				(void)ColumnBegin;

				// Attribute the reported line to a block.
				std::string   Section;
				std::uint32_t RelativeLine = 0;
				if (IsAuthorBlockLine(KSurfaceCodeLineBase, Number))
				{
					Section      = KSurfaceSection;
					RelativeLine = Number - KSurfaceCodeLineBase + 1u;
				}
				else if (IsAuthorBlockLine(KVertexOffsetLineBase, Number))
				{
					Section      = KVertexOffsetSection;
					RelativeLine = Number - KVertexOffsetLineBase + 1u;
				}
				else if (IsAuthorBlockLine(KCustomLightingLineBase, Number))
				{
					Section      = KCustomLightingSection;
					RelativeLine = Number - KCustomLightingLineBase + 1u;
				}
				else
				{
					Section      = KTemplateSection;
					RelativeLine = 0u;
				}

				// The message is everything after the `error:` / `warning:` marker when there is one.
				std::string_view Message = LogLine;
				for (const char* Marker : { "error: ", "warning: " })
				{
					const std::size_t MarkerPos = LogLine.find(Marker);
					if (MarkerPos != std::string_view::npos)
					{
						Message = LogLine.substr(MarkerPos + std::string_view(Marker).size());
						break;
					}
				}

				OutDiag.Section = Section;
				OutDiag.Line    = RelativeLine;
				OutDiag.Column  = bHasColumn ? Column : 0u;
				OutDiag.Message.assign(Message.data(), Message.size());
				return;
			}
		}

		if (LineEnd >= RawLog.size())
		{
			break;
		}
		LineBegin = LineEnd + 1u;
	}

	// No attributable line at all: keep the whole log so the caller can still show something useful.
	OutDiag.Message = RawLog.empty() ? std::string("the GLSL compiler failed without a diagnostic")
	                                 : std::string(RawLog.substr(0, RawLog.find('\n')));
}

} // namespace Maho::MaterialDetail
