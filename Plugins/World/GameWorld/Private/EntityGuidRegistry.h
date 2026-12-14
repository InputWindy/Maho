/// @file
/// @brief `FEntityGuid` ↔ ECS `FEntity` 的双向注册表（`GameWorld` 私有）。
///
/// 为什么需要它：`.mentity` / `world_scene_manifest.json` 用 128 位 GUID 标识对象（跨进程、跨编辑
/// 会话稳定），而 ECS 用 `{Index, Generation}` 句柄（进程内、可回收）。两边都要能反查，而且必须是
/// **确定性**的：两个有序关联容器分别按 GUID 和句柄排列，同一部件的别名按最近登记次序排列。
///
/// 它只回答"这个持久身份现在是哪个句柄 / 这个句柄是谁"——**不**保存修订号、**不**做写冲突仲裁：
/// 身份是引擎的跨分区稳定标识，编辑协作（修订号 / OCC）不属于引擎机制。
///
/// 回收语义：`UnregisterEntity` 同时清两个方向，保证"句柄被销毁后不会再反查出一个已死 GUID"，也保证
/// 被回收的句柄不会继承前一个对象的身份。`Register` 对**仍然存活**的另一个实体占用同一 GUID 时返回
/// `false`（拒绝覆盖）；"原持有者是否还活着"这个问题本表**不回答**——它没有容器可问，而唯一能回答它的
/// 是拥有 `IECSService` 的 `FGameWorldModule`：它会在调用 `Register` 之前把"持有者已经消失"的绑定清掉
/// （见 `RegisterEntityGuid`）。因此到达本函数的冲突一定是"两个仍然存活的部件抢同一个身份"，绝不允许。
/// @note `FEntity` 的 `Generation` 由 `FArchetypeStorage` 在已加载的 ECS 服务内统一发放，所以一个句柄在
///       整个生命周期里最多对应一个实体：本表以句柄打包值为键，在不同容器之间不会误判。
#pragma once

#include <ECS/IECS.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>

namespace Maho::WorldDetail
{

/// @brief 持久身份与 ECS 句柄的双向映射表。
class CEntityGuidRegistry
{
public:
	void Reset();

	/// @brief 登记身份。
	///
	/// `Guid` 无效、`Entity` 无效、或 `Guid` 已被**另一个仍登记在案的实体**占用时返回 `false`，且表
	/// 内容不变（绝不覆盖已有对象）。同一实体重复登记同一 GUID 是幂等的。
	[[nodiscard]] bool Register(const FEntityGuid& Guid, FEntity Entity);

	/// @brief 按完整句柄移除该部件的全部身份。
	[[nodiscard]] bool UnregisterEntity(FEntity Entity);

	[[nodiscard]] bool FindEntity(const FEntityGuid& Guid, FEntity& OutEntity) const noexcept;

	[[nodiscard]] bool FindGuid(FEntity Entity, FEntityGuid& OutGuid) const noexcept;

	[[nodiscard]] std::size_t GetCount() const noexcept;

private:
	/// @brief 句柄打包成 64 位键（`Index` 高 32 位、`Generation` 低 32 位）。
	[[nodiscard]] static std::uint64_t PackEntity(FEntity Entity) noexcept;

	std::map<FEntityGuid, FEntity>  ByGuid;
	std::multimap<std::uint64_t, FEntityGuid> ByEntity;
};

} // namespace Maho::WorldDetail
