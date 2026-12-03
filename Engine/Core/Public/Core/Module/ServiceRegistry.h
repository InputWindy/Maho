/// @file
/// @brief RTTI-free, cross-DLL service locator (`FServiceRegistry`) and process-wide `GetService<T>()`.
///
/// Replaces legacy `Query.h` + `dllimport GetXXX()` for anonymous runtime-unloadable plugins:
///   - Consumers only include a pure interface header (`ISomething.h`) and call `Maho::GetService<ISomething>()`.
///   - Zero link dependency on the implementing DLL -> OS loader refcount stays clean -> clean `FreeLibrary`.
///   - Keyed by `TypeToken<T>()` inside MahoCore, so all DLLs agree on the exact same service slot.
#pragma once

#include <Core/Base/Export.h>
#include <Core/Base/TypeToken.h>

#include <cstddef>
#include <memory>

namespace Maho
{

class MAHO_CORE_API FServiceRegistry
{
public:
	FServiceRegistry();
	~FServiceRegistry();

	FServiceRegistry(const FServiceRegistry&) = delete;
	FServiceRegistry& operator=(const FServiceRegistry&) = delete;

	/// @brief Registers a service pointer under `Token`. Fails and reports if already registered.
	bool RegisterRaw(const void* Token, void* Instance);

	/// @brief Unregisters a service pointer. When `ExpectedInstance` is non-null, removes only if matching.
	bool UnregisterRaw(const void* Token, void* ExpectedInstance = nullptr);

	/// @brief Looks up a service pointer by `Token`, or `nullptr` if absent.
	[[nodiscard]] void* FindRaw(const void* Token) const noexcept;

	[[nodiscard]] std::size_t Count() const noexcept;
	void Clear();

	template <typename TInterface>
	bool Register(TInterface* Instance)
	{
		return RegisterRaw(TypeToken<TInterface>(), static_cast<void*>(Instance));
	}

	template <typename TInterface>
	bool Unregister(TInterface* ExpectedInstance = nullptr)
	{
		return UnregisterRaw(TypeToken<TInterface>(), static_cast<void*>(ExpectedInstance));
	}

	template <typename TInterface>
	[[nodiscard]] TInterface* Find() const noexcept
	{
		return static_cast<TInterface*>(FindRaw(TypeToken<TInterface>()));
	}

private:
	struct FImpl;
	std::unique_ptr<FImpl> Impl;
};

/// @brief Process-wide service registry hosted in MahoCore.dll.
[[nodiscard]] MAHO_CORE_API FServiceRegistry& GetServiceRegistry() noexcept;

/// @brief Cross-DLL anonymous service lookup (ergonomic equivalent of legacy `GetXXX()` without linking).
template <typename TInterface>
[[nodiscard]] inline TInterface* GetService() noexcept
{
	return GetServiceRegistry().Find<TInterface>();
}

} // namespace Maho
