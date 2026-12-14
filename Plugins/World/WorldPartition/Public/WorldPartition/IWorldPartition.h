/// @file
/// @brief 第 3 层纯机制服务：网格注册、Cell 注册、流送更新、数据层状态解析、LWC 原点跟踪与诊断。
///
/// **不接触** ECS / 资产 / 文件系统 / 线程池：它拥有所有「什么时候加载什么」的数学与状态机，不拥有
/// 任何「怎么加载」的实现。唯一的落地缝是 `ICellActivationSink`：第 3 层做完决策后只说这四件事
/// （load / activate / deactivate / unload），第 4 层（`GameWorld`）负责真正的实体创建与销毁。
///
/// 线程契约：除标注 `noexcept` 的只读查询外，全部方法**只允许在主线程**调用，且必须在帧安全点。
/// 实现内部不加锁（理由：输入本来只能在帧安全点采集；单次更新是 O(相交 cell 数)）。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <Core/Module/ServiceRegistry.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Cell 状态机的落地缝。实现者（第 4 层）把回调翻译成 ECS / 资产 / 文件系统动作。
///
/// @note `OnCellLoadRequested` / `OnCellActivateRequested` 返回 `false` 表示「本帧额度耗尽或无法
///       加载」，此时状态机把该 cell 留在原状态并在下一帧重试（不丢队列项）。
/// @note 卸载回调执行期间该 cell 的状态是 `ECellStateType::Unloading`；回调返回后即为 `Unloaded`。
class ICellActivationSink
{
public:
	virtual ~ICellActivationSink() = default;

	/// @brief 请求把 cell 内容加载进内存（不要求可见）。
	virtual bool OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& Desc) = 0;

	/// @brief 请求让已加载的 cell 变为可见 / 参与模拟。
	virtual bool OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor& Desc) = 0;

	/// @brief 请求隐藏（实体移出可见 / 模拟集，但保留内存）。
	virtual void OnCellDeactivateRequested(const FCellKey& Key) = 0;

	/// @brief 请求卸载（销毁实体、释放引用）。
	virtual void OnCellUnloadRequested(const FCellKey& Key) = 0;
};

/// @brief 大世界分区服务（匿名 `WorldPartition.dll` 实现）。
///
/// 生命周期：`Reset()` 是唯一的重置入口（幂等）。服务没有「初始化参数」：网格、数据层、cell 全部
/// 通过 `Register*` 注入，因此可以在一个进程里换世界（`Reset` + 重新注册）。
///
/// 职责边界：本接口**只**回答"什么时候该加载 / 激活 / 卸载哪一格"。它不持有租约、不仲裁写冲突、
/// 不记录任何编辑修订号——那些是编辑器的协作概念，已随编辑总线一起从引擎里分解掉。世界状态的唯一
/// 落地缝是 `ICellActivationSink`。
class IWorldPartitionService
{
public:
	virtual ~IWorldPartitionService() = default;

	// ── 生命周期 ──────────────────────────────────────────────────────────────

	/// @brief 清空网格 / cell / 数据层 / 流送源 / 统计，并复位 LWC 原点。幂等。
	virtual void Reset() = 0;

	/// @brief 配置 LWC：`TileSize`（米，2 的幂）与重定基准阈值（米）。
	/// @note 非法值（非有限 / `TileSize <= 0` / 阈值 `< 0`）被忽略，保持原配置。
	virtual void ConfigureLwc(double TileSize, double RebaseThreshold) = 0;

	// ── 网格 ──────────────────────────────────────────────────────────────────

	/// @brief 注册一套网格。
	/// @return `false`：重名、`CellSize <= 0`、`LoadingRange < CellSize`、或 `LevelCount` 越界。
	/// @note 注册顺序即 `GridIndex`（0 起）。
	virtual bool RegisterGrid(const FGridDesc& Desc) = 0;

	/// @brief 已注册网格（下标即 `FCellKey::GridIndex`）。
	[[nodiscard]] virtual std::span<const FGridDesc> GetGrids() const noexcept = 0;

	// ── Cell 注册（由 Cooker / 文档加载器注入）────────────────────────────────

