/// @file
/// @brief LevelInstance / PackedLevelActor 的实例集群归并器（纯机制，header-only）。
///
/// 对标 UE 5.6 的 `APackedLevelActor`：一个 LevelInstance 里成百上千个静态摆件如果是**同一个网格 +
/// 同一材质**，渲染侧只需要一条实例化绘制记录，而不是几百个实体。本头文件提供那段纯 CPU 的归并
/// 数学，`WorldPartition.dll` 与 `GameWorld.dll` 都不需要为此新增任何依赖：
///
///   - **归并键是 `(MeshKey, MaterialKey)` 这一对**。两个摆件只要网格与材质相同就属于同一个集群，
///     与它们的变换无关 —— 这正是 GPU instancing 的前提。
///   - **顺序完全确定**。分组容器是 `std::map`（键全序），组内先按 `(X, Y, Z)` 平移、再按旋转 /
///     缩放 / 实体 GUID 全序排序，因此"同一份摆放列表跑两遍"得到逐元素一致的集群。
///   - **每实例 36 字节**。集群只保存相对 `Origin` 的 f32 平移 / 旋转 / 缩放（3 × 12 B），`Origin`
///     本身是 D1 绝对 double —— 200 km 处依然只有毫米级量化误差，而一条 `FWorldManifestInstanceDesc`
///     远比它重。
///   - **零静默丢弃**。没有网格身份的摆放（`MeshKey` 无效，无法实例化）与非有限坐标不会被塞进
///     集群：它们计入 `FLevelInstancePackStats::DroppedInstanceCount`，调用方看得见。
///
/// 压缩率口径（`FLevelInstancePackStats::CompressionRatio`）= `归并进集群的实例数 / 集群数`：500 个
/// 摆件归并成 3 条集群就是 166.7 倍，验收单测要求 ≥ 10 倍。被丢弃的实例只在分母之外单独计数，
/// 绝不参与"压缩"的分子 —— 那会把"丢东西"伪装成"压得好"。
#pragma once

#include <WorldPartition/WorldPartitionTypes.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief `PackedInstanceCount / ClusterCount`（集群数为 0 时返回 1.0，绝不除零）。
[[nodiscard]] constexpr double LevelInstanceCompressionRatio(std::uint32_t PackedInstanceCount,
	std::uint32_t ClusterCount) noexcept
{
	if (ClusterCount == 0)
	{
		return 1.0;
	}
	return static_cast<double>(PackedInstanceCount) / static_cast<double>(ClusterCount);
}

namespace LevelInstancePackerDetail
{

/// @brief 集群表里不同网格身份的个数（O(n²) 且**零分配**：`EvaluateLevelInstancePackStats` 是
///        `noexcept` 的，绝不能在里边分配一个可能抛 `bad_alloc` 的容器）。
[[nodiscard]] inline std::uint32_t CountDistinctMeshKeys(const FPackedInstanceCluster* Clusters,
	std::size_t Count) noexcept
{
	std::uint32_t Distinct = 0;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		bool bSeen = false;
		for (std::size_t Previous = 0; Previous < Index; ++Previous)
		{
			if (Clusters[Previous].MeshKey == Clusters[Index].MeshKey)
			{
				bSeen = true;
				break;
			}
		}
		if (!bSeen)
		{
			++Distinct;
		}
	}
	return Distinct;
}

/// @brief 集群表里不同材质身份的个数（同一套零分配口径）。
[[nodiscard]] inline std::uint32_t CountDistinctMaterialKeys(const FPackedInstanceCluster* Clusters,
	std::size_t Count) noexcept
{
	std::uint32_t Distinct = 0;
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		bool bSeen = false;
		for (std::size_t Previous = 0; Previous < Index; ++Previous)
		{
			if (Clusters[Previous].MaterialKey == Clusters[Index].MaterialKey)
			{
				bSeen = true;
				break;
			}
		}
		if (!bSeen)
		{
			++Distinct;
		}
	}
	return Distinct;
}

} // namespace LevelInstancePackerDetail

