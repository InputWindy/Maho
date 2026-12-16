/// @file
/// @brief Pure OS shared-library RAII wrapper (`FAssembly`) with optional hot-reload Shadow-Copy.
///
/// Zero JSON, zero manifest assumptions, zero third-party dependencies.
/// On Windows, paths convert UTF-8 <-> UTF-16 (`LoadLibraryW` / `GetModuleFileNameW`).
/// When `bShadowCopy = true`, the binary is copied to a unique temp image before loading so the
/// original `.dll` stays unlocked for recompilation during live hot-reload; the shadow copy is
/// automatically removed on `Unload()`.
#pragma once

#include <Core/Base/Export.h>

#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace Maho
{

[[nodiscard]] MAHO_CORE_API std::string ApplyModuleExtension(std::string_view BaseName);

struct FAssemblyLoadOptions
{
	/// @brief Copies the DLL to a unique shadow file before loading so the original file can be
	///        overwritten by a compiler while loaded (Windows hot-reload).
	bool bShadowCopy = false;
};

class MAHO_CORE_API FAssembly
{
public:
	FAssembly();
	explicit FAssembly(std::string_view Path, FAssemblyLoadOptions Options = {});
	~FAssembly();

	FAssembly(const FAssembly&) = delete;
	FAssembly& operator=(const FAssembly&) = delete;

	FAssembly(FAssembly&& Other) noexcept;
	FAssembly& operator=(FAssembly&& Other) noexcept;

	bool Load(std::string_view Path, FAssemblyLoadOptions Options = {});
	bool Unload();

	[[nodiscard]] bool               IsLoaded() const noexcept;
	[[nodiscard]] void*              GetSymbol(const char* SymbolName) const noexcept;
	[[nodiscard]] const std::string& GetLoadedPath() const noexcept;
	[[nodiscard]] const std::string& GetShadowPath() const noexcept;
	[[nodiscard]] const std::string& GetLastError() const noexcept;

	template <typename TFunc>
	[[nodiscard]] TFunc GetSymbolAs(const char* SymbolName) const noexcept
	{
		return reinterpret_cast<TFunc>(GetSymbol(SymbolName));
	}

	[[nodiscard]] static std::filesystem::path ExecutableDir();

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
