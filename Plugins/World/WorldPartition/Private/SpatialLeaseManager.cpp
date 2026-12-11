#include "SpatialLeaseManager.h"

#include <algorithm>
#include <string>
#include <utility>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief TTL 上下界：1 ms ~ 10 分钟（长事务饿死他人的唯一防线）。
constexpr std::uint32_t KMinTtlMs = 1u;
constexpr std::uint32_t KMaxTtlMs = 600000u;

/// @brief 区域 / 实体位置判定的容差（米）：贴面允许，压线算覆盖。
constexpr double KContainmentTolerance = 0.001;

[[nodiscard]] std::uint32_t ClampTtl(std::uint32_t TtlMs) noexcept
{
	return std::clamp(TtlMs, KMinTtlMs, KMaxTtlMs);
}

/// @brief 区域必须有正体积（三个轴 `Min < Max`），否则"相交"的几何意义不成立。
[[nodiscard]] bool HasPositiveVolume(const FBox3d& Region) noexcept
{
	return Region.IsValid() && Region.Min.X < Region.Max.X && Region.Min.Y < Region.Max.Y
		&& Region.Min.Z < Region.Max.Z;
}

[[nodiscard]] bool ContainsWithTolerance(const FBox3d& Region, const FVec3d& Point) noexcept
{
	return Point.X >= Region.Min.X - KContainmentTolerance
		&& Point.X <= Region.Max.X + KContainmentTolerance
		&& Point.Y >= Region.Min.Y - KContainmentTolerance
		&& Point.Y <= Region.Max.Y + KContainmentTolerance
		&& Point.Z >= Region.Min.Z - KContainmentTolerance
		&& Point.Z <= Region.Max.Z + KContainmentTolerance;
}

/// @brief 冲突回填：把持有者身份 / 句柄 / 区域写进调用方的 `FLeaseConflict`。
template <typename TLeaseRecord>
void FillHolder(FLeaseConflict& Conflict, const TLeaseRecord& Holder)
{
	Conflict.ConflictType  = ELeaseConflictType::HeldByOther;
	Conflict.HolderActorId = Holder.ActorId;
	Conflict.HolderHandle  = Holder.Handle;
	Conflict.HolderRegion  = Holder.Region;
}

} // namespace

void CSpatialLeaseManager::Reset()
{
	Leases.clear();
	Revisions.clear();
	NextHandle = 1;
	NowMs      = 0;
}

bool CSpatialLeaseManager::IsExpired(const FLeaseRecord& Record) const noexcept
{
	return NowMs > Record.AcquiredMs + static_cast<std::uint64_t>(Record.TtlMs);
}

const CSpatialLeaseManager::FLeaseRecord* CSpatialLeaseManager::FindConflictingRegion(
	std::string_view ActorId, const FBox3d& Region) const
{
	for (const auto& Pair : Leases)
	{
		const FLeaseRecord& Record = Pair.second;
		if (Record.ActorId == ActorId || IsExpired(Record))
		{
			continue; // 同一 Actor 的多个会话共享租约
		}
		if (Record.LeaseType == ELeaseType::Region)
		{
			// 正体积相交：贴面不算冲突（相邻区域可以无缝拼接）。
			if (Region.OverlapsStrictly(Record.Region))
			{
				return &Record;
			}
		}
		else if (ContainsWithTolerance(Region, Record.EntityPosition))
		{
			return &Record;
		}
	}
	return nullptr;
}

const CSpatialLeaseManager::FLeaseRecord* CSpatialLeaseManager::FindConflictingEntity(
	std::string_view ActorId, const FEntityGuid& Entity, const FVec3d& WorldPos) const
{
	for (const auto& Pair : Leases)
	{
		const FLeaseRecord& Record = Pair.second;
		if (Record.ActorId == ActorId || IsExpired(Record))
		{
			continue;
		}
		if (Record.LeaseType == ELeaseType::Entity)
		{
			if (Record.Entity == Entity)
			{
				return &Record;
			}
		}
		else if (ContainsWithTolerance(Record.Region, WorldPos))
		{
			return &Record;
		}
	}
	return nullptr;
}

FLeaseHandle CSpatialLeaseManager::AcquireRegion(std::string_view ActorId, const FBox3d& Region,
	std::uint32_t TtlMs, std::uint64_t NowMsValue, FLeaseConflict* OutConflict)
{
	if (OutConflict != nullptr)
	{
		OutConflict->Clear();
	}
	NowMs = NowMsValue;

	if (ActorId.empty() || !HasPositiveVolume(Region))
	{
		if (OutConflict != nullptr)
		{
			OutConflict->ConflictType = ELeaseConflictType::InvalidArgument;
			OutConflict->Message = "AcquireRegionLease: empty actor id or a region without positive volume";
		}
		return FLeaseHandle{};
	}

	if (const FLeaseRecord* Holder = FindConflictingRegion(ActorId, Region))
	{
		if (OutConflict != nullptr)
		{
			FillHolder(*OutConflict, *Holder);
			OutConflict->Message = "region overlaps an active lease held by '" + Holder->ActorId + "'";
		}
		return FLeaseHandle{};
	}

	FLeaseRecord Record;
	Record.Handle     = FLeaseHandle{ NextHandle++ };
	Record.LeaseType  = ELeaseType::Region;
	Record.ActorId    = std::string(ActorId);
	Record.Region     = Region;
	Record.TtlMs      = ClampTtl(TtlMs);
	Record.AcquiredMs = NowMs;
	const FLeaseHandle Handle = Record.Handle;
	Leases.emplace(Handle.Value, std::move(Record));
	return Handle;
}