	/// @brief 注册一个 cell。
	/// @return `false`：网格不存在、`Level` 越界、包围盒非法、`Bounds` 与 key 的格坐标不一致、或
	///         key 已存在（不覆盖；内容变更走 Revision 语义）。
	virtual bool RegisterCell(const FCellDescriptor& Desc) = 0;

	/// @brief 增量移除（编辑期热更新用）。若该 cell 处于 Loaded / Activated，先请求卸载。
	virtual bool UnregisterCell(const FCellKey& Key) = 0;

	/// @brief 清空所有 cell（保留网格与数据层配置）。
	virtual void ClearCells() = 0;

	[[nodiscard]] virtual std::uint32_t GetCellCount() const noexcept = 0;

	/// @brief 查找 cell 描述（`nullptr` 表示未注册）。
	[[nodiscard]] virtual const FCellDescriptor* FindCell(const FCellKey& Key) const noexcept = 0;

	// ── 数据层 ────────────────────────────────────────────────────────────────

	/// @brief 注册数据层。`LayerBit` 冲突 / 父层不存在 / 成环返回 `false`。
	virtual bool RegisterDataLayer(const FDataLayerDesc& Desc) = 0;

	/// @brief 设置某层**目标**状态（父链 `min` 在查询时求值，因此子层无需被"推送"）。
	/// @return `false` 表示层不存在。
	virtual bool SetDataLayerState(std::string_view LayerName, EDataLayerStateType StateType) = 0;

	/// @brief 有效状态（自身与全部祖先的 `min`）。未知层返回 `Unloaded`。
	[[nodiscard]] virtual EDataLayerStateType GetEffectiveDataLayerState(
		std::string_view LayerName) const = 0;

	/// @brief 有效状态 epoch：任一层的有效状态变化 +1（供上层缓存判定）。
	[[nodiscard]] virtual std::uint32_t GetDataLayerEpoch() const noexcept = 0;

	// ── 流送 ──────────────────────────────────────────────────────────────────

	/// @brief 替换本帧流送源集合（拷贝，不跨帧持有调用方的 span）。
	virtual void SetStreamingSources(std::span<const FStreamingSourceDesc> Sources) = 0;

	/// @brief 注册落地缝（`nullptr` 只解除绑定，不改变任何 cell 状态）。
	virtual void SetActivationSink(ICellActivationSink* Sink) = 0;

	/// @brief 执行一帧流送：确定性排序 + 逐类数量预算闸门 + 迟滞卸载。
	///
	/// 排序键（升序，全部字段参与全序）：`距离` → `网格优先级` → `cell 优先级` → `FCellKey`。
	/// 卸载队列反向（最远优先）。每帧至多 `MaxLoadsPerFrame` 次加载、`MaxActivationsPerFrame` 次
	/// 激活、`MaxUnloadsPerFrame` 次卸载；`Loaded → Activated` 必须等 `NotifyCellLoaded` 之后，
	/// 因此一个 cell 至少跨两帧才可见（这正是"每帧预算"可观测的原因）。
	/// @return 实际执行的动作数（0 表示本帧无事可做）。
	virtual std::size_t UpdateStreaming(std::uint32_t MaxLoadsPerFrame,
		std::uint32_t MaxActivationsPerFrame, std::uint32_t MaxUnloadsPerFrame) = 0;

	/// @brief 第 4 层告知「该 cell 的内容真的加载完成了」。
	/// @return `false`（状态不是 `Loading` / cell 不存在时），调用方可以安全重复上报。
	virtual bool NotifyCellLoaded(const FCellKey& Key) = 0;

	[[nodiscard]] virtual ECellStateType GetCellState(const FCellKey& Key) const = 0;

	// ── 查询（供 MCP / lint / 调试可视化）──────────────────────────────────────

	/// @brief 与给定盒相交的已注册 cell（按 `FCellKey` 全序，去重，不排序预算）。
	virtual void QueryIntersectingCells(const FBox3d& Region,
		std::vector<FCellKey>& OutCells) const = 0;

	/// @brief 包含给定位置的 cell（每个网格的每一层各一个，按 `FCellKey` 全序）。
	virtual void QueryCellsAt(const FVec3d& Position, std::vector<FCellKey>& OutCells) const = 0;

	// ── LWC 原点跟踪 ──────────────────────────────────────────────────────────

