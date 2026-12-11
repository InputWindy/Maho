#include "WorldDocumentWriter.h"

#include "MiniJson.h"
#include "WorldPathUtil.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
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

/// @brief 弧度 → 度（磁盘 `.mentity` 的旋转单位）。
///
/// 与 `WorldDocumentLoader.cpp` 的 `KDegToRadians` 严格互逆：写出除以本常数、读入乘同一个常数，
/// 因此 `rad -> deg -> rad` 只损失 1 ulp 量级，远小于契约要求的 `1e-3`。
constexpr double KRadiansToDegrees = 57.29577951308232087679815481410517;

/// @brief 一层已经合并完成的 GUID 列表（去重 + 排序）。
using FGuidList = std::vector<FEntityGuid>;

void SetError(std::string* OutError, std::string Message)
{
	if (OutError != nullptr)
	{
		*OutError = std::move(Message);
	}
}

/// @brief 一个把非法 / 非有限浮点折叠成 `0.0` 的入口（JSON 里不允许 `NaN` / `Infinity`）。
[[nodiscard]] double SanitizeNumber(double Value) noexcept
{
	if (!std::isfinite(Value))
	{
		return 0.0;
	}
	// `-0.0` 与 `0.0` 在磁盘上必须是同一个文本，否则两次写盘会产生假的 diff。
	return (Value == 0.0) ? 0.0 : Value;
}

/// @brief 最短往返的 double 文本（`std::to_chars`，locale 无关、不产生 `1.0000000000000002`）。
void AppendNumber(std::string& Out, double Value)
{
	char       Buffer[64] = {};
	const auto Result     = std::to_chars(Buffer, Buffer + sizeof(Buffer), SanitizeNumber(Value));
	if (Result.ec != std::errc{})
	{
		Out += "0";
		return;
	}
	Out.append(Buffer, Result.ptr);
}

/// @brief 极简的规范 JSON 写出器：2 空格缩进、固定调用顺序即固定键序、尾部换行。
///
/// 它同时承担"原样重发一棵已解析子树"的职责（`.mlayer` 的 `operations`），因此 `Value(const
/// FJsonValue&)` 是必需的 —— 保存一个层不能丢掉另一个工具写进去的操作记录。
class CJsonTextBuilder
{
public:
	void BeginObject()
	{
		BeforeValue();
		Buffer.push_back('{');
		bFirstInContainer.push_back(true);
	}

	void EndObject() { EndContainer('}'); }

	void BeginArray()
	{
		BeforeValue();
		Buffer.push_back('[');
		bFirstInContainer.push_back(true);
	}

	void EndArray() { EndContainer(']'); }

	void Key(std::string_view Name)
	{
		BeforeValue();
		AppendQuoted(Name);
		Buffer += ": ";
		bAfterKey = true;
	}

	void String(std::string_view Value)
	{
		BeforeValue();
		AppendQuoted(Value);
	}

	void Number(double Value)
	{
		BeforeValue();
		AppendNumber(Buffer, Value);
	}

	void Unsigned(std::uint64_t Value)
	{
		BeforeValue();
		char       Buffer64[32] = {};
		const auto Result       = std::to_chars(Buffer64, Buffer64 + sizeof(Buffer64), Value);
		if (Result.ec == std::errc{})
		{
			Buffer.append(Buffer64, Result.ptr);
			return;
		}
		Buffer += "0";
	}

	void Boolean(bool Value)
	{
		BeforeValue();
		Buffer += (Value ? "true" : "false");
	}

	/// @brief 单行三元向量 `[x, y, z]` —— 变换数值占 3 行会让大世界文件体积翻三倍、diff 全是噪声。
	void Vector3(double X, double Y, double Z)
	{
		BeforeValue();
		Buffer.push_back('[');
		AppendNumber(Buffer, X);
		Buffer += ", ";
		AppendNumber(Buffer, Y);
		Buffer += ", ";
		AppendNumber(Buffer, Z);
		Buffer.push_back(']');
	}

