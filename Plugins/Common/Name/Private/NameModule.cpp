#include <Core/Module/Module.h>
#include <Name/IName.h>

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

struct FTransparentStringViewHash
{
	using is_transparent = void;

	[[nodiscard]] std::size_t operator()(std::string_view Value) const noexcept
	{
		return std::hash<std::string_view>{}(Value);
	}
};

struct FTransparentStringViewEqual
{
	using is_transparent = void;

	[[nodiscard]] bool operator()(std::string_view Left, std::string_view Right) const noexcept
	{
		return Left == Right;
	}
};

class FNameModule final
	: public Maho::IModule
	, public Maho::INamePool
{
public:
	bool Startup(Maho::FModuleContext& Context) override
	{
		{
			std::unique_lock Lock(Mutex);
			Storage.clear();
			Lookup.clear();
			// Index 0 is reserved for KNameNone (empty string).
			Storage.push_back(std::make_unique<std::string>());
		}
		return Context.Services.Register<Maho::INamePool>(this);
	}

	void Shutdown(Maho::FModuleContext& Context) override
	{
		Context.Services.Unregister<Maho::INamePool>(this);
		std::unique_lock Lock(Mutex);
		Lookup.clear();
		Storage.clear();
	}

	Maho::FName Intern(std::string_view Text) override
	{
		if (Text.empty())
		{
			return Maho::KNameNone;
		}

		// Fast path: shared lock lookup.
		{
			std::shared_lock Lock(Mutex);
			const auto It = Lookup.find(Text);
			if (It != Lookup.end())
			{
				return Maho::FName{ It->second };
			}
		}

		// Slow path: exclusive lock double-check and insert.
		std::unique_lock Lock(Mutex);
		const auto It = Lookup.find(Text);
		if (It != Lookup.end())
		{
			return Maho::FName{ It->second };
		}

		if (Storage.size() >= static_cast<std::size_t>(std::numeric_limits<std::uint32_t>::max()))
		{
			return Maho::KNameNone;
		}

		const std::uint32_t NewId = static_cast<std::uint32_t>(Storage.size());
		auto Entry = std::make_unique<std::string>(Text);
		const std::string_view StableView(*Entry);
		Storage.push_back(std::move(Entry));
		Lookup.emplace(StableView, NewId);
		return Maho::FName{ NewId };
	}

	std::string_view Resolve(Maho::FName Name) const noexcept override
	{
		if (Name.IsNone())
		{
			return {};
		}
		std::shared_lock Lock(Mutex);
		if (Name.Id >= Storage.size() || !Storage[Name.Id])
		{
			return {};
		}
		return std::string_view(*Storage[Name.Id]);
	}

	std::size_t Count() const noexcept override
	{
		std::shared_lock Lock(Mutex);
		return Lookup.size();
	}

private:
	using FLookupMap = std::unordered_map<
		std::string_view,
		std::uint32_t,
		FTransparentStringViewHash,
		FTransparentStringViewEqual>;

	mutable std::shared_mutex                 Mutex;
	std::vector<std::unique_ptr<std::string>> Storage; // Heap-allocated strings so views never invalidate.
	FLookupMap                                Lookup;
};

} // namespace

MAHO_IMPLEMENT_MODULE(FNameModule, "Name", nullptr)