	/// @brief 按视点推进原点：任一分量超过重定基准阈值即重定，并把新原点吸附到 `SnapCellSize`。
	virtual void UpdateWorldOrigin(const FVec3d& FocusWorldPos) = 0;

	[[nodiscard]] virtual FWorldOriginState GetWorldOriginState() const = 0;

	/// @brief D1 绝对 → D2 相对 f32（在 double 域减一次原点后收窄一次）。
	[[nodiscard]] virtual FVec3 ToRelative(const FVec3d& Absolute) const = 0;

	/// @brief D2 相对 f32 → D1 绝对 double。
	[[nodiscard]] virtual FVec3d ToAbsolute(const FVec3& Relative) const = 0;

	// ── 诊断 ──────────────────────────────────────────────────────────────────

	[[nodiscard]] virtual FWorldPartitionStats GetStats() const = 0;

	// ════════════════════════════════════════════════════════════════════════════════════════════════
	// Wave 2C / W2C.2 — HLOD 分层 / LevelInstance 集群 / LWC 原点重定事件（APPEND-ONLY）
	// ════════════════════════════════════════════════════════════════════════════════════════════════
	//
	// 这三组方法**严格追加在 `GetStats()` 之后**，因此 `Reset` / `RegisterGrid` / `RegisterCell` /
	// `UpdateStreaming` / `NotifyCellLoaded` / `UpdateWorldOrigin` / `GetStats` 等每一个既有 vtable 槽位
	// 都逐字节不变：Wave A 与 DataLayer 64-bit 的既有消费者（包括已经编译好的 `.dll` / 测试二进制）
	// 继续按原槽位派发。
	//
	// ── 一、HLOD 分层（关闭 M65）────────────────────────────────────────────────────────────────
	//
	// 一个 HLOD 层是"把若干源 cell 合并成更粗的代理 cell"的一档精度。调用方的全部工作只有两步：
	//   1. `RegisterHlodLayer` 注册层（先于 cell，因为 cell 的 `HlodLayerIndex` 要校验）；
	//   2. 注册源 cell 时把 `FCellDescriptor::HlodLayerIndex` 填成该层的下标。
	// 之后代理 cell（以及 `ParentLayerName` 链上每一档更粗的代理）由服务**自动推导并注册**：它的
	// `FCellKey` 落在源网格自己的多尺度坐标里（`grid.CellSize * 2^Level >= layer.CellSize` 的最小
	// `Level`），因此距离排序、每帧预算、迟滞卸载、空间哈希全部复用，没有第二套索引。
	//
	// 运行时不变式（`StreamingStateMachine::Plan` 的两个 HLOD 相位 + `UpdateStreaming` 的应用顺序）：
	//   - 同一条互斥链（源 cell → 代理 1 → 代理 2 → …）上**任何时刻最多一个 cell 可见**；
	//   - 源 cell 进入 `Activated` 之前，它的代理**已经**在同一帧被取消 → 零重影；
	//   - 源 cell 离开可见态之后，代理**在同一帧**上台 → 零远景空白；
	//   - 激活回调被拒绝（落地缝本帧额度耗尽）时，同一帧把被取消的代理**回滚**上台 → 零空洞。

	/// @brief 注册一个 HLOD 层。
	/// @return `false`：重名、`CellSize <= 0`、`LoadingRange <= 0`、`ParentLayerName` 不存在或成环。
	/// @note 只允许在注册带 `HlodLayerIndex` 的 cell 之前调用（层的下标就是 cell 引用的身份）。
	virtual bool RegisterHlodLayer(const FHlodLayerDesc& Desc) = 0;

	/// @brief 已注册的 HLOD 层（下标即 `FCellDescriptor::HlodLayerIndex`）。
	[[nodiscard]] virtual std::span<const FHlodLayerDesc> GetHlodLayers() const noexcept = 0;

	/// @brief 层名 → 下标（`-1` = 没有这一层）。
	[[nodiscard]] virtual std::int32_t FindHlodLayer(std::string_view LayerName) const = 0;

	/// @brief 纯函数：源 cell 在给定 HLOD 层里的代理 cell key（注册前预演 / 测试用）。
	///
	/// 实现是"把 `layer.CellSize` 映射到源网格的最粗一档不超过它的层，然后在该层量化源格的最小角"。
	/// 返回 `SourceKey` 本身表示"该层不比源格更粗"（退化为无代理）。
	[[nodiscard]] virtual FCellKey ComputeHlodProxyCellKey(const FCellKey& SourceKey,
		std::int32_t HlodLayerIndex) const = 0;