	/// @brief 原样重发一个已解析的 JSON 子树（缩进跟随当前层级）。
	void Value(const FJsonValue& Node)
	{
		switch (Node.Type)
		{
		case EJsonValueType::Object:
			BeginObject();
			for (const FJsonMember& Member : Node.ObjectMembers)
			{
				Key(Member.Name);
				Value(Member.Value);
			}
			EndObject();
			break;
		case EJsonValueType::Array:
			BeginArray();
			for (const FJsonValue& Element : Node.ArrayValues)
			{
				Value(Element);
			}
			EndArray();
			break;
		case EJsonValueType::String:
			String(Node.StringValue);
			break;
		case EJsonValueType::Number:
			Number(Node.NumberValue);
			break;
		case EJsonValueType::Bool:
			Boolean(Node.BoolValue);
			break;
		case EJsonValueType::Null:
		default:
			BeforeValue();
			Buffer += "null";
			break;
		}
	}

	/// @brief 完整文档文本（结尾补一个换行，让 Git / 编辑器的"末行换行"约定成立）。
	[[nodiscard]] std::string GetText() const
	{
		std::string Text = Buffer;
		if (Text.empty() || Text.back() != '\n')
		{
			Text.push_back('\n');
		}
		return Text;
	}

private:
	void BeforeValue()
	{
		if (bAfterKey)
		{
			bAfterKey = false; // 值紧跟在 `"key": ` 之后，不需要分隔
			return;
		}
		if (bFirstInContainer.empty())
		{
			return; // 顶层值
		}
		if (!bFirstInContainer.back())
		{
			Buffer.push_back(',');
		}
		bFirstInContainer.back() = false;
		Buffer.push_back('\n');
		Buffer.append(bFirstInContainer.size() * 2, ' ');
	}

	void EndContainer(char Closing)
	{
		const bool bEmpty = bFirstInContainer.empty() ? true : bFirstInContainer.back();
		if (!bFirstInContainer.empty())
		{
			bFirstInContainer.pop_back();
		}
		if (!bEmpty)
		{
			Buffer.push_back('\n');
			Buffer.append(bFirstInContainer.size() * 2, ' ');
		}
		Buffer.push_back(Closing);
	}

	void AppendQuoted(std::string_view Value)
	{
		static constexpr char KHexDigits[] = "0123456789abcdef";

		Buffer.push_back('"');
		for (const char Character : Value)
		{
			const auto Byte = static_cast<unsigned char>(Character);
			switch (Character)
			{
			case '"':
				Buffer += "\\\"";
				break;
			case '\\':
				Buffer += "\\\\";
				break;
			case '\b':
				Buffer += "\\b";
				break;
			case '\f':
				Buffer += "\\f";
				break;
			case '\n':
				Buffer += "\\n";
				break;
			case '\r':
				Buffer += "\\r";
				break;
			case '\t':
				Buffer += "\\t";
				break;
			default:
				if (Byte < 0x20u)
				{
					Buffer += "\\u00";
					Buffer.push_back(KHexDigits[(Byte >> 4) & 0x0Fu]);
					Buffer.push_back(KHexDigits[Byte & 0x0Fu]);
				}
				else
				{
					// UTF-8 字节原样直出：文件是 UTF-8，不做转义也不做码页转换。
					Buffer.push_back(Character);
				}
				break;
			}
		}
		Buffer.push_back('"');
	}

	std::string       Buffer;
	std::vector<bool> bFirstInContainer;
	bool              bAfterKey = false;
};

/// @brief `[x, y, z]`（JSON 单行数组：磁盘上的向量拼写）。
void WriteVector3(CJsonTextBuilder& Json, const FVec3d& Value)
{
	Json.Vector3(Value.X, Value.Y, Value.Z);
}

/// @brief 弧度 → 度（逐分量）。
[[nodiscard]] FVec3d RadiansToDegrees(const FVec3d& Radians) noexcept
{
	return FVec3d{ Radians.X * KRadiansToDegrees, Radians.Y * KRadiansToDegrees,
		Radians.Z * KRadiansToDegrees };
}

