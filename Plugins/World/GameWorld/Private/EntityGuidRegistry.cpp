#include "EntityGuidRegistry.h"

#include <GameWorld/EntityEditContract.h>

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

bool CEntityGuidRegistry::Register(const FEntityGuid& Guid, FEntity Entity,
	std::uint64_t InitialRevision)
{
	if (!Guid.IsValid() || !Entity.IsValid())
	{
		return false;
	}

	const std::uint64_t Packed = PackEntity(Entity);

	// ── 拒绝覆盖：GUID 已经属于**另一个仍然登记在案**的实体 ────────────────────────────────────
	//
	// `ByEntity` 就是"仍登记在案"的集合，所以这里不需要再问容器是否存活：原持有者还在表里 = 它还在
	// 使用这个身份，此时把身份改绑给别人会静默地把一个项目对象从世界里"抹掉"。清单里出现重复
	// `instanceId` 正是走到这里（导入层自己也已经在解析阶段拒绝，这是第二道闸）。
	//
	// 原持有者已经不在表里（句柄被回收 / `Clear()` 之后重新导入）时允许接管：同一个逻辑实例重新物化
	// 必须能拿回同一个 GUID，否则"重开工程后保存成两个文件"就会发生。
	if (const auto Existing = ByGuid.find(Guid); Existing != ByGuid.end() && Existing->second != Entity)
	{
		if (ByEntity.find(PackEntity(Existing->second)) != ByEntity.end())
		{
			return false;
		}
		ByGuid.erase(Existing);
	}

	// 句柄被复用时，它原来的身份与版本必须一起失效。
	if (const auto Previous = ByEntity.find(Packed); Previous != ByEntity.end())
	{
		const FEntityGuid PreviousGuid = Previous->second.Guid;
		if (const auto Old = ByGuid.find(PreviousGuid); Old != ByGuid.end())
		{
			ByGuid.erase(Old);
		}
	}

	FEntry Entry;
	Entry.Guid     = Guid;
	// 修订号下界就是"初始版本"：调用方传 0 表示"用契约默认值"，也落在 1 —— 登记一个身份在语义上就
	// 等于"该对象存在第 1 版"，而 0 保留给"没有持久身份"（见 `EntityEditContract.h`）。
	Entry.Revision = (InitialRevision < Maho::KInitialEntityEditRevision)
		? Maho::KInitialEntityEditRevision
		: InitialRevision;

	ByGuid.insert_or_assign(Guid, Entity);
	ByEntity.insert_or_assign(Packed, Entry);
	return true;
}

bool CEntityGuidRegistry::UnregisterEntity(FEntity Entity)
{
	const auto Found = ByEntity.find(PackEntity(Entity));
	if (Found == ByEntity.end())
	{
		return false;
	}
	const FEntityGuid Guid = Found->second.Guid;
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
	OutGuid = Found->second.Guid;
	return true;
}

bool CEntityGuidRegistry::TryGetRevision(FEntity Entity, std::uint64_t& OutRevision) const noexcept
{
	const auto Found = ByEntity.find(PackEntity(Entity));
	if (Found == ByEntity.end())
	{
		return false;
	}
	OutRevision = Found->second.Revision;
	return true;
}

bool CEntityGuidRegistry::CommitRevision(FEntity Entity, std::uint64_t& OutRevision)
{
	const auto Found = ByEntity.find(PackEntity(Entity));
	if (Found == ByEntity.end())
	{
		return false;
	}

	Found->second.Revision = Maho::NextEntityEditRevision(Found->second.Revision);
	OutRevision            = Found->second.Revision;
	return true;
}

std::size_t CEntityGuidRegistry::GetCount() const noexcept
{
	return ByGuid.size();
}

} // namespace Maho::WorldDetail
