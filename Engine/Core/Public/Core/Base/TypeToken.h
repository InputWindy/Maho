/// @file
/// @brief RTTI-free, process-unique type identity tokens stable across DLL boundaries.
///
/// Every DLL compiling `TypeToken<T>()` hashes/interns the compiler's spelling of `T` inside
/// MahoCore's process-wide intern table and caches the stable entry pointer. Two modules naming
/// the same C++ type therefore agree on the exact same `const void*` token without RTTI.
#pragma once

#include <Core/Base/Export.h>

#include <cstddef>
#include <string_view>

namespace Maho
{

/// @brief Interns a stable name in MahoCore's process-wide table and returns its unique address.
///        Entries live for the lifetime of the process so pointers never dangle.
[[nodiscard]] MAHO_CORE_API const void* InternTypeToken(std::string_view Spelling) noexcept;

/// @brief Returns the compiler's canonical spelling of type `T` with leading struct/class/enum stripped.
template <typename T>
[[nodiscard]] constexpr std::string_view TypeSpelling() noexcept
{
#if defined(_MSC_VER)
	constexpr std::string_view Raw   = __FUNCSIG__;
	constexpr std::string_view Open  = "TypeSpelling<";
	constexpr std::string_view Close = ">(void)";
	constexpr std::size_t From = Raw.find(Open);
	constexpr std::size_t To   = Raw.rfind(Close);
	if constexpr (From == std::string_view::npos || To == std::string_view::npos)
	{
		return Raw;
	}
	constexpr std::string_view Name = Raw.substr(From + Open.size(), To - From - Open.size());
#else
	constexpr std::string_view Raw   = __PRETTY_FUNCTION__;
	constexpr std::string_view Open  = "T = ";
	constexpr std::size_t From = Raw.find(Open);
	constexpr std::size_t To   = Raw.rfind(';');
	constexpr std::size_t End  = (To != std::string_view::npos) ? To : Raw.rfind(']');
	if constexpr (From == std::string_view::npos || End == std::string_view::npos)
	{
		return Raw;
	}
	constexpr std::string_view Name = Raw.substr(From + Open.size(), End - From - Open.size());
#endif

	for (const std::string_view Keyword : { "struct ", "class ", "union ", "enum " })
	{
		if (Name.size() > Keyword.size() && Name.compare(0, Keyword.size(), Keyword) == 0)
		{
			return Name.substr(Keyword.size());
		}
	}
	return Name;
}

/// @brief Returns the process-unique, cross-DLL opaque identity token for type `T`.
template <typename T>
[[nodiscard]] const void* TypeToken() noexcept
{
	static const void* const Cached = InternTypeToken(TypeSpelling<T>());
	return Cached;
}

} // namespace Maho
