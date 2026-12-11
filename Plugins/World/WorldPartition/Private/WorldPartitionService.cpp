#include "WorldPartitionService.h"

#include <WorldPartition/LevelInstancePacker.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <utility>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief 网格层数上限（同时是 `1u << Level` 的安全边界）。
constexpr std::int32_t KMaxLevelCount = 32;

/// @brief HLOD 层链 / 代理链的防御深度（正常 HLOD 是 2–3 档）。
constexpr std::int32_t KMaxHlodChainLength = 32;

} // namespace

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// CWorldPartitionService
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void CWorldPartitionService::Reset()
{
	Grids.clear();
	Sources.clear();
	HlodLayers.clear();
	LevelInstances.clear();
	Hash.Reset();
	Machine.Reset();
	Layers.Reset();
	Origin.Reset();
	RebaseEvents.Reset();
	Sink                = nullptr;
	LastLoadCount       = 0;
	LastActivateCount   = 0;
	LastDeactivateCount = 0;
	LastUnloadCount     = 0;
	LastHysteresisCount = 0;
	LastPendingCount    = 0;
	LastHlodActivateCount   = 0;
	LastHlodDeactivateCount = 0;
	HlodFailoverCount       = 0;
	HlodRollbackCount       = 0;
	UpdateCount             = 0;
}

void CWorldPartitionService::ConfigureLwc(double TileSize, double RebaseThreshold)
{
	Origin.Configure(TileSize, RebaseThreshold);
}

bool CWorldPartitionService::RegisterGrid(const FGridDesc& Desc)
{
	if (Desc.Name.empty() || !(Desc.CellSize > 0.0) || !std::isfinite(Desc.CellSize)
		|| !std::isfinite(Desc.LoadingRange) || !std::isfinite(Desc.OriginX)
		|| !std::isfinite(Desc.OriginY))
	{
		return false;
	}
	// 加载范围必须 >= 格边长，否则一格都装不下（永远只能加载 1 格）。
	if (!(Desc.LoadingRange >= Desc.CellSize))
	{
		return false;
	}
	if (Desc.LevelCount < 1 || Desc.LevelCount > KMaxLevelCount)
	{
		return false;
	}
	for (const FGridDesc& Existing : Grids)
	{
		if (Existing.Name == Desc.Name)
		{
			return false;
		}
	}
	Grids.push_back(Desc);
	return true;
}

std::span<const FGridDesc> CWorldPartitionService::GetGrids() const noexcept
{
	return std::span<const FGridDesc>(Grids.data(), Grids.size());
}

