/// @file
/// @brief 租约 + Revision CAS（内部机制）：区域 / 实体排他、TTL 回收、乐观并发拦截。
///
/// 冲突判定的完整规则（对齐契约 §6.2.2）：
///   - 区域 vs 区域：AABB **正体积**相交（贴面 / 贴棱 / 贴角不算冲突，允许相邻区域无缝拼接）；
///   - 区域 vs 实体：实体位置落在区域内（容差 `+0.001 m`）；
///   - 实体 vs 实体：同一个 `FEntityGuid`；
///   - **同一 Actor 的多个会话共享租约，不互相冲突**（同一 Agent 的并发批产应被允许）。
///
/// TTL：`now > acquired + ttl` 即过期。判定用调用方注入的单调毫秒，因此没有隐藏的时间依赖；
/// `Tick` 是唯一真正回收记录的入口（`GetActiveLeaseCount` 也会先按当前时刻过滤，二者结果一致）。
///
/// Revision：`GetRevision` 未登记时为 `0`；`CommitRevision` 从 1 开始单调递增，绝不回退、绝不重用。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>
#include <WorldPartition/ISpatialLease.h>

#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace Maho::WorldPartitionDetail
{

/// @brief 租约表 + Revision 表。
class CSpatialLeaseManager
{
public:
	void Reset();

	[[nodiscard]] FLeaseHandle AcquireRegion(std::string_view ActorId, const FBox3d& Region,
		std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict);

	[[nodiscard]] FLeaseHandle AcquireEntity(std::string_view ActorId, const FEntityGuid& Entity,
		const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
		FLeaseConflict* OutConflict);

	[[nodiscard]] bool Renew(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs);

	[[nodiscard]] bool Release(FLeaseHandle Handle);

	[[nodiscard]] std::uint32_t Tick(std::uint64_t NowMs);

	[[nodiscard]] bool CheckWrite(std::string_view ActorId, const FEntityGuid& Entity,
		const FVec3d& WorldPos, std::uint64_t ExpectedRevision, FLeaseConflict* OutConflict);

	[[nodiscard]] std::uint64_t CommitRevision(const FEntityGuid& Entity);

	[[nodiscard]] std::uint64_t GetRevision(const FEntityGuid& Entity) const;

	[[nodiscard]] std::uint32_t GetActiveLeaseCount() const;

private:
	/// @brief 一条租约记录。
	struct FLeaseRecord
	{
		FLeaseHandle  Handle{};
		ELeaseType    LeaseType = ELeaseType::Region;
		std::string   ActorId;
		FBox3d        Region{};
		FEntityGuid   Entity{};
		FVec3d        EntityPosition{};
		std::uint32_t TtlMs     = 0;
		std::uint64_t AcquiredMs = 0;
	};

	[[nodiscard]] bool IsExpired(const FLeaseRecord& Record) const noexcept;

	/// @brief 查找与给定目标冲突的**他人**租约（`nullptr` = 无冲突）。
	[[nodiscard]] const FLeaseRecord* FindConflictingRegion(std::string_view ActorId,
		const FBox3d& Region) const;

	[[nodiscard]] const FLeaseRecord* FindConflictingEntity(std::string_view ActorId,
		const FEntityGuid& Entity, const FVec3d& WorldPos) const;

	std::map<std::uint64_t, FLeaseRecord> Leases;
	std::map<FEntityGuid, std::uint64_t>  Revisions;
	std::uint64_t                         NextHandle = 1;
	std::uint64_t                         NowMs      = 0;
};

} // namespace Maho::WorldPartitionDetail