/// @brief 从**已经归并好**的 `FLevelInstanceDesc` 反算统计（服务与 HUD 共用同一个口径）。
[[nodiscard]] inline FLevelInstancePackStats EvaluateLevelInstancePackStats(
	const FLevelInstanceDesc& Desc) noexcept
{
	FLevelInstancePackStats Stats;
	Stats.SourceInstanceCount = Desc.SourceInstanceCount;
	Stats.ClusterCount        = static_cast<std::uint32_t>(Desc.Clusters.size());

	for (const FPackedInstanceCluster& Cluster : Desc.Clusters)
	{
		Stats.PackedInstanceCount += Cluster.InstanceCount();
	}

	Stats.DistinctMeshCount = LevelInstancePackerDetail::CountDistinctMeshKeys(
		Desc.Clusters.data(), Desc.Clusters.size());
	Stats.DistinctMaterialCount = LevelInstancePackerDetail::CountDistinctMaterialKeys(
		Desc.Clusters.data(), Desc.Clusters.size());
	Stats.DroppedInstanceCount = (Desc.SourceInstanceCount > Stats.PackedInstanceCount)
		? (Desc.SourceInstanceCount - Stats.PackedInstanceCount)
		: 0u;
	Stats.CompressionRatio =
		LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);
	return Stats;
}

