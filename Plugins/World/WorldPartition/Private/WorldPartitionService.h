/// @file
/// @brief `IWorldPartitionService` / `ISpatialLeaseService` 的具体实现（匿名 DLL 内部类型）。
///
/// 这两个类把五个纯机制（空间哈希 / 流送状态机 / 数据层求值器 / 原点跟踪器 / 原点重定事件环）组装成
/// 对外的两个服务。它们**不**创建线程、**不**读写文件、**不**认识 ECS 或资产：所有副作用都经
/// `ICellActivationSink` 交回第 4 层。
///
/// Wave 2C / W2C.2 新增的三块状态全部落在本类里，并且都是**纯值 + 确定性容器**：
///   - `HlodLayers`：HLOD 层表（注册顺序即 `FCellDescriptor::HlodLayerIndex`）；
///   - `LevelInstances`：LevelInstance 表（`std::map` 以 128 位身份全序，遍历顺序与注册顺序无关）；
///   - `RebaseEvents`：原点重定事件有界环（多消费者游标，零 Delegate）。
#pragma once

#include <WorldPartition/IWorldPartition.h>
#include <WorldPartition/ISpatialLease.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "DataLayerEvaluator.h"
#include "OriginRebaseEventRing.h"
#include "SpatialHash.h"
#include "SpatialLeaseManager.h"
#include "StreamingStateMachine.h"
#include "WorldOriginTracker.h"

namespace Maho::WorldPartitionDetail
{

/// @brief 大世界分区服务。
class CWorldPartitionService final : public IWorldPartitionService
{
public:
	CWorldPartitionService() = default;
	~CWorldPartitionService() override = default;

	CWorldPartitionService(const CWorldPartitionService&) = delete;
	CWorldPartitionService& operator=(const CWorldPartitionService&) = delete;

	// ── IWorldPartitionService ───────────────────────────────────────────────
	void Reset() override;
	void ConfigureLwc(double TileSize, double RebaseThreshold) override;

	[[nodiscard]] bool RegisterGrid(const FGridDesc& Desc) override;
	[[nodiscard]] std::span<const FGridDesc> GetGrids() const noexcept override;

	[[nodiscard]] bool RegisterCell(const FCellDescriptor& Desc) override;
	[[nodiscard]] bool UnregisterCell(const FCellKey& Key) override;
	void ClearCells() override;
	[[nodiscard]] std::uint32_t GetCellCount() const noexcept override;
	[[nodiscard]] const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept override;

	[[nodiscard]] bool RegisterDataLayer(const FDataLayerDesc& Desc) override;
	[[nodiscard]] bool SetDataLayerState(std::string_view LayerName,
		EDataLayerStateType StateType) override;
	[[nodiscard]] EDataLayerStateType GetEffectiveDataLayerState(
		std::string_view LayerName) const override;
	[[nodiscard]] std::uint32_t GetDataLayerEpoch() const noexcept override;

	void SetStreamingSources(std::span<const FStreamingSourceDesc> InSources) override;
	void SetActivationSink(ICellActivationSink* InSink) override;
	std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
		std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) override;
	[[nodiscard]] bool NotifyCellLoaded(const FCellKey& Key) override;
	[[nodiscard]] ECellStateType GetCellState(const FCellKey& Key) const override;

	void QueryIntersectingCells(const FBox3d& Region,
		std::vector<FCellKey>& OutCells) const override;
	void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const override;

	void UpdateWorldOrigin(const FVec3d& FocusWorldPos) override;
	[[nodiscard]] FWorldOriginState GetWorldOriginState() const override;
	[[nodiscard]] FVec3 ToRelative(const FVec3d& Absolute) const override;
	[[nodiscard]] FVec3d ToAbsolute(const FVec3& Relative) const override;

	[[nodiscard]] FWorldPartitionStats GetStats() const override;

	// ── Wave 2C / W2C.2（APPEND-ONLY）────────────────────────────────────────

	[[nodiscard]] bool RegisterHlodLayer(const FHlodLayerDesc& Desc) override;
	[[nodiscard]] std::span<const FHlodLayerDesc> GetHlodLayers() const noexcept override;
	[[nodiscard]] std::int32_t FindHlodLayer(std::string_view LayerName) const override;
	[[nodiscard]] FCellKey ComputeHlodProxyCellKey(const FCellKey& SourceKey,
		std::int32_t HlodLayerIndex) const override;
	[[nodiscard]] std::uint32_t GetHlodProxyCellCount() const noexcept override;
	[[nodiscard]] bool IsHlodProxyCell(const FCellKey& Key) const override;
	[[nodiscard]] bool IsHlodProxyActive(const FCellKey& Key) const override;

	[[nodiscard]] bool RegisterLevelInstance(const FLevelInstanceDesc& Desc) override;
	[[nodiscard]] std::uint32_t GetLevelInstanceCount() const noexcept override;
	[[nodiscard]] std::span<const FPackedInstanceCluster> GetLevelInstanceClusters(
		const FEntityGuid& InstanceGuid) const override;
	[[nodiscard]] FLevelInstancePackStats GetLevelInstanceStats() const noexcept override;
	[[nodiscard]] FCellKey GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const override;

	[[nodiscard]] std::size_t ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
		std::vector<FWorldOriginRebaseEvent>& OutEvents) const override;
	[[nodiscard]] std::uint64_t GetOriginRebaseEventSequence() const noexcept override;
	[[nodiscard]] std::uint32_t GetOriginRebaseEventCount() const noexcept override;

