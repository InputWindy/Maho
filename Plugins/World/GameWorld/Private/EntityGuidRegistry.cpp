#include "EntityGuidRegistry.h"

#include <utility>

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

	// 句柄被复用时旧 GUID 必须失效，否则反查会命中一个已被销毁的对象。
	if (const auto Existing = ByEntity.find(Packed); Existing != ByEntity.end())
	{
		if (const auto Old = ByGuid.find(Existing->second); Old != ByGuid.end())
		{
			ByGuid.erase(Old);
		}
	}

	// GUID 重复登记时以最后一次为准（同一个实体被两次物化只能是同一份数据）。
	if (const auto Existing = ByGuid.find(Guid); Existing != ByGuid.end())
	{
		if (const auto Old = ByEntity.find(PackEntity(Existing->second)); Old != ByEntity.end())
		{
			ByEntity.erase(Old);
		}
	}

	ByGuid.insert_or_assign(Guid, Entity);
	ByEntity.insert_or_assign(Packed, Guid);
	return true;
}

bool CEntityGuidRegistry::UnregisterEntity(FEntity Entity)
{
	const auto Found = ByEntity.find(PackEntity(Entity));
	if (Found == ByEntity.end())
	{
		return false;
	}
	const FEntityGuid Guid = Found->second;
	ByEntity.erase(Found);
	ByGuid.erase(Guid);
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
	const auto Found = ByEntity.find(PackEntity(Entity));
	if (Found == ByEntity.end())
	{
		return false;
	}
	OutGuid = Found->second;
	return true;
}

std::size_t CEntityGuidRegistry::GetCount() const noexcept
{
	return ByGuid.size();
}

} // namespace Maho::WorldDetail
