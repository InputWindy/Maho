/// @file
/// @brief Pure interface for interned string identifiers (`FName` + `INamePool`).
///        Zero link dependency on Name.dll.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <functional>
#include <string_view>

namespace Maho
{

struct FName
{
	std::uint32_t Id = 0; // 0 == None

	[[nodiscard]] constexpr bool IsNone() const noexcept { return Id == 0; }
	[[nodiscard]] constexpr bool operator==(const FName&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FName&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FName& Other) const noexcept { return Id < Other.Id; }
};

inline constexpr FName KNameNone{};

class INamePool
{
public:
	virtual ~INamePool() = default;

	/// @brief Thread-safe string interning: identical strings return the same `FName`.
	[[nodiscard]] virtual FName Intern(std::string_view Text) = 0;

	/// @brief Resolves an interned `FName` back to its stored UTF-8 string view (valid until Name.dll unloads).
	[[nodiscard]] virtual std::string_view Resolve(FName Name) const noexcept = 0;

	[[nodiscard]] virtual std::size_t Count() const noexcept = 0;
};

[[nodiscard]] inline INamePool* GetNamePool() noexcept
{
	return GetService<INamePool>();
}

[[nodiscard]] inline FName MakeName(std::string_view Text) noexcept
{
	INamePool* Pool = GetNamePool();
	return (Pool != nullptr) ? Pool->Intern(Text) : KNameNone;
}

[[nodiscard]] inline std::string_view NameToString(FName Name) noexcept
{
	INamePool* Pool = GetNamePool();
	return (Pool != nullptr) ? Pool->Resolve(Name) : std::string_view{};
}

} // namespace Maho

template <>
struct std::hash<Maho::FName>
{
	std::size_t operator()(const Maho::FName& Name) const noexcept
	{
		return std::hash<std::uint32_t>{}(Name.Id);
	}
};
