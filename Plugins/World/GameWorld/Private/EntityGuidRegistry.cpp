#include "EntityGuidRegistry.h"

#include <iterator>

namespace Maho::WorldDetail
{

void CEntityGuidRegistry::Reset()
{
	ByGuid.clear();
	ByEntity.clear();
}

std::uint64_t CEntityGuidRegistry::PackEntity(FEntity Entity) noexcept
{
	return (static_cast<std::uint64_t>(Entity.Index) << 32)
		| static_cast<std::uint64_t>(Entity.Generation);
}

bool CEntityGuidRegistry::Register(const FEntityGuid& Guid, FEntity Entity)
{
	if (!Guid.IsValid() || !Entity.IsValid())
	{
		return false;
	}

	const std::uint64_t Packed = PackEntity(Entity);

	// GameWorld checks liveness across registries before rebinding a GUID.
	// Equal multimap keys retain insertion order, so the last alias wins
	// reverse lookup. Re-registering an alias moves its node to the end.
	const auto [Entry, Inserted] = ByGuid.try_emplace(Guid, Entity);
	if (!Inserted)
	{
		if (Entry->second != Entity)
		{
			return false;
		}
		const auto [First, Last] = ByEntity.equal_range(Packed);
		for (auto It = First; It != Last; ++It)
		{
			if (It->second == Guid)
			{
				if (std::next(It) != Last)
				{
					ByEntity.insert(ByEntity.extract(It));
				}
				return true;
			}
		}
		return false;
	}
	try
	{
		ByEntity.emplace(Packed, Guid);
	}
	catch (...)
	{
		ByGuid.erase(Entry);
		throw;
	}
	return true;
}

bool CEntityGuidRegistry::UnregisterEntity(FEntity Entity)
{
	const auto [First, Last] = ByEntity.equal_range(PackEntity(Entity));
	if (First == Last)
	{
		return false;
	}
	for (auto It = First; It != Last; ++It)
	{
		ByGuid.erase(It->second);
	}
	ByEntity.erase(First, Last);
	return true;
}

bool CEntityGuidRegistry::FindEntity(const FEntityGuid& Guid, FEntity& OutEntity) const noexcept
{
	const auto Found = ByGuid.find(Guid);
	if (Found == ByGuid.end())
	{
		return false;
	}
	OutEntity = Found->second;
	return true;
}

bool CEntityGuidRegistry::FindGuid(FEntity Entity, FEntityGuid& OutGuid) const noexcept
{
	const auto [First, Last] = ByEntity.equal_range(PackEntity(Entity));
	if (First == Last)
	{
		return false;
	}
	OutGuid = std::prev(Last)->second;
	return true;
}

std::size_t CEntityGuidRegistry::GetCount() const noexcept
{
	return ByGuid.size();
}

} // namespace Maho::WorldDetail
