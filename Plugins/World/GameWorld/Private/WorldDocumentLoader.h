/// @file
/// @brief Wave A 世界文档加载器（`GameWorld` 私有）：把转换后的工程目录读成 `FLoadedWorldPackage`。
///
/// 读取的内容（全部**可选**，缺哪个就跳过哪个，绝不因为少一个可选文档而整体失败）：
///   - `*.mworld`                       世界总契约（网格 / 数据层 / LWC 原语）
///   - `Regions/**/Entities/*.mentity`   单实体 OFPA
///   - `Regions/**/Clusters/*.mcluster`  批量小物件簇（其 `overrides` 被物化成实例）
///   - `Layers/*.mlayer`                 非破坏性覆写层（只做清单与统计）
///   - `WorldFX/*.mworldfx.json`         世界特效挂点
///   - `world_scene_manifest.json`       转换器产出的唯一运行时索引（优先）
///   - `benchmark_cameras.json`          对标机位
///
/// **确定性**是这个类的硬要求：文件枚举顺序在 Windows 上是不稳定的，所以每个集合都先按
/// `generic_string()` 排序再解析，使得"同一目录两次加载"得到逐元素一致的 `FLoadedWorldPackage`。
#pragma once

#include <GameWorld/WorldDocumentTypes.h>

#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::WorldDetail
{

/// @brief 目录 / 文本 → `FLoadedWorldPackage` 的纯函数集合。
///
/// 每个 `Parse*` 都是无状态的，可以独立单测（Sandbox 的 Wave A 组就是用临时目录里的合成文档驱动
/// 它们）；`LoadFromDirectory` 只负责枚举 + 排序 + 汇总。
class CWorldDocumentLoader
{
public:
	/// @brief 加载一个转换后的工程目录。
	/// @param ProjectDir 工程根（含 `Content/` 或直接含 `.mworld`）。
	/// @return `false` 只在"完全没有 Wave A 内容"或"主文档存在但畸形"时发生。
	[[nodiscard]] static bool LoadFromDirectory(std::string_view ProjectDir,
		FLoadedWorldPackage& Out, std::string* OutError = nullptr);

	/// @brief 解析 `.mworld`。
	[[nodiscard]] static bool ParseWorldDocument(std::string_view Json, FLoadedWorldPackage& Out,
		std::string* OutError = nullptr);

	/// @brief 解析 `world_scene_manifest.json`。
	[[nodiscard]] static bool ParseSceneManifest(std::string_view Json, FWorldSceneManifest& Out,
		std::string* OutError = nullptr);

	/// @brief 解析 `.mentity`。
	[[nodiscard]] static bool ParseEntityDocument(std::string_view Json, FWorldEntityRecord& Out,
		std::string* OutError = nullptr);

	/// @brief 解析 `.mcluster`。
	[[nodiscard]] static bool ParseClusterDocument(std::string_view Json, FWorldClusterRecord& Out,
		std::string* OutError = nullptr);

	/// @brief 解析 `.mlayer`。
	[[nodiscard]] static bool ParseLayerDocument(std::string_view Json, FWorldLayerRecord& Out,
		std::string* OutError = nullptr);

	/// @brief 解析 `benchmark_cameras.json`（顶层数组或 `{ "cameras": [...] }`）。
	[[nodiscard]] static bool ParseCameraList(std::string_view Json,
		std::vector<FWorldManifestCameraDesc>& Out, std::string* OutError = nullptr);

	/// @brief 解析一个 `*.mworldfx.json`（顶层数组 / `{ "effects": [...] }` / 单个对象）。
	[[nodiscard]] static bool ParseWorldFxDocument(std::string_view Json,
		std::vector<FWorldManifestWorldFxDesc>& Out, std::string* OutError = nullptr);
};

} // namespace Maho::WorldDetail
