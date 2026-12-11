/// @file
/// @brief 第 3 层与第 4 层之间**唯一**的落地缝实现（`GameWorld` 私有）。
///
/// 第 3 层（`WorldPartition.dll`）做完所有距离 / 预算 / 迟滞判定后，只剩一句话要对第 4 层说：
/// 「这个 cell 该 load / activate / deactivate / unload」。本类把这四句话翻译成 ECS 动作：
///   - **load**      —— 只是记账（内容早已在 `FLoadedWorldPackage` 里解析完毕，无需 IO）；
///   - **activate**  —— 按该 cell 的实例清单创建实体，并登记 `FEntityGuid`；
///   - **deactivate**—— 销毁实体并注销 GUID（内存里的文档保持不动）；
///   - **unload**    —— 同上，并清掉"已就绪"标记。
///
/// 分帧语义：`OnCellLoadRequested` 只标记，真正的 `Loading → Loaded` 由
/// `IGameWorld::PumpWorldStreaming` 在同一帧末尾调用 `NotifyCellLoaded` 完成，因此一个 cell 至少跨
/// **两帧**才可见 —— 这正是"每帧预算闸门"可观测、可测的原因。
///
/// 坐标：实体位置写的是 **D2 相对坐标**（`FTransformComponent` 是 f32，绝对 200 km 坐标会在那里丢掉
/// 毫米精度）。相对原点由 `IWorldPartitionService::ToRelative` 提供，原点为 (0,0,0) 时与绝对坐标一致。
///
/// ── Wave 2C / W2C.2：本类新增的两条落地路径（关闭 M65 / M66）──────────────────────────────────
///
///   1. **HLOD 代理 cell**（`FCellDescriptor::bHlodProxy`）：代理的合并网格是 Cooker / HLOD Builder
///      的产物，不是世界内容，因此这里**不创建任何实体** —— "内容就绪"与"可以上台"都只是一个
///      记账回答。真身实体由源 cell 的 activate 创建，代理的可见性完全由第 3 层的两个 HLOD 相位
///      决定（`ToDeactivateHlod` 早于真身激活、`ToActivateHlod` 晚于真身取消）。
///   2. **LevelInstance 集群**（`FLoadedWorldPackage::LevelInstances`）：一个 cell 里的几百个
///      `(MeshKey, MaterialKey)` 同构摆件不再逐个 `CreateEntity`，而是**每个集群一个实体**（批量
///      注册 / 批量卸载），集群里的实例变换留在 `FPackedInstanceCluster` 里供渲染侧 instancing 使用。
///      批量注册 / 卸载的次数与实体数在 `GetClusterStats()` 上可观测。
#pragma once

#include <GameWorld/WorldDocumentTypes.h>
#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/LevelInstancePacker.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "EntityGuidRegistry.h"

namespace Maho::WorldDetail
{

/// @brief `ICellActivationSink` 的工程侧实现。
class CWorldStreamingBridge final : public ICellActivationSink
{
public:
	CWorldStreamingBridge(IECSRegistry& InRegistry, IWorldPartitionService& InPartition,
		FLoadedWorldPackage& InPackage, CEntityGuidRegistry& InGuidRegistry);

	~CWorldStreamingBridge() override = default;

	CWorldStreamingBridge(const CWorldStreamingBridge&) = delete;
	CWorldStreamingBridge& operator=(const CWorldStreamingBridge&) = delete;

	/// @brief 复位分区服务、注册网格 / 数据层 / HLOD 层 / LevelInstance / cell，并绑定自己为落地缝。
	/// @return `false` 只在一条 cell 都注册不上时发生（空世界是合法的，返回 `true`）。
	[[nodiscard]] bool Mount(std::string* OutError);

	/// @brief 只登记（不实例化、不创建实体）一个包：网格 / 数据层 / HLOD 层 / cell。
	///
	/// 供 `IGameWorld::LoadWorldPackageFromDirectory` 使用：加载完成后实例就已经"入格"，但一个实体
	/// 都还没有创建。重复 key 会被跳过（不覆盖），因此重复调用是安全的。
	/// @return 本次真正登记成功的 cell 数。
	[[nodiscard]] static std::size_t RegisterPackageCells(IWorldPartitionService& Service,
		const FLoadedWorldPackage& Package);

	/// @brief 把本帧已经"内容就绪"的 `Loading` cell 推进到 `Loaded`。返回推进成功的数量。
	std::size_t CompletePendingLoads();

	/// @brief 销毁所有已创建实体（新挂载 / 关闭时调用）。
	void ReleaseAll();

	[[nodiscard]] FWorldStreamingProgress GetProgress(std::uint32_t LastFrameActions) const;

	[[nodiscard]] std::size_t GetSpawnedEntityCount() const noexcept;

	[[nodiscard]] std::size_t GetCellCount() const noexcept;

	/// @brief Wave 2C：HLOD 代理与 LevelInstance 集群的运行期诊断（`IGameWorld` 直接转发）。
	[[nodiscard]] FWorldStreamingClusterStats GetClusterStats() const;