	/// @brief 服务合成的代理 cell 总数（含层链上的每一档）。
	[[nodiscard]] virtual std::uint32_t GetHlodProxyCellCount() const noexcept = 0;

	/// @brief `true` = 该 key 是一个 HLOD 代理 cell。
	[[nodiscard]] virtual bool IsHlodProxyCell(const FCellKey& Key) const = 0;

	/// @brief `true` = 该代理 cell 当前可见（`Activated`）。
	[[nodiscard]] virtual bool IsHlodProxyActive(const FCellKey& Key) const = 0;

	// ── 二、LevelInstance / PackedLevelActor 集群聚合（关闭 M66）──────────────────────────────
	//
	/// @brief 注册一个 LevelInstance（它的 `Clusters` 由 `Maho::PackLevelInstanceClusters` 归并好）。
	///
	/// 服务做四件事：校验（身份有效 / 集群非空 / 每个集群的数组等长）、把它的格算出来（`GridName` +
	/// `Level 0` 量化）、**自动注册该格**（若还没有），并把统计并进 `GetLevelInstanceStats()`。
	/// @return `false`：`InstanceGuid` 无效或重复、`Clusters` 为空、任一集群非法、`GridName` 未知。
	virtual bool RegisterLevelInstance(const FLevelInstanceDesc& Desc) = 0;

	/// @brief 已注册的 LevelInstance 数量。
	[[nodiscard]] virtual std::uint32_t GetLevelInstanceCount() const noexcept = 0;

	/// @brief 某个 LevelInstance 的集群表（未注册时返回空 span）。
	[[nodiscard]] virtual std::span<const FPackedInstanceCluster> GetLevelInstanceClusters(
		const FEntityGuid& InstanceGuid) const = 0;

	/// @brief 全部 LevelInstance 的汇总统计（源实例数 / 集群数 / 压缩率 / 丢弃数）。
	[[nodiscard]] virtual FLevelInstancePackStats GetLevelInstanceStats() const noexcept = 0;

	/// @brief 某个 LevelInstance 落在哪个 cell（未注册时返回默认 key）。
	[[nodiscard]] virtual FCellKey GetLevelInstanceCellKey(const FEntityGuid& InstanceGuid) const = 0;

	// ── 三、LWC 原点重定跨系统通知（关闭 M67，零 Delegate）────────────────────────────────────
	//
	/// @brief 读出比 `InOutCursor` 更新的原点重定事件，并推进游标（多消费者各自独立）。
	///
	/// 事件是**值**，没有 `Delegate`、没有注册步骤：每个需要跟随原点搬移的系统（流送焦点、渲染桥、
	/// 项目层任意系统）各自持有一个 `std::uint64_t`（从 0 起）就能同时收到每一条重定事件，谁也不会
	/// "偷走"别人的那一份。环容量 64，落后超过容量的消费者从最旧的一条保留事件恢复
	/// （`GetOriginRebaseEventCount()` 可核对）。
	/// @param InOutCursor 入：本消费者最后看到的序号（0 = 还没读过）。出：本次读到的最后序号。
	/// @param OutEvents   先清空，再按序号升序追加。
	/// @return 本次读到的事件数。
	[[nodiscard]] virtual std::size_t ReadOriginRebaseEvents(std::uint64_t& InOutCursor,
		std::vector<FWorldOriginRebaseEvent>& OutEvents) const = 0;

	/// @brief 事件环里最新的序号（0 = 还没有发生过任何重定）。
	[[nodiscard]] virtual std::uint64_t GetOriginRebaseEventSequence() const noexcept = 0;

	/// @brief 事件环当前保留的事件数（`<= 64`）。
	[[nodiscard]] virtual std::uint32_t GetOriginRebaseEventCount() const noexcept = 0;
};

/// @brief 匿名跨 DLL 查找（`nullptr` 表示插件未安装）。
[[nodiscard]] inline IWorldPartitionService* GetWorldPartitionService() noexcept
{
	return GetService<IWorldPartitionService>();
}

} // namespace Maho
