/// @file
/// @brief Cell 流送状态机（内部机制）：五态推进、确定性优先级排序、逐类数量预算、迟滞卸载，以及
///        Wave 2C 的 **HLOD 分相联动**（代理 cell 与真身 cell 的原子互斥切换）。
///
/// 状态迁移表（`UpdateStreaming` 是唯一的推进入口，`NotifyCellLoaded` 是唯一的异步回执）：
///
/// ```text
///  Unloaded --(命中预算内)--> Loading --(NotifyCellLoaded)--> Loaded --(激活请求)--> Activated
///      ^                         |                              |                        |
///      |                         |                              |                        |
///      |                         +-------- 离开迟滞区 ----------+---- 离开迟滞区 --------+
///      |                                                        |
///      +------------------ Unload（Activated 先经 Deactivate）<--+
/// ```
///
/// 迟滞：`UnloadRange = LoadingRange * 1.25`。距离落在 `(LoadingRange, UnloadRange]` 时**不产生任何
/// 动作**，cell 保持当前状态 —— 这就是"防边缘抖动"的全部实现（不是延时，而是不对称阈值）。
///
/// 排序键（全序，因此结果与容器遍历顺序无关）：距离 → 网格优先级 → cell 优先级 → `FCellKey`。
///
/// ── Wave 2C / W2C.2：HLOD 分相（关闭 M65）─────────────────────────────────────────────────────
///
/// HLOD 代理 cell 与它代表的真身 cell（以及更粗的上一层代理）构成一条**互斥链**：同一条链上任何
/// 时刻最多只有一个 cell 可见。为了让这条不变式"逐帧成立且切换不产生空洞"，`Plan` 把可见性切换
/// 拆成两个相位下发，而不是混在同一个激活列表里：
///
/// ```text
///   相位 1  ToUnload            卸载（最远优先，与 Wave A 一致）
///   相位 2  ToDeactivateHlod    代理下台 —— 必须在任何真身激活之前
///   相位 3  ToDeactivate        真身取消可见
///   相位 4  ToActivate          真身上台 —— 此时同一链上的代理已经不可见（无重影）
///   相位 5  ToActivateHlod      代理上台 —— 此时同一链上的真身已经不可见（无远景空白）
///   相位 6  ToLoad              加载（最后执行：本帧刚加载的 cell 不可能同帧可见）
/// ```
///
/// 相位 2/5 的动作是**补偿动作**，不受每帧激活预算截断：它们存在的唯一理由就是"让屏幕始终被某
/// 一档精度覆盖"，截断它们等于制造一个可见空洞（UE 用 HLOD warmup 保证同一件事）。真正的预算闸门
/// 仍然作用在 4/6（真身激活与加载）与 1/3（卸载与取消）上。
///
/// 距离口径：代理 cell 用它**自己**的粗格包围盒与 `FHlodLayerDesc::LoadingRange`（典型 5 km），
/// 真身 cell 用它自己的格与网格 `LoadingRange`（典型 512 m）—— 两级半径天然形成"远代理 / 近真身"。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <span>
#include <vector>

#include "DataLayerEvaluator.h"

namespace Maho::WorldPartitionDetail
{

/// @brief 一个 cell 的运行时记录。
struct FCellRuntime
{
	FCellDescriptor Desc;
	ECellStateType  StateType = ECellStateType::Unloaded;

	/// @brief 最近一次判定时到最近流送源的距离（米；无源时为 `+inf`）。
	double Distance = 0.0;

	/// @brief 最近一次判定时是否被任何源覆盖（诊断用）。
	bool bHasSource = false;
};

/// @brief 一帧的决策产出（已排序、已按预算截断）。
struct FStreamingPlan
{
	std::vector<FCellKey> ToLoad;
	std::vector<FCellKey> ToActivate;
	std::vector<FCellKey> ToDeactivate;
	std::vector<FCellKey> ToUnload;

	/// @brief Wave 2C：代理 cell 下台（相位 2，必须在任何真身激活之前执行）。
	std::vector<FCellKey> ToDeactivateHlod;

	/// @brief Wave 2C：代理 cell 上台（相位 5，必须在任何真身取消之后执行）。
	std::vector<FCellKey> ToActivateHlod;

	std::uint32_t HysteresisRetainedCount = 0;
	std::uint32_t PendingCount            = 0;

	[[nodiscard]] std::size_t TotalCount() const noexcept
	{
		return ToLoad.size() + ToActivate.size() + ToDeactivate.size() + ToUnload.size()
			+ ToDeactivateHlod.size() + ToActivateHlod.size();
	}

	void Clear()
	{
		ToLoad.clear();
		ToActivate.clear();
		ToDeactivate.clear();
		ToUnload.clear();
		ToDeactivateHlod.clear();
		ToActivateHlod.clear();
		HysteresisRetainedCount = 0;
		PendingCount            = 0;
	}
};

/// @brief 五态流送状态机。
class CStreamingStateMachine
{
public:
	void Reset();