bool CWorldPartitionService::RegisterCell(const FCellDescriptor& Desc)
{
	if (Desc.Key.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
	{
		return false;
	}
	const FGridDesc& Grid = Grids[Desc.Key.GridIndex];
	if (Desc.Key.Level < 0 || Desc.Key.Level >= Grid.LevelCount)
	{
		return false;
	}
	if (!Desc.Bounds.IsValid() || Machine.Contains(Desc.Key))
	{
		return false;
	}
	// key 是权威身份，但几何必须在自己的格上：`Bounds` 与 key 推出的格 AABB 相交才算一致。
	const FBox3d CellBounds = CellBoundsOf(Grid, Desc.Key.Level, Desc.Key.CoordX, Desc.Key.CoordY);
	if (!Desc.Bounds.Intersects(CellBounds))
	{
		return false;
	}

	// ── Wave 2C：HLOD 字段归一化 ────────────────────────────────────────────────────────────────
	//
	// 调用方只声明 `HlodLayerIndex`；代理 key（以及层链上的每一档）由服务推导。这里把
	// `ProxyCellKey` 归一化成"代表本 cell 的代理 key"，`ProxyCellKey == Key` 就是"无上层代理"。
	FCellDescriptor Normalized = Desc;
	if (Normalized.bHlodProxy)
	{
		return false; // 代理 cell 只能由本服务合成（否则 `bHlodProxy` 的语义就不可信了）
	}
	if (Normalized.HlodLayerIndex >= 0)
	{
		if (static_cast<std::size_t>(Normalized.HlodLayerIndex) >= HlodLayers.size())
		{
			return false; // 层没注册过 / 下标越界：拒绝而不是静默降级成"无 HLOD"
		}
		if (Normalized.LoadType != ECellLoadType::Spatial)
		{
			// 常驻 / 非空间 cell 没有"远景代理"的语义：显式清掉，而不是留一个永远不触发的配置。
			Normalized.HlodLayerIndex = -1;
			Normalized.ProxyCellKey   = Normalized.Key;
		}
		else
		{
			const FCellKey ProxyKey = ComputeProxyKeyOf(Normalized.Key, Normalized.HlodLayerIndex);
			// `FCellKey{}`（全零）是**未指定**哨兵：调用方通常只填 `HlodLayerIndex`，让服务推导。
			// 只有明确填了别的 key 才做一致性校验 —— 一个矛盾的 key 被拒绝，而不是被静默覆盖。
			const bool bCallerSpecifiedKey = !(Normalized.ProxyCellKey == FCellKey{});
			if (bCallerSpecifiedKey && Normalized.ProxyCellKey != Normalized.Key
				&& Normalized.ProxyCellKey != ProxyKey)
			{
				return false;
			}
			Normalized.ProxyCellKey = ProxyKey;
		}
	}
	else
	{
		// 无 HLOD：自代理哨兵（`ProxyCellKey == Key`），消费者不需要判空。
		Normalized.ProxyCellKey = Normalized.Key;
	}

	if (!Machine.Register(Normalized))
	{
		return false;
	}
	(void)Hash.Insert(Normalized.Key, Normalized.Bounds);
	if (Normalized.ProxyCellKey != Normalized.Key)
	{
		BuildHlodProxyChain(Normalized);
	}
	return true;
}

bool CWorldPartitionService::UnregisterCell(const FCellKey& Key)
{
	const FCellDescriptor* Desc = Machine.Find(Key);
	if (Desc == nullptr)
	{
		return false;
	}
	const FCellKey ProxyKey = Desc->ProxyCellKey;
	if (Machine.GetState(Key) != ECellStateType::Unloaded)
	{
		UnloadCell(Key);
	}
	(void)Hash.Remove(Key);
	if (!Machine.Unregister(Key))
	{
		return false;
	}
	if (ProxyKey != Key)
	{
		PruneOrphanProxies(ProxyKey);
	}
	return true;
}

void CWorldPartitionService::ClearCells()
{
	// 先按 `FCellKey` 全序卸载（`std::map` 的顺序天然确定），再清空。
	std::vector<FCellKey> Keys;
	Keys.reserve(Machine.GetCellCount());
	for (const auto& Pair : Machine.GetCells())
	{
		Keys.push_back(Pair.first);
	}
	for (const FCellKey& Key : Keys)
	{
		UnloadCell(Key);
	}
	Machine.Clear();
	Hash.Reset();
}

std::uint32_t CWorldPartitionService::GetCellCount() const noexcept
{
	return static_cast<std::uint32_t>(Machine.GetCellCount());
}

const FCellDescriptor* CWorldPartitionService::FindCell(const FCellKey& Key) const noexcept
{
	return Machine.Find(Key);
}

bool CWorldPartitionService::RegisterDataLayer(const FDataLayerDesc& Desc)
{
	return Layers.Register(Desc);
}

bool CWorldPartitionService::SetDataLayerState(std::string_view LayerName,
	EDataLayerStateType StateType)
{
	return Layers.SetState(LayerName, StateType);
}

EDataLayerStateType CWorldPartitionService::GetEffectiveDataLayerState(
	std::string_view LayerName) const
{
	return Layers.GetEffectiveState(LayerName);
}

std::uint32_t CWorldPartitionService::GetDataLayerEpoch() const noexcept
{
	return Layers.GetEpoch();
}

void CWorldPartitionService::SetStreamingSources(std::span<const FStreamingSourceDesc> InSources)
{
	Sources.assign(InSources.begin(), InSources.end());
}

void CWorldPartitionService::SetActivationSink(ICellActivationSink* InSink)
{
	Sink = InSink;
}

bool CWorldPartitionService::IsTransitionAllowed(ECellStateType From, ECellStateType To) noexcept
{
	// 五态迁移表：每一条合法边都在 `UpdateStreaming` / `NotifyCellLoaded` 里被用到。
	switch (From)
	{
	case ECellStateType::Unloaded:
		return To == ECellStateType::Loading;
	case ECellStateType::Loading:
		return To == ECellStateType::Loaded || To == ECellStateType::Unloading
			|| To == ECellStateType::Unloaded;
	case ECellStateType::Loaded:
		return To == ECellStateType::Activated || To == ECellStateType::Unloading
			|| To == ECellStateType::Unloaded;
	case ECellStateType::Activated:
		return To == ECellStateType::Loaded || To == ECellStateType::Unloading
			|| To == ECellStateType::Unloaded;
	case ECellStateType::Unloading:
		return To == ECellStateType::Unloaded || To == ECellStateType::Loading;
	}
	return false;
}

void CWorldPartitionService::UnloadCell(const FCellKey& Key)
{
	const ECellStateType StateType = Machine.GetState(Key);
	if (StateType == ECellStateType::Unloaded || StateType == ECellStateType::Unloading)
	{
		return;
	}
	// 可见的 cell 必须先取消可见性再销毁：第 4 层的 `OnCellUnloadRequested` 只负责销毁。
	if (StateType == ECellStateType::Activated && Sink != nullptr)
	{
		Sink->OnCellDeactivateRequested(Key);
	}
	(void)Machine.SetState(Key, ECellStateType::Unloading);
	if (Sink != nullptr)
	{
		Sink->OnCellUnloadRequested(Key);
	}
	(void)Machine.SetState(Key, ECellStateType::Unloaded);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2C / W2C.2 — HLOD 分层（关闭 M65）
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldPartitionService::RegisterHlodLayer(const FHlodLayerDesc& Desc)
{
	if (Desc.Name.empty() || !std::isfinite(Desc.CellSize) || !(Desc.CellSize > 0.0)
		|| !std::isfinite(Desc.LoadingRange) || !(Desc.LoadingRange > 0.0))
	{
		return false;
	}
	for (const FHlodLayerDesc& Existing : HlodLayers)
	{
		if (Existing.Name == Desc.Name)
		{
			return false;
		}
	}
	if (!Desc.ParentLayerName.empty())
	{
		const std::int32_t ParentIndex = FindHlodLayer(Desc.ParentLayerName);
		if (ParentIndex < 0)
		{
			return false; // 父层必须先注册（层链是注册顺序上的 DAG，天然无环）
		}
		// 防御性成环检查：沿父链走一圈，绝不允许把 `Desc.Name` 变成自己的祖先。
		std::int32_t Cursor = ParentIndex;
		std::int32_t Guard  = 0;
		while (Cursor >= 0 && Guard < KMaxHlodChainLength)
		{
			if (HlodLayers[static_cast<std::size_t>(Cursor)].Name == Desc.Name)
			{
				return false;
			}
			Cursor = FindHlodLayer(HlodLayers[static_cast<std::size_t>(Cursor)].ParentLayerName);
			++Guard;
		}
	}
	HlodLayers.push_back(Desc);
	return true;
}

std::span<const FHlodLayerDesc> CWorldPartitionService::GetHlodLayers() const noexcept
{
	return std::span<const FHlodLayerDesc>(HlodLayers.data(), HlodLayers.size());
}

std::int32_t CWorldPartitionService::FindHlodLayer(std::string_view LayerName) const
{
	if (LayerName.empty())
	{
		return -1;
	}
	for (std::size_t Index = 0; Index < HlodLayers.size(); ++Index)
	{
		if (HlodLayers[Index].Name == LayerName)
		{
			return static_cast<std::int32_t>(Index);
		}
	}
	return -1;
}

FCellKey CWorldPartitionService::ComputeProxyKeyOf(const FCellKey& SourceKey,
	std::int32_t HlodLayerIndex) const
{
	if (HlodLayerIndex < 0 || static_cast<std::size_t>(HlodLayerIndex) >= HlodLayers.size())
	{
		return SourceKey;
	}
	if (SourceKey.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
	{
		return SourceKey;
	}
	const FHlodLayerDesc& Layer = HlodLayers[static_cast<std::size_t>(HlodLayerIndex)];
	const FGridDesc&      Grid  = Grids[SourceKey.GridIndex];
	if (!(Layer.CellSize > 0.0) || !(Grid.CellSize > 0.0))
	{
		return SourceKey;
	}
	if (SourceKey.Level < 0 || SourceKey.Level >= Grid.LevelCount)
	{
		return SourceKey;
	}

	// 目标层 = 使 `grid.CellSize * 2^Level >= layer.CellSize` 的最小 Level（不超过网格自己的最粗层）。
	std::int32_t Level = SourceKey.Level;
	while (Level + 1 < Grid.LevelCount && GridCellSizeAtLevel(Grid, Level) < Layer.CellSize)
	{
		++Level;
	}
	const double TargetSize = GridCellSizeAtLevel(Grid, Level);
	const double SourceSize = GridCellSizeAtLevel(Grid, SourceKey.Level);
	if (!(TargetSize > 0.0) || !(SourceSize > 0.0))
	{
		return SourceKey;
	}

	// 源格的最小角（幂等：同一个源格永远量化到同一个代理格，与调用顺序无关）。
	const double MinX = Grid.OriginX + static_cast<double>(SourceKey.CoordX) * SourceSize;
	const double MinY = Grid.OriginY + static_cast<double>(SourceKey.CoordY) * SourceSize;
	const FCellCoord2 Coord = QuantizeToLevel(Grid, Level, MinX, MinY);

	FCellKey ProxyKey;
	ProxyKey.GridIndex = SourceKey.GridIndex;
	ProxyKey.Level     = Level;
	ProxyKey.CoordX    = Coord.X;
	ProxyKey.CoordY    = Coord.Y;
	if (ProxyKey == SourceKey)
	{
		return SourceKey; // 该层不比源格更粗：没有代理这一档
	}
	return ProxyKey;
}

FCellKey CWorldPartitionService::ComputeHlodProxyCellKey(const FCellKey& SourceKey,
	std::int32_t HlodLayerIndex) const
{
	return ComputeProxyKeyOf(SourceKey, HlodLayerIndex);
}

bool CWorldPartitionService::EnsureHlodProxyCell(const FCellKey& ProxyKey, std::int32_t LayerIndex,
	const FCellKey& CoarserKey, std::uint64_t DataLayerMask)
{
	if (Machine.Contains(ProxyKey))
	{
		// 共享代理（一个 1024 m 的粗格代表多条 256 m 源格）：把新源格的层掩码并进来。
		// 并集是**保守**方向：任一成员层被关掉，代理就不可见，绝不会泄漏本应隐藏的内容。
		(void)Machine.MergeDataLayerMask(ProxyKey, DataLayerMask);
		return true;
	}
	if (ProxyKey.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
	{
		return false;
	}
	const FGridDesc& Grid = Grids[ProxyKey.GridIndex];
	if (ProxyKey.Level < 0 || ProxyKey.Level >= Grid.LevelCount)
	{
		return false;
	}

	const FBox3d Bounds = CellBoundsOf(Grid, ProxyKey.Level, ProxyKey.CoordX, ProxyKey.CoordY);
	FCellDescriptor Desc;
	Desc.Key            = ProxyKey;
	Desc.Bounds         = Bounds;
	Desc.DataLayerMask  = DataLayerMask;
	Desc.InstanceCount  = 0;
	Desc.ActionCount    = 0;
	Desc.Priority       = 0;
	Desc.LoadType       = ECellLoadType::Spatial;
	Desc.HlodLayerIndex = LayerIndex;
	Desc.ProxyCellKey   = CoarserKey;
	Desc.bHlodProxy     = true;

	if (!Machine.Register(Desc))
	{
		return false;
	}
	(void)Hash.Insert(ProxyKey, Bounds);
	return true;
}

void CWorldPartitionService::BuildHlodProxyChain(const FCellDescriptor& SourceDesc)
{
	/// @brief 代理链上的一档。
	struct FLink
	{
		FCellKey     Key{};
		FCellKey     CoarserKey{};
		std::int32_t LayerIndex = -1;
	};

	std::vector<FLink> Chain;
	FCellKey           Coarser    = SourceDesc.ProxyCellKey;
	std::int32_t       LayerIndex = SourceDesc.HlodLayerIndex;
	std::int32_t       Guard      = 0;

	while (Coarser != SourceDesc.Key && Guard < KMaxHlodChainLength)
	{
		// 本档的更粗一档由 `ParentLayerName` 决定（UE 的 HLOD1 → HLOD2）。
		std::int32_t ParentIndex = -1;
		if (LayerIndex >= 0 && static_cast<std::size_t>(LayerIndex) < HlodLayers.size())
		{
			ParentIndex =
				FindHlodLayer(HlodLayers[static_cast<std::size_t>(LayerIndex)].ParentLayerName);
		}
		FCellKey CoarserOfCoarser = Coarser;
		if (ParentIndex >= 0)
		{
			CoarserOfCoarser = ComputeProxyKeyOf(Coarser, ParentIndex);
		}

		Chain.push_back(FLink{ Coarser, CoarserOfCoarser, LayerIndex });
		if (CoarserOfCoarser == Coarser)
		{
			break; // 顶层：本档就是链尾
		}
		Coarser    = CoarserOfCoarser;
		LayerIndex = ParentIndex;
		++Guard;
	}

	// 从最外层向内注册：每一档的"更粗一档"先于它自己存在，`ProxiedCells` 索引因此始终自洽。
	for (auto It = Chain.rbegin(); It != Chain.rend(); ++It)
	{
		(void)EnsureHlodProxyCell(It->Key, It->LayerIndex, It->CoarserKey, SourceDesc.DataLayerMask);
	}
}

void CWorldPartitionService::PruneOrphanProxies(const FCellKey& ProxyKey)
{
	FCellKey Cursor = ProxyKey;
	std::int32_t Guard = 0;
	while (Guard < KMaxHlodChainLength)
	{
		const FCellDescriptor* Desc = Machine.Find(Cursor);
		if (Desc == nullptr || !Desc->bHlodProxy)
		{
			return;
		}
		const std::vector<FCellKey>* Children = Machine.FindProxiedCells(Cursor);
		if (Children != nullptr && !Children->empty())
		{
			return; // 还有别的源格靠这一档，保留
		}
		const FCellKey Coarser = Desc->ProxyCellKey;
		if (Machine.GetState(Cursor) != ECellStateType::Unloaded)
		{
			UnloadCell(Cursor);
		}
		(void)Hash.Remove(Cursor);
		if (!Machine.Unregister(Cursor))
		{
			return;
		}
		if (Coarser == Cursor)
		{
			return;
		}
		Cursor = Coarser;
		++Guard;
	}
}

std::uint32_t CWorldPartitionService::GetHlodProxyCellCount() const noexcept
{
	return static_cast<std::uint32_t>(Machine.GetHlodProxyCount());
}

bool CWorldPartitionService::IsHlodProxyCell(const FCellKey& Key) const
{
	return Machine.IsHlodProxy(Key);
}

bool CWorldPartitionService::IsHlodProxyActive(const FCellKey& Key) const
{
	return Machine.IsHlodProxy(Key) && Machine.GetState(Key) == ECellStateType::Activated;
}

bool CWorldPartitionService::IsAnyDescendantActive(const FCellKey& ProxyKey) const
{
	return Machine.HasVisibleDescendant(ProxyKey);
}

bool CWorldPartitionService::ChainContains(const FCellKey& Candidate,
	const FCellKey& Ancestor) const
{
	FCellKey Cursor = Candidate;
	std::int32_t Guard = 0;
	while (Guard < KMaxHlodChainLength)
	{
		if (Cursor == Ancestor)
		{
			return true;
		}
		const FCellDescriptor* Desc = Machine.Find(Cursor);
		if (Desc == nullptr || Desc->ProxyCellKey == Cursor)
		{
			return false;
		}
		Cursor = Desc->ProxyCellKey;
		++Guard;
	}
	return false;
}

bool CWorldPartitionService::RollbackLowerVisible(const FCellKey& ProxyKey,
	const std::vector<FCellKey>& DeactivatedThisFrame)
{
	if (Sink == nullptr)
	{
		return false;
	}
	// 本帧被取消的、且确实位于本条链上更低一档的 cell：把它重新装回去（顺序即决策顺序，确定）。
	for (const FCellKey& Candidate : DeactivatedThisFrame)
	{
		if (Candidate == ProxyKey || !ChainContains(Candidate, ProxyKey))
		{
			continue;
		}
		const FCellDescriptor* Desc = Machine.Find(Candidate);
		if (Desc == nullptr || Machine.GetState(Candidate) != ECellStateType::Loaded)
		{
			continue;
		}
		if (!Sink->OnCellActivateRequested(Candidate, *Desc))
		{
			continue;
		}
		(void)Machine.SetState(Candidate, ECellStateType::Activated);
		++HlodFailoverCount;
		return true;
	}
	return false;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 流送
// ════════════════════════════════════════════════════════════════════════════════════════════════════

std::size_t CWorldPartitionService::UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
	std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame)
{
	++UpdateCount;

	// 没有落地缝就没有"执行"，但决策本身仍然是确定的：这里直接返回 0，状态不变。
	if (Sink == nullptr)
	{
		LastLoadCount           = 0;
		LastActivateCount       = 0;
		LastDeactivateCount     = 0;
		LastUnloadCount         = 0;
		LastHysteresisCount     = 0;
		LastPendingCount        = 0;
		LastHlodActivateCount   = 0;
		LastHlodDeactivateCount = 0;
		return 0;
	}

	FStreamingPlan Plan;
	Machine.Plan(Grids, std::span<const FStreamingSourceDesc>(Sources.data(), Sources.size()),
		Layers, std::span<const FHlodLayerDesc>(HlodLayers.data(), HlodLayers.size()),
		MaxLoadsPerFrame, MaxActivationsPerFrame, MaxUnloadsPerFrame,
		KWorldPartitionUnloadHysteresisRatio, Plan);

	std::size_t Applied = 0;

	// ── 相位 1：卸载（最远优先）。可见的 cell 由 `UnloadCell` 先隐藏再销毁。────────────────────
	for (const FCellKey& Key : Plan.ToUnload)
	{
		const ECellStateType Before = Machine.GetState(Key);
		UnloadCell(Key);
		if (Before != Machine.GetState(Key))
		{
			++Applied;
		}
	}
	LastUnloadCount = static_cast<std::uint32_t>(Plan.ToUnload.size());

	/// @brief 本帧真的被取消可见的 cell（按应用顺序）。回滚用它把被替换的那一档重新装回去。
	std::vector<FCellKey> DeactivatedThisFrame;
	/// @brief 其中由**相位 2**（代理下台）产生的那些；相位 4.5 的补偿只看这一份。
	std::vector<FCellKey> DeactivatedHlodThisFrame;

	// ── 相位 2：HLOD 代理下台（必须早于任何真身激活）─────────────────────────────────────────
	std::uint32_t HlodDeactivated = 0;
	for (const FCellKey& Key : Plan.ToDeactivateHlod)
	{
		if (Machine.GetState(Key) != ECellStateType::Activated)
		{
			continue; // 同一帧已被卸载 / 从没上台
		}
		Sink->OnCellDeactivateRequested(Key);
		(void)Machine.SetState(Key, ECellStateType::Loaded);
		++HlodDeactivated;
		++Applied;
		++HlodFailoverCount;
		DeactivatedThisFrame.push_back(Key);
		DeactivatedHlodThisFrame.push_back(Key);
	}
	LastHlodDeactivateCount = HlodDeactivated;

	// ── 相位 3：真身取消可见性 ────────────────────────────────────────────────────────────────
	std::uint32_t Deactivated = 0;
	for (const FCellKey& Key : Plan.ToDeactivate)
	{
		if (Machine.GetState(Key) != ECellStateType::Activated)
		{
			continue; // 同一帧已经被卸载掉的 cell（卸载先执行）不再重复回调
		}
		Sink->OnCellDeactivateRequested(Key);
		(void)Machine.SetState(Key, ECellStateType::Loaded);
		++Deactivated;
		++Applied;
		DeactivatedThisFrame.push_back(Key);
	}
	LastDeactivateCount = Deactivated;

	// ── 相位 4：真身激活（只能从 `Loaded` 出发）──────────────────────────────────────────────
	std::uint32_t Activated = 0;
	std::vector<FCellKey> ActivatedThisFrame;
	for (const FCellKey& Key : Plan.ToActivate)
	{
		if (Machine.GetState(Key) != ECellStateType::Loaded)
		{
			continue;
		}
		const FCellDescriptor* Desc = Machine.Find(Key);
		if (Desc == nullptr)
		{
			continue;
		}
		if (!Sink->OnCellActivateRequested(Key, *Desc))
		{
			continue; // 本帧额度耗尽：留在 Loaded，下一帧再试（补偿见相位 4.5）
		}
		(void)Machine.SetState(Key, ECellStateType::Activated);
		ActivatedThisFrame.push_back(Key);
		++Activated;
		++Applied;
	}
	LastActivateCount = Activated;

	// ── 相位 4.5：代理补偿 ────────────────────────────────────────────────────────────────────
	//
	/// @note 这个计数器在相位 4.5 就要开始累加（回滚上台也是一次真实的代理激活）。
	std::uint32_t HlodActivated = 0;
	//
	// 相位 2 为了让真身上台已经把代理按下去了；如果这一帧**没有任何**真身/更细一档真的上台
	// （落地缝把激活拒了、或预算没放行），就必须把那一档代理在同一帧装回去，否则这一帧既没有真身
	// 也没有代理 —— 那正是"远景空白"。判定是"后置"的，因此绝不会出现"代理 + 真身同时在台上"。
	for (const FCellKey& ProxyKey : DeactivatedHlodThisFrame)
	{
		if (Machine.GetState(ProxyKey) != ECellStateType::Loaded)
		{
			continue;
		}
		if (IsAnyDescendantActive(ProxyKey))
		{
			continue; // 链上已有更低一档在台上：代理保持下台（零重影）
		}
		bool bCoveredByThisFrame = false;
		for (const FCellKey& Fresh : ActivatedThisFrame)
		{
			if (ChainContains(Fresh, ProxyKey))
			{
				bCoveredByThisFrame = true;
				break;
			}
		}
		if (bCoveredByThisFrame)
		{
			continue;
		}
		const FCellDescriptor* Desc = Machine.Find(ProxyKey);
		if (Desc == nullptr || !Sink->OnCellActivateRequested(ProxyKey, *Desc))
		{
			continue;
		}
		(void)Machine.SetState(ProxyKey, ECellStateType::Activated);
		++HlodActivated; // 回滚上台同样是一档"本帧激活的代理"（诊断口径必须诚实）
		++HlodFailoverCount;
		++HlodRollbackCount;
		++Applied;
	}

	// ── 相位 5：HLOD 代理上台（必须晚于真身取消；失败则把链上更低一档回滚）──────────────────
	for (const FCellKey& Key : Plan.ToActivateHlod)
	{
		if (Machine.GetState(Key) != ECellStateType::Loaded)
		{
			continue;
		}
		if (IsAnyDescendantActive(Key))
		{
			continue; // 双保险：互斥链上更低一档还可见，本档绝不上台（零重影）
		}
		const FCellDescriptor* Desc = Machine.Find(Key);
		if (Desc == nullptr)
		{
			continue;
		}
		if (!Sink->OnCellActivateRequested(Key, *Desc))
		{
			if (RollbackLowerVisible(Key, DeactivatedThisFrame))
			{
				++HlodRollbackCount;
			}
			continue;
		}
		(void)Machine.SetState(Key, ECellStateType::Activated);
		++HlodActivated;
		++Applied;
		++HlodFailoverCount;
	}
	LastHlodActivateCount = HlodActivated;

	// ── 相位 6：加载（最后执行：本帧刚加载的 cell 不可能同帧可见）──────────────────────────
	std::uint32_t Loaded = 0;
	for (const FCellKey& Key : Plan.ToLoad)
	{
		const ECellStateType Before = Machine.GetState(Key);
		if (Before != ECellStateType::Unloaded && Before != ECellStateType::Unloading)
		{
			continue;
		}
		if (!IsTransitionAllowed(Before, ECellStateType::Loading))
		{
			continue;
		}
		const FCellDescriptor* Desc = Machine.Find(Key);
		if (Desc == nullptr)
		{
			continue;
		}
		(void)Machine.SetState(Key, ECellStateType::Loading);
		if (!Sink->OnCellLoadRequested(Key, *Desc))
		{
			(void)Machine.SetState(Key, ECellStateType::Unloaded);
			continue;
		}
		++Loaded;
		++Applied;
	}
	LastLoadCount = Loaded;

	LastHysteresisCount = Plan.HysteresisRetainedCount;
	LastPendingCount    = Plan.PendingCount;
	return Applied;
}

bool CWorldPartitionService::NotifyCellLoaded(const FCellKey& Key)
{
	return Machine.NotifyLoaded(Key);
}

ECellStateType CWorldPartitionService::GetCellState(const FCellKey& Key) const
{
	return Machine.GetState(Key);
}

void CWorldPartitionService::QueryIntersectingCells(const FBox3d& Region,
	std::vector<FCellKey>& OutCells) const
{
	OutCells.clear();
	Hash.Query(Region, Grids, OutCells);
}

void CWorldPartitionService::QueryCellsAt(const FVec3d& Position,
	std::vector<FCellKey>& OutCells) const
{
	OutCells.clear();
	Hash.QueryCoordsAt(Position, Grids, OutCells);
}

void CWorldPartitionService::UpdateWorldOrigin(const FVec3d& FocusWorldPos)
{
	const FWorldOriginState Before = Origin.GetState();
	if (!Origin.Update(FocusWorldPos))
	{
		return;
	}
	const FWorldOriginState After = Origin.GetState();

	// 事件是**纯值**：Physics / Navigation / AI / Audio 各持一个游标就能同时收到，零 Delegate。
	FWorldOriginRebaseEvent Event;
	Event.OldOrigin   = Before.Origin;
	Event.NewOrigin   = After.Origin;
	Event.Delta       = After.Origin - Before.Origin;
	Event.Focus       = FocusWorldPos;
	Event.RebaseCount = After.RebaseCount;
	RebaseEvents.Push(Event);
}

FWorldOriginState CWorldPartitionService::GetWorldOriginState() const
{
	return Origin.GetState();
}

FVec3 CWorldPartitionService::ToRelative(const FVec3d& Absolute) const
{
	return Origin.GetState().ToRelativeFloat(Absolute);
}

FVec3d CWorldPartitionService::ToAbsolute(const FVec3& Relative) const
{
	return Origin.GetState().ToAbsoluteDouble(Relative);
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2C / W2C.2 — LevelInstance 集群（关闭 M66）
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldPartitionService::RegisterLevelInstance(const FLevelInstanceDesc& Desc)
{
	if (!Desc.InstanceGuid.IsValid() || Desc.Clusters.empty())
	{
		return false;
	}
	if (LevelInstances.find(Desc.InstanceGuid) != LevelInstances.end())
	{
		return false; // 身份唯一：内容变更必须走 Revision，绝不静默覆盖
	}
	if (Grids.empty())
	{
		return false;
	}
	for (const FPackedInstanceCluster& Cluster : Desc.Clusters)
	{
		if (!Cluster.IsValid() || !Cluster.MeshKey.IsValid())
		{
			return false; // 空集群 / 无网格身份：拒绝而不是留一条画不出来的记录
		}
	}

	std::uint32_t GridIndex = 0;
	bool          bFoundGrid = Desc.GridName.empty();
	for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(Grids.size()); ++Index)
	{
		if (Grids[Index].Name == Desc.GridName)
		{
			GridIndex   = Index;
			bFoundGrid  = true;
			break;
		}
	}
	if (!bFoundGrid)
	{
		return false; // 未声明的网格：宁可拒绝，也不要把它扔进 0 号网格
	}

	const FGridDesc& Grid = Grids[GridIndex];
	if (Grid.LevelCount < 1 || !(Grid.CellSize > 0.0))
	{
		return false;
	}
	const FCellCoord2 Coord =
		QuantizeToLevel(Grid, 0, Desc.Translation.X, Desc.Translation.Y);

	FCellKey CellKey;
	CellKey.GridIndex = GridIndex;
	CellKey.Level     = 0;
	CellKey.CoordX    = Coord.X;
	CellKey.CoordY    = Coord.Y;

	// 自动落格：LevelInstance 的集群必须挂在一个真实存在的 cell 上，流送才会驱动它。
	if (!Machine.Contains(CellKey))
	{
		FCellDescriptor CellDesc;
		CellDesc.Key           = CellKey;
		CellDesc.Bounds        = CellBoundsOf(Grid, 0, CellKey.CoordX, CellKey.CoordY);
		CellDesc.DataLayerMask = Desc.DataLayerMask;
		CellDesc.LoadType      = ECellLoadType::Spatial;

		// 这个 cell 同样参与 HLOD：命中同一网格的第一层就是它的远景代理层（与桥接层的解析规则一致）。
		for (std::size_t LayerIndex = 0; LayerIndex < HlodLayers.size(); ++LayerIndex)
		{
			if (HlodLayers[LayerIndex].GridName.empty()
				|| HlodLayers[LayerIndex].GridName == Grid.Name)
			{
				CellDesc.HlodLayerIndex = static_cast<std::int32_t>(LayerIndex);
				break;
			}
		}

		// 复用手写校验路径：HLOD 归一化 / key 一致性 / 哈希插入都在 `RegisterCell` 里。
		if (!RegisterCell(CellDesc))
		{
			if (!Machine.Contains(CellKey))
			{
				return false;
			}
		}
	}

	FLevelInstanceRecord Record;
	Record.Desc    = Desc;
	Record.CellKey = CellKey;
	LevelInstances.emplace(Desc.InstanceGuid, std::move(Record));
	return true;
}

std::uint32_t CWorldPartitionService::GetLevelInstanceCount() const noexcept
{
	return static_cast<std::uint32_t>(LevelInstances.size());
}

std::span<const FPackedInstanceCluster> CWorldPartitionService::GetLevelInstanceClusters(
	const FEntityGuid& InstanceGuid) const
{
	const auto Found = LevelInstances.find(InstanceGuid);
	if (Found == LevelInstances.end())
	{
		return {};
	}
	return std::span<const FPackedInstanceCluster>(Found->second.Desc.Clusters.data(),
		Found->second.Desc.Clusters.size());
}

FLevelInstancePackStats CWorldPartitionService::GetLevelInstanceStats() const noexcept
{
	FLevelInstancePackStats Stats;
	for (const auto& Pair : LevelInstances)
	{
		const FLevelInstancePackStats One = EvaluateLevelInstancePackStats(Pair.second.Desc);
		Stats.SourceInstanceCount += One.SourceInstanceCount;
		Stats.ClusterCount += One.ClusterCount;
		Stats.PackedInstanceCount += One.PackedInstanceCount;
		Stats.DroppedInstanceCount += One.DroppedInstanceCount;
		Stats.DistinctMeshCount += One.DistinctMeshCount;
		Stats.DistinctMaterialCount += One.DistinctMaterialCount;
	}
	Stats.CompressionRatio =
		LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);
	return Stats;
}

FCellKey CWorldPartitionService::GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const
{
	const auto Found = LevelInstances.find(InstanceGuid);
	return (Found != LevelInstances.end()) ? Found->second.CellKey : FCellKey{};
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Wave 2C / W2C.2 — LWC 原点重定事件环（关闭 M67）
// ════════════════════════════════════════════════════════════════════════════════════════════════════

std::size_t CWorldPartitionService::ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
	std::vector<FWorldOriginRebaseEvent>& OutEvents) const
{
	return RebaseEvents.Read(InOutCursor, OutEvents);
}

std::uint64_t CWorldPartitionService::GetOriginRebaseEventSequence() const noexcept
{
	return RebaseEvents.GetLatestSequence();
}

std::uint32_t CWorldPartitionService::GetOriginRebaseEventCount() const noexcept
{
	return RebaseEvents.GetCount();
}

FWorldPartitionStats CWorldPartitionService::GetStats() const
{
	FWorldPartitionStats Stats;
	Stats.GridCount = static_cast<std::uint32_t>(Grids.size());
	Stats.CellCount = static_cast<std::uint32_t>(Machine.GetCellCount());
	Stats.HlodLayerCount      = static_cast<std::uint32_t>(HlodLayers.size());
	Stats.HlodProxyCellCount  = static_cast<std::uint32_t>(Machine.GetHlodProxyCount());
	Stats.HlodFailoverCount   = HlodFailoverCount;
	Stats.HlodRollbackCount   = HlodRollbackCount;
	Stats.LastHlodActivateCount   = LastHlodActivateCount;
	Stats.LastHlodDeactivateCount = LastHlodDeactivateCount;

	for (const auto& Pair : Machine.GetCells())
	{
		const bool bProxy = Pair.second.Desc.bHlodProxy;
		switch (Pair.second.StateType)
		{
		case ECellStateType::Unloaded:
			++Stats.UnloadedCount;
			break;
		case ECellStateType::Loading:
			++Stats.LoadingCount;
			break;
		case ECellStateType::Loaded:
			++Stats.LoadedCount;
			if (bProxy)
			{
				++Stats.HlodProxyLoadedCount;
			}
			break;
		case ECellStateType::Activated:
			++Stats.ActivatedCount;
			if (bProxy)
			{
				++Stats.HlodProxyActivatedCount;
			}
			break;
		case ECellStateType::Unloading:
			++Stats.UnloadingCount;
			break;
		}
	}

	Stats.LastLoadCount           = LastLoadCount;
	Stats.LastActivateCount       = LastActivateCount;
	Stats.LastDeactivateCount     = LastDeactivateCount;
	Stats.LastUnloadCount         = LastUnloadCount;
	Stats.HysteresisRetainedCount = LastHysteresisCount;
	Stats.PendingCount            = LastPendingCount;
	Stats.DataLayerEpoch          = Layers.GetEpoch();
	Stats.UpdateCount             = UpdateCount;

	const FLevelInstancePackStats PackedStats = GetLevelInstanceStats();
	Stats.LevelInstanceCount  = static_cast<std::uint32_t>(LevelInstances.size());
	Stats.PackedClusterCount  = PackedStats.ClusterCount;
	Stats.PackedInstanceCount = PackedStats.SourceInstanceCount;
	Stats.PackedDroppedCount  = PackedStats.DroppedInstanceCount;

	Stats.OriginRebaseEventSequence = RebaseEvents.GetLatestSequence();
	Stats.OriginRebaseEventCount    = RebaseEvents.GetCount();

	const FWorldOriginState OriginState = Origin.GetState();
	Stats.WorldOriginX = OriginState.Origin.X;
	Stats.WorldOriginY = OriginState.Origin.Y;
	Stats.WorldOriginZ = OriginState.Origin.Z;
	Stats.TileSize     = OriginState.TileSize;
	Stats.RebaseCount  = OriginState.RebaseCount;
	return Stats;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// CSpatialLeaseService
// ════════════════════════════════════════════════════════════════════════════════════════════════════

void CSpatialLeaseService::Reset()
{
	Manager.Reset();
}

FLeaseHandle CSpatialLeaseService::AcquireRegionLease(std::string_view ActorId,
	const FBox3d& Region, std::uint32_t TtlMs, std::uint64_t NowMs, FLeaseConflict* OutConflict)
{
	return Manager.AcquireRegion(ActorId, Region, TtlMs, NowMs, OutConflict);
}

FLeaseHandle CSpatialLeaseService::AcquireEntityLease(std::string_view ActorId,
	const FEntityGuid& Entity, const FVec3d& WorldPos, std::uint32_t TtlMs, std::uint64_t NowMs,
	FLeaseConflict* OutConflict)
{
	return Manager.AcquireEntity(ActorId, Entity, WorldPos, TtlMs, NowMs, OutConflict);
}

bool CSpatialLeaseService::RenewLease(FLeaseHandle Handle, std::uint32_t TtlMs, std::uint64_t NowMs)
{
	return Manager.Renew(Handle, TtlMs, NowMs);
}

bool CSpatialLeaseService::ReleaseLease(FLeaseHandle Handle)
{
	return Manager.Release(Handle);
}

std::uint32_t CSpatialLeaseService::TickExpiredLeases(std::uint64_t NowMs)
{
	return Manager.Tick(NowMs);
}

bool CSpatialLeaseService::CheckWritePermission(std::string_view ActorId, const FEntityGuid& Entity,
	const FVec3d& WorldPos, std::uint64_t ExpectedRevision, FLeaseConflict* OutConflict)
{
	return Manager.CheckWrite(ActorId, Entity, WorldPos, ExpectedRevision, OutConflict);
}

std::uint64_t CSpatialLeaseService::CommitRevision(const FEntityGuid& Entity)
{
	return Manager.CommitRevision(Entity);
}

std::uint64_t CSpatialLeaseService::GetEntityRevision(const FEntityGuid& Entity) const noexcept
{
	return Manager.GetRevision(Entity);
}

std::uint32_t CSpatialLeaseService::GetActiveLeaseCount() const noexcept
{
	return Manager.GetActiveLeaseCount();
}

} // namespace Maho::WorldPartitionDetail
