#include "StreamingStateMachine.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief 无限远（无源覆盖的 cell）的距离哨兵。
constexpr double KNoSourceDistance = std::numeric_limits<double>::infinity();

/// @brief 度 / 弧度换算（不引入 `<numbers>` 之外的任何依赖）。
constexpr double KDegreesPerRadian = 57.295779513082320876798154814105;

/// @brief HLOD 层链的最大深度（防御一个被手改成环的层链；正常 HLOD 是 2–3 档）。
constexpr std::int32_t KMaxHlodChainDepth = 32;

/// @brief XY 平面上的平方距离（Z 不是分区维度：一个正上方的源仍然流送它脚下的 cell）。
[[nodiscard]] double DistanceSqToCellXY(const FBox3d& Bounds, const FVec3d& Point) noexcept
{
	const double Dx =
		(Point.X < Bounds.Min.X) ? (Bounds.Min.X - Point.X)
								 : ((Point.X > Bounds.Max.X) ? (Point.X - Bounds.Max.X) : 0.0);
	const double Dy =
		(Point.Y < Bounds.Min.Y) ? (Bounds.Min.Y - Point.Y)
								 : ((Point.Y > Bounds.Max.Y) ? (Point.Y - Bounds.Max.Y) : 0.0);
	return Dx * Dx + Dy * Dy;
}

/// @brief 把角度归一化到 `(-180, 180]`。
[[nodiscard]] double NormalizeDegrees(double Degrees) noexcept
{
	double Wrapped = std::fmod(Degrees, 360.0);
	if (Wrapped > 180.0)
	{
		Wrapped -= 360.0;
	}
	else if (Wrapped <= -180.0)
	{
		Wrapped += 360.0;
	}
	return Wrapped;
}

/// @brief 扇形源是否覆盖一个 cell：格内直接命中；否则按 cell 中心的方位角与 facing 之差判定。
[[nodiscard]] bool SectorCoversCell(const FStreamingSourceDesc& Source, const FBox3d& Bounds,
	double DistanceSq) noexcept
{
	// 源已在格内（或压在格边界上）：扇形朝向无意义，必须覆盖。
	if (!(DistanceSq > 0.0))
	{
		return true;
	}
	if (!(Source.SectorAngleDegrees < 180.0))
	{
		return true;
	}

	const double HalfAngle = std::max(Source.SectorAngleDegrees, 0.0) * 0.5;
	const FVec3d Center    = Bounds.Center();
	const double Dx        = Center.X - Source.Location.X;
	const double Dy        = Center.Y - Source.Location.Y;
	if (!(Dx * Dx + Dy * Dy > 0.0))
	{
		return true;
	}

	const double CellYaw = std::atan2(Dy, Dx) * KDegreesPerRadian;
	const double Delta   = NormalizeDegrees(CellYaw - Source.FacingYawDegrees);
	return std::abs(Delta) <= HalfAngle;
}

/// @brief 一次遍历得到的"最近源"信息（真身 cell 与 HLOD 代理 cell 共用同一套距离语义）。
struct FNearestSourceInfo
{
	double NearestSq        = KNoSourceDistance;
	double NearestInRangeSq = KNoSourceDistance;
	bool   bWantsActivate   = true;

	/// @brief 判定用的对外距离：优先"加载半径内的最近源"，否则退化为任意源的最近距离。
	[[nodiscard]] double OfficalDistance() const noexcept
	{
		if (std::isfinite(NearestInRangeSq))
		{
			return std::sqrt(NearestInRangeSq);
		}
		return std::isfinite(NearestSq) ? std::sqrt(NearestSq) : KNoSourceDistance;
	}

	[[nodiscard]] bool HasAnySource() const noexcept { return std::isfinite(NearestSq); }

	[[nodiscard]] bool IsInRange() const noexcept { return std::isfinite(NearestInRangeSq); }
};

