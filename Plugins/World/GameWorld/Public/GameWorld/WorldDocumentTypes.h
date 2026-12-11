/// @file
/// @brief Wave A 世界文档的**纯值**描述：`.mworld` + `Regions/*/Entities/*.mentity` +
///        `Regions/*/Clusters/*.mcluster` + `Layers/*.mlayer` + `world_scene_manifest.json` +
///        `WorldFX/*.mworldfx.json` + `benchmark_cameras.json` 的加载结果。
///
/// 这一层只描述"磁盘上写了什么"，不含任何策略：哪一格该不该加载、什么时候卸载，全部由第 3 层
/// `IWorldPartitionService` 决定；把决策翻译成 ECS 实体则是 `IGameWorld::PumpWorldStreaming` 的事。
///
/// 单位约定（与 `docs/WORLD_PARTITION_ARCHITECTURE.md` §1.1 一致）：
///   - 位置 / 尺寸：**米**，`double`（D1 授权域）；
///   - 旋转：磁盘上的 `.mentity` / `.mworldfx.json` 是**度**，加载时一次性换算成 `FTransformComponent`
///     需要的**弧度**；`world_scene_manifest.json` 用顶层 `"rotationUnits"` 显式声明（缺省 `degrees`）；
///   - 贴图 / 材质 / 网格身份：`FAssetGuid`（资产层），实体身份：`FEntityGuid`（分区层）。
///
/// 命名红线：所有分类枚举与分类字段一律 `Type` 后缀。
#pragma once