FLeaseHandle CSpatialLeaseManager::AcquireEntity(std::string_view ActorId, const FEntityGuid& Entity,
	const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMsValue, FLeaseConflict* OutConflict)
{
	if (OutConflict != nullptr)
	{
		OutConflict->Clear();
	}
	NowMs = NowMsValue;

	if (ActorId.empty() || !Entity.IsValid() || !WorldPos.IsFinite())
	{
		if (OutConflict != nullptr)
		{
			OutConflict->ConflictType = ELeaseConflictType::InvalidArgument;
			OutConflict->Message =
				"AcquireEntityLease: empty actor id, invalid guid or a non-finite position";
		}
		return FLeaseHandle{};
	}

	if (const FLeaseRecord* Holder = FindConflictingEntity(ActorId, Entity, WorldPos))
	{
		if (OutConflict != nullptr)
		{
			FillHolder(*OutConflict, *Holder);
			OutConflict->Message = "entity lease collides with an active lease held by '"
				+ Holder->ActorId + "'";
		}
		return FLeaseHandle{};
	}

	FLeaseRecord Record;
	Record.Handle         = FLeaseHandle{ NextHandle++ };
	Record.LeaseType      = ELeaseType::Entity;
	Record.ActorId        = std::string(ActorId);
	Record.Entity         = Entity;
	Record.EntityPosition = WorldPos;
	Record.TtlMs          = ClampTtl(TtlMs);
	Record.AcquiredMs     = NowMs;
	const FLeaseHandle Handle = Record.Handle;
	Leases.emplace(Handle.Value, std::move(Record));
	return Handle;
}

bool CSpatialLeaseManager::Renew(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMsValue)
{
	NowMs = NowMsValue;
	const auto Found = Leases.find(Handle.Value);
	if (Found == Leases.end() || IsExpired(Found->second))
	{
		return false; // 已过期 / 不存在：续租必须失败，由调用方重新申请（fail-fast）
	}
	if (TtlMs != 0u)
	{
		Found->second.TtlMs = ClampTtl(TtlMs);
	}
	Found->second.AcquiredMs = NowMs;
	return true;
}

bool CSpatialLeaseManager::Release(FLeaseHandle Handle)
{
	return Leases.erase(Handle.Value) != 0;
}

std::uint32_t CSpatialLeaseManager::Tick(std::uint64_t NowMsValue)
{
	NowMs = NowMsValue;
	std::uint32_t Reclaimed = 0;
	for (auto Iterator = Leases.begin(); Iterator != Leases.end();)
	{
		if (IsExpired(Iterator->second))
		{
			Iterator = Leases.erase(Iterator);
			++Reclaimed;
		}
		else
		{
			++Iterator;
		}
	}
	return Reclaimed;
}

bool CSpatialLeaseManager::CheckWrite(std::string_view ActorId, const FEntityGuid& Entity,
	const FVec3d& WorldPos, std::uint64_t ExpectedRevision, FLeaseConflict* OutConflict)
{
	if (OutConflict != nullptr)
	{
		OutConflict->Clear();
	}

	// 1) CAS 先于租约：版本不匹配时租约持有者信息没有意义（这次写本来就不该发生）。
	const std::uint64_t CurrentRevision = GetRevision(Entity);
	if (ExpectedRevision != CurrentRevision)
	{
		if (OutConflict != nullptr)
		{
			OutConflict->ConflictType    = ELeaseConflictType::StaleRevision;
			OutConflict->ExpectedRevision = ExpectedRevision;
			OutConflict->CurrentRevision  = CurrentRevision;
			OutConflict->Message = "stale revision: expected " + std::to_string(ExpectedRevision)
				+ ", current is " + std::to_string(CurrentRevision);
		}
		return false;
	}

	// 2) 排他性：目标实体 / 位置被他人租约覆盖。
	if (const FLeaseRecord* Holder = FindConflictingEntity(ActorId, Entity, WorldPos))
	{
		if (OutConflict != nullptr)
		{
			FillHolder(*OutConflict, *Holder);
			OutConflict->CurrentRevision = CurrentRevision;
			OutConflict->Message = "target is leased by '" + Holder->ActorId + "'";
		}
		return false;
	}
	return true;
}

std::uint64_t CSpatialLeaseManager::CommitRevision(const FEntityGuid& Entity)
{
	std::uint64_t& Revision = Revisions[Entity];
	++Revision; // 从 1 开始、只增不减、绝不重用（删除也 +1 留墓碑语义）
	return Revision;
}

std::uint64_t CSpatialLeaseManager::GetRevision(const FEntityGuid& Entity) const
{
	const auto Found = Revisions.find(Entity);
	return (Found != Revisions.end()) ? Found->second : 0;
}

std::uint32_t CSpatialLeaseManager::GetActiveLeaseCount() const
{
	std::uint32_t Count = 0;
	for (const auto& Pair : Leases)
	{
		if (!IsExpired(Pair.second))
		{
			++Count;
		}
	}
	return Count;
}

} // namespace Maho::WorldPartitionDetail