/// @brief 一次遍历同时得到两个量：任意源的最近距离（迟滞带判定）与加载半径内的最近距离。
[[nodiscard]] FNearestSourceInfo QueryNearestSource(const FBox3d& Bounds,
	std::span<const FStreamingSourceDesc> Sources, double DefaultRange) noexcept
{
	FNearestSourceInfo Info;

	for (const FStreamingSourceDesc& Source : Sources)
	{
		const double DistanceSq = DistanceSqToCellXY(Bounds, Source.Location);
		if (!SectorCoversCell(Source, Bounds, DistanceSq))
		{
			continue;
		}

		Info.NearestSq = std::min(Info.NearestSq, DistanceSq);

		// 源半径：`Radius > 0` 覆盖默认值（一个源可以比它所在网格更"近"）。
		const double Range = (Source.Radius > 0.0) ? Source.Radius : DefaultRange;
		if (DistanceSq > Range * Range)
		{
			continue;
		}
		if (DistanceSq < Info.NearestInRangeSq)
		{
			Info.NearestInRangeSq = DistanceSq;
			Info.bWantsActivate   = Source.bActivate;
		}
	}
	return Info;
}

/// @brief 一个 cell 的判定结果。
struct FCellEvaluation
{
	ECellStateType DesiredStateType = ECellStateType::Unloaded;
	double         Distance         = KNoSourceDistance;
	bool           bHasSource       = false;
	bool           bInHysteresis    = false;
};

/// @brief 数据层天花板：空掩码 = 不受层约束。
[[nodiscard]] EDataLayerStateType LayerCapOf(std::uint64_t DataLayerMask,
	const CDataLayerEvaluator& Layers) noexcept
{
	if (DataLayerMask == 0u)
	{
		return EDataLayerStateType::Activated;
	}
	return Layers.GetEffectiveStateForMask(DataLayerMask);
}

/// @brief 计算一个**真身** cell 在给定源集合 / 层约束下的目标状态。
[[nodiscard]] FCellEvaluation EvaluateCell(const FCellRuntime& Runtime, const FGridDesc& Grid,
	std::span<const FStreamingSourceDesc> Sources, const CDataLayerEvaluator& Layers,
	double HysteresisRatio) noexcept
{
	FCellEvaluation Evaluation;

	if (Runtime.Desc.LoadType == ECellLoadType::NonSpatial)
	{
		// 不参与空间求交：保持当前状态（由数据层 / 内容包显式驱动）。
		Evaluation.DesiredStateType = Runtime.StateType;
		return Evaluation;
	}

	const FNearestSourceInfo Info =
		QueryNearestSource(Runtime.Desc.Bounds, Sources, Grid.LoadingRange);

	const bool bHasAnySource = Info.HasAnySource();
	const bool bInRange      = Info.IsInRange();

	Evaluation.bHasSource = bHasAnySource;
	Evaluation.Distance   = Info.OfficalDistance();

	const EDataLayerStateType LayerCap = LayerCapOf(Runtime.Desc.DataLayerMask, Layers);

	if (Runtime.Desc.LoadType == ECellLoadType::AlwaysLoaded)
	{
		Evaluation.DesiredStateType = ECellStateType::Activated;
	}
	else if (LayerCap == EDataLayerStateType::Unloaded)
	{
		// 层没加载：无论距离多近都不可见，并且应当被卸载（层是硬门）。
		Evaluation.DesiredStateType = ECellStateType::Unloaded;
	}
	else if (bInRange)
	{
		Evaluation.DesiredStateType = Info.bWantsActivate ? ECellStateType::Activated
														 : ECellStateType::Loaded;
	}
	else
	{
		// 没有源命中加载半径：落在迟滞带内则保持现状（且不产生卸载动作）。
		const double UnloadRange = UnloadRangeOf(Grid.LoadingRange, HysteresisRatio);
		const bool   bRetained   = bHasAnySource && (Evaluation.Distance <= UnloadRange)
			&& Runtime.StateType != ECellStateType::Unloaded;
		if (bRetained)
		{
			Evaluation.bInHysteresis    = true;
			Evaluation.DesiredStateType = Runtime.StateType;
		}
		else
		{
			Evaluation.DesiredStateType = ECellStateType::Unloaded;
		}
	}

	// 层天花板把 Activated 压到 Loaded（"已加载但不可见"）。
	if (LayerCap == EDataLayerStateType::Loaded
		&& Evaluation.DesiredStateType == ECellStateType::Activated)
	{
		Evaluation.DesiredStateType = ECellStateType::Loaded;
	}
	return Evaluation;
}

