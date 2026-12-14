#include "EntityGuidRegistry.h"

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

	// ── Refuse to overwrite: this GUID already names a DIFFERENT entity ───────────────────────────
	//
	// A handle is `{Index, Generation}` with a PROCESS-UNIQUE generation stamp (`FArchetypeStorage`
	// mints one per allocation), so "a different handle" always means "a different entity" -- a live
	// one, or one that has been destroyed. The table itself cannot tell those two apart, and it must
	// not try: it is a pure bidirectional map with no access to a container. The ONE caller that can
	// answer "is the current owner still alive" is `FGameWorldModule`, which owns the `IECSService`
	// and therefore prunes a binding whose part is GONE before it calls this (see
	// `RegisterEntityGuid`). By the time a conflict reaches this function, the owner is live and the
	// registration is a duplicate identity for a second live part -- never a legal state.
	if (const auto Existing = ByGuid.find(Guid);
		Existing != ByGuid.end() && Existing->second != Entity)
	{
		return false;
	}

	ByGuid.insert_or_assign(Guid, Entity);
	// One runtime part may own more than one identity (a master GUID plus a per-material-slot GUID), so
	// the reverse row keeps the MOST RECENT binding: `FindGuid` answers "which identity does this part
	// answer to now", and re-pointing it cannot orphan the other GUID (it stays in `ByGuid`).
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
