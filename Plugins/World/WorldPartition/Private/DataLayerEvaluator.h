/// @file
/// @brief 数据层求值器（内部机制）：父链 `min` 优先级 + 状态上限传播 + epoch 缓存判据。
///
/// 语义（对齐契约 §3.1 `EDataLayerStateType`）：
///   - 每层有一个**目标**状态（`SetDataLayerState` 写入）；
///   - **有效**状态 = 自身与全部祖先目标状态的 `min`（数值最小 = 最受限）。父层未加载则子层绝不
///     可能可见 —— 这条规则是"父子层"存在的唯一理由；
///   - `bIsExternalCap` 的层还额外作为其所有子孙的天花板（同一套 `min` 规则，无需特判）；
///   - 任一层的有效状态变化都会让 `Epoch + 1`，上层据此丢弃自己的缓存。
///
/// 确定性：层表是 `std::map`（按名字全序），父链在注册时解析成 `ParentName` 指针并缓存，求值是
/// O(链长)；结果只取决于"层名 + 目标状态"，与注册顺序无关。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>

namespace Maho::WorldPartitionDetail
{

/// @brief 父链 `min` 求值器。
class CDataLayerEvaluator
{
public:
	/// @brief 一条层记录。
	struct FLayerNode
	{
		FDataLayerDesc      Desc;
		EDataLayerStateType StateType = EDataLayerStateType::Activated;
		EDataLayerStateType EffectiveStateType = EDataLayerStateType::Activated;
		std::string         ParentName; ///< 已校验存在（空 = 无父层）
	};

	void Reset();

	/// @brief 注册。重名 / `LayerBit` 冲突 / 父层不存在 / 父链成环返回 `false`。
	[[nodiscard]] bool Register(const FDataLayerDesc& Desc);

	[[nodiscard]] bool Contains(std::string_view LayerName) const;

	/// @brief 写入目标状态。层不存在返回 `false`；有效状态真的变了才 bump epoch。
	[[nodiscard]] bool SetState(std::string_view LayerName, EDataLayerStateType StateType);

	/// @brief 目标状态（未知层返回 `Unloaded`）。
	[[nodiscard]] EDataLayerStateType GetState(std::string_view LayerName) const;

	/// @brief 有效状态 = 父链 `min`（未知层返回 `Unloaded`）。
	[[nodiscard]] EDataLayerStateType GetEffectiveState(std::string_view LayerName) const;

	/// @brief 位掩码覆盖的层集合的**最受限**状态（未注册的 bit 被忽略）。
	/// @note 掩码为空表示"不按层约束"，返回 `Activated`（调用方仍受距离约束）。
	/// @note W0.6：掩码是 64 位，`LayerBit = 0..63` 全部参与求值（旧实现 `Bit > 31` 直接跳过，即静默丢弃）。
	[[nodiscard]] EDataLayerStateType GetEffectiveStateForMask(std::uint64_t LayerMask) const;

	[[nodiscard]] std::uint32_t GetEpoch() const noexcept;

	[[nodiscard]] std::size_t GetLayerCount() const noexcept;

private:
	/// @brief 重算全部层的有效状态；返回是否至少有一层发生变化。
	[[nodiscard]] bool RecomputeEffectiveStates();

	std::map<std::string, FLayerNode, std::less<>> Layers;
	std::uint32_t Epoch = 0;
};

} // namespace Maho::WorldPartitionDetail
