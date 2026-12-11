#include "WorldDocumentLoader.h"

#include "MiniJson.h"
#include "WorldPathUtil.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace Maho::WorldDetail
{
namespace
{

using namespace Maho::GameWorldJson;

/// @brief 度 → 弧度（磁盘上的 `.mentity` / `.mworldfx.json` 用度，ECS 组件用弧度）。
constexpr double KDegToRadians = 0.017453292519943295769236907684886;

/// @brief 网格未声明层数时的缺省层数（64 m → 256 m，256 m → 1024 m，1024 m → 4096 m）。
constexpr std::int32_t KDefaultLevelCount = 3;

void SetError(std::string* OutError, std::string Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
}

/// @brief 解析一个 32 位十六进制实体 GUID（空串返回 `false`，不覆盖 `Out`）。
[[nodiscard]] bool ReadEntityGuid(const FJsonValue& Object, std::initializer_list<std::string_view> Names,
	FEntityGuid& Out)
{
	const FJsonValue* Node = JsonFindFirst(Object, Names);
	if (Node == nullptr || !Node->IsString())
	{
		return false;
	}
	return FEntityGuid::Parse(Node->StringValue, Out);
}

/// @brief 解析一个资产 GUID：接受 `"32hex"` 字符串，也接受 `{ "high": u64, "low": u64 }` 对象。
[[nodiscard]] bool ReadAssetGuid(const FJsonValue* Node, FAssetGuid& Out)
{
	if (Node == nullptr)
	{
		return false;
	}
	if (Node->IsString())
	{
		return ParseGuid(Node->StringValue, Out);
	}
	if (Node->IsObject())
	{
		std::int64_t High = 0;
		std::int64_t Low  = 0;
		if (!JsonGetInt64(*Node, "high", High) || !JsonGetInt64(*Node, "low", Low))
		{
			return false;
		}
		Out.High = static_cast<std::uint64_t>(High);
		Out.Low  = static_cast<std::uint64_t>(Low);
		return true;
	}
	return false;
}

/// @brief 读取一个 `[x, y, z]` / `[x, y]` / `{x,y,z}` 形式的向量（缺 Z 取 `DefaultZ`）。
[[nodiscard]] bool ReadVector3Node(const FJsonValue* Node, FVec3d& Out, double DefaultZ = 0.0)
{
	double Values[3] = { 0.0, 0.0, DefaultZ };
	if (Node == nullptr)
	{
		return false;
	}
	const bool bOk = Node->IsArray() ? JsonReadVector3(Node, Values, DefaultZ)
									 : (Node->IsObject() ? JsonReadObjectVector3(*Node, Values, DefaultZ)
														 : false);
	if (!bOk)
	{
		return false;
	}
	Out = FVec3d{ Values[0], Values[1], Values[2] };
	return true;
}

/// @brief 读取第一个命中的向量字段（别名容错）。
[[nodiscard]] bool ReadVector3Field(const FJsonValue& Object, std::initializer_list<std::string_view> Names,
	FVec3d& Out, double DefaultZ = 0.0)
{
	for (const std::string_view Name : Names)
	{
		if (const FJsonValue* Node = Object.Find(Name); Node != nullptr)
		{
			return ReadVector3Node(Node, Out, DefaultZ);
		}
	}
	return false;
}

/// @brief 读取 `{ "min": [...], "max": [...] }`。
[[nodiscard]] bool ReadBounds(const FJsonValue* Node, FBox3d& Out)
{
	if (Node == nullptr || !Node->IsObject())
	{
		return false;
	}
	FVec3d Min{};
	FVec3d Max{};
	if (!ReadVector3Node(JsonFindFirst(*Node, { "min", "minimum", "boundsMin" }), Min)
		|| !ReadVector3Node(JsonFindFirst(*Node, { "max", "maximum", "boundsMax" }), Max))
	{
		return false;
	}
	const FBox3d Box{ Min, Max };
	if (!Box.IsValid())
	{
		return false;
	}
	Out = Box;
	return true;
}

/// @brief 读取 `{ "translation"/"location": [...], "rotation": [...], "scale": [...] }`。
/// @param RotationInRadians 输入角度是否已经是弧度（manifest 可显式声明）。
void ReadTransform(const FJsonValue* Node, FVec3d& Translation, FVec3d& RotationRadians,
	FVec3d& Scale, bool bRotationInRadians)
{
	if (Node == nullptr || !Node->IsObject())
	{
		return;
	}
	(void)ReadVector3Field(*Node, { "translation", "location", "position" }, Translation);
	(void)ReadVector3Field(*Node, { "rotation", "euler", "rotationEuler", "rotationDegrees" },
		RotationRadians);
	if (ReadVector3Field(*Node, { "scale" }, Scale) && (Scale.X == 0.0 && Scale.Y == 0.0 && Scale.Z == 0.0))
	{
		Scale = FVec3d{ 1.0, 1.0, 1.0 }; // 全零缩放会塌掉实例，按"未声明"处理
	}
	if (!bRotationInRadians)
	{
		RotationRadians = RotationRadians * KDegToRadians;
	}
}

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Left, std::string_view Right) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		const char A = (Left[Index] >= 'A' && Left[Index] <= 'Z')
			? static_cast<char>(Left[Index] - 'A' + 'a')
			: Left[Index];
		const char B = (Right[Index] >= 'A' && Right[Index] <= 'Z')
			? static_cast<char>(Right[Index] - 'A' + 'a')
			: Right[Index];
		if (A != B)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] EGridType ParseGridType(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "SmallProps"))
	{
		return EGridType::SmallProps;
	}
	if (EqualsIgnoreCase(Name, "Landmark"))
	{
		return EGridType::Landmark;
	}
	if (EqualsIgnoreCase(Name, "Custom"))
	{
		return EGridType::Custom;
	}
	return EGridType::MainArch;
}

[[nodiscard]] EDataLayerStateType ParseDataLayerState(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "Activated"))
	{
		return EDataLayerStateType::Activated;
	}
	if (EqualsIgnoreCase(Name, "Loaded"))
	{
		return EDataLayerStateType::Loaded;
	}
	return EDataLayerStateType::Unloaded;
}