	// ── ICellActivationSink ──────────────────────────────────────────────────
	[[nodiscard]] bool OnCellLoadRequested(const FCellKey& Key,
		const FCellDescriptor& Desc) override;
	[[nodiscard]] bool OnCellActivateRequested(const FCellKey& Key,
		const FCellDescriptor& Desc) override;
	void OnCellDeactivateRequested(const FCellKey& Key) override;
	void OnCellUnloadRequested(const FCellKey& Key) override;

private:
	/// @brief 本 cell 已创建的一个实体。
	struct FSpawnedEntity
	{
		FEntity      Entity{};
		FEntityGuid  Guid{};
		std::size_t  PackageEntityIndex = 0; ///< 来自 `.mentity` 时的下标（`SIZE_MAX` = manifest 实例）
	};

	/// @brief 一个 cell 的内容清单（下标指回 `FLoadedWorldPackage`）。
	struct FCellContent
	{
		FCellKey Key{};
		std::vector<std::size_t> EntityIndices;
		std::vector<std::size_t> InstanceIndices;
		/// @brief Wave 2C：本 cell 里的 LevelInstance 下标（`Package.LevelInstances`）。
		std::vector<std::size_t> LevelInstanceIndices;
		std::vector<FSpawnedEntity> Spawned;
		/// @brief Wave 2C：一次 `RegisterCellClusters` 创建的集群实体（批量注册 / 卸载的单位）。
		std::vector<FEntity> ClusterEntities;
		bool bLoaded = false;
	};

	/// @brief 按名字找网格下标（空名字 = 包的默认网格，即 `Package.Grids` 的第一个）。
	/// @return 匹配不到时返回无效哨兵 `KInvalidGridIndex`（`std::numeric_limits<std::uint32_t>::max()`，
	///         定义在 `WorldStreamingBridge.cpp`）——调用方必须跳过该实例并计数，**不退回** `MainArch`，
	///         也不退回下标 `0`。唯一实现是同文件的 `FindGridIndex`。
	[[nodiscard]] std::uint32_t ResolveGridIndex(std::string_view GridName) const;

	/// @brief 某个网格名对应的 HLOD 层下标（`-1` = 这一层不参与 HLOD）。
	///
	/// 匹配规则：层的 `GridName` 为空（任意网格）或与网格同名；返回**第一个**匹配项，因此结果与
	/// 遍历顺序无关（层表本身就是注册顺序的 `std::vector`）。
	[[nodiscard]] std::int32_t ResolveHlodLayerIndex(std::string_view GridName) const;

	/// @brief 层名集合 → 位掩码。
	/// @note W0.6: the cell mask is 64 bits wide, so this reaches every addressable `LayerBit` (0..63).
	[[nodiscard]] std::uint64_t MaskOfLayerNames(const std::vector<std::string>& Names) const;

	/// @brief 计算一条世界位置所属的 cell key。
	[[nodiscard]] FCellKey CellKeyOfPosition(std::uint32_t GridIndex, const FVec3d& Position) const;

	/// @brief 计算一条 world 位置所属 cell 的包围盒。
	[[nodiscard]] FBox3d CellBoundsOfKey(std::uint32_t GridIndex, std::int64_t CoordX,
		std::int64_t CoordY) const;

	/// @brief 取（或创建并注册）一个 cell 的内容槽。
	[[nodiscard]] FCellContent* AcquireCell(const FCellKey& Key, std::uint64_t DataLayerMask);

	/// @brief 创建一个实体（位置写 D2 相对坐标）并登记 GUID。
	[[nodiscard]] FEntity SpawnEntity(const FEntityGuid& Guid, const FVec3d& Translation,
		const FVec3d& RotationRadians, const FVec3d& Scale, const FAssetGuid& MeshGuid,
		const std::array<FAssetGuid, 4>& MaterialSlotGuids, std::uint32_t MaterialSlotCount);

	/// @brief Wave 2C：批量注册一个 cell 的全部 LevelInstance 集群（每集群一个实体）。
	void RegisterCellClusters(FCellContent& Content);

	/// @brief Wave 2C：批量卸载一个 cell 的全部集群实体（一次调用，一个计数）。
	void DestroyCellClusters(FCellContent& Content);

	/// @brief 销毁一个 cell 已创建的全部实体（先集群、再逐实例）。
	void DestroyCellEntities(FCellContent& Content);

	IECSRegistry&            Registry;
	IWorldPartitionService&  Partition;
	FLoadedWorldPackage&     Package;
	CEntityGuidRegistry&     GuidRegistry;

	std::map<FCellKey, FCellContent> Contents;

	/// @brief 世界包围盒的 Z 范围（cell 的 Z 跨度；分区本身只按 XY 分格）。
	double CellMinZ = -1000.0;
	double CellMaxZ = 1000.0;

	// Wave 2C 诊断计数（集群批量注册 / 卸载的"批次"与"实体"两个口径）。
	std::uint32_t ClusterEntityCount  = 0;
	std::uint32_t BatchRegisterCount  = 0;
	std::uint32_t BatchUnregisterCount = 0;
};

} // namespace Maho::WorldDetail
