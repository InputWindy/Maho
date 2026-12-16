#include <Core/Module/ServiceRegistry.h>

#include <Core/Base/Fatal.h>

#include <shared_mutex>
#include <unordered_map>

namespace Maho
{

struct FServiceRegistry::FImpl
{
	mutable std::shared_mutex             Mutex;
	std::unordered_map<const void*, void*> Services;
};

FServiceRegistry::FServiceRegistry()
	: Impl(std::make_unique<FImpl>())
{
}

FServiceRegistry::~FServiceRegistry() = default;

bool FServiceRegistry::RegisterRaw(const void* Token, void* Instance)
{
	if (Token == nullptr || Instance == nullptr)
	{
		ReportError("FServiceRegistry::Register: null token or instance");
		return false;
	}
	std::unique_lock Lock(Impl->Mutex);
	auto [It, bInserted] = Impl->Services.try_emplace(Token, Instance);
	if (!bInserted)
	{
		ReportError("FServiceRegistry::Register: service type is already registered");
		return false;
	}
	return true;
}

bool FServiceRegistry::UnregisterRaw(const void* Token, void* ExpectedInstance)
{
	if (Token == nullptr)
	{
		return false;
	}
	std::unique_lock Lock(Impl->Mutex);
	const auto It = Impl->Services.find(Token);
	if (It == Impl->Services.end())
	{
		return false;
	}
	if (ExpectedInstance != nullptr && It->second != ExpectedInstance)
	{
		return false;
	}
	Impl->Services.erase(It);
	return true;
}

void* FServiceRegistry::FindRaw(const void* Token) const noexcept
{
	if (Token == nullptr)
	{
		return nullptr;
	}
	std::shared_lock Lock(Impl->Mutex);
	const auto It = Impl->Services.find(Token);
	return (It == Impl->Services.end()) ? nullptr : It->second;
}

std::size_t FServiceRegistry::Count() const noexcept
{
	std::shared_lock Lock(Impl->Mutex);
	return Impl->Services.size();
}

void FServiceRegistry::Clear()
{
	std::unique_lock Lock(Impl->Mutex);
	Impl->Services.clear();
}

FServiceRegistry& GetServiceRegistry() noexcept
{
	static FServiceRegistry* const Instance = new FServiceRegistry();
	return *Instance;
}

} // namespace Maho
