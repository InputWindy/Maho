#include "WorldStreamingBridge.h"

#include <Components/StandardComponents.h>
#include <GameWorld/EntityEditContract.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <limits>
#include <string_view>
#include <utility>

namespace Maho::WorldDetail
{
namespace
{

/// @brief `PackageEntityIndex` 的"不是来自 `.mentity`"哨兵。
constexpr std::size_t KNoPackageEntity = std::numeric_limits<std::size_t>::max();

/// @brief 网格名解析失败时的下标值（"这个包没有声明这个名字的网格"）。
///
/// 成员 `ResolveGridIndex` 的返回类型是 `std::uint32_t`（`WorldStreamingBridge.h` 的既有签名），所以
/// 失败用**哨兵值**表达，和 `KInvalidMeshId` / `KNoPackageEntity` 同一个约定：它一定不小于网格数量，
/// 任何 `Index < Grids.size()` 的判断都会把它挡在外面，因此它不可能被误当成一个合法网格。
constexpr std::uint32_t KInvalidGridIndex = std::numeric_limits<std::uint32_t>::max();

/// @brief 网格名 → 网格下标。**本文件里唯一的一处网格名解析。**
///
/// 语义（三条，缺一不可）：
///   1. **空名字 = 包的默认网格**，取 `Grids` 的**第一个** —— 网格的声明顺序就是 manifest 的显式
///      顺序（`WorldDocumentLoader` 按文档顺序装入），因此"默认网格"由数据决定，不再按名字认
///      `"MainArch"`。一个包想换默认网格，改文档里的顺序即可，不需要改一行代码。
///   2. **有名字就精确匹配**，匹配不到返回 `KInvalidGridIndex`。
///   3. **失败不兜底。** 旧实现在这里退回 `"MainArch"`、再退回下标 `0`：把一条声明了未知网格的实例
///      静默塞进另一个层，正是"实例出现在它不该出现的 cell 里 / 世界有洞"的来源。调用方必须跳过它
///      并把条数报出来（`Mount` 与 `RegisterPackageCells` 各计一次）。
[[nodiscard]] std::uint32_t FindGridIndex(const std::vector<FGridDesc>& Grids,
	std::string_view GridName) noexcept
{
	if (Grids.empty())
	{
		return KInvalidGridIndex;
	}
	if (GridName.empty())
	{
		return 0u; // 默认网格 == manifest 声明的第一个网格
	}
	for (std::uint32_t Index = 0; Index < static_cast<std::uint32_t>(Grids.size()); ++Index)
	{
		if (Grids[Index].Name == GridName)
		{
			return Index;
		}
	}
	return KInvalidGridIndex;
}

/// @brief 层 L 的格边长（与第 3 层的推导保持一致；这里是它唯一的消费点）。
[[nodiscard]] double CellSizeAtLevel(const FGridDesc& Grid, std::int32_t Level) noexcept
{
	if (!(Grid.CellSize > 0.0) || Level < 0 || Level > 31)
	{
		return Grid.CellSize;
	}
	return Grid.CellSize * static_cast<double>(std::uint64_t{ 1 } << static_cast<unsigned>(Level));
}

/// @brief 世界坐标 → 层 `L` 的格坐标。
[[nodiscard]] std::int64_t QuantizeComponent(double Coordinate, double CellSize, double Origin) noexcept
{
	if (!std::isfinite(Coordinate) || !(CellSize > 0.0))
	{
		return 0;
	}
	const double Relative = Coordinate - Origin;
	const double Index    = std::floor(Relative / CellSize);
	if (!std::isfinite(Index))
	{
		return 0;
	}
	return static_cast<std::int64_t>(std::clamp(Index, -4.0e15, 4.0e15));
}

} // namespace

CWorldStreamingBridge::CWorldStreamingBridge(IECSRegistry& InRegistry,
	IWorldPartitionService& InPartition, FLoadedWorldPackage& InPackage,
	CEntityGuidRegistry& InGuidRegistry)
	: Registry(InRegistry)
	, Partition(InPartition)
	, Package(InPackage)
	, GuidRegistry(InGuidRegistry)
{
	if (Package.WorldBounds.IsValid())
	{
		CellMinZ = Package.WorldBounds.Min.Z - 1.0;
		CellMaxZ = Package.WorldBounds.Max.Z + 1.0;
	}
}

std::uint32_t CWorldStreamingBridge::ResolveGridIndex(std::string_view GridName) const
{
	// 唯一的实现是文件级的 `FindGridIndex`（见那里的三条语义）。这个成员只是"头文件已声明的入口"，
	// 两个调用方（`Mount` 的两条循环、`RegisterPackageCells`）走的都是同一份逻辑，不再各写一遍。
	return FindGridIndex(Package.Grids, GridName);
}

std::int32_t CWorldStreamingBridge::ResolveHlodLayerIndex(std::string_view GridName) const
{
	// 匹配的是**服务里真的注册成功**的层表（`Mount` 会先用本包的 `HlodLayers` 注册），因此这里
	// 返回的下标一定可以被 `RegisterCell` 接受；注册失败的层不会把 cell 拖下水。
	const std::span<const FHlodLayerDesc> Layers = Partition.GetHlodLayers();
	if (Layers.empty())
	{
		return -1;
	}
	for (std::size_t Index = 0; Index < Layers.size(); ++Index)
	{
		if (Layers[Index].GridName.empty() || Layers[Index].GridName == GridName)
		{
			return static_cast<std::int32_t>(Index);
		}
	}
	return -1;
}

std::uint64_t CWorldStreamingBridge::MaskOfLayerNames(const std::vector<std::string>& Names) const{
	std::uint64_t Mask = 0;
	for (const std::string& Name : Names)
	{
		for (const FDataLayerDesc& Layer : Package.DataLayers)
		{
			// W0.6: the cell mask is 64 bits wide -- every addressable `LayerBit` (0..63) participates. The
			// old `< 32u` guard silently dropped bits 32..63, i.e. a correctly configured layer never applied.
			if (Layer.Name == Name && Layer.LayerBit < 64u)
			{
				Mask |= (std::uint64_t{ 1 } << Layer.LayerBit);
			}
		}
	}
	return Mask;
}

FCellKey CWorldStreamingBridge::CellKeyOfPosition(std::uint32_t GridIndex,
	const FVec3d& Position) const
{
	FCellKey Key;
	Key.GridIndex = GridIndex;
	Key.Level     = 0;
	if (GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
	{
		const FGridDesc& Grid = Package.Grids[GridIndex];
		const double     Size = CellSizeAtLevel(Grid, 0);
		Key.CoordX = QuantizeComponent(Position.X, Size, Grid.OriginX);
		Key.CoordY = QuantizeComponent(Position.Y, Size, Grid.OriginY);
	}
	return Key;
}

FBox3d CWorldStreamingBridge::CellBoundsOfKey(std::uint32_t GridIndex, std::int64_t CoordX,
	std::int64_t CoordY) const
{
	FBox3d Bounds{ FVec3d{ 0.0, 0.0, CellMinZ }, FVec3d{ 0.0, 0.0, CellMaxZ } };
	if (GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
	{
		const FGridDesc& Grid = Package.Grids[GridIndex];
		const double     Size = CellSizeAtLevel(Grid, 0);
		const double     MinX = Grid.OriginX + static_cast<double>(CoordX) * Size;
		const double     MinY = Grid.OriginY + static_cast<double>(CoordY) * Size;
		Bounds.Min.X = MinX;
		Bounds.Min.Y = MinY;
		Bounds.Max.X = MinX + Size;
		Bounds.Max.Y = MinY + Size;
	}
	return Bounds;
}

CWorldStreamingBridge::FCellContent* CWorldStreamingBridge::AcquireCell(const FCellKey& Key,
	std::uint64_t DataLayerMask)
{
	const auto Existing = Contents.find(Key);
	if (Existing != Contents.end())
	{
		return &Existing->second;
	}

	// 服务可能已经先注册过这个格（`RegisterLevelInstance` 会自动落格）。此时只补本地的内容槽，
	// **不**重复注册（重复 key 会被服务拒绝，而且会把一个合法的格误判成失败）。
	if (Partition.FindCell(Key) == nullptr)
	{
		FCellDescriptor Desc;
		Desc.Key           = Key;
		Desc.Bounds        = CellBoundsOfKey(Key.GridIndex, Key.CoordX, Key.CoordY);
		Desc.DataLayerMask = DataLayerMask;
		Desc.LoadType      = ECellLoadType::Spatial;
		Desc.InstanceCount = 0;
		Desc.ActionCount   = 0;
		Desc.Priority      = 0;

		// Wave 2C：把"这个网格属于哪一档 HLOD"声明给服务，代理 cell 由服务自动推导并注册。
		std::string_view GridName;
		if (Key.GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
		{
			GridName = Package.Grids[Key.GridIndex].Name;
		}
		Desc.HlodLayerIndex = ResolveHlodLayerIndex(GridName);

		if (!Partition.RegisterCell(Desc))
		{
			return nullptr; // 网格越界 / 包围盒不一致：这条内容无处安放，调用方跳过它
		}
	}

	FCellContent Content;
	Content.Key = Key;
	const auto Result = Contents.emplace(Key, std::move(Content));
	return &Result.first->second;
}

FEntity CWorldStreamingBridge::SpawnEntity(const FEntityGuid& Guid, const FVec3d& Translation,
	const FVec3d& RotationRadians, const FVec3d& Scale, const FAssetGuid& MeshGuid,
	const std::array<FAssetGuid, 4>& MaterialSlotGuids, std::uint32_t MaterialSlotCount)
{
	FTransformComponent Transform;

	// D2：相对当前世界原点。f32 在这个域里的 ulp 是毫米级；写绝对坐标会立刻掉精度。
	const FVec3 Relative = Partition.ToRelative(Translation);
	Transform.Position = Relative;
	Transform.RotationEuler = FVec3{ static_cast<float>(RotationRadians.X),
		static_cast<float>(RotationRadians.Y), static_cast<float>(RotationRadians.Z) };
	Transform.Scale = FVec3{ static_cast<float>(Scale.X), static_cast<float>(Scale.Y),
		static_cast<float>(Scale.Z) };

	FEntity Entity{};
	if (MeshGuid.IsValid())
	{
		// 持久身份进组件；`MeshId` 保持内建缺省值，渲染侧必须经 `MeshAssetGuid` 重新解析（这正是
		// `SpawnPrefab` / `.mscene` 的既有路径）。无渲染器的 CLI 进程里这个字段从不被读取。
		FMeshRenderComponent Mesh;
		Mesh.bVisible           = true;
		Mesh.MeshAssetGuid      = MeshGuid;
		Mesh.MaterialSlotGuids  = MaterialSlotGuids;
		Mesh.MaterialSlotCount  = MaterialSlotCount;
		Entity = Registry.CreateEntity<FTransformComponent, FMeshRenderComponent>(Transform, Mesh);
	}
	else
	{
		Entity = Registry.CreateEntity<FTransformComponent>(Transform);
	}

	if (Entity.IsValid() && Guid.IsValid())
	{
		// A streamed-in entity is a project object from the moment it materialises: it gets its persistent
		// identity AND its first edit revision in one call (T08), exactly like an imported instance.
		(void)GuidRegistry.Register(Guid, Entity, KInitialEntityEditRevision);
	}
	return Entity;
}

bool CWorldStreamingBridge::Mount(std::string* OutError)
{
	// 每次挂载都是"换世界"：分区状态、实体、GUID 表全部从头开始，避免上一份内容残留。
	ReleaseAll();
	Contents.clear();
	GuidRegistry.Reset();
	ClusterEntityCount   = 0;
	BatchRegisterCount   = 0;
	BatchUnregisterCount = 0;

	Partition.Reset();
	Partition.ConfigureLwc(Package.TileSize, Package.TileSize * 0.5);

	if (Package.Grids.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = "MountWorldPartitionStreaming: the package declares no grid";
		}
		return false;
	}

	for (const FGridDesc& Grid : Package.Grids)
	{
		if (!Partition.RegisterGrid(Grid))
		{
			if (OutError != nullptr)
			{
				*OutError = "MountWorldPartitionStreaming: grid '" + Grid.Name
					+ "' was rejected (duplicate name, non-positive cell size, or a loading range "
					  "smaller than the cell)";
			}
			return false;
		}
	}

	// 数据层按拓扑顺序注册（父层先于子层），因此这里按包内的声明顺序注册即可；失败只影响该层。
	for (const FDataLayerDesc& Layer : Package.DataLayers)
	{
		(void)Partition.RegisterDataLayer(Layer);
	}

	// ── Wave 2C：HLOD 层必须**先于** cell 注册（cell 的 `HlodLayerIndex` 是要校验的下标）。──────
	for (const FHlodLayerDesc& Layer : Package.HlodLayers)
	{
		(void)Partition.RegisterHlodLayer(Layer);
	}

	// ── Wave 2C：LevelInstance 先落格（服务会自动注册它的 cell），随后本类再补内容槽。────────
	for (const FLevelInstanceDesc& Instance : Package.LevelInstances)
	{
		(void)Partition.RegisterLevelInstance(Instance);
	}

	// GCC/Clang 的 `std::array` 之外的确定性：`.mentity` 与 manifest 实例各走一遍，顺序即包内顺序。
	//
	// 网格解析失败（声明了一个本包没有的名字）的条目**跳过并计数**：见 `FindGridIndex`。计数在两条循环
	// 结束后合成一行日志，因此"某个网格名写错了"是一条可观测的事实，而不是一屏沉默的丢实例。
	std::size_t SkippedUnknownGrid = 0;
	for (std::size_t Index = 0; Index < Package.Entities.size(); ++Index)
	{
		const FWorldEntityRecord& Record = Package.Entities[Index];
		const std::uint32_t GridIndex = ResolveGridIndex(Record.GridName);
		if (GridIndex == KInvalidGridIndex)
		{
			++SkippedUnknownGrid;
			continue;
		}
		const FCellKey Key = CellKeyOfPosition(GridIndex, Record.Translation);
		if (FCellContent* Content = AcquireCell(Key, MaskOfLayerNames(Record.DataLayerNames)))
		{
			Content->EntityIndices.push_back(Index);
		}
	}

	for (std::size_t Index = 0; Index < Package.Manifest.Instances.size(); ++Index)
	{
		const FWorldManifestInstanceDesc& Instance = Package.Manifest.Instances[Index];
		const std::uint32_t GridIndex = ResolveGridIndex(Instance.GridName);
		if (GridIndex == KInvalidGridIndex)
		{
			++SkippedUnknownGrid;
			continue;
		}
		const FCellKey Key = CellKeyOfPosition(GridIndex, Instance.Translation);

		std::vector<std::string> LayerNames;
		if (!Instance.DataLayer.empty())
		{
			LayerNames.push_back(Instance.DataLayer);
		}
		if (FCellContent* Content = AcquireCell(Key, MaskOfLayerNames(LayerNames)))
		{
			Content->InstanceIndices.push_back(Index);
		}
	}
	if (SkippedUnknownGrid > 0u)
	{
		MAHO_LOG_WARN("GameWorld",
			"MountWorldPartitionStreaming: {} instance(s) skipped -- their gridName is not declared by "
			"this package's grid list", SkippedUnknownGrid);
	}

	// ── Wave 2C：每个 LevelInstance 挂到它所属的 cell 上（激活时按集群批量实例化）。────────────
	for (std::size_t Index = 0; Index < Package.LevelInstances.size(); ++Index)
	{
		const FLevelInstanceDesc& Instance = Package.LevelInstances[Index];
		if (!Instance.InstanceGuid.IsValid())
		{
			continue;
		}
		const FCellKey Key = Partition.GetLevelInstanceCellKey(Instance.InstanceGuid);
		if (FCellContent* Content = AcquireCell(Key, Instance.DataLayerMask))
		{
			Content->LevelInstanceIndices.push_back(Index);
		}
	}

	Partition.SetActivationSink(this);
	Package.RegisteredCellCount = Contents.size();
	return true;
}

std::size_t CWorldStreamingBridge::CompletePendingLoads()
{
	std::size_t Completed = 0;
	for (auto& Pair : Contents)
	{
		FCellContent& Content = Pair.second;
		if (!Content.bLoaded)
		{
			continue;
		}
		// 只推进仍在 `Loading` 的 cell：已经 `Loaded` / `Activated` 的重复上报是无害的 no-op。
		if (Partition.GetCellState(Content.Key) != ECellStateType::Loading)
		{
			continue;
		}
		if (Partition.NotifyCellLoaded(Content.Key))
		{
			++Completed;
		}
	}
	return Completed;
}

bool CWorldStreamingBridge::OnCellLoadRequested(const FCellKey& Key, const FCellDescriptor& Desc)
{
	const auto Found = Contents.find(Key);
	if (Found == Contents.end())
	{
		// Wave 2C：HLOD 代理 cell 的"内容"是 Cooker 产出的合并网格，不在包文档里。它照样要走完
		// Loading → Loaded → Activated 的两次泵，只是这里不需要任何实体：记账即为就绪。
		if (!Desc.bHlodProxy)
		{
			return false; // 不是本包登记过的 cell：拒绝，让状态机留在 Unloaded
		}
		FCellContent Content;
		Content.Key = Key;
		const auto Inserted = Contents.emplace(Key, std::move(Content));
		Inserted.first->second.bLoaded = true;
		return true;
	}
	Found->second.bLoaded = true;
	return true;
}

bool CWorldStreamingBridge::OnCellActivateRequested(const FCellKey& Key, const FCellDescriptor& Desc)
{
	(void)Desc;

	// Wave 2C：代理上台不创建实体（合并网格由 HLOD 管线产出）。可见性已经由第 3 层的两个相位
	// 与真身严格分相，因此这里的回答只需要是"可以"。
	if (Desc.bHlodProxy)
	{
		const auto Found = Contents.find(Key);
		if (Found == Contents.end())
		{
			return false; // 连"内容就绪"都没记过账：说明本帧顺序被打乱了，宁可拒绝
		}
		return Found->second.bLoaded;
	}

	const auto Found = Contents.find(Key);
	if (Found == Contents.end())
	{
		return false;
	}
	FCellContent& Content = Found->second;
	if (!Content.bLoaded)
	{
		return false; // 内容都还没就绪：不允许可见
	}

	// idempotent：已经物化过就不再重复创建（状态机的 Activate 只会从 Loaded 出发，这里只是保险）。
	if (!Content.Spawned.empty() || !Content.ClusterEntities.empty())
	{
		return true;
	}

	Content.Spawned.reserve(Content.EntityIndices.size() + Content.InstanceIndices.size());

	for (const std::size_t Index : Content.EntityIndices)
	{
		if (Index >= Package.Entities.size())
		{
			continue;
		}
		FWorldEntityRecord& Record = Package.Entities[Index];
		const FEntity Entity = SpawnEntity(Record.EntityGuid, Record.Translation,
			Record.RotationEulerRadians, Record.Scale, Record.MeshAssetGuid,
			Record.MaterialSlotGuids, Record.MaterialSlotCount);
		if (!Entity.IsValid())
		{
			continue;
		}
		Record.Entity = Entity;
		Content.Spawned.push_back(FSpawnedEntity{ Entity, Record.EntityGuid, Index });
	}

	for (const std::size_t Index : Content.InstanceIndices)
	{
		if (Index >= Package.Manifest.Instances.size())
		{
			continue;
		}
		const FWorldManifestInstanceDesc& Instance = Package.Manifest.Instances[Index];
		const FEntity Entity = SpawnEntity(Instance.EntityGuid, Instance.Translation,
			Instance.RotationEulerRadians, Instance.Scale, Instance.MeshAssetGuid,
			Instance.MaterialSlotGuids, Instance.MaterialSlotCount);
		if (!Entity.IsValid())
		{
			continue;
		}
		Content.Spawned.push_back(FSpawnedEntity{ Entity, Instance.EntityGuid, KNoPackageEntity });
	}

	// Wave 2C：本 cell 的 LevelInstance 集群**批量**注册（每集群一个实体，而不是每实例一个）。
	RegisterCellClusters(Content);
	return true;
}

void CWorldStreamingBridge::RegisterCellClusters(FCellContent& Content)
{
	for (const std::size_t InstanceIndex : Content.LevelInstanceIndices)
	{
		if (InstanceIndex >= Package.LevelInstances.size())
		{
			continue;
		}
		const FLevelInstanceDesc& Instance = Package.LevelInstances[InstanceIndex];

		for (std::size_t ClusterIndex = 0; ClusterIndex < Instance.Clusters.size(); ++ClusterIndex)
		{
			const FPackedInstanceCluster& Cluster = Instance.Clusters[ClusterIndex];
			if (!Cluster.IsValid())
			{
				continue;
			}

			// 一个集群 = 一个实体（"批量注册"的单位）。逐实例的 f32 变换留在集群记录里，渲染侧拿
			// `(InstanceGuid, ClusterIndex)` 就能取到全部实例矩阵去做 instancing。
			const FEntityGuid ClusterGuid = FEntityGuid::FromName(
				Instance.InstanceGuid.ToString() + "#cluster", ClusterIndex);

			const FAssetGuid MeshGuid{ Cluster.MeshKey.High, Cluster.MeshKey.Low };
			std::array<FAssetGuid, 4> Materials{};
			Materials[0] = FAssetGuid{ Cluster.MaterialKey.High, Cluster.MaterialKey.Low };

			const FEntity Entity = SpawnEntity(ClusterGuid, Cluster.Origin, FVec3d{},
				FVec3d{ 1.0, 1.0, 1.0 }, MeshGuid, Materials,
				Cluster.MaterialKey.IsValid() ? 1u : 0u);
			if (!Entity.IsValid())
			{
				continue;
			}
			Content.ClusterEntities.push_back(Entity);
			++ClusterEntityCount;
		}
	}
	if (!Content.ClusterEntities.empty())
	{
		++BatchRegisterCount;
	}
}

void CWorldStreamingBridge::DestroyCellClusters(FCellContent& Content)
{
	if (Content.ClusterEntities.empty())
	{
		return;
	}
	for (const FEntity Entity : Content.ClusterEntities)
	{
		if (!Entity.IsValid())
		{
			continue;
		}
		(void)GuidRegistry.UnregisterEntity(Entity);
		(void)Registry.DestroyEntity(Entity);
		if (ClusterEntityCount > 0u)
		{
			--ClusterEntityCount;
		}
	}
	Content.ClusterEntities.clear();
	++BatchUnregisterCount;
}

void CWorldStreamingBridge::DestroyCellEntities(FCellContent& Content)
{
	// 先批量收掉集群（一次调用一个计数），再逐个收实例。
	DestroyCellClusters(Content);

	for (const FSpawnedEntity& Spawned : Content.Spawned)
	{
		if (Spawned.PackageEntityIndex != KNoPackageEntity
			&& Spawned.PackageEntityIndex < Package.Entities.size())
		{
			Package.Entities[Spawned.PackageEntityIndex].Entity = FEntity{};
		}
		if (Spawned.Entity.IsValid())
		{
			(void)GuidRegistry.UnregisterEntity(Spawned.Entity);
			(void)Registry.DestroyEntity(Spawned.Entity);
		}
	}
	Content.Spawned.clear();
}

void CWorldStreamingBridge::OnCellDeactivateRequested(const FCellKey& Key)
{
	const auto Found = Contents.find(Key);
	if (Found == Contents.end())
	{
		return;
	}
	// 只销毁实体，`bLoaded` 保持：cell 仍在内存里，重新靠近时只需再 Activate 一次。
	DestroyCellEntities(Found->second);
}

void CWorldStreamingBridge::OnCellUnloadRequested(const FCellKey& Key)
{
	const auto Found = Contents.find(Key);
	if (Found == Contents.end())
	{
		return;
	}
	DestroyCellEntities(Found->second);
	Found->second.bLoaded = false;
}

void CWorldStreamingBridge::ReleaseAll()
{
	for (auto& Pair : Contents)
	{
		DestroyCellEntities(Pair.second);
		Pair.second.bLoaded = false;
	}
}

std::size_t CWorldStreamingBridge::GetSpawnedEntityCount() const noexcept
{
	return GuidRegistry.GetCount();
}

std::size_t CWorldStreamingBridge::GetCellCount() const noexcept
{
	return Contents.size();
}

std::size_t CWorldStreamingBridge::RegisterPackageCells(IWorldPartitionService& Service,
	const FLoadedWorldPackage& Package)
{
	// 网格：重名 / 非法规格由服务自己拒绝；这里只关心"最多注册一次"。
	for (const FGridDesc& Grid : Package.Grids)
	{
		(void)Service.RegisterGrid(Grid);
	}
	for (const FDataLayerDesc& Layer : Package.DataLayers)
	{
		(void)Service.RegisterDataLayer(Layer);
	}

	std::size_t Registered = 0;

	// 网格名解析**复用** `FindGridIndex`（与 `Mount` 同一份逻辑，唯一实现），不再在下面另写一份
	// "找不到就退回 MainArch / 0" 的表。解析失败的实例在这里同样跳过并计数。
	std::size_t SkippedUnknownGrid = 0;

	// 一个 key 只注册一次：同一格内的多条实例共享同一条 cell 描述。
	std::map<FCellKey, std::uint64_t> LayerMasks;

	const auto RegisterKey = [&Service, &Package, &LayerMasks, &Registered](const FCellKey& Key,
								std::uint64_t Mask)
	{
		if (const auto Existing = LayerMasks.find(Key); Existing != LayerMasks.end())
		{
			Existing->second |= Mask;
			return;
		}
		LayerMasks.emplace(Key, Mask);

		FBox3d Bounds{ FVec3d{ 0.0, 0.0, -1000.0 }, FVec3d{ 0.0, 0.0, 1000.0 } };
		if (Package.WorldBounds.IsValid())
		{
			Bounds.Min.Z = Package.WorldBounds.Min.Z - 1.0;
			Bounds.Max.Z = Package.WorldBounds.Max.Z + 1.0;
		}
		if (Key.GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
		{
			const FGridDesc& Grid = Package.Grids[Key.GridIndex];
			const double     Size = CellSizeAtLevel(Grid, Key.Level);
			const double     MinX = Grid.OriginX + static_cast<double>(Key.CoordX) * Size;
			const double     MinY = Grid.OriginY + static_cast<double>(Key.CoordY) * Size;
			Bounds.Min.X = MinX;
			Bounds.Min.Y = MinY;
			Bounds.Max.X = MinX + Size;
			Bounds.Max.Y = MinY + Size;
		}

		FCellDescriptor Desc;
		Desc.Key           = Key;
		Desc.Bounds        = Bounds;
		Desc.DataLayerMask = Mask;
		Desc.LoadType      = ECellLoadType::Spatial;
		if (Service.RegisterCell(Desc))
		{
			++Registered;
		}
	};

	const auto MaskOf = [&Package](const std::vector<std::string>& Names)
	{
		std::uint64_t Mask = 0;
		for (const std::string& Name : Names)
		{
			for (const FDataLayerDesc& Layer : Package.DataLayers)
			{
				if (Layer.Name == Name && Layer.LayerBit < 64u)
				{
					Mask |= (std::uint64_t{ 1 } << Layer.LayerBit);
				}
			}
		}
		return Mask;
	};

	for (const FWorldEntityRecord& Record : Package.Entities)
	{
		const std::uint32_t GridIndex = FindGridIndex(Package.Grids, Record.GridName);
		if (GridIndex == KInvalidGridIndex)
		{
			++SkippedUnknownGrid;
			continue;
		}
		FCellKey Key;
		Key.GridIndex = GridIndex;
		Key.Level     = 0;
		if (GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
		{
			const FGridDesc& Grid = Package.Grids[GridIndex];
			const double     Size = CellSizeAtLevel(Grid, 0);
			Key.CoordX = QuantizeComponent(Record.Translation.X, Size, Grid.OriginX);
			Key.CoordY = QuantizeComponent(Record.Translation.Y, Size, Grid.OriginY);
		}
		RegisterKey(Key, MaskOf(Record.DataLayerNames));
	}

	for (const FWorldManifestInstanceDesc& Instance : Package.Manifest.Instances)
	{
		const std::uint32_t GridIndex = FindGridIndex(Package.Grids, Instance.GridName);
		if (GridIndex == KInvalidGridIndex)
		{
			++SkippedUnknownGrid;
			continue;
		}
		FCellKey Key;
		Key.GridIndex = GridIndex;
		Key.Level     = 0;
		if (GridIndex < static_cast<std::uint32_t>(Package.Grids.size()))
		{
			const FGridDesc& Grid = Package.Grids[GridIndex];
			const double     Size = CellSizeAtLevel(Grid, 0);
			Key.CoordX = QuantizeComponent(Instance.Translation.X, Size, Grid.OriginX);
			Key.CoordY = QuantizeComponent(Instance.Translation.Y, Size, Grid.OriginY);
		}
		std::vector<std::string> Names;
		if (!Instance.DataLayer.empty())
		{
			Names.push_back(Instance.DataLayer);
		}
		RegisterKey(Key, MaskOf(Names));
	}
	if (SkippedUnknownGrid > 0u)
	{
		MAHO_LOG_WARN("GameWorld",
			"{} instance(s) not registered into any cell -- their gridName is not declared by this "
			"package's grid list", SkippedUnknownGrid);
	}

	return Registered;
}

FWorldStreamingProgress CWorldStreamingBridge::GetProgress(std::uint32_t LastFrameActions) const
{
	FWorldStreamingProgress Progress;
	Progress.LastFrameActions   = LastFrameActions;
	Progress.SpawnedEntityCount = GuidRegistry.GetCount();
	Progress.TotalInstanceCount = Package.TotalInstanceCount;

	const FWorldPartitionStats Stats = Partition.GetStats();
	Progress.LoadingCells   = Stats.LoadingCount;
	Progress.LoadedCells    = Stats.LoadedCount;
	Progress.ActivatedCells = Stats.ActivatedCount;
	Progress.UnloadedCells  = Stats.UnloadedCount;

	// Wave 2C：HLOD 代理永远与真身互斥，因此"完成"必须按**真身 cell** 的口径算，
	// 否则一个有远景代理的世界永远报 `bComplete == false`。
	const std::uint32_t RealCellCount = (Stats.CellCount > Stats.HlodProxyCellCount)
		? (Stats.CellCount - Stats.HlodProxyCellCount)
		: 0u;
	const std::uint32_t RealActivatedCount = (Stats.ActivatedCount > Stats.HlodProxyActivatedCount)
		? (Stats.ActivatedCount - Stats.HlodProxyActivatedCount)
		: 0u;
	Progress.bComplete = RealCellCount > 0u && RealActivatedCount == RealCellCount;
	return Progress;
}

FWorldStreamingClusterStats CWorldStreamingBridge::GetClusterStats() const
{
	FWorldStreamingClusterStats Stats;

	// HLOD 的真相在决策层（服务）手里：代理有多少档、有几档在台上、切换过多少次。
	const FWorldPartitionStats PartitionStats = Partition.GetStats();
	Stats.HlodLayerCount          = PartitionStats.HlodLayerCount;
	Stats.HlodProxyCellCount      = PartitionStats.HlodProxyCellCount;
	Stats.HlodProxyActivatedCount = PartitionStats.HlodProxyActivatedCount;
	Stats.HlodFailoverCount       = PartitionStats.HlodFailoverCount;
	Stats.HlodRollbackCount       = PartitionStats.HlodRollbackCount;

	Stats.LevelInstanceCount = static_cast<std::uint32_t>(Package.LevelInstances.size());

	std::uint32_t PackedInstances = 0;
	std::uint32_t Clusters        = 0;
	for (const FLevelInstanceDesc& Instance : Package.LevelInstances)
	{
		Stats.SourceInstanceCount += Instance.SourceInstanceCount;
		Clusters += static_cast<std::uint32_t>(Instance.Clusters.size());
		for (const FPackedInstanceCluster& Cluster : Instance.Clusters)
		{
			PackedInstances += Cluster.InstanceCount();
		}
	}
	Stats.ClusterCount = Clusters;
	Stats.CompressionRatio = LevelInstanceCompressionRatio(PackedInstances, Clusters);

	// 集群实体与批量注册 / 卸载的真相在本类手里（它们是 ECS 动作，不是决策）。
	Stats.ClusterEntityCount   = ClusterEntityCount;
	Stats.BatchRegisterCount   = BatchRegisterCount;
	Stats.BatchUnregisterCount = BatchUnregisterCount;
	return Stats;
}

} // namespace Maho::WorldDetail
