/// @file
/// @brief OFPA 分区增量写盘器（`GameWorld` 私有）：`FWorldWriteEntity` → `main.mworld` +
///        `Regions/<rx>_<rz>/Entities/<guid32hex>.mentity` + `Layers/<layer>.mlayer`。
///
/// 它为什么必须和 `WorldDocumentLoader` 住在同一个插件里：写出的每一个字节都要能被那个加载器
/// **原样读回**。这个契约不是"差不多兼容"，而是双向的：
///   - 旋转：磁盘上是**度**，ECS 组件里是**弧度**。写出时除以 `WorldDocumentLoader.cpp` 的同一个
///     `KDegToRadians`，因此 `rad -> deg -> rad` 的往返误差只有 1 ulp 量级；
///   - 包围盒：`.mentity` 的 `worldBounds` 用"退化的点盒"（Min == Max == 平移），正是加载器在
///     "没有包围盒"时自己合成的那一个，所以读回来的 `Bounds` 与写出前逐分量一致；
///   - 键序 / 缩进 / 数字格式全部固定（2 空格缩进、最短往返 double、禁用 `NaN` / `Inf`），因此同一
///     份世界两次写盘得到**逐字节相同**的文件 —— 这是 Git 里"diff 只显示真正改了什么"的前提。
///
/// 三条不可退让的写盘规则：
///   1. **只覆写本次传入的 `.mentity`**：其他 Region / 其他实体的文件既不读也不写，更不删除。两个
///      Agent 各自保存自己的脏实体时，磁盘上只会多出两个互不相交的文件；
///   2. **`main.mworld` 只在缺失时创建**：已存在就一个字节都不动（网格配置归人类 / 转换器所有）；
///   3. **`.mlayer` 是合并写**：先解析已有文件里的实体 GUID 列表（`entities` 与
///      `operations[].targetGuid` 两种拼写都认），与本次集合求并、去重、排序后写回，同时原样保留
///      已有的 `operations` 操作记录。两个 Agent 写同一层时结果是两边的并集，而不是"后写覆盖先写"。
///
/// 依赖红线：只用 C++ 标准库 + 本插件的 `MiniJson` / `WorldPathUtil`，不链接任何插件 `.lib`，
/// 不包含 `<Windows.h>`。
#pragma once

