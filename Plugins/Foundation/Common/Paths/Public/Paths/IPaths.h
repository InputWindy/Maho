/// @file
/// @brief Pure interface for virtual path root resolution (`IPaths`). Zero link dependency on Paths.dll.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <filesystem>
#include <string_view>

namespace Maho
{

class IPaths
{
public:
	virtual ~IPaths() = default;

	/// @brief Registers or updates a root alias (e.g. "Engine", "Project", "Config", "Saved").
	virtual void SetRoot(std::string_view Alias, const std::filesystem::path& PhysicalPath) = 0;

	/// @brief True if `Alias` is registered.
	[[nodiscard]] virtual bool HasRoot(std::string_view Alias) const = 0;

	/// @brief Resolves `"Alias/Sub/Path"` or `"Alias:Sub/Path"` to a physical path.
	///        Passes through plain relative/absolute paths unchanged when no known alias matches.
	[[nodiscard]] virtual std::filesystem::path Resolve(std::string_view VirtualPath) const = 0;

	/// @brief Directory of the running executable.
	[[nodiscard]] virtual std::filesystem::path GetExecutableDir() const = 0;
};

[[nodiscard]] inline IPaths* GetPaths() noexcept
{
	return GetService<IPaths>();
}

} // namespace Maho