/// @brief 写一个文本文件（父目录按需创建；二进制写，不做换行转换）。
[[nodiscard]] bool WriteTextFile(const std::filesystem::path& Path, std::string_view Text,
	std::string* OutError)
{
	std::error_code Error;
	if (Path.has_parent_path())
	{
		std::filesystem::create_directories(Path.parent_path(), Error);
		if (Error)
		{
			SetError(OutError, "cannot create '" + Path.parent_path().generic_string() + "': "
					+ Error.message());
			return false;
		}
	}

	std::ofstream File(Path, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		SetError(OutError, "cannot open '" + Path.generic_string() + "' for writing");
		return false;
	}
	File.write(Text.data(), static_cast<std::streamsize>(Text.size()));
	File.close();
	if (File.fail())
	{
		SetError(OutError, "writing '" + Path.generic_string() + "' failed");
		return false;
	}
	return true;
}

/// @brief `std::filesystem::path` 的一个 UTF-8 分量（ASCII 原样，非 ASCII 走 `u8string` 构造）。
[[nodiscard]] std::filesystem::path PathComponent(std::string_view Text)
{
	return PathFromUtf8(Text);
}

/// @brief 世界目录名（UTF-8 安全；`.mworld` 的 `displayName` 缺省值）。
[[nodiscard]] std::string DirectoryNameUtf8(const std::filesystem::path& Root)
{
	const std::u8string Utf8 = Root.filename().u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief 一个实体的可读名：调用方给的优先，否则由 GUID 派生（确定性，绝不随机）。
[[nodiscard]] std::string DisplayNameOf(const FWorldWriteEntity& Entity)
{
	if (!Entity.DisplayName.empty())
	{
		return Entity.DisplayName;
	}
	const std::string Guid = Entity.Guid.ToString();
	return "Entity_" + Guid.substr(0, 8);
}

/// @brief 去重 + 排序（`FEntityGuid` 自带全序，因此排序结果与插入顺序无关）。
void NormalizeGuids(FGuidList& Guids)
{
	Guids.erase(std::remove_if(Guids.begin(), Guids.end(),
					[](const FEntityGuid& Guid) { return !Guid.IsValid(); }),
		Guids.end());
	std::sort(Guids.begin(), Guids.end());
	Guids.erase(std::unique(Guids.begin(), Guids.end()), Guids.end());
}

/// @brief 一个网格坐标夹到 `int64` 的安全范围（`floor` 之后的 double 理论上可能是 `±Inf`）。
[[nodiscard]] std::int64_t ClampToInt64(double Value) noexcept
{
	if (!std::isfinite(Value))
	{
		return 0;
	}
	if (Value >= 9.0e15)
	{
		return 9000000000000000ll;
	}
	if (Value <= -9.0e15)
	{
		return -9000000000000000ll;
	}
	return static_cast<std::int64_t>(Value);
}

/// @brief 文件名里允许的 UTF-8 字节（Windows 的非法字符 + 控制字符之外全部放行）。
[[nodiscard]] bool IsFileStemCharacter(char Character) noexcept
{
	if (static_cast<unsigned char>(Character) < 0x20u)
	{
		return false;
	}
	switch (Character)
	{
	case '<':
	case '>':
	case ':':
	case '"':
	case '/':
	case '\\':
	case '|':
	case '?':
	case '*':
		return false;
	default:
		return true;
	}
}

} // namespace

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 网格键 / 文件名
// ════════════════════════════════════════════════════════════════════════════════════════════════════

std::string CWorldDocumentWriter::RegionNameOf(double X, double Z, double CellSizeMetres)
{
	const double CellSize = (std::isfinite(CellSizeMetres) && CellSizeMetres > 0.0)
		? CellSizeMetres
		: KDefaultWorldCellSizeMetres;

	// `floor` 而不是 `trunc`：负坐标必须落到它自己那一格里（-1 m 在 64 m 网格中是 -1 号格）。
	const double CellX = std::floor(SanitizeNumber(X) / CellSize);
	const double CellZ = std::floor(SanitizeNumber(Z) / CellSize);
	return std::to_string(ClampToInt64(CellX)) + "_" + std::to_string(ClampToInt64(CellZ));
}

