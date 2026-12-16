#include <Core/Base/TypeToken.h>

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Maho
{
namespace
{

struct FTransparentStringHash
{
	using is_transparent = void;

	std::size_t operator()(std::string_view View) const noexcept
	{
		return std::hash<std::string_view>{}(View);
	}
	std::size_t operator()(const std::string& Str) const noexcept
	{
		return std::hash<std::string_view>{}(Str);
	}
};

struct FTransparentStringEqual
{
	using is_transparent = void;

	bool operator()(std::string_view A, std::string_view B) const noexcept
	{
		return A == B;
	}
};

struct FTokenTable
{
	std::mutex Mutex;
	// Heap-allocated entries guarantee returned `const void*` addresses never move on rehash.
	std::unordered_map<std::string, std::unique_ptr<std::string>, FTransparentStringHash, FTransparentStringEqual>
		Entries;
};

FTokenTable& GetTokenTable() noexcept
{
	// Intentionally leaked: tokens must remain valid until process termination.
	static FTokenTable* const Instance = new FTokenTable();
	return *Instance;
}

} // namespace

const void* InternTypeToken(std::string_view Spelling) noexcept
{
	FTokenTable& Table = GetTokenTable();
	std::lock_guard Lock(Table.Mutex);
	if (const auto It = Table.Entries.find(Spelling); It != Table.Entries.end())
	{
		return static_cast<const void*>(It->second.get());
	}
	auto Stored = std::make_unique<std::string>(Spelling);
	const void* Addr = static_cast<const void*>(Stored.get());
	Table.Entries.emplace(std::string(Spelling), std::move(Stored));
	return Addr;
}

} // namespace Maho