#include <Asset/IAsset.h>
#include <ECS/IECS.h>
#include <WorldPartition/WorldPartitionTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace Maho
{

/// @brief 光源分类（与 UE 的 Directional / Point / Spot / Rect / Sky 五类对齐）。
enum class ELightType : std::uint8_t
{
	Directional = 0,
	Point       = 1,
	Spot        = 2,
	Rect        = 3,
	Sky         = 4,
};

/// @brief 贴图用途分类（决定材质槽位绑定）。
enum class ETextureUsageType : std::uint8_t
{
	Albedo    = 0,
	Normal    = 1,
	RoughnessMetallic = 2,
	Emissive  = 3,
	Mask      = 4,
	Unknown   = 5,
};

/// @brief 一条静态网格条目（`.glb` 转换产物）。
struct FWorldManifestMeshDesc
{
	std::string  Name;
	std::string  RelativePath;
	FAssetGuid   AssetGuid{};
	std::uint32_t VertexCount = 0;
	std::uint32_t IndexCount  = 0;
	FBox3d       Bounds{};
};

/// @brief 一条贴图条目（`.png` 转换产物）。
struct FWorldManifestTextureDesc
{
	std::string        Name;
	std::string        RelativePath;
	FAssetGuid         AssetGuid{};
	ETextureUsageType  UsageType = ETextureUsageType::Albedo;
};

/// @brief 一条材质条目（`.mmat` / `.mmatinst.json` 转换产物）。
struct FWorldManifestMaterialDesc
{
	std::string Name;
	std::string RelativePath;
	FAssetGuid  AssetGuid{};
	FVec4       BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	float       Roughness = 1.0f;
	float       Metallic  = 0.0f;
	FAssetGuid  AlbedoTextureGuid{};
	FAssetGuid  NormalTextureGuid{};
	FAssetGuid  RoughnessMetallicTextureGuid{};
	FAssetGuid  EmissiveTextureGuid{};
};

/// @brief 一条静态实例（多槽位材质 + 双精度世界变换）。
struct FWorldManifestInstanceDesc
{
	std::string Name;
	FEntityGuid EntityGuid{};
	FAssetGuid  MeshAssetGuid{};
	std::string MeshRelativePath;

	FVec3d Translation{};
	FVec3d RotationEulerRadians{};
	FVec3d Scale{ 1.0, 1.0, 1.0 };

	std::array<FAssetGuid, 4> MaterialSlotGuids{};
	std::uint32_t             MaterialSlotCount = 0;

	std::string Region;
	std::string GridName;
	std::string DataLayer;
	bool        bCastShadow = true;
};

/// @brief 一条光源。
struct FWorldManifestLightDesc
{
	std::string  Name;
	ELightType   LightType = ELightType::Directional;
	FVec3d       Location{};
	FVec3d       Direction{ 0.0, 0.0, -1.0 };
	FVec3        Color{ 1.0f, 1.0f, 1.0f };
	float        Intensity         = 1.0f;
	float        AttenuationRadius = 0.0f;
	float        InnerConeAngleDegrees = 0.0f;
	float        OuterConeAngleDegrees = 45.0f;
	bool         bCastShadow       = true;
};

/// @brief 一条 WorldFX 条目（对应 `WorldFX/*.mworldfx.json`）。
struct FWorldManifestWorldFxDesc
{
	std::string Name;
	std::string SourceRelativePath;
	std::string FxTypeName;
	FEntityGuid EntityGuid{};
	FVec3d      Location{};
};

/// @brief 一个玩家出生点。
struct FWorldManifestPlayerStartDesc
{
	std::string Name;
	FVec3d      Location{};
	FVec3d      RotationEulerRadians{};
};

/// @brief 一台对标机位（`benchmark_cameras.json`）。
struct FWorldManifestCameraDesc
{
	std::string Name;
	FVec3d      Location{};
	FVec3d      LookAt{};
	double      FovYRadians = 1.0471975511965976; ///< 60 度
};

/// @brief `world_scene_manifest.json` 的完整内容（唯一索引，零摩擦加载入口）。
struct FWorldSceneManifest
{
	std::uint32_t SchemaVersion = 1;
	std::string   WorldName;
	std::string   SourceEngine;

	FBox3d WorldBounds{};

	std::vector<FWorldManifestMeshDesc>        Meshes;
	std::vector<FWorldManifestTextureDesc>     Textures;
	std::vector<FWorldManifestMaterialDesc>    Materials;
	std::vector<FWorldManifestInstanceDesc>    Instances;
	std::vector<FWorldManifestLightDesc>       Lights;
	std::vector<FWorldManifestWorldFxDesc>     WorldFx;
	std::vector<FWorldManifestPlayerStartDesc> PlayerStarts;
	std::vector<FWorldManifestCameraDesc>      Cameras;
};

/// @brief 一条 `.mentity` 实体记录。
struct FWorldEntityRecord
{
	FEntityGuid EntityGuid{};
	std::string Name;
	std::string Region;
	std::string GridName;
	FBox3d      Bounds{};
	std::vector<std::string> DataLayerNames;

	FVec3d Translation{};
	FVec3d RotationEulerRadians{};
	FVec3d Scale{ 1.0, 1.0, 1.0 };

	FAssetGuid                MeshAssetGuid{};
	std::array<FAssetGuid, 4> MaterialSlotGuids{};
	std::uint32_t             MaterialSlotCount = 0;
	std::uint32_t             Revision = 0;

	/// @brief 流送时创建的 ECS 句柄（无效 = 尚未实例化）。
	FEntity Entity{};
};

/// @brief `.mcluster` 里的一条微调覆盖（`localId` + 变换 + 删除标记）。
struct FWorldClusterInstance
{
	std::uint32_t LocalId = 0;
	FVec3d        Translation{};
	FVec3d        RotationEulerRadians{};
	FVec3d        Scale{ 1.0, 1.0, 1.0 };
	FAssetGuid    AssetGuid{};
	bool          bDeleted = false;
};

/// @brief 一条 `.mcluster` 记录（批量小物件）。
struct FWorldClusterRecord
{
	FEntityGuid ClusterGuid{};
	std::string Name;
	std::string Region;
	std::string GridName;
	std::vector<std::string> DataLayerNames;

	FBox3d        RegionBox{};
	std::uint64_t Seed          = 0;
	std::uint32_t InstanceCount = 0;
	std::uint32_t Revision      = 0;

	std::vector<FAssetGuid>           AssetGuids;
	std::vector<FWorldClusterInstance> Instances;
};

/// @brief 一条 `.mlayer` 数据层文档记录。
struct FWorldLayerRecord
{
	FEntityGuid LayerGuid{};
	std::string LayerName;
	std::string ParentLayerName;
	std::string UsageTypeName;
	std::uint32_t LayerBit = 0;
	std::uint32_t Revision = 0;
	std::uint32_t InitialStateValue = 0;
	std::size_t   OperationCount = 0;
};

/// @brief 一个从工程目录加载完成的 Wave A 世界包。
struct FLoadedWorldPackage
{
	std::uint32_t SchemaVersion = 1;

	std::string WorldName;
	std::string ContentRoot;
	FEntityGuid WorldGuid{};
	FBox3d      WorldBounds{};

	double  TileSize    = KWorldPartitionTileSize;
	FVec3d  WorldOrigin{};
	bool    bHasWorldDocument = false;
	bool    bHasManifest      = false;

	std::vector<FGridDesc>          Grids;
	std::vector<FDataLayerDesc>     DataLayers;
	std::vector<FWorldEntityRecord> Entities;
	std::vector<FWorldClusterRecord> Clusters;
	std::vector<FWorldLayerRecord>   Layers;

	FWorldSceneManifest Manifest;

	/// @brief Wave 2C / W2C.2：工程的 HLOD 层表（`.mworld` 解析器目前不产出它；转换器 / 测试 /
	///        上层配置直接填充，`MountWorldPartitionStreaming` 会把它注册进分区服务）。
	std::vector<FHlodLayerDesc> HlodLayers;

	/// @brief Wave 2C / W2C.2：LevelInstance（PackedLevelActor）集群表。
	///
	/// 每个条目的 `Clusters` 由 `Maho::PackLevelInstanceClusters` 从摆放列表归并出；挂载后这些集群
	/// 随所属 cell 的激活 / 卸载**批量**注册 / 卸载（每集群一个实体，而不是每实例一个）。
	std::vector<FLevelInstanceDesc> LevelInstances;

	/// @brief 实例总数（`.mentity` + manifest 实例 + cluster 覆盖）。
	std::size_t TotalInstanceCount = 0;

	/// @brief 已注册进 `IWorldPartitionService` 的 cell 数（未安装服务时为 0）。
	std::size_t RegisteredCellCount = 0;

	[[nodiscard]] bool HasAnyContent() const noexcept
	{
		return bHasWorldDocument || bHasManifest || !Entities.empty() || !Clusters.empty();
	}
};

/// @brief 流送进度快照（`PumpWorldStreaming` 的诊断输出）。
struct FWorldStreamingProgress
{
	std::uint32_t LoadingCells   = 0;
	std::uint32_t LoadedCells    = 0;
	std::uint32_t ActivatedCells = 0;
	std::uint32_t UnloadedCells  = 0;

	std::size_t   SpawnedEntityCount = 0;
	std::size_t   TotalInstanceCount = 0;
	std::uint32_t LastFrameActions   = 0;
	std::uint64_t FrameCount         = 0;

	/// @brief 全部 cell 都已激活（`ActivatedCells == 已注册 cell 数`）。
	bool bComplete = false;
};

/// @brief Wave 2C / W2C.2：HLOD 代理 + LevelInstance 集群的运行期诊断快照。
///
/// 这是 `IGameWorld::GetStreamingClusterStats()` 的载荷：一张表同时回答三个问题 ——
///   1. HLOD 这一帧到底有几档代理在台上（`HlodProxyActivatedCount`），切换过多少次
///      （`HlodFailoverCount`：真身 ↔ 代理的双向切换总数）；
///   2. LevelInstance 归并把多少实例压成了多少条集群（`SourceInstanceCount` / `ClusterCount` /
///      `CompressionRatio`），当前有多少集群实体真的在容器里（`ClusterEntityCount`）；
///   3. 批量注册 / 卸载各发生过几次（`BatchRegisterCount` / `BatchUnregisterCount`）—— 一次 cell
///      激活只应产生一次批量注册，而不是每个实例一次。
struct FWorldStreamingClusterStats
{
	std::uint32_t HlodLayerCount          = 0;
	std::uint32_t HlodProxyCellCount      = 0;
	std::uint32_t HlodProxyActivatedCount = 0;
	std::uint32_t HlodFailoverCount       = 0;
	std::uint32_t HlodRollbackCount       = 0;

	std::uint32_t LevelInstanceCount  = 0;
	std::uint32_t SourceInstanceCount = 0;
	std::uint32_t ClusterCount        = 0;
	std::uint32_t ClusterEntityCount  = 0;
	std::uint32_t BatchRegisterCount  = 0;
	std::uint32_t BatchUnregisterCount = 0;

	/// @brief `归并进集群的实例数 / 集群数`（没有集群时为 1.0）。
	double CompressionRatio = 1.0;
};

} // namespace Maho