/// @brief 一个 HLOD 代理 cell 的"在场性"判定（**不**含可见性：可见性由相位 2 决定）。
struct FHlodEvaluation
{
	ECellStateType ResidencyType = ECellStateType::Unloaded;
	double         Distance      = KNoSourceDistance;
	bool           bInHysteresis = false;
};

/// @brief 代理 cell 的在场性：进入 HLOD 层半径 → 在场（`Loaded`，可见性待相位 2），离开迟滞带 → 离场。
///
/// 距离口径是**代理自己的粗格包围盒**与 `FHlodLayerDesc::LoadingRange`：一个 1024 m 的代理格在
/// 5 km 外仍然命中，而它代表的 256 m 真身格早在 512 m 就已经离场 —— 这正是"远景不空白"的来源。
[[nodiscard]] FHlodEvaluation EvaluateHlodResidency(const FCellRuntime& Runtime,
	std::span<const FStreamingSourceDesc> Sources, const CDataLayerEvaluator& Layers,
	double LayerLoadingRange, double HysteresisRatio) noexcept
{
	FHlodEvaluation Evaluation;

	const FNearestSourceInfo Info =
		QueryNearestSource(Runtime.Desc.Bounds, Sources, LayerLoadingRange);
	Evaluation.Distance = Info.OfficalDistance();

	const EDataLayerStateType LayerCap = LayerCapOf(Runtime.Desc.DataLayerMask, Layers);
	if (LayerCap == EDataLayerStateType::Unloaded)
	{
		Evaluation.ResidencyType = ECellStateType::Unloaded;
		return Evaluation;
	}

	if (Info.IsInRange())
	{
		// 在场（`Loaded`）。是否可见由相位 2 结合"链上更低一档是否可见"决定；层天花板（`Loaded`）
		// 在这里已经不再产生差别 —— 两者都是"在场但可见性待定"。
		Evaluation.ResidencyType = ECellStateType::Loaded;
		return Evaluation;
	}

	const double UnloadRange = UnloadRangeOf(LayerLoadingRange, HysteresisRatio);
	const bool   bRetained   = Info.HasAnySource() && (Evaluation.Distance <= UnloadRange)
		&& Runtime.StateType != ECellStateType::Unloaded;
	if (bRetained)
	{
		Evaluation.bInHysteresis = true;
		// 迟滞带内保持**现状**：已经可见的代理不会因为跨过半径就突然消失（那才是远景空白）。
		Evaluation.ResidencyType =
			(Runtime.StateType == ECellStateType::Unloaded) ? ECellStateType::Unloaded
														   : Runtime.StateType;
		return Evaluation;
	}

	Evaluation.ResidencyType = ECellStateType::Unloaded;
	return Evaluation;
}

} // namespace

void CStreamingStateMachine::Reset()
{
	Cells.clear();
	ProxiedCells.clear();
}

void CStreamingStateMachine::AttachToProxyIndex(const FCellDescriptor& Desc)
{
	if (Desc.ProxyCellKey == Desc.Key)
	{
		return; // 自代理哨兵：本 cell 上没有更粗的一档
	}
	std::vector<FCellKey>& Siblings = ProxiedCells[Desc.ProxyCellKey];
	if (std::find(Siblings.begin(), Siblings.end(), Desc.Key) != Siblings.end())
	{
		return;
	}
	Siblings.push_back(Desc.Key);
	// 全序：相位 2 的"链上更低一档是否可见"遍历必须与注册顺序无关。
	std::sort(Siblings.begin(), Siblings.end());
}

