/// @file
/// @brief The editor-only DCC import contract (`AssimpImporter.dll`, `TYPE Editor`): an external
///        `.glb` / `.gltf` / `.fbx` / `.obj` / `.stl` / `.ply` model, or a `.png` / `.jpg` / `.tga` /
///        `.bmp` / `.hdr` image, is decomposed into ENGINE-NATIVE `.masset` files on disk.
///
/// The layering rule this header encodes:
///   - `<assimp/...>` never appears here (nor in ANY `Public/` header of this repo). The whole
///     third-party surface is private to `Private/AssimpImporterModule.cpp`, and the DLL statically
///     absorbs `assimp` + `zlibstatic`, so `AssimpImporter.dll`'s PE import table is
///     `MahoCore.dll + CRT + KERNEL32.dll` -- zero third-party DLL, zero cross-plugin `.lib`.
///   - **An import writes files, never entities.** The result is a set of `.masset` assets plus the
///     guids that identify them; adding a prefab to a `World` is the CALLER's decision (the editor's
///     asset browser / the drag-and-drop layer of Step 4.2). That is what lets the same import run
///     in a headless tool, in a batch cooker, or from a CLI test.
///   - **Only the `Editor` preset ever compiles Assimp.** The plugin is `TYPE Editor`, so a `Runtime`
///     configure prints `[Maho] Skipping Editor-only plugin`, generates no target and therefore puts
///     no `Assimp*` file into `build/runtime/bin` -- the "runtime has no Assimp" promise is a build
///     system property, not a checklist.
#pragma once

#include <Asset/IAsset.h>

#include <Core/Base/TypeToken.h>
#include <Core/Module/ServiceRegistry.h>

#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief How a DCC file is turned into engine-native assets.
struct FAssimpImportOptions
{
	bool  bFlipUVs          = true;  ///< flip V (Vulkan / D3D-style Y-down texture space)
	bool  bGenerateNormals  = true;  ///< generate smooth normals when the file has none
	bool  bCalcTangentSpace = true;  ///< compute tangents / bitangents for a future normal-mapped pass
	bool  bMergeMeshes      = false; ///< `false` == one `SM_*` per `aiMesh` and a real `PF_*` hierarchy
	float UniformScale      = 1.0f;  ///< applied to every position and to the mesh AABB
};

/// @brief What one import produced: the root prefab guid plus every guid / file it wrote.
///
/// The vectors are in WRITE order, so a caller that wants "the first texture" or "the mesh of node 0"
/// has a stable index. `WrittenFiles` carries the absolute paths, which is what a test asserts
/// against ("the file really exists on disk").
struct FAssimpImportResult
{
	bool                     bSucceeded = false;
	std::string              ErrorMessage;
	FAssetGuid               PrefabGuid{};
	std::vector<FAssetGuid>  TextureGuids;
	std::vector<FAssetGuid>  MaterialGuids;
	std::vector<FAssetGuid>  MeshGuids;
	std::vector<std::string> WrittenFiles;
};

/// @brief The editor-only importer service (implemented by the anonymous `AssimpImporter.dll`).
class IAssimpImporterService
{
public:
	virtual ~IAssimpImporterService() = default;

	/// @brief Decomposes an external DCC model into engine-native `.masset` files under `OutputDir`.
	///
	/// Writes `T_*.masset` (textures), `M_*.masset` (materials), `SM_*.masset` (meshes) and
	/// `PF_*.masset` (the node hierarchy) and refreshes the asset registry for `OutputDir`.
	/// @param SourceDccPath   `.glb` / `.gltf` / `.fbx` / `.obj` / `.stl` / `.ply` on disk.
	/// @param OutputContentDir Directory the assets land in (created when missing).
	/// @return The guids / files that were written; `bSucceeded == false` with an `ErrorMessage`
	///         when the file cannot be read, Assimp cannot parse it, or no mesh was produced.
	/// @note Never touches a `World` / an entity: an import is a file operation.
	virtual FAssimpImportResult ImportModelToContent(std::string_view SourceDccPath,
		std::string_view OutputContentDir, const FAssimpImportOptions& Options = {}) = 0;

	/// @brief Decodes an external image and writes it as a `T_*.masset` engine-native texture asset.
	/// @param SourceImagePath `.png` / `.jpg` / `.tga` / `.bmp` / `.hdr` on disk.
	/// @param OutputContentDir Directory the asset lands in (created when missing).
	virtual FAssimpImportResult ImportImageToContent(std::string_view SourceImagePath,
		std::string_view OutputContentDir) = 0;

	/// @brief The model extensions this build can parse (`{"glb","gltf","fbx","obj","stl","ply"}`).
	[[nodiscard]] virtual std::vector<std::string> GetSupportedModelExtensions() const = 0;

	/// @brief The image extensions this build can decode (`{"png","jpg","jpeg","tga","bmp","hdr"}`).
	[[nodiscard]] virtual std::vector<std::string> GetSupportedImageExtensions() const = 0;
};

/// @brief Anonymous lookup of the importer service (`nullptr` outside an `Editor` build).
[[nodiscard]] inline IAssimpImporterService* GetAssimpImporter() noexcept
{
	return GetService<IAssimpImporterService>();
}

} // namespace Maho