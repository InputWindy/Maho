/// @file
/// @brief 并发编辑的排他性原语：区域 / 实体租约（带 TTL）+ Revision CAS（乐观并发）。
///
/// 纯机制：不认识实体内容、不认识补丁语义、不碰事务栈。设计底线是三条：
///   1. **永不阻塞等待** —— 想写就拿，拿不到立刻失败并显式返回持有者；
///   2. **永不死锁** —— 没有队列、没有等待、没有抢占，只有 TTL 到期与显式释放；
///   3. **冲突必定显式返回** —— 禁止静默覆盖（`FLeaseConflict` 回填持有者 ActorId / 句柄 / 区域）。
///
/// 时间来源：所有带 `NowMs` 的方法都由调用方注入单调毫秒（确定性测试可以任意推进时钟），服务内部
/// 只用最近一次注入的 `NowMs` 判断 TTL，因此没有任何隐藏的时间依赖。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <Core/Module/ServiceRegistry.h>

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho
{

/// @brief 租约句柄（`0` = 无效）。
struct FLeaseHandle
{
	std::uint64_t Value = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Value != 0;
	}

	[[nodiscard]] constexpr bool operator==(const FLeaseHandle&) const noexcept = default;

	[[nodiscard]] constexpr bool operator!=(const FLeaseHandle&) const noexcept = default;
};

/// @brief 租约冲突详情（冲突时回传，禁止静默覆盖）。
struct FLeaseConflict
{
	ELeaseConflictType ConflictType = ELeaseConflictType::None;

	/// @brief 人类 / Agent 可读的一句话（含持有者与区域，便于自治决策）。
	std::string Message;

	/// @brief 冲突持有者（`HeldByOther` 时有效）。
	std::string   HolderActorId;
	FLeaseHandle  HolderHandle{};
	FBox3d        HolderRegion{};

	/// @brief `StaleRevision` 时回填：调用方期望的版本与服务器实际版本。
	std::uint64_t ExpectedRevision = 0;
	std::uint64_t CurrentRevision  = 0;

	void Clear() noexcept
	{
		ConflictType = ELeaseConflictType::None;
		Message.clear();
		HolderActorId.clear();
		HolderHandle = FLeaseHandle{};
		HolderRegion = FBox3d{};
		ExpectedRevision = 0;
		CurrentRevision  = 0;
	}
};

/// @brief 租约与 Revision 服务（匿名 `WorldPartition.dll` 实现）。
class ISpatialLeaseService
{
public:
	virtual ~ISpatialLeaseService() = default;

	// ── 生命周期 ──────────────────────────────────────────────────────────────

	/// @brief 释放全部租约与 Revision 记录。幂等。
	virtual void Reset() = 0;

	// ── 租约 ──────────────────────────────────────────────────────────────────

	/// @brief 申请区域租约（AABB，**正体积**相交才算冲突：贴面允许相邻区域拼接）。
	/// @param TtlMs 有效期（毫秒），被 clamp 到 `[1, 600000]`。
	/// @param NowMs 调用方的单调毫秒时钟。
	/// @return 无效句柄表示未授予；`OutConflict`（可空）已回填持有者。
	virtual FLeaseHandle AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
		std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict = nullptr) = 0;

	/// @brief 申请单个实体租约（`WorldPos` 只用于「区域租约 vs 实体租约」的冲突判定）。
	virtual FLeaseHandle AcquireEntityLease(std::string_view ActorId, const FEntityGuid& Entity,
		const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
		FLeaseConflict* OutConflict = nullptr) = 0;

	/// @brief 续租。`TtlMs == 0` 表示沿用原值。句柄无效 / 已过期返回 `false`。
	virtual bool RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs) = 0;

	/// @brief 释放。幂等（已释放的句柄再释放返回 `false`，不报错）。
	virtual bool ReleaseLease(FLeaseHandle Handle) = 0;

	/// @brief reaper 推进：把 `now > acquired + ttl` 的租约标为过期并回收。
	/// @return 本次被回收的租约数。
	virtual std::uint32_t TickExpiredLeases(std::uint64_t NowMs) = 0;

	// ── Revision CAS ─────────────────────────────────────────────────────────

	/// @brief 写前检查（**不修改**任何状态）：
	///        1. `ExpectedRevision` 与当前版本不等 → `StaleRevision`（回填实际版本）；
	///        2. 目标位置 / 实体被**他人**的有效租约覆盖 → `HeldByOther`（回填持有者）；
	///        3. 否则 `true`。同一 Actor 的多个会话共享租约，不互相冲突。
	virtual bool CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
		const FVec3d& WorldPos, std::uint64_t ExpectedRevision,
		FLeaseConflict* OutConflict = nullptr) = 0;

	/// @brief 提交一个新版本（CAS 通过后调用）。版本从 1 开始、只增不减、绝不重用。
	/// @return 提交后的新版本。
	virtual std::uint64_t CommitRevision(const FEntityGuid& Entity) = 0;

	/// @brief 读取当前版本（未登记的实体为 `0`）。
	[[nodiscard]] virtual std::uint64_t GetEntityRevision(const FEntityGuid& Entity) const noexcept = 0;

	// ── 诊断 ──────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual std::uint32_t GetActiveLeaseCount() const noexcept = 0;
};

/// @brief 匿名跨 DLL 查找（`nullptr` 表示插件未安装）。
[[nodiscard]] inline ISpatialLeaseService* GetSpatialLeaseService() noexcept
{
	return GetService<ISpatialLeaseService>();
}

} // namespace Maho
