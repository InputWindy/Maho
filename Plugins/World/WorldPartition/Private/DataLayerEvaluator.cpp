#include "DataLayerEvaluator.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cstddef>
#include <string>
#include <utility>

namespace Maho::WorldPartitionDetail
{
namespace
{

/// @brief 父链深度上限：超过即视为损坏（同时保证求值循环一定终止）。
constexpr int KMaxParentDepth = 64;

[[nodiscard]] std::uint8_t StateValue(EDataLayerStateType StateType) noexcept
{
	return static_cast<std::uint8_t>(StateType);
}

} // namespace

void CDataLayerEvaluator::Reset()
{
	Layers.clear();
	Epoch = 0;
}

bool CDataLayerEvaluator::Contains(std::string_view LayerName) const
{
	return Layers.find(LayerName) != Layers.end();
}

bool CDataLayerEvaluator::Register(const FDataLayerDesc& Desc)
{
	// W0.6: Zero Silent Failure. `LayerBit` addresses one bit of the 64-bit `FCellDescriptor::DataLayerMask`,
	// so `> 63` can never be evaluated. It used to be accepted here and then skipped by BOTH the mask
	// evaluator and the streaming bridge -- a layer an author registered, that never took effect and never
	// said so. It is now refused AT REGISTRATION and logged, which is the only point where a caller can still
	// react (fix the config) instead of debugging a level that loads the wrong thing.
	if (Desc.LayerBit > 63u)
	{
		MAHO_LOG_WARN("WorldPartition",
			"data layer '{}' refused: LayerBit {} is outside the addressable [0, 63] (the cell mask is 64 bits)",
			Desc.Name, Desc.LayerBit);
		return false;
	}
	if (Desc.Name.empty())
	{
		return false;
	}
	if (Layers.find(Desc.Name) != Layers.end())
	{
		return false;
	}
	// `LayerBit` 必须全局唯一：位掩码是 cell 与层的唯一关联方式。
	for (const auto& Pair : Layers)
	{
		if (Pair.second.Desc.LayerBit == Desc.LayerBit)
		{
			return false;
		}
	}

	FLayerNode Node;
	Node.Desc       = Desc;
	Node.StateType  = Desc.InitialStateType;
	Node.ParentName = Desc.ParentName;
	Layers.emplace(Desc.Name, std::move(Node));

	// 父层必须已经存在（注册顺序 = 拓扑顺序），并做一次成环检测：沿父链往上走，若回到自己就是环。
	if (!Desc.ParentName.empty())
	{
		std::string_view Cursor = Desc.ParentName;
		int              Depth  = 0;
		while (!Cursor.empty())
		{
			if (Cursor == Desc.Name || Depth > KMaxParentDepth)
			{
				Layers.erase(Desc.Name);
				return false;
			}
			const auto Found = Layers.find(Cursor);
			if (Found == Layers.end())
			{
				Layers.erase(Desc.Name);
				return false;
			}
			Cursor = Found->second.ParentName;
			++Depth;
		}
	}

	(void)RecomputeEffectiveStates();
	return true;
}

bool CDataLayerEvaluator::SetState(std::string_view LayerName, EDataLayerStateType StateType)
{
	const auto Found = Layers.find(LayerName);
	if (Found == Layers.end())
	{
		return false;
	}
	Found->second.StateType = StateType;
	(void)RecomputeEffectiveStates();
	return true;
}

EDataLayerStateType CDataLayerEvaluator::GetState(std::string_view LayerName) const
{
	const auto Found = Layers.find(LayerName);
	return (Found != Layers.end()) ? Found->second.StateType : EDataLayerStateType::Unloaded;
}

EDataLayerStateType CDataLayerEvaluator::GetEffectiveState(std::string_view LayerName) const
{
	const auto Found = Layers.find(LayerName);
	return (Found != Layers.end()) ? Found->second.EffectiveStateType : EDataLayerStateType::Unloaded;
}

EDataLayerStateType CDataLayerEvaluator::GetEffectiveStateForMask(std::uint64_t LayerMask) const
{
	bool                bAny       = false;
	EDataLayerStateType ResultType = EDataLayerStateType::Activated;

	for (const auto& Pair : Layers)
	{
		const std::uint32_t Bit = Pair.second.Desc.LayerBit;
		// W0.6: the mask is 64 bits wide, so ALL 64 layers participate. The old `Bit > 31` guard silently
		// dropped every layer from bit 32 up even though `FDataLayerDesc::LayerBit` documents `[0, 63]`.
		if (Bit > 63u || (LayerMask & (std::uint64_t{ 1 } << Bit)) == 0u)
		{
			continue;
		}
		if (!bAny || StateValue(Pair.second.EffectiveStateType) < StateValue(ResultType))
		{
			ResultType = Pair.second.EffectiveStateType;
		}
		bAny = true;
	}

	// 掩码为空 = "不按层约束"：距离仍然生效，所以上限是 Activated。
	return bAny ? ResultType : EDataLayerStateType::Activated;
}

std::uint32_t CDataLayerEvaluator::GetEpoch() const noexcept
{
	return Epoch;
}

std::size_t CDataLayerEvaluator::GetLayerCount() const noexcept
{
	return Layers.size();
}

bool CDataLayerEvaluator::RecomputeEffectiveStates()
{
	bool bChanged = false;

	for (auto& Pair : Layers)
	{
		EDataLayerStateType Effective = Pair.second.StateType;

		std::string_view Cursor = Pair.second.ParentName;
		int              Depth  = 0;
		while (!Cursor.empty() && Depth <= KMaxParentDepth)
		{
			const auto Found = Layers.find(Cursor);
			if (Found == Layers.end())
			{
				break;
			}
			// 父链 `min`：数值越小越受限，min 是本机制唯一的组合子。
			if (StateValue(Found->second.StateType) < StateValue(Effective))
			{
				Effective = Found->second.StateType;
			}
			Cursor = Found->second.ParentName;
			++Depth;
		}

		if (Effective != Pair.second.EffectiveStateType)
		{
			Pair.second.EffectiveStateType = Effective;
			bChanged = true;
		}
	}

	if (bChanged)
	{
		++Epoch;
	}
	return bChanged;
}

} // namespace Maho::WorldPartitionDetail