void CStreamingStateMachine::DetachFromProxyIndex(const FCellDescriptor& Desc)
{
	if (Desc.ProxyCellKey == Desc.Key)
	{
		return;
	}
	const auto Found = ProxiedCells.find(Desc.ProxyCellKey);
	if (Found == ProxiedCells.end())
	{
		return;
	}
	std::vector<FCellKey>& Siblings = Found->second;
	Siblings.erase(std::remove(Siblings.begin(), Siblings.end(), Desc.Key), Siblings.end());
	if (Siblings.empty())
	{
		ProxiedCells.erase(Found);
	}
}

bool CStreamingStateMachine::Register(const FCellDescriptor& Desc)
{
	const auto Result = Cells.emplace(Desc.Key, FCellRuntime{ Desc, ECellStateType::Unloaded, 0.0, false });
	if (!Result.second)
	{
		return false;
	}
	AttachToProxyIndex(Desc);
	return true;
}

bool CStreamingStateMachine::Unregister(const FCellKey& Key)
{
	const auto Found = Cells.find(Key);
	if (Found == Cells.end())
	{
		return false;
	}
	DetachFromProxyIndex(Found->second.Desc);
	Cells.erase(Found);
	return true;
}

bool CStreamingStateMachine::Contains(const FCellKey& Key) const
{
	return Cells.find(Key) != Cells.end();
}

const FCellDescriptor* CStreamingStateMachine::Find(const FCellKey& Key) const
{
	const auto Found = Cells.find(Key);
	return (Found != Cells.end()) ? &Found->second.Desc : nullptr;
}

ECellStateType CStreamingStateMachine::GetState(const FCellKey& Key) const
{
	const auto Found = Cells.find(Key);
	return (Found != Cells.end()) ? Found->second.StateType : ECellStateType::Unloaded;
}

bool CStreamingStateMachine::SetState(const FCellKey& Key, ECellStateType StateType)
{
	const auto Found = Cells.find(Key);
	if (Found == Cells.end())
	{
		return false;
	}
	Found->second.StateType = StateType;
	return true;
}

bool CStreamingStateMachine::NotifyLoaded(const FCellKey& Key)
{
	const auto Found = Cells.find(Key);
	if (Found == Cells.end() || Found->second.StateType != ECellStateType::Loading)
	{
		return false;
	}
	Found->second.StateType = ECellStateType::Loaded;
	return true;
}

std::size_t CStreamingStateMachine::GetCellCount() const noexcept
{
	return Cells.size();
}

const std::map<FCellKey, FCellRuntime>& CStreamingStateMachine::GetCells() const noexcept
{
	return Cells;
}

bool CStreamingStateMachine::IsHlodProxy(const FCellKey& Key) const
{
	const auto Found = Cells.find(Key);
	return (Found != Cells.end()) && Found->second.Desc.bHlodProxy;
}

std::size_t CStreamingStateMachine::GetHlodProxyCount() const noexcept
{
	std::size_t Count = 0;
	for (const auto& Pair : Cells)
	{
		if (Pair.second.Desc.bHlodProxy)
		{
			++Count;
		}
	}
	return Count;
}

const std::vector<FCellKey>* CStreamingStateMachine::FindProxiedCells(const FCellKey& ProxyKey) const
{
	const auto Found = ProxiedCells.find(ProxyKey);
	return (Found != ProxiedCells.end()) ? &Found->second : nullptr;
}

bool CStreamingStateMachine::MergeDataLayerMask(const FCellKey& Key, std::uint64_t Mask)
{
	const auto Found = Cells.find(Key);
	if (Found == Cells.end())
	{
		return false;
	}
	Found->second.Desc.DataLayerMask |= Mask;
	return true;
}

