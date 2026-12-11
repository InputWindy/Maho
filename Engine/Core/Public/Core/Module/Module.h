/// @file
/// @brief Runtime anonymous DLL plugin protocol (`IModule`, C ABI `FModuleDescriptor`) and
///        dependency-safe installer/uninstaller (`FModuleManager`) with topological `InstallBatch`
///        and optional Shadow-Copy hot-reload.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Module/Assembly.h>
#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

inline constexpr std::uint32_t KModuleAbiVersion  = 1;
inline constexpr const char*   KModuleEntrySymbol = "MahoGetModuleDescriptor";

class FModuleManager;

struct FModuleContext
{
	FServiceRegistry& Services;
	FModuleManager&   Modules;
};

class MAHO_CORE_API IModule
{
public:
	virtual ~IModule() = default;

	[[nodiscard]] virtual bool Startup(FModuleContext& Context) = 0;
	virtual void               Shutdown(FModuleContext& Context) = 0;
};

struct FModuleDescriptor
{
	std::uint32_t      AbiVersion    = KModuleAbiVersion;
	const char*        Name          = nullptr;
	const char* const* Dependencies  = nullptr; // nullptr-terminated array of required module names
	IModule*         (*CreateModule)()          = nullptr;
	void             (*DestroyModule)(IModule*) = nullptr;
};

using FGetModuleDescriptorFn = const FModuleDescriptor* (*)();

#define MAHO_IMPLEMENT_MODULE(ModuleClass, ModuleNameLiteral, DependenciesArray)         \
	extern "C" MAHO_EXPORT const ::Maho::FModuleDescriptor* MahoGetModuleDescriptor()    \
	{                                                                                    \
		static const ::Maho::FModuleDescriptor Descriptor{                               \
			::Maho::KModuleAbiVersion,                                                   \
			ModuleNameLiteral,                                                           \
			DependenciesArray,                                                           \
			[]() -> ::Maho::IModule* { return new ModuleClass(); },                      \
			[](::Maho::IModule* Instance) { delete Instance; }                           \
		};                                                                               \
		return &Descriptor;                                                              \
	}

class MAHO_CORE_API FModuleManager
{
public:
	explicit FModuleManager(FServiceRegistry& InServices = GetServiceRegistry());
	~FModuleManager();

	FModuleManager(const FModuleManager&) = delete;
	FModuleManager& operator=(const FModuleManager&) = delete;

	void SetQuiescenceFence(std::function<void()> InFence);

	/// @brief Controls whether subsequent `Install` / `InstallBatch` calls load DLLs via Shadow-Copy
	///        (keeping original DLL files unlocked on Windows for live hot-reload).
	void SetShadowCopyEnabled(bool bEnabled) noexcept;
	[[nodiscard]] bool IsShadowCopyEnabled() const noexcept;

	bool Install(std::string_view DllPath, std::string* OutModuleName = nullptr);

	/// @brief Loads descriptors for all `DllPaths`, automatically topologically sorts them by their
	///        declared `Dependencies`, detects cycles or missing external deps, and starts them in
	///        exact dependency order. Returns true only if every module in the batch started cleanly.
	bool InstallBatch(std::span<const std::string_view> DllPaths);

	bool        Uninstall(std::string_view ModuleName);
	std::size_t UninstallCascade(std::string_view ModuleName);
	void        UninstallAll();

	/// @brief Convenience hot-reload: fences, shuts down and unloads `ModuleName`, then re-installs
	///        from its original DLL path (works live on Windows when Shadow-Copy is enabled).
	bool Reload(std::string_view ModuleName);

	[[nodiscard]] bool                     IsInstalled(std::string_view ModuleName) const;
	[[nodiscard]] std::size_t              InstalledCount() const;
	[[nodiscard]] std::vector<std::string> ListInstalled() const;

	[[nodiscard]] void* GetSymbol(std::string_view ModuleName, const char* SymbolName) const;

	template <typename TFunc>
	[[nodiscard]] TFunc GetSymbolAs(std::string_view ModuleName, const char* SymbolName) const
	{
		return reinterpret_cast<TFunc>(GetSymbol(ModuleName, SymbolName));
	}

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

} // namespace Maho