[[nodiscard]] ELightType ParseLightType(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "Point") || EqualsIgnoreCase(Name, "PointLight"))
	{
		return ELightType::Point;
	}
	if (EqualsIgnoreCase(Name, "Spot") || EqualsIgnoreCase(Name, "SpotLight"))
	{
		return ELightType::Spot;
	}
	if (EqualsIgnoreCase(Name, "Rect") || EqualsIgnoreCase(Name, "RectLight"))
	{
		return ELightType::Rect;
	}
	if (EqualsIgnoreCase(Name, "Sky") || EqualsIgnoreCase(Name, "SkyLight"))
	{
		return ELightType::Sky;
	}
	return ELightType::Directional;
}

[[nodiscard]] ETextureUsageType ParseTextureUsage(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "Albedo") || EqualsIgnoreCase(Name, "BaseColor") || EqualsIgnoreCase(Name, "Diffuse"))
	{
		return ETextureUsageType::Albedo;
	}
	if (EqualsIgnoreCase(Name, "Normal"))
	{
		return ETextureUsageType::Normal;
	}
	if (EqualsIgnoreCase(Name, "Orm") || EqualsIgnoreCase(Name, "RoughnessMetallic"))
	{
		return ETextureUsageType::RoughnessMetallic;
	}
	if (EqualsIgnoreCase(Name, "Emissive"))
	{
		return ETextureUsageType::Emissive;
	}
	if (EqualsIgnoreCase(Name, "Mask"))
	{
		return ETextureUsageType::Mask;
	}
	return ETextureUsageType::Unknown;
}

/// @brief 三档默认网格（文档没声明 `grids` 时使用；与契约 §4.3 的默认值一致）。
void AppendDefaultGrids(FLoadedWorldPackage& Out)
{
	const struct
	{
		const char* Name;
		EGridType   GridType;
		double      CellSize;
		double      LoadingRange;
		std::int32_t Priority;
	} Defaults[] = {
		{ "SmallProps", EGridType::SmallProps, 64.0, 128.0, 0 },
		{ "MainArch", EGridType::MainArch, 256.0, 512.0, 10 },
		{ "Landmark", EGridType::Landmark, 1024.0, 2048.0, 20 },
	};

	for (const auto& Default : Defaults)
	{
		FGridDesc Grid;
		Grid.Name         = Default.Name;
		Grid.GridType     = Default.GridType;
		Grid.CellSize     = Default.CellSize;
		Grid.LoadingRange = Default.LoadingRange;
		Grid.LevelCount   = KDefaultLevelCount;
		Grid.Priority     = Default.Priority;
		Out.Grids.push_back(std::move(Grid));
	}
}

/// @brief 至少一条数据层（"常驻基础层"），保证 cell 的位掩码永远有意义。
void AppendDefaultDataLayers(FLoadedWorldPackage& Out)
{
	FDataLayerDesc Base;
	Base.Name             = "DL_Base";
	Base.LayerBit         = 0;
	Base.InitialStateType = EDataLayerStateType::Activated;
	Base.Priority         = 0;
	Out.DataLayers.push_back(std::move(Base));
}