	/// @brief 注册（重复 key 返回 `false`）。
	///
	/// Wave 2C：代理 cell（`Desc.bHlodProxy == true`）与其代表的 cell 一起进同一张表，因此预算闸门、
	/// 距离排序、迟滞卸载、空间哈希全部复用，没有第二套索引。
	[[nodiscard]] bool Register(const FCellDescriptor& Desc);

	/// @brief 移除（同时释放其状态记录与 HLOD 代理索引）。
	[[nodiscard]] bool Unregister(const FCellKey& Key);

	[[nodiscard]] bool Contains(const FCellKey& Key) const;

	[[nodiscard]] const FCellDescriptor* Find(const FCellKey& Key) const;

	[[nodiscard]] ECellStateType GetState(const FCellKey& Key) const;

	/// @brief 直接写入状态（服务在应用计划时使用；非法 key 返回 `false`）。
	[[nodiscard]] bool SetState(const FCellKey& Key, ECellStateType StateType);

	/// @brief 异步回执：`Loading → Loaded`。其它状态返回 `false`（幂等安全）。
	[[nodiscard]] bool NotifyLoaded(const FCellKey& Key);

	[[nodiscard]] std::size_t GetCellCount() const noexcept;

	[[nodiscard]] const std::map<FCellKey, FCellRuntime>& GetCells() const noexcept;

	// ── Wave 2C：HLOD 索引（只读，供服务与诊断使用）─────────────────────────────

	/// @brief `true` = 该 key 是服务合成的 HLOD 代理 cell。
	[[nodiscard]] bool IsHlodProxy(const FCellKey& Key) const;

	/// @brief 代理 cell 的总数（含层链上的每一档）。
	[[nodiscard]] std::size_t GetHlodProxyCount() const noexcept;

	/// @brief 某个代理 cell 直接代表的 cell（真身或下一档代理）；未注册的 key 返回 `nullptr`。
	[[nodiscard]] const std::vector<FCellKey>* FindProxiedCells(const FCellKey& ProxyKey) const;

	/// @brief 把 `Mask` 并进某个 cell 的数据层掩码（HLOD 共享代理继承全部源 cell 的并集）。
	/// @return `false`：cell 不存在。
	[[nodiscard]] bool MergeDataLayerMask(const FCellKey& Key, std::uint64_t Mask);

	/// @brief 某个 cell 在互斥链上是否还有**任何**后代（直接或间接被它代表的 cell）处于可见态。
	/// @note 服务用它做激活失败后的回滚判定，因此它读的是**当前**状态而不是计划。
	[[nodiscard]] bool HasVisibleDescendant(const FCellKey& ProxyKey) const;

	/// @brief 全量清空（保留网格 / 层配置，服务自己负责那些）。
	void Clear();

	/// @brief 计算一帧的决策。
	/// @param Grids      网格表（下标即 `GridIndex`）。
	/// @param Sources    本帧流送源。
	/// @param Layers     数据层求值器（cell 的位掩码被折算成状态天花板）。
	/// @param HlodLayers HLOD 层表（代理 cell 的 `LoadingRange` / 迟滞口径来自这里；空表 = 无 HLOD）。
	/// @param MaxLoads   `/` `MaxActivations` `/` `MaxUnloads`：逐类硬预算。
	/// @note `Deactivate` 与 `Activate` 共用 `MaxActivations`（两者都是"可见性切换"，同一个毫秒预算
	///       下的两半）。HLOD 的相位 2/5 是补偿动作，**不**吃这份预算（见文件头）。
	/// @param HysteresisRatio 迟滞比例（`<= 0` 关闭迟滞）。
	void Plan(const std::vector<FGridDesc>& Grids, std::span<const FStreamingSourceDesc> Sources,
		const CDataLayerEvaluator& Layers, std::span<const FHlodLayerDesc> HlodLayers,
		std::uint32_t MaxLoads, std::uint32_t MaxActivations, std::uint32_t MaxUnloads,
		double HysteresisRatio, FStreamingPlan& Out) const;

private:
	/// @brief 一个待排序的动作候选。
	struct FActionCandidate
	{
		FCellKey     Key{};
		double       Distance     = 0.0;
		std::int32_t GridPriority = 0;
		std::int64_t CellPriority = 0;
	};

	/// @brief 代理 cell 的"在场/可见"目标（相位 1 只决定在场性，相位 2 才决定可见性）。
	struct FHlodResidency
	{
		ECellStateType StateType      = ECellStateType::Unloaded;
		double         Distance       = 0.0;
		bool           bInRange       = false;
		bool           bInHysteresis  = false;
	};

	std::map<FCellKey, FCellRuntime> Cells;

	/// @brief 代理 key → 它直接代表的 cell（真身或下一档代理）。子项保持 `FCellKey` 全序。
	std::map<FCellKey, std::vector<FCellKey>> ProxiedCells;

	/// @brief 把 `Key` 从 `ProxiedCells` 索引里摘掉（幂等）。
	void DetachFromProxyIndex(const FCellDescriptor& Desc);

	/// @brief 把 `Key` 挂到 `Desc.ProxyCellKey` 的名下（幂等、保持全序）。
	void AttachToProxyIndex(const FCellDescriptor& Desc);
};

} // namespace Maho::WorldPartitionDetail