std::string CWorldDocumentWriter::SanitizeFileStem(std::string_view Name)
{
	std::string Stem;
	Stem.reserve(Name.size());
	for (const char Character : Name)
	{
		Stem.push_back(IsFileStemCharacter(Character) ? Character : '_');
	}
	// 结尾的空格与点在 Windows 上会被静默截掉，那就不再是同一个文件了。
	while (!Stem.empty() && (Stem.back() == ' ' || Stem.back() == '.'))
	{
		Stem.pop_back();
	}
	if (Stem.empty())
	{
		Stem = "Default";
	}
	return Stem;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mentity
// ════════════════════════════════════════════════════════════════════════════════════════════════════

std::string CWorldDocumentWriter::SerializeEntityDocument(const FWorldWriteEntity& Entity)
{
	const FVec3d RotationDegrees = RadiansToDegrees(Entity.RotationEulerRadians);

	CJsonTextBuilder Json;
	Json.BeginObject();
	Json.Key("$type");
	Json.String("FEntityDocument");
	Json.Key("$version");
	Json.Unsigned(1);
	Json.Key("entityGuid");
	Json.String(Entity.Guid.ToString());
	Json.Key("displayName");
	Json.String(DisplayNameOf(Entity));
	Json.Key("region");
	Json.String(Entity.Region);
	Json.Key("gridName");
	Json.String(Entity.GridName.empty() ? std::string_view("MainArch") : std::string_view(Entity.GridName));

	// 退化点盒：加载器在没有 `worldBounds` 时合成的正是这一种，因此读回来的 Bounds 与写出前一致。
	Json.Key("worldBounds");
	Json.BeginObject();
	Json.Key("min");
	WriteVector3(Json, Entity.Translation);
	Json.Key("max");
	WriteVector3(Json, Entity.Translation);
	Json.EndObject();

	Json.Key("dataLayers");
	Json.BeginArray();
	if (!Entity.LayerName.empty())
	{
		Json.String(Entity.LayerName);
	}
	Json.EndArray();

	Json.Key("revision");
	Json.Unsigned(Entity.Revision);

	Json.Key("transform");
	Json.BeginObject();
	Json.Key("translation");
	WriteVector3(Json, Entity.Translation);
	Json.Key("rotation");
	WriteVector3(Json, RotationDegrees);
	Json.Key("scale");
	WriteVector3(Json, Entity.Scale);
	Json.EndObject();

	// 只有真的拥有网格 / 材质身份时才写组件条目：一个纯变换实体读回来必须还是纯变换实体，
	// 绝不能凭空长出一个缺省立方体。
	Json.Key("components");
	Json.BeginArray();
	const std::size_t SlotCount =
		std::min<std::size_t>(Entity.MaterialSlotCount, Entity.MaterialSlotGuids.size());
	if (Entity.MeshAssetGuid.IsValid() || SlotCount > 0)
	{
		Json.BeginObject();
		Json.Key("$type");
		Json.String("FMeshRenderComponent");
		Json.Key("meshAssetGuid");
		Json.String(GuidToString(Entity.MeshAssetGuid));
		Json.Key("bVisible");
		Json.Boolean(Entity.bVisible);
		if (SlotCount > 0)
		{
			Json.Key("materialSlotGuids");
			Json.BeginArray();
			for (std::size_t Index = 0; Index < SlotCount; ++Index)
			{
				Json.String(GuidToString(Entity.MaterialSlotGuids[Index]));
			}
			Json.EndArray();
		}
		Json.EndObject();
	}
	Json.EndArray();

	Json.EndObject();
	return Json.GetText();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mlayer（合并写）
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentWriter::ParseLayerEntityGuids(std::string_view Json, std::vector<FEntityGuid>& Out)
{
	if (Json.empty())
	{
		return false;
	}

	FJsonValue Root;
	if (!ParseJson(Json, Root, nullptr) || !Root.IsObject())
	{
		return false;
	}

	bool bFound = false;

	// 本插件自己写出的拼写：`entities` 数组；同时容忍 `entityGuids` 与对象元素。
	if (const FJsonValue* Entities = JsonFindFirst(Root, { "entities", "entityGuids", "entityGuidList" });
		Entities != nullptr && Entities->IsArray())
	{
		for (const FJsonValue& Node : Entities->ArrayValues)
		{
			FEntityGuid Guid;
			bool        bParsed = false;
			if (Node.IsString())
			{
				bParsed = FEntityGuid::Parse(Node.StringValue, Guid);
			}
			else if (Node.IsObject())
			{
				const FJsonValue* GuidNode = JsonFindFirst(Node, { "entityGuid", "guid" });
				bParsed = (GuidNode != nullptr && GuidNode->IsString())
					&& FEntityGuid::Parse(GuidNode->StringValue, Guid);
			}
			if (!bParsed || !Guid.IsValid())
			{
				continue;
			}
			Out.push_back(Guid);
			bFound = true;
		}
	}

	// 转换器写出的非破坏性操作也引用实体：合并时不能把它们漏掉，否则第二次保存会"丢掉"这些成员。
	if (const FJsonValue* Operations = Root.Find("operations"); Operations != nullptr
		&& Operations->IsArray())
	{
		for (const FJsonValue& Node : Operations->ArrayValues)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			const FJsonValue* GuidNode = JsonFindFirst(Node, { "targetGuid", "entityGuid" });
			if (GuidNode == nullptr || !GuidNode->IsString())
			{
				continue;
			}
			FEntityGuid Guid;
			if (!FEntityGuid::Parse(GuidNode->StringValue, Guid) || !Guid.IsValid())
			{
				continue;
			}
			Out.push_back(Guid);
			bFound = true;
		}
	}

	return bFound;
}

std::string CWorldDocumentWriter::SerializeLayerDocument(const FWorldLayerWriteDesc& Desc,
	const std::vector<FEntityGuid>& Guids, std::string_view ExistingJson)
{
	// 已有文件：头字段与 `operations` 全部保留（合并写的语义是"谁都不覆盖"，不是"我重写你的层"）。
	FJsonValue           Existing;
	const bool           bHasExisting = !ExistingJson.empty()
		&& ParseJson(ExistingJson, Existing, nullptr) && Existing.IsObject();

	std::string LayerName = Desc.LayerName;
	if (bHasExisting)
	{
		std::string ExistingName;
		if (JsonGetString(Existing, "layerName", ExistingName) && !ExistingName.empty())
		{
			LayerName = std::move(ExistingName);
		}
		else if (JsonGetString(Existing, "name", ExistingName) && !ExistingName.empty())
		{
			LayerName = std::move(ExistingName);
		}
	}
	if (LayerName.empty())
	{
		LayerName = "Default";
	}

	std::string LayerGuidText;
	if (bHasExisting)
	{
		(void)JsonGetString(Existing, "layerGuid", LayerGuidText);
	}
	FEntityGuid LayerGuid;
	if (!FEntityGuid::Parse(LayerGuidText, LayerGuid) || !LayerGuid.IsValid())
	{
		LayerGuid = FEntityGuid::FromName("layer:" + LayerName);
	}

	std::string   UsageType        = "Runtime";
	std::string   ParentLayerName  = Desc.ParentLayerName;
	std::string   InitialStateName = "Activated";
	std::uint32_t LayerBit         = Desc.LayerBit;
	std::uint32_t Revision         = 1;
	if (bHasExisting)
	{
		(void)JsonGetString(Existing, "usageType", UsageType);
		(void)JsonGetString(Existing, "initialStateType", InitialStateName);
		std::string ExistingParent;
		if (JsonGetString(Existing, "parentLayerName", ExistingParent))
		{
			// 已有文件的父层链优先：写盘器不知道层拓扑，绝不擅自改它。
			ParentLayerName = std::move(ExistingParent);
		}
		if (!Desc.bOverrideLayerBit)
		{
			std::uint32_t ExistingBit = LayerBit;
			if (JsonGetUInt32(Existing, "layerBit", ExistingBit) && ExistingBit <= 63u)
			{
				LayerBit = ExistingBit;
			}
		}
		std::uint32_t ExistingRevision = 0;
		if (JsonGetUInt32(Existing, "revision", ExistingRevision) && ExistingRevision > 0u)
		{
			Revision = ExistingRevision; // 保留版本号：重复保存同一层产生逐字节相同的文件
		}
	}

	FGuidList Merged = Guids;
	if (bHasExisting)
	{
		(void)ParseLayerEntityGuids(ExistingJson, Merged);
	}
	NormalizeGuids(Merged);

	CJsonTextBuilder Json;
	Json.BeginObject();
	Json.Key("$type");
	Json.String("FDataLayerDocument");
	Json.Key("$version");
	Json.Unsigned(1);
	Json.Key("layerGuid");
	Json.String(LayerGuid.ToString());
	Json.Key("layerName");
	Json.String(LayerName);
	Json.Key("usageType");
	Json.String(UsageType);
	Json.Key("layerBit");
	Json.Unsigned(LayerBit);
	Json.Key("parentLayerName");
	Json.String(ParentLayerName);
	Json.Key("initialStateType");
	Json.String(InitialStateName);
	Json.Key("revision");
	Json.Unsigned(Revision);
	Json.Key("entityCount");
	Json.Unsigned(static_cast<std::uint64_t>(Merged.size()));
	Json.Key("entities");
	Json.BeginArray();
	for (const FEntityGuid& Guid : Merged)
	{
		Json.String(Guid.ToString());
	}
	Json.EndArray();

	if (bHasExisting)
	{
		if (const FJsonValue* Operations = Existing.Find("operations");
			Operations != nullptr && Operations->IsArray() && !Operations->ArrayValues.empty())
		{
			Json.Key("operations");
			Json.Value(*Operations);
		}
	}

	Json.EndObject();
	return Json.GetText();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// .mworld（仅在缺失时写出）
// ════════════════════════════════════════════════════════════════════════════════════════════════════

std::string CWorldDocumentWriter::SerializeWorldDocument(double CellSizeMetres,
	std::string_view DisplayName, const std::vector<std::string>& LayerNames)
{
	const double CellSize = (std::isfinite(CellSizeMetres) && CellSizeMetres > 0.0)
		? CellSizeMetres
		: KDefaultWorldCellSizeMetres;

	std::vector<std::string> Layers = LayerNames;
	std::sort(Layers.begin(), Layers.end());
	Layers.erase(std::unique(Layers.begin(), Layers.end()), Layers.end());
	if (Layers.empty())
	{
		Layers.emplace_back("DL_Base");
	}

	const std::string Name = DisplayName.empty() ? std::string("World") : std::string(DisplayName);

	CJsonTextBuilder Json;
	Json.BeginObject();
	Json.Key("$type");
	Json.String("FWorldDocument");
	Json.Key("$version");
	Json.Unsigned(1);
	Json.Key("worldGuid");
	Json.String(FEntityGuid::FromName("world:" + Name).ToString());
	Json.Key("displayName");
	Json.String(Name);
	Json.Key("cellSize");
	Json.Number(CellSize);

	Json.Key("lwc");
	Json.BeginObject();
	Json.Key("origin");
	WriteVector3(Json, FVec3d{});
	Json.Key("tileSize");
	Json.Number(KWorldPartitionTileSize);
	Json.EndObject();

	// 三档默认网格（与 `WorldDocumentLoader.cpp` 的 `AppendDefaultGrids` 同规格），`MainArch`
	// 携带调用方传入的 `CellSizeMetres` —— 分区落盘的 `Regions/<rx>_<rz>` 就是按这一档切的。
	Json.Key("grids");
	Json.BeginArray();

	const auto WriteGrid = [&Json](std::string_view GridName, std::string_view GridType, double Cell,
									double LoadingRange, std::uint64_t Priority)
	{
		Json.BeginObject();
		Json.Key("gridName");
		Json.String(GridName);
		Json.Key("gridType");
		Json.String(GridType);
		Json.Key("cellSize");
		Json.Number(Cell);
		Json.Key("loadingRange");
		Json.Number(LoadingRange);
		Json.Key("maxLevelCount");
		Json.Unsigned(3);
		Json.Key("priority");
		Json.Unsigned(Priority);
		Json.EndObject();
	};

	WriteGrid("SmallProps", "SmallProps", 64.0, 128.0, 0);
	WriteGrid("MainArch", "MainArch", CellSize, CellSize * 2.0, 10);
	WriteGrid("Landmark", "Landmark", 1024.0, 2048.0, 20);
	Json.EndArray();

	// 数据层表：本世界实际写出的层，按名字排序逐个分配 `layerBit`（与 `Layers/*.mlayer` 完全一致，
	// 这样层位掩码不会出现两个层抢同一个 bit）。
	Json.Key("dataLayers");
	Json.BeginArray();
	for (std::size_t Index = 0; Index < Layers.size() && Index <= 63u; ++Index)
	{
		Json.BeginObject();
		Json.Key("layerName");
		Json.String(Layers[Index]);
		Json.Key("usageType");
		Json.String("Runtime");
		Json.Key("layerBit");
		Json.Unsigned(static_cast<std::uint64_t>(Index));
		Json.Key("initialStateType");
		Json.String("Activated");
		Json.Key("parentLayerName");
		Json.String("");
		Json.EndObject();
	}
	Json.EndArray();

	Json.EndObject();
	return Json.GetText();
}

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// 增量写盘
// ════════════════════════════════════════════════════════════════════════════════════════════════════

bool CWorldDocumentWriter::WriteWorld(const FWorldWriteOptions& Options,
	const std::vector<FWorldWriteEntity>& Entities, FWorldWriteResult& OutResult,
	std::string* OutError)
{
	OutResult = FWorldWriteResult{};

	if (Options.WorldDir.empty())
	{
		SetError(OutError, "SaveWorldEntitiesToDirectory: empty world directory");
		return false;
	}

	const double CellSize = (std::isfinite(Options.CellSizeMetres) && Options.CellSizeMetres > 0.0)
		? Options.CellSizeMetres
		: KDefaultWorldCellSizeMetres;
	const std::string DefaultLayer =
		Options.DefaultLayerName.empty() ? std::string("Default") : Options.DefaultLayerName;

	const std::filesystem::path Root = PathFromUtf8(Options.WorldDir);
	std::error_code             Error;
	if (!std::filesystem::exists(Root, Error))
	{
		std::filesystem::create_directories(Root, Error);
	}
	if (Error)
	{
		SetError(OutError, "cannot create world directory '" + Root.generic_string() + "': "
				+ Error.message());
		return false;
	}
	if (!std::filesystem::is_directory(Root, Error) || Error)
	{
		SetError(OutError, "world directory '" + Root.generic_string() + "' is not a directory");
		return false;
	}

	// ── 1. 归一化 + 去重（同一个 (Region, GUID) 只写一个文件：后出现的条目胜出）─────────────
	//
	// `std::map` 而不是哈希容器：迭代顺序就是 `(Region, GUID)` 的全序，因此两次保存的写盘顺序
	// （以及日志顺序、`WrittenRelativePaths` 的顺序）逐元素一致。
	struct FResolvedEntity
	{
		std::string Region;
		std::string Layer;
		const FWorldWriteEntity* Source = nullptr;
	};
	std::map<std::string, FResolvedEntity> Unique;

	for (const FWorldWriteEntity& Entity : Entities)
	{
		if (!Entity.Guid.IsValid())
		{
			continue; // 没有身份就没有文件名：调用方必须先把 GUID 分配好
		}

		FResolvedEntity Resolved;
		Resolved.Region = Entity.Region.empty()
			? RegionNameOf(Entity.Translation.X, Entity.Translation.Z, CellSize)
			: SanitizeFileStem(Entity.Region);
		Resolved.Layer = SanitizeFileStem(Entity.LayerName.empty() ? DefaultLayer : Entity.LayerName);
		Resolved.Source = &Entity;
		Unique[Resolved.Region + "/" + Entity.Guid.ToString()] = std::move(Resolved);
	}

	// ── 2. 实体：只写本次传入的 `.mentity`，其他文件一个字节都不碰 ────────────────────────────
	std::map<std::string, FGuidList> LayerGuids;
	std::vector<std::string>         WrittenPaths;
	std::uint32_t                    RegionCount = 0;
	std::string                      LastRegion;

	for (const auto& Pair : Unique)
	{
		const FResolvedEntity& Resolved = Pair.second;
		const FWorldWriteEntity& Source = *Resolved.Source;

		FWorldWriteEntity Document = Source;
		Document.Region    = Resolved.Region;
		Document.LayerName = Resolved.Layer;

		const std::string FileName = Document.Guid.ToString() + ".mentity";
		const std::filesystem::path Path = Root / PathComponent("Regions")
			/ PathComponent(Resolved.Region) / PathComponent("Entities") / PathComponent(FileName);
		if (!WriteTextFile(Path, SerializeEntityDocument(Document), OutError))
		{
			return false;
		}

		WrittenPaths.push_back(
			"Regions/" + Resolved.Region + "/Entities/" + FileName);
		LayerGuids[Resolved.Layer].push_back(Document.Guid);
		if (Resolved.Region != LastRegion)
		{
			LastRegion = Resolved.Region;
			++RegionCount;
		}
	}

	// ── 3. 层：并集写（`entities` 与已有 `operations` 都保留）────────────────────────────────
	//
	// `layerBit` 按层名字典序分配，与随后写出的 `main.mworld` 的 `dataLayers` 一一对应。
	std::vector<std::string> LayerOrder;
	LayerOrder.reserve(LayerGuids.size());
	for (const auto& Pair : LayerGuids)
	{
		LayerOrder.push_back(Pair.first);
	}

	std::uint32_t LayerWriteCount = 0;
	std::size_t   LayerIndex      = 0;
	for (const std::string& LayerName : LayerOrder)
	{
		const std::filesystem::path Path = Root / PathComponent("Layers")
			/ PathComponent(LayerName + ".mlayer");

		std::string Existing;
		if (std::filesystem::exists(Path, Error) && !Error)
		{
			(void)ReadTextFile(Path, Existing, nullptr); // 读不出来就按"新建"处理（绝不因此失败）
		}
		Error.clear();

		FWorldLayerWriteDesc Desc;
		Desc.LayerName          = LayerName;
		Desc.LayerBit           = (LayerIndex <= 63u) ? static_cast<std::uint32_t>(LayerIndex) : 0u;
		Desc.bOverrideLayerBit  = false; // 已有文件的 bit 优先（别的工具可能已经给它定过位）
		if (!WriteTextFile(Path, SerializeLayerDocument(Desc, LayerGuids[LayerName], Existing), OutError))
		{
			return false;
		}
		WrittenPaths.push_back("Layers/" + LayerName + ".mlayer");
		++LayerWriteCount;
		++LayerIndex;
	}

	// ── 4. main.mworld：只在缺失时创建 ──────────────────────────────────────────────────────
	const std::filesystem::path WorldDocumentPath = Root / PathComponent("main.mworld");
	bool                        bWorldDocumentExists = false;
	if (const bool bExists = std::filesystem::exists(WorldDocumentPath, Error); !Error)
	{
		bWorldDocumentExists = bExists;
	}
	Error.clear();

	if (!bWorldDocumentExists)
	{
		const std::string DisplayName = Options.DisplayName.empty()
			? DirectoryNameUtf8(Root)
			: Options.DisplayName;
		if (!WriteTextFile(WorldDocumentPath,
				SerializeWorldDocument(CellSize, DisplayName, LayerOrder), OutError))
		{
			return false;
		}
		WrittenPaths.push_back("main.mworld");
	}

	std::sort(WrittenPaths.begin(), WrittenPaths.end());

	OutResult.SavedEntityCount = static_cast<std::uint32_t>(Unique.size());
	OutResult.SavedRegionCount = RegionCount;
	OutResult.SavedLayerCount  = LayerWriteCount;
	OutResult.WrittenRelativePaths = std::move(WrittenPaths);
	return true;
}

} // namespace Maho::WorldDetail