/// @brief 一条 `.mlayer` 的 `initialStateType` 文本 → 状态值（`FWorldLayerRecord` 存原始值）。
[[nodiscard]] std::uint32_t StateValueOf(std::string_view Name) noexcept
{
	return static_cast<std::uint32_t>(ParseDataLayerState(Name));
}

} // namespace

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mworld
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseWorldDocument(std::string_view Json, FLoadedWorldPackage& Out,
	std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, ".mworld: " + ParseError);
		return false;
	}
	if (!Root.IsObject())
	{
		SetError(OutError, ".mworld: the top-level value must be an object");
		return false;
	}

	(void)ReadEntityGuid(Root, { "worldGuid", "guid" }, Out.WorldGuid);
	(void)JsonGetString(Root, "displayName", Out.WorldName);
	(void)JsonGetString(Root, "worldName", Out.WorldName);
	(void)JsonGetString(Root, "contentRoot", Out.ContentRoot);

	if (const FJsonValue* Bounds = JsonFindFirst(Root, { "worldBounds", "bounds" }); Bounds != nullptr)
	{
		(void)ReadBounds(Bounds, Out.WorldBounds);
	}

	if (const FJsonValue* Lwc = Root.Find("lwc"); Lwc != nullptr && Lwc->IsObject())
	{
		(void)ReadVector3Field(*Lwc, { "origin", "worldOrigin" }, Out.WorldOrigin);
		double TileSize = Out.TileSize;
		if (JsonGetNumber(*Lwc, "tileSize", TileSize) && TileSize >= 1024.0)
		{
			Out.TileSize = TileSize;
		}
	}

	if (const FJsonValue* Grids = Root.Find("grids"); Grids != nullptr && Grids->IsArray())
	{
		for (const FJsonValue& Node : Grids->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FGridDesc Grid;
			(void)JsonGetString(Node, "gridName", Grid.Name);
			(void)JsonGetString(Node, "name", Grid.Name);
			if (Grid.Name.empty())
			{
				continue;
			}

			std::string GridTypeName;
			if (JsonGetString(Node, "gridType", GridTypeName))
			{
				Grid.GridType = ParseGridType(GridTypeName);
			}

			double CellSize = Grid.CellSize;
			if (JsonGetNumber(Node, "cellSize", CellSize) && CellSize > 0.0)
			{
				Grid.CellSize = CellSize;
			}
			double LoadingRange = Grid.LoadingRange;
			if (JsonGetNumber(Node, "loadingRange", LoadingRange) && LoadingRange > 0.0)
			{
				Grid.LoadingRange = LoadingRange;
			}
			if (Grid.LoadingRange < Grid.CellSize)
			{
				Grid.LoadingRange = Grid.CellSize * 2.0; // 一格都装不下的规格是坏数据，按 2 倍修正
			}

			FVec3d Origin{};
			if (ReadVector3Field(Node, { "origin", "gridOrigin" }, Origin))
			{
				Grid.OriginX = Origin.X;
				Grid.OriginY = Origin.Y;
			}

			std::int64_t LevelCount = KDefaultLevelCount;
			if (JsonGetInt64(Node, "maxLevelCount", LevelCount) && LevelCount <= 0)
			{
				LevelCount = KDefaultLevelCount; // 0 = "由世界包围盒推导"，v1 用缺省层数
			}
			if (JsonGetInt64(Node, "levelCount", LevelCount) && LevelCount <= 0)
			{
				LevelCount = KDefaultLevelCount;
			}
			Grid.LevelCount = static_cast<std::int32_t>(std::clamp<std::int64_t>(LevelCount, 1, 32));

			std::int64_t Priority = Grid.Priority;
			if (JsonGetInt64(Node, "priority", Priority))
			{
				Grid.Priority = static_cast<std::int32_t>(std::clamp<std::int64_t>(Priority, -100000, 100000));
			}
			Out.Grids.push_back(std::move(Grid));
		}
	}

	if (const FJsonValue* DataLayers = Root.Find("dataLayers"); DataLayers != nullptr
		&& DataLayers->IsArray())
	{
		for (const FJsonValue& Node : DataLayers->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FDataLayerDesc Layer;
			(void)JsonGetString(Node, "layerName", Layer.Name);
			(void)JsonGetString(Node, "name", Layer.Name);
			if (Layer.Name.empty())
			{
				continue;
			}
			std::uint32_t BitValue = Layer.LayerBit;
			if (JsonGetUInt32(Node, "layerBit", BitValue))
			{
				Layer.LayerBit = BitValue;
			}
			if (Layer.LayerBit > 63u)
			{
				continue;
			}
			(void)JsonGetString(Node, "parentLayerName", Layer.ParentName);
			std::string StateName;
			if (JsonGetString(Node, "initialStateType", StateName))
			{
				Layer.InitialStateType = ParseDataLayerState(StateName);
			}
			(void)JsonGetBool(Node, "isExternalCap", Layer.bIsExternalCap);
			std::int64_t LayerPriority = Layer.Priority;
			if (JsonGetInt64(Node, "priority", LayerPriority))
			{
				Layer.Priority = static_cast<std::int32_t>(
					std::clamp<std::int64_t>(LayerPriority, -100000, 100000));
			}
			Out.DataLayers.push_back(std::move(Layer));
		}
	}

	if (Out.Grids.empty())
	{
		AppendDefaultGrids(Out);
	}
	if (Out.DataLayers.empty())
	{
		AppendDefaultDataLayers(Out);
	}

	Out.bHasWorldDocument = true;
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// world_scene_manifest.json
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseSceneManifest(std::string_view Json, FWorldSceneManifest& Out,
	std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, "world_scene_manifest.json: " + ParseError);
		return false;
	}
	if (!Root.IsObject())
	{
		SetError(OutError, "world_scene_manifest.json: the top-level value must be an object");
		return false;
	}

	std::uint32_t Version = Out.SchemaVersion;
	if (JsonGetUInt32(Root, "$version", Version))
	{
		Out.SchemaVersion = Version;
	}
	(void)JsonGetString(Root, "worldName", Out.WorldName);
	(void)JsonGetString(Root, "name", Out.WorldName);
	(void)JsonGetString(Root, "sourceEngine", Out.SourceEngine);
	(void)JsonGetString(Root, "engine", Out.SourceEngine);
	if (const FJsonValue* Bounds = JsonFindFirst(Root, { "worldBounds", "bounds" }); Bounds != nullptr)
	{
		(void)ReadBounds(Bounds, Out.WorldBounds);
	}

	// 旋转单位：缺省 degrees（与 `.mentity` 一致）；转换器可以显式声明 radians。
	bool bRotationInRadians = false;
	std::string RotationUnits;
	if (JsonGetString(Root, "rotationUnits", RotationUnits))
	{
		bRotationInRadians = EqualsIgnoreCase(RotationUnits, "radians");
	}

	if (const FJsonValue* Meshes = JsonFindFirst(Root, { "meshes", "meshLibrary", "staticMeshes" });
		Meshes != nullptr && Meshes->IsArray())
	{
		for (const FJsonValue& Node : Meshes->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestMeshDesc Mesh;
			(void)JsonGetString(Node, "name", Mesh.Name);
			(void)JsonGetString(Node, "relativePath", Mesh.RelativePath);
			(void)JsonGetString(Node, "path", Mesh.RelativePath);
			// The converter's own spelling for the `.glb` payload: `glbPath`.
			(void)JsonGetString(Node, "glbPath", Mesh.RelativePath);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "assetGuid", "guid", "meshAssetGuid" }), Mesh.AssetGuid);
			std::uint32_t Count = 0;
			if (JsonGetUInt32(Node, "vertexCount", Count))
			{
				Mesh.VertexCount = Count;
			}
			if (JsonGetUInt32(Node, "indexCount", Count))
			{
				Mesh.IndexCount = Count;
			}
			if (const FJsonValue* Bounds = Node.Find("bounds"); Bounds != nullptr)
			{
				(void)ReadBounds(Bounds, Mesh.Bounds);
			}
			// …and its flat `boundsMin` / `boundsMax` pair, which is what `world_scene_manifest.json`
			// actually writes. Both spellings are accepted; the nested one keeps priority.
			if (!Mesh.Bounds.IsValid())
			{
				FVec3d BoundsMin{};
				FVec3d BoundsMax{};
				if (ReadVector3Field(Node, { "boundsMin", "min" }, BoundsMin)
					&& ReadVector3Field(Node, { "boundsMax", "max" }, BoundsMax))
				{
					const FBox3d Box{ BoundsMin, BoundsMax };
					if (Box.IsValid())
					{
						Mesh.Bounds = Box;
					}
				}
			}
			Out.Meshes.push_back(std::move(Mesh));
		}
	}

	if (const FJsonValue* Textures = JsonFindFirst(Root, { "textures", "textureLibrary" });
		Textures != nullptr && Textures->IsArray())
	{
		for (const FJsonValue& Node : Textures->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestTextureDesc Texture;
			(void)JsonGetString(Node, "name", Texture.Name);
			(void)JsonGetString(Node, "relativePath", Texture.RelativePath);
			(void)JsonGetString(Node, "path", Texture.RelativePath);
			// The converter's own spelling for the decoded image payload: `pngPath`.
			(void)JsonGetString(Node, "pngPath", Texture.RelativePath);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "assetGuid", "guid" }), Texture.AssetGuid);
			std::string UsageName;
			if (JsonGetString(Node, "usageType", UsageName))
			{
				Texture.UsageType = ParseTextureUsage(UsageName);
			}
			else if (JsonGetString(Node, "textureUsage", UsageName))
			{
				Texture.UsageType = ParseTextureUsage(UsageName);
			}
			else
			{
				// A manifest marks a tangent-space normal map with the `isNormalMap` flag instead of a
				// usage name; honouring it here keeps the slot binding correct for that schema too.
				bool bNormalMap = false;
				if (JsonGetBool(Node, "isNormalMap", bNormalMap) && bNormalMap)
				{
					Texture.UsageType = ETextureUsageType::Normal;
				}
			}
			Out.Textures.push_back(std::move(Texture));
		}
	}

	if (const FJsonValue* Materials = JsonFindFirst(Root, { "materials", "materialLibrary" });
		Materials != nullptr && Materials->IsArray())
	{
		for (const FJsonValue& Node : Materials->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestMaterialDesc Material;
			(void)JsonGetString(Node, "name", Material.Name);
			(void)JsonGetString(Node, "relativePath", Material.RelativePath);
			(void)JsonGetString(Node, "path", Material.RelativePath);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "assetGuid", "guid" }), Material.AssetGuid);

			double Color[3] = { 1.0, 1.0, 1.0 };
			if (const FJsonValue* BaseColor = Node.Find("baseColor"); BaseColor != nullptr
				&& JsonReadVector3(BaseColor, Color))
			{
				Material.BaseColor = FVec4{ static_cast<float>(Color[0]), static_cast<float>(Color[1]),
					static_cast<float>(Color[2]), 1.0f };
				if (BaseColor->IsArray() && BaseColor->ArrayValues.size() >= 4
					&& BaseColor->ArrayValues[3].IsNumber())
				{
					Material.BaseColor.W = static_cast<float>(BaseColor->ArrayValues[3].NumberValue);
				}
			}
			double Scalar = 0.0;
			if (JsonGetNumber(Node, "roughness", Scalar))
			{
				Material.Roughness = static_cast<float>(std::clamp(Scalar, 0.0, 1.0));
			}
			if (JsonGetNumber(Node, "metallic", Scalar))
			{
				Material.Metallic = static_cast<float>(std::clamp(Scalar, 0.0, 1.0));
			}
			(void)ReadAssetGuid(JsonFindFirst(Node, { "albedoTexture", "albedoTextureGuid" }),
				Material.AlbedoTextureGuid);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "normalTexture", "normalTextureGuid" }),
				Material.NormalTextureGuid);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "ormTexture", "roughnessMetallicTexture" }),
				Material.RoughnessMetallicTextureGuid);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "emissiveTexture", "emissiveTextureGuid" }),
				Material.EmissiveTextureGuid);
			Out.Materials.push_back(std::move(Material));
		}
	}

	if (const FJsonValue* Instances = JsonFindFirst(Root, { "instances", "staticMeshInstances" });
		Instances != nullptr && Instances->IsArray())
	{
		for (const FJsonValue& Node : Instances->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestInstanceDesc Instance;
			(void)JsonGetString(Node, "name", Instance.Name);
			(void)ReadEntityGuid(Node, { "entityGuid", "guid" }, Instance.EntityGuid);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "meshGuid", "meshAssetGuid" }), Instance.MeshAssetGuid);
			(void)JsonGetString(Node, "meshPath", Instance.MeshRelativePath);
			(void)JsonGetString(Node, "meshRelativePath", Instance.MeshRelativePath);

			(void)ReadVector3Field(Node, { "translation", "location", "position" }, Instance.Translation);
			FVec3d Rotation{};
			// Two spellings with DIFFERENT units, and the difference is not optional:
			//   - `rotation` / `rotationDegrees` are DEGREES (the `.mentity` convention, and the one
			//     `rotationUnits` declares);
			//   - `rotationEuler` is the converter's explicit RADIAN field (it mirrors
			//     `FTransformComponent::RotationEuler`, which is always radians), so it is never
			//     re-scaled -- treating it as degrees would collapse every rotated prop to ~0 degrees.
			if (ReadVector3Field(Node, { "rotation", "euler", "rotationDegrees" }, Rotation))
			{
				Instance.RotationEulerRadians = bRotationInRadians ? Rotation : Rotation * KDegToRadians;
			}
			else if (ReadVector3Field(Node, { "rotationEuler", "rotationRadians" }, Rotation))
			{
				Instance.RotationEulerRadians = Rotation;
			}
			if (ReadVector3Field(Node, { "scale" }, Instance.Scale)
				&& Instance.Scale.X == 0.0 && Instance.Scale.Y == 0.0 && Instance.Scale.Z == 0.0)
			{
				Instance.Scale = FVec3d{ 1.0, 1.0, 1.0 };
			}

			if (const FJsonValue* Slots = Node.Find("materialSlotGuids"); Slots != nullptr
				&& Slots->IsArray())
			{
				for (const FJsonValue& Slot : Slots->ArrayValues)
				{
					FAssetGuid Guid;
					if (ReadAssetGuid(&Slot, Guid)
						&& Instance.MaterialSlotCount < Instance.MaterialSlotGuids.size())
					{
						Instance.MaterialSlotGuids[Instance.MaterialSlotCount] = Guid;
						++Instance.MaterialSlotCount;
					}
				}
			}
			std::uint32_t SlotCount = 0;
			if (JsonGetUInt32(Node, "materialSlotCount", SlotCount))
			{
				Instance.MaterialSlotCount =
					std::min<std::uint32_t>(SlotCount, static_cast<std::uint32_t>(Instance.MaterialSlotGuids.size()));
			}

			(void)JsonGetString(Node, "region", Instance.Region);
			(void)JsonGetString(Node, "gridName", Instance.GridName);
			(void)JsonGetString(Node, "grid", Instance.GridName);
			if (const FJsonValue* LayerNames = JsonFindFirst(Node, { "dataLayer", "dataLayers", "layers" });
				LayerNames != nullptr && LayerNames->IsString())
			{
				Instance.DataLayer = LayerNames->StringValue;
			}
			(void)JsonGetBool(Node, "castShadow", Instance.bCastShadow);
			Out.Instances.push_back(std::move(Instance));
		}
	}

	if (const FJsonValue* Lights = JsonFindFirst(Root, { "lights", "sceneLights" }); Lights != nullptr
		&& Lights->IsArray())
	{
		for (const FJsonValue& Node : Lights->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestLightDesc Light;
			(void)JsonGetString(Node, "name", Light.Name);
			std::string LightTypeName;
			if (JsonGetString(Node, "lightType", LightTypeName) || JsonGetString(Node, "type", LightTypeName))
			{
				Light.LightType = ParseLightType(LightTypeName);
			}
			(void)ReadVector3Field(Node, { "location", "translation", "position" }, Light.Location);
			(void)ReadVector3Field(Node, { "direction", "forward" }, Light.Direction, -1.0);

			double Color[3] = { 1.0, 1.0, 1.0 };
			if (const FJsonValue* ColorNode = Node.Find("color"); ColorNode != nullptr
				&& JsonReadVector3(ColorNode, Color))
			{
				Light.Color = FVec3{ static_cast<float>(Color[0]), static_cast<float>(Color[1]),
					static_cast<float>(Color[2]) };
			}
			double Scalar = 0.0;
			if (JsonGetNumber(Node, "intensity", Scalar))
			{
				Light.Intensity = static_cast<float>(Scalar);
			}
			if (JsonGetNumber(Node, "attenuationRadius", Scalar))
			{
				Light.AttenuationRadius = static_cast<float>(Scalar);
			}
			if (JsonGetNumber(Node, "innerConeAngle", Scalar))
			{
				Light.InnerConeAngleDegrees = static_cast<float>(Scalar);
			}
			if (JsonGetNumber(Node, "outerConeAngle", Scalar))
			{
				Light.OuterConeAngleDegrees = static_cast<float>(Scalar);
			}
			(void)JsonGetBool(Node, "castShadow", Light.bCastShadow);
			Out.Lights.push_back(std::move(Light));
		}
	}

	if (const FJsonValue* Fx = JsonFindFirst(Root, { "worldFx", "effects" }); Fx != nullptr
		&& Fx->IsArray())
	{
		for (const FJsonValue& Node : Fx->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestWorldFxDesc Effect;
			(void)JsonGetString(Node, "name", Effect.Name);
			(void)JsonGetString(Node, "fxType", Effect.FxTypeName);
			(void)JsonGetString(Node, "effectType", Effect.FxTypeName);
			(void)JsonGetString(Node, "sourcePath", Effect.SourceRelativePath);
			(void)JsonGetString(Node, "relativePath", Effect.SourceRelativePath);
			(void)ReadEntityGuid(Node, { "entityGuid", "guid" }, Effect.EntityGuid);
			(void)ReadVector3Field(Node, { "location", "translation", "position" }, Effect.Location);
			Out.WorldFx.push_back(std::move(Effect));
		}
	}

	if (const FJsonValue* Starts = JsonFindFirst(Root, { "playerStarts", "playerStart" });
		Starts != nullptr)
	{
		const auto ReadOne = [&Out](const FJsonValue& Node)
		{
			if (!Node.IsObject())
			{
				return;
			}
			FWorldManifestPlayerStartDesc Start;
			(void)JsonGetString(Node, "name", Start.Name);
			(void)ReadVector3Field(Node, { "location", "translation", "position" }, Start.Location);
			FVec3d Rotation{};
			if (ReadVector3Field(Node, { "rotation", "euler" }, Rotation))
			{
				Start.RotationEulerRadians = Rotation * KDegToRadians;
			}
			else
			{
				// `yawRadians` is the converter's yaw-only spelling (a single number, in radians).
				double Yaw = 0.0;
				if (JsonGetNumber(Node, "yawRadians", Yaw))
				{
					Start.RotationEulerRadians = FVec3d{ 0.0, Yaw, 0.0 };
				}
			}
			Out.PlayerStarts.push_back(std::move(Start));
		};
		if (Starts->IsArray())
		{
			for (const FJsonValue& Node : Starts->ArrayValues)
			{
				ReadOne(Node);
			}
		}
		else
		{
			ReadOne(*Starts);
		}
	}

	if (const FJsonValue* Cameras = JsonFindFirst(Root, { "cameras", "benchmarkCameras" });
		Cameras != nullptr && Cameras->IsArray())
	{
		for (const FJsonValue& Node : Cameras->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldManifestCameraDesc Camera;
			(void)JsonGetString(Node, "name", Camera.Name);
			(void)ReadVector3Field(Node, { "location", "translation", "position" }, Camera.Location);
			(void)ReadVector3Field(Node, { "lookAt", "target" }, Camera.LookAt);
			double Scalar = 0.0;
			if (JsonGetNumber(Node, "fovYRadians", Scalar) && Scalar > 0.0)
			{
				Camera.FovYRadians = Scalar;
			}
			else if (JsonGetNumber(Node, "fovYDegrees", Scalar) && Scalar > 0.0)
			{
				Camera.FovYRadians = Scalar * KDegToRadians;
			}
			Out.Cameras.push_back(std::move(Camera));
		}
	}

	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mentity
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseEntityDocument(std::string_view Json, FWorldEntityRecord& Out,
	std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, ".mentity: " + ParseError);
		return false;
	}
	if (!Root.IsObject())
	{
		SetError(OutError, ".mentity: the top-level value must be an object");
		return false;
	}

	(void)ReadEntityGuid(Root, { "entityGuid", "guid" }, Out.EntityGuid);
	(void)JsonGetString(Root, "displayName", Out.Name);
	(void)JsonGetString(Root, "name", Out.Name);
	(void)JsonGetString(Root, "region", Out.Region);
	(void)JsonGetString(Root, "gridName", Out.GridName);
	(void)ReadBounds(Root.Find("worldBounds"), Out.Bounds);

	JsonReadStringArray(JsonFindFirst(Root, { "dataLayers", "layers" }), Out.DataLayerNames);

	std::int64_t Revision = 0;
	if (JsonGetInt64(Root, "revision", Revision) && Revision >= 0)
	{
		Out.Revision = static_cast<std::uint32_t>(std::min<std::int64_t>(Revision, 0xFFFFFFFFll));
	}

	ReadTransform(Root.Find("transform"), Out.Translation, Out.RotationEulerRadians, Out.Scale, false);

	if (const FJsonValue* Components = Root.Find("components"); Components != nullptr
		&& Components->IsArray())
	{
		for (const FJsonValue& Component : Components->ArrayValues)
		{
			if (!Component.IsObject())
			{
				continue;
			}
			std::string TypeName;
			if (!JsonGetString(Component, "$type", TypeName)
				|| !EqualsIgnoreCase(TypeName, "FMeshRenderComponent"))
			{
				continue;
			}
			(void)ReadAssetGuid(JsonFindFirst(Component, { "meshAssetGuid", "meshGuid" }),
				Out.MeshAssetGuid);
			if (const FJsonValue* Slots = Component.Find("materialSlotGuids"); Slots != nullptr
				&& Slots->IsArray())
			{
				for (const FJsonValue& Slot : Slots->ArrayValues)
				{
					FAssetGuid Guid;
					if (ReadAssetGuid(&Slot, Guid)
						&& Out.MaterialSlotCount < Out.MaterialSlotGuids.size())
					{
						Out.MaterialSlotGuids[Out.MaterialSlotCount] = Guid;
						++Out.MaterialSlotCount;
					}
				}
			}
			break; // 一个实体只有一个 MeshRender 组件
		}
	}

	// `worldBounds` 缺失时用 transform 造一个退化盒：入格规则要求"无需加载网格即可入格"。
	if (!Out.Bounds.IsValid())
	{
		Out.Bounds = FBox3d{ Out.Translation, Out.Translation };
	}
	if (!Out.EntityGuid.IsValid())
	{
		Out.EntityGuid = FEntityGuid::FromName(Out.Name.empty() ? std::string_view("entity") : Out.Name);
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mcluster
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseClusterDocument(std::string_view Json, FWorldClusterRecord& Out,
	std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, ".mcluster: " + ParseError);
		return false;
	}
	if (!Root.IsObject())
	{
		SetError(OutError, ".mcluster: the top-level value must be an object");
		return false;
	}

	(void)ReadEntityGuid(Root, { "clusterGuid", "guid" }, Out.ClusterGuid);
	(void)JsonGetString(Root, "displayName", Out.Name);
	(void)JsonGetString(Root, "name", Out.Name);
	(void)JsonGetString(Root, "region", Out.Region);
	(void)JsonGetString(Root, "gridName", Out.GridName);
	JsonReadStringArray(JsonFindFirst(Root, { "dataLayers", "layers" }), Out.DataLayerNames);

	std::int64_t Scalar = 0;
	if (JsonGetInt64(Root, "revision", Scalar) && Scalar >= 0)
	{
		Out.Revision = static_cast<std::uint32_t>(std::min<std::int64_t>(Scalar, 0xFFFFFFFFll));
	}

	if (const FJsonValue* Generator = Root.Find("generator"); Generator != nullptr
		&& Generator->IsObject())
	{
		(void)ReadBounds(JsonFindFirst(*Generator, { "regionBox", "bounds" }), Out.RegionBox);
		if (JsonGetInt64(*Generator, "seed", Scalar) && Scalar >= 0)
		{
			Out.Seed = static_cast<std::uint64_t>(Scalar);
		}
		std::uint32_t InstanceCount = 0;
		if (JsonGetUInt32(*Generator, "instanceCount", InstanceCount))
		{
			Out.InstanceCount = InstanceCount;
		}
	}

	if (const FJsonValue* Assets = Root.Find("assets"); Assets != nullptr && Assets->IsArray())
	{
		for (const FJsonValue& Node : Assets->ArrayValues)
		{
			FAssetGuid Guid;
			if (ReadAssetGuid(JsonFindFirst(Node, { "assetGuid", "guid" }), Guid))
			{
				Out.AssetGuids.push_back(Guid);
			}
		}
	}

	if (const FJsonValue* Overrides = Root.Find("overrides"); Overrides != nullptr
		&& Overrides->IsArray())
	{
		for (const FJsonValue& Node : Overrides->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			FWorldClusterInstance Instance;
			std::int64_t LocalId = 0;
			if (JsonGetInt64(Node, "localId", LocalId) && LocalId >= 0)
			{
				Instance.LocalId = static_cast<std::uint32_t>(std::min<std::int64_t>(LocalId, 0xFFFFFFFFll));
			}
			(void)JsonGetBool(Node, "deleted", Instance.bDeleted);
			ReadTransform(Node.Find("transform"), Instance.Translation, Instance.RotationEulerRadians,
				Instance.Scale, false);
			(void)ReadAssetGuid(JsonFindFirst(Node, { "assetGuid", "guid" }), Instance.AssetGuid);
			Out.Instances.push_back(std::move(Instance));
		}
	}

	if (Out.InstanceCount == 0)
	{
		Out.InstanceCount = static_cast<std::uint32_t>(Out.Instances.size());
	}
	if (!Out.ClusterGuid.IsValid())
	{
		Out.ClusterGuid = FEntityGuid::FromName(Out.Name.empty() ? std::string_view("cluster") : Out.Name);
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mlayer
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseLayerDocument(std::string_view Json, FWorldLayerRecord& Out,
	std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, ".mlayer: " + ParseError);
		return false;
	}
	if (!Root.IsObject())
	{
		SetError(OutError, ".mlayer: the top-level value must be an object");
		return false;
	}

	(void)ReadEntityGuid(Root, { "layerGuid", "guid" }, Out.LayerGuid);
	(void)JsonGetString(Root, "layerName", Out.LayerName);
	(void)JsonGetString(Root, "name", Out.LayerName);
	(void)JsonGetString(Root, "parentLayerName", Out.ParentLayerName);
	(void)JsonGetString(Root, "usageType", Out.UsageTypeName);

	std::uint32_t BitValue = 0;
	if (JsonGetUInt32(Root, "layerBit", BitValue) && BitValue <= 63u)
	{
		Out.LayerBit = BitValue;
	}

	std::int64_t Scalar = 0;
	if (JsonGetInt64(Root, "revision", Scalar) && Scalar >= 0)
	{
		Out.Revision = static_cast<std::uint32_t>(std::min<std::int64_t>(Scalar, 0xFFFFFFFFll));
	}

	std::string StateName;
	if (JsonGetString(Root, "initialStateType", StateName))
	{
		Out.InitialStateValue = StateValueOf(StateName);
	}

	if (const FJsonValue* Operations = Root.Find("operations"); Operations != nullptr
		&& Operations->IsArray())
	{
		Out.OperationCount = Operations->ArrayValues.size();
	}

	if (Out.LayerName.empty())
	{
		SetError(OutError, ".mlayer: missing layerName");
		return false;
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// benchmark_cameras.json / *.mworldfx.json
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::ParseCameraList(std::string_view Json,
	std::vector<FWorldManifestCameraDesc>& Out, std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, "benchmark_cameras.json: " + ParseError);
		return false;
	}

	const FJsonValue* Array = nullptr;
	if (Root.IsArray())
	{
		Array = &Root;
	}
	else if (Root.IsObject())
	{
		Array = JsonFindFirst(Root, { "cameras", "benchmarkCameras", "shots" });
	}
	if (Array == nullptr || !Array->IsArray())
	{
		SetError(OutError, "benchmark_cameras.json: expected an array of cameras");
		return false;
	}

	for (const FJsonValue& Node : Array->ArrayValues)
	{
		if (!Node.IsObject())
		{
			continue;
		}
		FWorldManifestCameraDesc Camera;
		(void)JsonGetString(Node, "name", Camera.Name);
		(void)ReadVector3Field(Node, { "location", "translation", "position" }, Camera.Location);
		(void)ReadVector3Field(Node, { "lookAt", "target" }, Camera.LookAt);
		double Scalar = 0.0;
		if (JsonGetNumber(Node, "fovYRadians", Scalar) && Scalar > 0.0)
		{
			Camera.FovYRadians = Scalar;
		}
		else if (JsonGetNumber(Node, "fovYDegrees", Scalar) && Scalar > 0.0)
		{
			Camera.FovYRadians = Scalar * KDegToRadians;
		}
		Out.push_back(std::move(Camera));
	}
	return true;
}

