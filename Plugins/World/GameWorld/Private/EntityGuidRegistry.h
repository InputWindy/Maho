/// @file
/// @brief `FEntityGuid` ↔ ECS `FEntity` 的双向注册表 + 每个持久身份的编辑修订号（`GameWorld` 私有）。
///
/// 为什么需要它：`.mentity` / `world_scene_manifest.json` 用 128 位 GUID 标识对象（跨进程、跨编辑
/// 会话稳定），而 ECS 用 `{Index, Generation}` 句柄（进程内、可回收）。两边都要能反查，而且必须是
/// **确定性**的：两个 `std::map` 而不是哈希容器，迭代顺序就是 GUID / 句柄的全序。
///
/// 修订号为什么和身份放在同一张表里：一个"持久身份"就是项目的逻辑实例，T08 要求它一登记就带非零
/// 初始修订号，并且**只有一份**真值（否则编辑器总线与本表会各说各的）。把两者放进同一个句柄键，
/// 语义上不可能出现"有身份但没版本"的中间态。
///
/// 回收语义：`UnregisterEntity` 同时清两个方向与修订号，保证"句柄被销毁后不会再反查出一个已死 GUID"，
/// 也保证被回收的句柄不会继承前一个对象的版本。`Register` 对**仍然存活**的另一个实体占用同一 GUID
/// 时返回 `false`（拒绝覆盖），只有原持有者已经不在 `ByEntity` 里（句柄被回收）时才允许接管。
#pragma once

#include <ECS/IECS.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>

namespace Maho::WorldDetail
{

/// @brief 双向映射表 + 每个身份当前的编辑修订号。
class CEntityGuidRegistry
{
public:
	void Reset();

	/// @brief 登记身份，并把修订号设置为 `InitialRevision`。
	///
	/// `Guid` 无效、`Entity` 无效、或 `Guid` 已被**另一个仍登记在案的实体**占用时返回 `false`，且表
	/// 内容不变（绝不覆盖已有对象）。同一实体重复登记同一 GUID 是幂等的。
	[[nodiscard]] bool Register(const FEntityGuid& Guid, FEntity Entity,
		std::uint64_t InitialRevision);

	/// @brief 按句柄反查并移除（身份 + 修订号）。
	[[nodiscard]] bool UnregisterEntity(FEntity Entity);

	[[nodiscard]] bool FindEntity(const FEntityGuid& Guid, FEntity& OutEntity) const noexcept;

	[[nodiscard]] bool FindGuid(FEntity Entity, FEntityGuid& OutGuid) const noexcept;

	/// @brief 该句柄的当前修订号。
	/// @return `false` 表示这个句柄没有持久身份（不是可编辑的项目对象），`OutRevision` 不被修改。
	[[nodiscard]] bool TryGetRevision(FEntity Entity, std::uint64_t& OutRevision) const noexcept;

	/// @brief 推进该句柄的修订号并回填新值。
	/// @return `false` 表示没有持久身份，`OutRevision` 不被修改。
	[[nodiscard]] bool CommitRevision(FEntity Entity, std::uint64_t& OutRevision);

	[[nodiscard]] std::size_t GetCount() const noexcept;

private:
	/// @brief 句柄打包成 64 位键（`Index` 高 32 位、`Generation` 低 32 位）。
	[[nodiscard]] static std::uint64_t PackEntity(FEntity Entity) noexcept;

	/// @brief 一个句柄的全部持久状态：身份 + 当前编辑修订号。
	struct FEntry
	{
		FEntityGuid   Guid;
		std::uint64_t Revision = 0;
	};

	std::map<FEntityGuid, FEntity> ByGuid;
	std::map<std::uint64_t, FEntry> ByEntity;
};

} // namespace Maho::WorldDetail