/// @brief 把一批 `(MeshKey, MaterialKey)` 同构的摆放归并成实例化集群。
///
/// @param Header       LevelInstance 的头部（身份 / 放置 / 数据层）。`InstanceGuid` 必须有效。
/// @param Placements  待归并的摆放（顺序任意：函数内部会做全序排序）。
/// @param Out         被整体替换：`Header` 的副本 + 归并出的 `Clusters` + 重新计算的
///                    `SourceInstanceCount` / `Bounds`。失败时保持调用方传进来的旧值不动。
/// @param OutStats    可选：归并统计（成功与失败都会被填成"本次尝试"的真实结果）。
/// @return `false`：`InstanceGuid` 无效、`Placements` 为空、或没有任何一条摆放能被归并。
[[nodiscard]] inline bool PackLevelInstanceClusters(const FLevelInstanceDesc& Header,
	std::span<const FLevelInstancePlacement> Placements, FLevelInstanceDesc& Out,
	FLevelInstancePackStats* OutStats = nullptr)
{
	FLevelInstancePackStats Stats;
	Stats.SourceInstanceCount = static_cast<std::uint32_t>(Placements.size());

	if (!Header.InstanceGuid.IsValid())
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	std::vector<const FLevelInstancePlacement*> Sorted;
	Sorted.reserve(Placements.size());
	for (const FLevelInstancePlacement& Placement : Placements)
	{
		const bool bFinite = Placement.Translation.IsFinite()
			&& Placement.RotationEulerRadians.IsFinite() && Placement.Scale.IsFinite();
		if (!Placement.MeshKey.IsValid() || !bFinite)
		{
			++Stats.DroppedInstanceCount;
			continue;
		}
		Sorted.push_back(&Placement);
	}

	/// @brief 组内全序：平移 → 旋转 → 缩放 → 实体 GUID（`(Mesh, Material)` 是分组键，不参与排序）。
	const auto Before = [](const FLevelInstancePlacement* Left,
							const FLevelInstancePlacement* Right) noexcept
	{
		if (Left->MeshKey != Right->MeshKey)
		{
			return Left->MeshKey < Right->MeshKey;
		}
		if (Left->MaterialKey != Right->MaterialKey)
		{
			return Left->MaterialKey < Right->MaterialKey;
		}
		if (Left->Translation.X != Right->Translation.X)
		{
			return Left->Translation.X < Right->Translation.X;
		}
		if (Left->Translation.Y != Right->Translation.Y)
		{
			return Left->Translation.Y < Right->Translation.Y;
		}
		if (Left->Translation.Z != Right->Translation.Z)
		{
			return Left->Translation.Z < Right->Translation.Z;
		}
		if (Left->RotationEulerRadians.X != Right->RotationEulerRadians.X)
		{
			return Left->RotationEulerRadians.X < Right->RotationEulerRadians.X;
		}
		if (Left->RotationEulerRadians.Y != Right->RotationEulerRadians.Y)
		{
			return Left->RotationEulerRadians.Y < Right->RotationEulerRadians.Y;
		}
		if (Left->RotationEulerRadians.Z != Right->RotationEulerRadians.Z)
		{
			return Left->RotationEulerRadians.Z < Right->RotationEulerRadians.Z;
		}
		if (Left->Scale.X != Right->Scale.X)
		{
			return Left->Scale.X < Right->Scale.X;
		}
		if (Left->Scale.Y != Right->Scale.Y)
		{
			return Left->Scale.Y < Right->Scale.Y;
		}
		if (Left->Scale.Z != Right->Scale.Z)
		{
			return Left->Scale.Z < Right->Scale.Z;
		}
		return Left->EntityGuid < Right->EntityGuid;
	};
	std::sort(Sorted.begin(), Sorted.end(), Before);

	if (Sorted.empty())
	{
		if (OutStats != nullptr)
		{
			*OutStats = Stats;
		}
		return false;
	}

	FLevelInstanceDesc Packed = Header;
	Packed.Clusters.clear();

	FBox3d Bounds{};
	bool   bHasBounds = false;

	std::size_t Begin = 0;
	while (Begin < Sorted.size())
	{
		std::size_t End = Begin + 1;
		while (End < Sorted.size() && Sorted[End]->MeshKey == Sorted[Begin]->MeshKey
			&& Sorted[End]->MaterialKey == Sorted[Begin]->MaterialKey)
		{
			++End;
		}

		FPackedInstanceCluster Cluster;
		Cluster.MeshKey     = Sorted[Begin]->MeshKey;
		Cluster.MaterialKey = Sorted[Begin]->MaterialKey;

		// 集群原点 = 组内平移的逐分量最小值：相对坐标因此非负且最小，f32 精度最好。
		Cluster.Origin = Sorted[Begin]->Translation;
		for (std::size_t Index = Begin; Index < End; ++Index)
		{
			const FVec3d& Translation = Sorted[Index]->Translation;
			Cluster.Origin.X         = std::min(Cluster.Origin.X, Translation.X);
			Cluster.Origin.Y         = std::min(Cluster.Origin.Y, Translation.Y);
			Cluster.Origin.Z         = std::min(Cluster.Origin.Z, Translation.Z);
		}

		const std::size_t GroupCount = End - Begin;
		Cluster.RelativeTranslations.reserve(GroupCount);
		Cluster.RelativeRotations.reserve(GroupCount);
		Cluster.RelativeScales.reserve(GroupCount);

		for (std::size_t Index = Begin; Index < End; ++Index)
		{
			const FLevelInstancePlacement& Placement = *Sorted[Index];

			// 先减（double 域）后收窄（一次 f32）：与 `FWorldOriginState::ToRelativeFloat` 同一条纪律。
			Cluster.RelativeTranslations.push_back(FVec3{
				static_cast<float>(Placement.Translation.X - Cluster.Origin.X),
				static_cast<float>(Placement.Translation.Y - Cluster.Origin.Y),
				static_cast<float>(Placement.Translation.Z - Cluster.Origin.Z) });
			Cluster.RelativeRotations.push_back(FVec3{
				static_cast<float>(Placement.RotationEulerRadians.X),
				static_cast<float>(Placement.RotationEulerRadians.Y),
				static_cast<float>(Placement.RotationEulerRadians.Z) });
			Cluster.RelativeScales.push_back(FVec3{ static_cast<float>(Placement.Scale.X),
				static_cast<float>(Placement.Scale.Y), static_cast<float>(Placement.Scale.Z) });

			const FBox3d PointBox{ Placement.Translation, Placement.Translation };
			if (!bHasBounds)
			{
				Bounds     = PointBox;
				bHasBounds = true;
			}
			else
			{
				Bounds.Encapsulate(PointBox);
			}
		}

		Packed.Clusters.push_back(std::move(Cluster));
		Begin = End;
	}

	Packed.SourceInstanceCount = Stats.SourceInstanceCount;
	if (!Header.Bounds.IsValid() && bHasBounds)
	{
		Packed.Bounds = Bounds;
	}

	Stats.PackedInstanceCount = Stats.SourceInstanceCount - Stats.DroppedInstanceCount;
	Stats.ClusterCount        = static_cast<std::uint32_t>(Packed.Clusters.size());
	Stats.DistinctMeshCount   = LevelInstancePackerDetail::CountDistinctMeshKeys(
		Packed.Clusters.data(), Packed.Clusters.size());
	Stats.DistinctMaterialCount = LevelInstancePackerDetail::CountDistinctMaterialKeys(
		Packed.Clusters.data(), Packed.Clusters.size());
	Stats.CompressionRatio =
		LevelInstanceCompressionRatio(Stats.PackedInstanceCount, Stats.ClusterCount);

	Out = std::move(Packed);
	if (OutStats != nullptr)
	{
		*OutStats = Stats;
	}
	return true;
}

} // namespace Maho
