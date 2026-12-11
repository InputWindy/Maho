/// @file
/// @brief `FEntityGuid` ↔ ECS `FEntity` 的双向注册表（`GameWorld` 私有）。
///
/// 为什么需要它：`.mentity` / `world_scene_manifest.json` 用 128 位 GUID 标识对象（跨进程、跨编辑
/// 会话稳定），而 ECS 用 `{Index, Generation}` 句柄（进程内、可回收）。两边都要能反查，而且必须是
/// **确定性**的：两个 `std::map` 而不是哈希容器，迭代顺序就是 GUID / 句柄的全序。
///
/// 回收语义：`UnregisterEntity` 同时清两个方向，保证"句柄被销毁后不会再反查出一个已死 GUID"。
#pragma once

#include <ECS/IECS.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>

namespace Maho::WorldDetail
{

/// @brief 双向映射表。
class CEntityGuidRegistry
{
public:
	void Reset();

	/// @brief 登记。`Guid` 无效或 `Entity` 无效返回 `false`；重复登记会先移除旧记录。
	[[nodiscard]] bool Register(const FEntityGuid& Guid, FEntity Entity);

	/// @brief 按句柄反查并移除。
	[[nodiscard]] bool UnregisterEntity(FEntity Entity);

	[[nodiscard]] bool FindEntity(const FEntityGuid& Guid, FEntity& OutEntity) const noexcept;

	[[nodiscard]] bool FindGuid(FEntity Entity, FEntityGuid& OutGuid) const noexcept;

	[[nodiscard]] std::size_t GetCount() const noexcept;

private:
	/// @brief 句柄打包成 64 位键（`Index` 高 32 位、`Generation` 低 32 位）。
	[[nodiscard]] static std::uint64_t PackEntity(FEntity Entity) noexcept;

	std::map<FEntityGuid, FEntity>       ByGuid;
	std::map<std::uint64_t, FEntityGuid> ByEntity;
};

} // namespace Maho::WorldDetail