#include <GameWorld/WorldDocumentTypes.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::WorldDetail
{

/// @brief 网格边长缺省值（米）：`CellSizeMetres <= 0` 时的回退值（与 `IGameWorld` 的契约一致）。
inline constexpr double KDefaultWorldCellSizeMetres = 64.0;

/// @brief 实体材质槽位数（与 `FMeshRenderComponent::KMaxMaterialSlots` 同值）。
///
/// 这里复制成常量而不是包含 `Components/StandardComponents.h`：写盘器只关心磁盘格式，不应该为了
/// 一个数组长度把整个组件头（以及它背后的 Asset / RHI / Math）拉进来。
inline constexpr std::size_t KWorldWriteMaterialSlotCount = 4;

/// @brief 一条待写盘的实体（writer 的纯输入：不含 ECS 句柄，只有磁盘上需要的字段）。
struct FWorldWriteEntity
{
	FEntityGuid Guid{};
	std::string DisplayName;
	/// @brief 网格键 `"<rx>_<rz>"`；空串时由 `Translation` 与 `CellSizeMetres` 推导。
	std::string Region;
	/// @brief `.mentity` 的 `gridName`；空串写出 `"MainArch"`。
	std::string GridName;
	/// @brief 所属层名（同时是 `Layers/<name>.mlayer` 的文件名主干）；空串走缺省层。
	std::string LayerName;

	FVec3d Translation{};
	FVec3d RotationEulerRadians{};
	FVec3d Scale{ 1.0, 1.0, 1.0 };

	FAssetGuid MeshAssetGuid{};
	std::array<FAssetGuid, KWorldWriteMaterialSlotCount> MaterialSlotGuids{};
	std::uint32_t MaterialSlotCount = 0;
	std::uint32_t Revision          = 0;
	bool          bVisible          = true;
};

/// @brief 一次 `WriteWorld` 调用需要的全部策略参数。
struct FWorldWriteOptions
{
	std::string WorldDir;
	double      CellSizeMetres   = KDefaultWorldCellSizeMetres;
	std::string DefaultLayerName = "Default";
	/// @brief `.mworld` 的 `displayName`；空串时用世界目录名（UTF-8，不失真）。
	std::string DisplayName;
};

/// @brief 一个层的写出参数（`bOverrideLayerBit == false` 时保留已有文件里的 `layerBit`）。
struct FWorldLayerWriteDesc
{
	std::string   LayerName;
	std::string   ParentLayerName;
	std::uint32_t LayerBit          = 0;
	bool          bOverrideLayerBit = false;
};

/// @brief 一次 `WriteWorld` 调用的结果（`WrittenRelativePaths` 已按字典序排序）。
struct FWorldWriteResult
{
	std::uint32_t            SavedEntityCount = 0;
	std::uint32_t            SavedRegionCount = 0;
	std::uint32_t            SavedLayerCount  = 0;
	std::vector<std::string> WrittenRelativePaths;
};

/// @brief 目录 / 实体 → OFPA 文档的纯函数集合（每个 `Serialize*` 都可以独立单测）。
class CWorldDocumentWriter
{
public:
	/// @brief 把一个实体集合增量写进 `Options.WorldDir`。
	///
	/// 写盘顺序是**确定性**的（实体按 `(Region, Guid)` 字典序、层按 `LayerName` 字典序、
	/// `WrittenRelativePaths` 最后再整体排序），因此同一份输入两次调用产生逐字节相同的文件树。
	/// @param Entities 待写实体；空集合是合法的（只保证目录 / `main.mworld` 就绪）。
	/// @return `false` 只在目录不可创建、文件不可写时发生（`OutError` 给出具体路径）。
	[[nodiscard]] static bool WriteWorld(const FWorldWriteOptions& Options,
		const std::vector<FWorldWriteEntity>& Entities, FWorldWriteResult& OutResult,
		std::string* OutError = nullptr);

	/// @brief 网格坐标文本 `"<rx>_<rz>"`（`rx = floor(X / CellSize)`，`CellSize <= 0` 回退 64）。
	[[nodiscard]] static std::string RegionNameOf(double X, double Z, double CellSizeMetres);

	/// @brief 文件名主干净化：把 Windows 非法字符（`<>:"/\|?*`）与控制字符换成 `_`。
	[[nodiscard]] static std::string SanitizeFileStem(std::string_view Name);

	/// @brief 一份 `.mentity` 的规范文本（`Entity.Region` 必须是已解析的网格键）。
	[[nodiscard]] static std::string SerializeEntityDocument(const FWorldWriteEntity& Entity);

	/// @brief 一份 `.mlayer` 的规范文本：已有文件的 GUID 与 `Guids` 求并、去重、排序后写回。
	/// @param ExistingJson 已有文件内容（空串 == 新建）；已有的 `operations` 会原样保留。
	[[nodiscard]] static std::string SerializeLayerDocument(const FWorldLayerWriteDesc& Desc,
		const std::vector<FEntityGuid>& Guids, std::string_view ExistingJson = {});

	/// @brief 一份 `main.mworld` 的规范文本（默认三档网格，`MainArch` 用 `CellSizeMetres`）。
	/// @param LayerNames 该世界实际写出的层名（去重排序后成为 `dataLayers`，逐个分配 `layerBit`）。
	[[nodiscard]] static std::string SerializeWorldDocument(double CellSizeMetres,
		std::string_view DisplayName, const std::vector<std::string>& LayerNames);

	/// @brief 解析已有 `.mlayer` 里的实体 GUID 列表并**追加**到 `Out`（不清空）。
	///
	/// 两种拼写都认：`entities` / `entityGuids`（字符串数组，或带 `entityGuid` / `guid` 的对象数组）
	/// 与 `operations[].targetGuid`（转换器写入的非破坏性操作也引用实体）。
	/// @return 至少解析出一个有效 GUID 时为 `true`；文件为空 / 畸形 / 没有列表时为 `false`（`Out` 不变）。
	[[nodiscard]] static bool ParseLayerEntityGuids(std::string_view Json,
		std::vector<FEntityGuid>& Out);
};

} // namespace Maho::WorldDetail