bool CStreamingStateMachine::HasVisibleDescendant(const FCellKey& ProxyKey) const
{
	// 显式栈 + 访问集：链深在真实世界里是 2–3 档，但一个被手改坏的文档不该把这里变成死循环。
	std::vector<FCellKey> Pending{ ProxyKey };
	std::map<FCellKey, bool> Visited;
	while (!Pending.empty())
	{
		const FCellKey Current = Pending.back();
		Pending.pop_back();
		if (!Visited.emplace(Current, true).second)
		{
			continue;
		}
		const std::vector<FCellKey>* Children = FindProxiedCells(Current);
		if (Children == nullptr)
		{
			continue;
		}
		for (const FCellKey& Child : *Children)
		{
			const auto Found = Cells.find(Child);
			if (Found == Cells.end())
			{
				continue;
			}
			if (Found->second.StateType == ECellStateType::Activated)
			{
				return true;
			}
			Pending.push_back(Child);
		}
	}
	return false;
}

void CStreamingStateMachine::Clear()
{
	Cells.clear();
	ProxiedCells.clear();
}

void CStreamingStateMachine::Plan(const std::vector<FGridDesc>& Grids,
	std::span<const FStreamingSourceDesc> Sources, const CDataLayerEvaluator& Layers,
	std::span<const FHlodLayerDesc> HlodLayers, std::uint32_t MaxLoads,
	std::uint32_t MaxActivations, std::uint32_t MaxUnloads, double HysteresisRatio,
	FStreamingPlan& Out) const
{
	Out.Clear();

	std::vector<FActionCandidate> Loads;
	std::vector<FActionCandidate> Activations;
	std::vector<FActionCandidate> Deactivations;
	std::vector<FActionCandidate> Unloads;
	std::vector<FActionCandidate> HlodActivations;
	std::vector<FActionCandidate> HlodDeactivations;

	/// @brief 本帧结束后的状态（相位 1 定真身，相位 2 定代理可见性）。
	std::map<FCellKey, ECellStateType> Predicted;
	/// @brief 代理的在场目标（相位 1 计算，相位 2 只用不改）。
	std::map<FCellKey, ECellStateType> Residency;

	// ── 相位 1a：真身 cell（与 Wave A 逐字节一致）──────────────────────────────────────────────
	for (const auto& Pair : Cells)
	{
		const FCellRuntime& Runtime = Pair.second;
		Predicted.emplace(Pair.first, Runtime.StateType);

		if (Runtime.Desc.bHlodProxy)
		{
			continue;
		}
		if (Runtime.Desc.Key.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
		{
			continue; // 网格被移除后的孤儿记录：由 RegisterGrid / Reset 管理，这里只跳过
		}

		const FGridDesc& Grid       = Grids[Runtime.Desc.Key.GridIndex];
		const FCellEvaluation Result = EvaluateCell(Runtime, Grid, Sources, Layers, HysteresisRatio);

		if (Result.bInHysteresis)
		{
			++Out.HysteresisRetainedCount;
		}

		const FActionCandidate Candidate{ Runtime.Desc.Key, Result.Distance,
			Grid.Priority, Runtime.Desc.Priority };

		switch (Runtime.StateType)
		{
		case ECellStateType::Unloaded:
			if (Result.DesiredStateType != ECellStateType::Unloaded)
			{
				Loads.push_back(Candidate);
			}
			break;

		case ECellStateType::Loading:
			// 还在等 `NotifyCellLoaded`：只可能在"源已经离开"时被取消。
			if (Result.DesiredStateType == ECellStateType::Unloaded)
			{
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Loaded:
			if (Result.DesiredStateType == ECellStateType::Activated)
			{
				Activations.push_back(Candidate);
			}
			else if (Result.DesiredStateType == ECellStateType::Unloaded)
			{
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Activated:
			if (Result.DesiredStateType == ECellStateType::Loaded)
			{
				Deactivations.push_back(Candidate);
			}
			else if (Result.DesiredStateType == ECellStateType::Unloaded)
			{
				// 卸载前必须先取消可见性：同一帧内先 Deactivate 再 Unload，顺序由服务保证。
				Deactivations.push_back(Candidate);
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Unloading:
			if (Result.DesiredStateType != ECellStateType::Unloaded)
			{
				Loads.push_back(Candidate);
			}
			break;
		}
	}

	// ── 相位 1b：HLOD 代理 cell 的在场性（加载 / 卸载；可见性留给相位 2）─────────────────────
	for (const auto& Pair : Cells)
	{
		const FCellRuntime& Runtime = Pair.second;
		if (!Runtime.Desc.bHlodProxy)
		{
			continue;
		}
		if (Runtime.Desc.Key.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
		{
			continue;
		}

		const FGridDesc& Grid = Grids[Runtime.Desc.Key.GridIndex];
		double           LayerLoadingRange = Grid.LoadingRange;
		std::int32_t     LayerPriority     = 0;
		if (Runtime.Desc.HlodLayerIndex >= 0
			&& static_cast<std::size_t>(Runtime.Desc.HlodLayerIndex) < HlodLayers.size())
		{
			const FHlodLayerDesc& Layer = HlodLayers[static_cast<std::size_t>(Runtime.Desc.HlodLayerIndex)];
			if (Layer.LoadingRange > 0.0)
			{
				LayerLoadingRange = Layer.LoadingRange;
			}
			LayerPriority = Layer.Priority;
		}

		const FHlodEvaluation Result = EvaluateHlodResidency(
			Runtime, Sources, Layers, LayerLoadingRange, HysteresisRatio);
		if (Result.bInHysteresis)
		{
			++Out.HysteresisRetainedCount;
		}
		Residency[Pair.first] = Result.ResidencyType;

		const FActionCandidate Candidate{ Runtime.Desc.Key, Result.Distance,
			Grid.Priority, static_cast<std::int64_t>(LayerPriority) + Runtime.Desc.Priority };

		switch (Runtime.StateType)
		{
		case ECellStateType::Unloaded:
			if (Result.ResidencyType != ECellStateType::Unloaded)
			{
				Loads.push_back(Candidate);
			}
			break;

		case ECellStateType::Loading:
			if (Result.ResidencyType == ECellStateType::Unloaded)
			{
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Loaded:
			if (Result.ResidencyType == ECellStateType::Unloaded)
			{
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Activated:
			if (Result.ResidencyType == ECellStateType::Unloaded)
			{
				// 代理下台必须在任何真身激活之前执行（相位 2 的补偿动作同一张表）。
				HlodDeactivations.push_back(Candidate);
				Unloads.push_back(Candidate);
			}
			break;

		case ECellStateType::Unloading:
			if (Result.ResidencyType != ECellStateType::Unloaded)
			{
				Loads.push_back(Candidate);
			}
			break;
		}
	}

	// 升序：距离 → 网格优先级 → 单元优先级（代理含层偏置）→ key。`FCellKey` 的全序保证结果与 map 遍历顺序无关。
	const auto Ascending = [](const FActionCandidate& Left, const FActionCandidate& Right) noexcept
	{
		if (Left.Distance != Right.Distance)
		{
			return Left.Distance < Right.Distance;
		}
		if (Left.GridPriority != Right.GridPriority)
		{
			return Left.GridPriority < Right.GridPriority;
		}
		if (Left.CellPriority != Right.CellPriority)
		{
			return Left.CellPriority < Right.CellPriority;
		}
		return Left.Key < Right.Key;
	};
	// 卸载侧反向：最远优先（把"看不见的东西"先还回去）。
	const auto Descending = [](const FActionCandidate& Left,
								  const FActionCandidate& Right) noexcept
	{
		if (Left.Distance != Right.Distance)
		{
			return Left.Distance > Right.Distance;
		}
		if (Left.GridPriority != Right.GridPriority)
		{
			return Left.GridPriority < Right.GridPriority;
		}
		if (Left.CellPriority != Right.CellPriority)
		{
			return Left.CellPriority < Right.CellPriority;
		}
		return Left.Key < Right.Key;
	};

	std::sort(Loads.begin(), Loads.end(), Ascending);
	std::sort(Activations.begin(), Activations.end(), Ascending);
	std::sort(Deactivations.begin(), Deactivations.end(), Descending);
	std::sort(Unloads.begin(), Unloads.end(), Descending);

	// 预算闸门：逐类独立截断，被截断的部分计入 `PendingCount`（下一帧自然会再被选中）。
	const auto ApplyBudget = [&Out](const std::vector<FActionCandidate>& Source,
								  std::uint32_t Budget, std::vector<FCellKey>& Destination)
	{
		const std::size_t Keep = std::min<std::size_t>(Source.size(), Budget);
		Destination.reserve(Keep);
		for (std::size_t Index = 0; Index < Keep; ++Index)
		{
			Destination.push_back(Source[Index].Key);
		}
		Out.PendingCount += static_cast<std::uint32_t>(Source.size() - Keep);
	};

	ApplyBudget(Loads, MaxLoads, Out.ToLoad);
	ApplyBudget(Activations, MaxActivations, Out.ToActivate);
	ApplyBudget(Deactivations, MaxActivations, Out.ToDeactivate);
	ApplyBudget(Unloads, MaxUnloads, Out.ToUnload);

	// 截断之后再"预测"本帧结束状态：相位 2 必须依据**真正会发生**的动作，否则代理会为一个没被
	// 预算放行的真身让位，屏幕当场出现空洞。
	for (const FCellKey& Key : Out.ToLoad)
	{
		Predicted[Key] = ECellStateType::Loading;
	}
	for (const FCellKey& Key : Out.ToActivate)
	{
		Predicted[Key] = ECellStateType::Activated;
	}
	for (const FCellKey& Key : Out.ToDeactivate)
	{
		Predicted[Key] = ECellStateType::Loaded;
	}
	for (const FCellKey& Key : Out.ToUnload)
	{
		Predicted[Key] = ECellStateType::Unloaded;
	}

	// ── 相位 1c：代理互斥链的深度（离真身由近到远），保证相位 2 的子项先定案 ─────────────────
	std::map<FCellKey, std::int32_t> DepthMemo;
	const auto DepthOf = [this, &DepthMemo](auto&& Self, const FCellKey& Key,
							 std::int32_t Guard) -> std::int32_t
	{
		if (Guard <= 0)
		{
			return 1; // 被手改成环的层链：截断，绝不递归爆栈
		}
		const auto Memo = DepthMemo.find(Key);
		if (Memo != DepthMemo.end())
		{
			return Memo->second;
		}
		std::int32_t Result = 1;
		if (const std::vector<FCellKey>* Children = FindProxiedCells(Key))
		{
			for (const FCellKey& Child : *Children)
			{
				if (!IsHlodProxy(Child))
				{
					continue;
				}
				Result = std::max(Result, Self(Self, Child, Guard - 1) + 1);
			}
		}
		DepthMemo[Key] = Result;
		return Result;
	};

	std::vector<FCellKey> ProxyKeys;
	ProxyKeys.reserve(Cells.size());
	for (const auto& Pair : Cells)
	{
		if (Pair.second.Desc.bHlodProxy)
		{
			ProxyKeys.push_back(Pair.first);
		}
	}
	std::sort(ProxyKeys.begin(), ProxyKeys.end(),
		[&DepthOf](const FCellKey& Left, const FCellKey& Right)
		{
			const std::int32_t LeftDepth  = DepthOf(DepthOf, Left, KMaxHlodChainDepth);
			const std::int32_t RightDepth = DepthOf(DepthOf, Right, KMaxHlodChainDepth);
			if (LeftDepth != RightDepth)
			{
				return LeftDepth < RightDepth;
			}
			return Left < Right;
		});

	// ── 相位 2：代理可见性（互斥链上只允许一档可见）────────────────────────────────────────────
	std::map<FCellKey, bool> VisibleBelow;
	for (const FCellKey& ProxyKey : ProxyKeys)
	{
		const ECellStateType Current = Predicted[ProxyKey];

		// 链上更低一档（真身或更细的代理）**本帧结束后**是否可见。传递闭包：一个"自己不可见但
		// 孙辈可见"的中间档同样禁止本档上台 —— 否则同一片几何会被画两遍。
		bool bDescendantVisible = false;
		if (const std::vector<FCellKey>* Children = FindProxiedCells(ProxyKey))
		{
			for (const FCellKey& Child : *Children)
			{
				const auto ChildState = Predicted.find(Child);
				if (ChildState != Predicted.end() && ChildState->second == ECellStateType::Activated)
				{
					bDescendantVisible = true;
					break;
				}
				const auto Below = VisibleBelow.find(Child);
				if (Below != VisibleBelow.end() && Below->second)
				{
					bDescendantVisible = true;
					break;
				}
			}
		}
		VisibleBelow[ProxyKey] = bDescendantVisible;

		if (Current == ECellStateType::Unloaded || Current == ECellStateType::Loading
			|| Current == ECellStateType::Unloading)
		{
			continue; // 还没在场：谈不上可见性
		}

		const auto ResidencyIt   = Residency.find(ProxyKey);
		const bool bCanBeVisible = (ResidencyIt != Residency.end())
			&& (ResidencyIt->second != ECellStateType::Unloaded) && !bDescendantVisible;

		const FCellDescriptor* Desc = Find(ProxyKey);
		if (Desc == nullptr || Desc->Key.GridIndex >= static_cast<std::uint32_t>(Grids.size()))
		{
			continue;
		}

		const FGridDesc& Grid              = Grids[Desc->Key.GridIndex];
		double           LayerLoadingRange = Grid.LoadingRange;
		std::int32_t     LayerPriority     = 0;
		if (Desc->HlodLayerIndex >= 0
			&& static_cast<std::size_t>(Desc->HlodLayerIndex) < HlodLayers.size())
		{
			const FHlodLayerDesc& Layer = HlodLayers[static_cast<std::size_t>(Desc->HlodLayerIndex)];
			if (Layer.LoadingRange > 0.0)
			{
				LayerLoadingRange = Layer.LoadingRange;
			}
			LayerPriority = Layer.Priority;
		}
		const FNearestSourceInfo Info =
			QueryNearestSource(Desc->Bounds, Sources, LayerLoadingRange);
		const FActionCandidate Candidate{ ProxyKey, Info.OfficalDistance(),
			Grid.Priority, static_cast<std::int64_t>(LayerPriority) + Desc->Priority };

		if (Current == ECellStateType::Loaded && bCanBeVisible)
		{
			HlodActivations.push_back(Candidate);
			Predicted[ProxyKey] = ECellStateType::Activated;
		}
		else if (Current == ECellStateType::Activated && !bCanBeVisible)
		{
			HlodDeactivations.push_back(Candidate);
			Predicted[ProxyKey] = ECellStateType::Loaded;
		}
	}

	std::sort(HlodActivations.begin(), HlodActivations.end(), Ascending);
	std::sort(HlodDeactivations.begin(), HlodDeactivations.end(), Descending);

	// 相位 2 每个 key 至多产生一个动作（`Loaded→Activated` 或 `Activated→Loaded` 互斥），相位 1b 与
	// 相位 2 也不会对同一 key 重复下台（相位 1b 只处理"离场"，那时相位 2 早已跳过它）。因此这里
	// 是纯搬运：顺序即决策顺序，绝不重排。
	Out.ToDeactivateHlod.reserve(HlodDeactivations.size());
	for (const FActionCandidate& Candidate : HlodDeactivations)
	{
		Out.ToDeactivateHlod.push_back(Candidate.Key);
	}
	Out.ToActivateHlod.reserve(HlodActivations.size());
	for (const FActionCandidate& Candidate : HlodActivations)
	{
		Out.ToActivateHlod.push_back(Candidate.Key);
	}
}

} // namespace Maho::WorldPartitionDetail