private:
	/// @brief 一个已注册的 LevelInstance（描述 + 它落在哪个 cell）。
	struct FLevelInstanceRecord
	{
		FLevelInstanceDesc Desc;
		FCellKey           CellKey{};
	};

	/// @brief 状态机的合法迁移表（服务在应用计划时用来拒绝非法跳步）。
	[[nodiscard]] static bool IsTransitionAllowed(ECellStateType From, ECellStateType To) noexcept;

	/// @brief 把 cell 推进到 `Unloaded`（若原本可见则先请求隐藏），并请求卸载。
	void UnloadCell(const FCellKey& Key);

	/// @brief 层 `HlodLayerIndex` 对 `SourceKey` 的代理 cell key（`SourceKey` 本身表示"无更粗一档"）。
	[[nodiscard]] FCellKey ComputeProxyKeyOf(const FCellKey& SourceKey,
		std::int32_t HlodLayerIndex) const;

	/// @brief 沿 `ParentLayerName` 把一条代理链注册出来（共享代理不重复注册，只并层掩码）。
	void BuildHlodProxyChain(const FCellDescriptor& SourceDesc);

	/// @brief 确保一个代理 cell 存在（幂等）。
	[[nodiscard]] bool EnsureHlodProxyCell(const FCellKey& ProxyKey, std::int32_t LayerIndex,
		const FCellKey& CoarserKey, std::uint64_t DataLayerMask);

	/// @brief 源 cell 移除后，清掉因它而变成孤儿的代理链。
	void PruneOrphanProxies(const FCellKey& ProxyKey);

	/// @brief 互斥链上是否还有**任何**后代处于 `Activated`（激活前的双保险判定）。
	[[nodiscard]] bool IsAnyDescendantActive(const FCellKey& ProxyKey) const;

	/// @brief `Candidate` 的代理链上是否包含 `Ancestor`（即 `Candidate` 被 `Ancestor` 代表）。
	[[nodiscard]] bool ChainContains(const FCellKey& Candidate, const FCellKey& Ancestor) const;

	/// @brief 回滚：把 `ProxyKey` 链上本帧刚下台的那一档（更细的可见 cell）重新上台。
	[[nodiscard]] bool RollbackLowerVisible(const FCellKey& ProxyKey,
		const std::vector<FCellKey>& DeactivatedThisFrame);

	std::vector<FGridDesc>              Grids;
	std::vector<FStreamingSourceDesc>   Sources;
	std::vector<FHlodLayerDesc>         HlodLayers;
	std::map<FEntityGuid, FLevelInstanceRecord> LevelInstances;

	CSpatialHash                        Hash;
	CStreamingStateMachine              Machine;
	CDataLayerEvaluator                 Layers;
	CWorldOriginTracker                 Origin;
	COriginRebaseEventRing              RebaseEvents;
	ICellActivationSink*                Sink = nullptr;

	// 上一帧的观测值（诊断用）。
	std::uint32_t LastLoadCount         = 0;
	std::uint32_t LastActivateCount     = 0;
	std::uint32_t LastDeactivateCount   = 0;
	std::uint32_t LastUnloadCount       = 0;
	std::uint32_t LastHysteresisCount   = 0;
	std::uint32_t LastPendingCount      = 0;
	std::uint32_t LastHlodActivateCount = 0;
	std::uint32_t LastHlodDeactivateCount = 0;
	std::uint64_t UpdateCount           = 0;

	// Wave 2C 累计计数。
	std::uint32_t HlodFailoverCount = 0;
	std::uint32_t HlodRollbackCount = 0;
};

/// @brief 租约 + Revision CAS 服务。
class CSpatialLeaseService final : public ISpatialLeaseService
{
public:
	CSpatialLeaseService() = default;
	~CSpatialLeaseService() override = default;

	CSpatialLeaseService(const CSpatialLeaseService&) = delete;
	CSpatialLeaseService& operator=(const CSpatialLeaseService&) = delete;

	void Reset() override;

	[[nodiscard]] FLeaseHandle AcquireRegionLease(std::string_view ActorId, const FBox3d& Region,
		std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict) override;
	[[nodiscard]] FLeaseHandle AcquireEntityLease(std::string_view ActorId,
		const FEntityGuid& Entity, const FVec3d& WorldPos, std::uint32_t TtlMs,
		std::uint64_t NowMs, FLeaseConflict* OutConflict) override;
	[[nodiscard]] bool RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs,
		std::uint64_t NowMs) override;
	[[nodiscard]] bool ReleaseLease(FLeaseHandle Handle) override;
	[[nodiscard]] std::uint32_t TickExpiredLeases(std::uint64_t NowMs) override;

	[[nodiscard]] bool CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
		const FVec3d& WorldPos, std::uint64_t ExpectedRevision,
		FLeaseConflict* OutConflict) override;
	[[nodiscard]] std::uint64_t CommitRevision(const FEntityGuid& Entity) override;
	[[nodiscard]] std::uint64_t GetEntityRevision(const FEntityGuid& Entity) const noexcept override;

	[[nodiscard]] std::uint32_t GetActiveLeaseCount() const noexcept override;

private:
	CSpatialLeaseManager Manager;
};

} // namespace Maho::WorldPartitionDetail