bool CWorldDocumentLoader::ParseWorldFxDocument(std::string_view Json,
	std::vector<FWorldManifestWorldFxDesc>& Out, std::string* OutError)
{
	FJsonValue Root;
	std::string ParseError;
	if (!ParseJson(Json, Root, &ParseError))
	{
		SetError(OutError, ".mworldfx.json: " + ParseError);
		return false;
	}

	std::vector<const FJsonValue*> Nodes;
	if (Root.IsArray())
	{
		for (const FJsonValue& Node : Root.ArrayValues)
		{
			Nodes.push_back(&Node);
		}
	}
	else if (Root.IsObject())
	{
		if (const FJsonValue* Effects = JsonFindFirst(Root, { "effects", "worldFx" });
			Effects != nullptr && Effects->IsArray())
		{
			for (const FJsonValue& Node : Effects->ArrayValues)
			{
				Nodes.push_back(&Node);
			}
		}
		else
		{
			Nodes.push_back(&Root);
		}
	}

	for (const FJsonValue* Node : Nodes)
	{
		if (Node == nullptr || !Node->IsObject())
		{
			continue;
		}
		FWorldManifestWorldFxDesc Effect;
		(void)JsonGetString(*Node, "name", Effect.Name);
		(void)JsonGetString(*Node, "fxType", Effect.FxTypeName);
		(void)JsonGetString(*Node, "effectType", Effect.FxTypeName);
		(void)JsonGetString(*Node, "sourcePath", Effect.SourceRelativePath);
		(void)ReadEntityGuid(*Node, { "entityGuid", "guid" }, Effect.EntityGuid);
		(void)ReadVector3Field(*Node, { "location", "translation", "position" }, Effect.Location);
		Out.push_back(std::move(Effect));
	}
	return true;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 目录加载
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentLoader::LoadFromDirectory(std::string_view ProjectDir, FLoadedWorldPackage& Out,
	std::string* OutError)
{
	Out = FLoadedWorldPackage{};

	if (ProjectDir.empty())
	{
		SetError(OutError, "LoadWorldPackageFromDirectory: empty project directory");
		return false;
	}

	const std::filesystem::path Root = PathFromUtf8(ProjectDir);
	std::error_code             Error;
	if (!std::filesystem::exists(Root, Error) || !std::filesystem::is_directory(Root, Error))
	{
		SetError(OutError, "LoadWorldPackageFromDirectory: '" + Root.generic_string()
				+ "' is not a directory");
		return false;
	}

	// ── 枚举 + 排序 ───────────────────────────────────────────────────────────────────────────────
	//
	// Windows 的目录枚举顺序不稳定，因此每一个集合都先按 `generic_string()` 排序：同一目录两次加载
	// 必须产生逐元素一致的包（这是 `MahoSandbox` 的确定性断言所依赖的）。
	std::vector<std::filesystem::path> WorldDocuments;
	std::vector<std::filesystem::path> EntityDocuments;
	std::vector<std::filesystem::path> ClusterDocuments;
	std::vector<std::filesystem::path> LayerDocuments;
	std::vector<std::filesystem::path> WorldFxDocuments;
	std::vector<std::filesystem::path> ManifestDocuments;
	std::vector<std::filesystem::path> CameraDocuments;

	std::filesystem::recursive_directory_iterator Iterator(
		Root, std::filesystem::directory_options::skip_permission_denied, Error);
	const std::filesystem::recursive_directory_iterator End;
	while (!Error && Iterator != End)
	{
		const std::filesystem::directory_entry& Entry = *Iterator;
		if (Entry.is_regular_file(Error) && !Error)
		{
			const std::filesystem::path& Path = Entry.path();
			if (HasSuffix(Path, ".mworldfx.json"))
			{
				WorldFxDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, "world_scene_manifest.json"))
			{
				ManifestDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, "benchmark_cameras.json"))
			{
				CameraDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, ".mworld"))
			{
				WorldDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, ".mentity"))
			{
				EntityDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, ".mcluster"))
			{
				ClusterDocuments.push_back(Path);
			}
			else if (HasSuffix(Path, ".mlayer"))
			{
				LayerDocuments.push_back(Path);
			}
		}
		Iterator.increment(Error);
	}

	const auto SortPaths = [](std::vector<std::filesystem::path>& Paths)
	{
		std::sort(Paths.begin(), Paths.end(),
			[](const std::filesystem::path& Left, const std::filesystem::path& Right)
			{ return Left.generic_string() < Right.generic_string(); });
	};
	SortPaths(WorldDocuments);
	SortPaths(EntityDocuments);
	SortPaths(ClusterDocuments);
	SortPaths(LayerDocuments);
	SortPaths(WorldFxDocuments);
	SortPaths(ManifestDocuments);
	SortPaths(CameraDocuments);

	// ── 主文档 ───────────────────────────────────────────────────────────────────────────────────
	std::string Text;
	if (!WorldDocuments.empty())
	{
		if (!ReadTextFile(WorldDocuments.front(), Text, OutError))
		{
			return false;
		}
		if (!ParseWorldDocument(Text, Out, OutError))
		{
			return false;
		}
	}

	// ── 运行时索引（优先）──────────────────────────────────────────────────────────────────────
	if (!ManifestDocuments.empty())
	{
		if (!ReadTextFile(ManifestDocuments.front(), Text, OutError))
		{
			return false;
		}
		if (ParseSceneManifest(Text, Out.Manifest, OutError))
		{
			Out.bHasManifest = true;
			if (Out.WorldName.empty())
			{
				Out.WorldName = Out.Manifest.WorldName;
			}
			if (!Out.WorldBounds.IsValid() && Out.Manifest.WorldBounds.IsValid())
			{
				Out.WorldBounds = Out.Manifest.WorldBounds;
			}
		}
	}

	// ── 对齐机位（独立文件，manifest 里没有时使用）─────────────────────────────────────────────
	if (Out.Manifest.Cameras.empty() && !CameraDocuments.empty())
	{
		if (!ReadTextFile(CameraDocuments.front(), Text, OutError))
		{
			return false;
		}
		(void)ParseCameraList(Text, Out.Manifest.Cameras, OutError);
	}

	// ── WorldFX 挂点（逐文件追加；manifest 已提供的不重复）────────────────────────────────────
	for (const std::filesystem::path& Path : WorldFxDocuments)
	{
		if (!ReadTextFile(Path, Text, OutError))
		{
			return false;
		}
		if (!ParseWorldFxDocument(Text, Out.Manifest.WorldFx, OutError))
		{
			return false;
		}
	}

	// ── 实体 / 簇 / 层 ──────────────────────────────────────────────────────────────────────────
	for (const std::filesystem::path& Path : EntityDocuments)
	{
		if (!ReadTextFile(Path, Text, OutError))
		{
			return false;
		}
		FWorldEntityRecord Record;
		if (!ParseEntityDocument(Text, Record, OutError))
		{
			return false;
		}
		Out.Entities.push_back(std::move(Record));
	}

	for (const std::filesystem::path& Path : ClusterDocuments)
	{
		if (!ReadTextFile(Path, Text, OutError))
		{
			return false;
		}
		FWorldClusterRecord Record;
		if (!ParseClusterDocument(Text, Record, OutError))
		{
			return false;
		}
		Out.Clusters.push_back(std::move(Record));
	}

	for (const std::filesystem::path& Path : LayerDocuments)
	{
		if (!ReadTextFile(Path, Text, OutError))
		{
			return false;
		}
		FWorldLayerRecord Record;
		if (!ParseLayerDocument(Text, Record, OutError))
		{
			return false;
		}
		Out.Layers.push_back(std::move(Record));
	}

	if (!Out.bHasWorldDocument && !Out.bHasManifest && Out.Entities.empty() && Out.Clusters.empty())
	{
		SetError(OutError, "LoadWorldPackageFromDirectory: no Wave A content under '"
				+ Root.generic_string() + "'");
		return false;
	}

	// ── 缺省填充 ─────────────────────────────────────────────────────────────────────────────────
	if (Out.Grids.empty())
	{
		AppendDefaultGrids(Out);
	}
	if (Out.DataLayers.empty())
	{
		AppendDefaultDataLayers(Out);
	}

	// `.mlayer` 声明的层也进数据层表（`RegisterDataLayer` 需要它才能被 `SetDataLayerState` 驱动）。
	for (const FWorldLayerRecord& Layer : Out.Layers)
	{
		const bool bKnown = std::any_of(Out.DataLayers.begin(), Out.DataLayers.end(),
			[&Layer](const FDataLayerDesc& Desc) { return Desc.Name == Layer.LayerName; });
		if (bKnown)
		{
			continue;
		}
		FDataLayerDesc Desc;
		Desc.Name             = Layer.LayerName;
		Desc.ParentName       = Layer.ParentLayerName;
		Desc.LayerBit         = Layer.LayerBit;
		Desc.InitialStateType = static_cast<EDataLayerStateType>(
			std::min<std::uint32_t>(Layer.InitialStateValue, 2u));
		Out.DataLayers.push_back(std::move(Desc));
	}

	// ── 簇的 `overrides` 物化成实例（确定性 GUID 由 `localId` 派生）───────────────────────────
	for (const FWorldClusterRecord& Cluster : Out.Clusters)
	{
		for (const FWorldClusterInstance& Delta : Cluster.Instances)
		{
			if (Delta.bDeleted)
			{
				continue;
			}
			FWorldManifestInstanceDesc Instance;
			Instance.Name = Cluster.Name + "#" + std::to_string(Delta.LocalId);
			Instance.EntityGuid = FEntityGuid::FromName(Instance.Name, Cluster.Seed);
			Instance.Translation = Delta.Translation;
			Instance.RotationEulerRadians = Delta.RotationEulerRadians;
			Instance.Scale = Delta.Scale;
			Instance.MeshAssetGuid = Delta.AssetGuid.IsValid()
				? Delta.AssetGuid
				: (Cluster.AssetGuids.empty() ? FAssetGuid{} : Cluster.AssetGuids.front());
			Instance.Region    = Cluster.Region;
			Instance.GridName  = Cluster.GridName;
			Instance.DataLayer = Cluster.DataLayerNames.empty() ? std::string{} : Cluster.DataLayerNames.front();
			Out.Manifest.Instances.push_back(std::move(Instance));
		}
	}

	// ── 去重：同一 GUID 只保留一条（`.mentity` 优先，manifest 只补它没有的）─────────────────
	std::vector<FWorldManifestInstanceDesc> UniqueInstances;
	UniqueInstances.reserve(Out.Manifest.Instances.size());
	for (const FWorldManifestInstanceDesc& Instance : Out.Manifest.Instances)
	{
		bool bDuplicate = false;
		if (Instance.EntityGuid.IsValid())
		{
			bDuplicate = std::any_of(Out.Entities.begin(), Out.Entities.end(),
				[&Instance](const FWorldEntityRecord& Record)
				{ return Record.EntityGuid == Instance.EntityGuid; });
		}
		if (!bDuplicate)
		{
			UniqueInstances.push_back(Instance);
		}
	}
	Out.Manifest.Instances = std::move(UniqueInstances);

	Out.TotalInstanceCount = Out.Entities.size() + Out.Manifest.Instances.size();
	if (Out.WorldName.empty())
	{
		Out.WorldName = Root.filename().generic_string();
	}
	return true;
}

} // namespace Maho::WorldDetail
