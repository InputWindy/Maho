/// @file
/// @brief Anonymous `AssimpImporter.dll` (`TYPE Editor`): the ONE translation unit of this repository
///        that includes `<assimp/...>`.
///
/// What it does -- decompose an external DCC file into engine-native `.masset` assets:
///   1. `Assimp::Importer` parses `.glb` / `.gltf` / `.fbx` / `.obj` / `.stl` / `.ply` with a minimal,
///      deterministic post-process chain (triangulate + join-identical + bounding boxes);
///   2. every texture (embedded `aiTexture` compressed bytes, embedded raw `aiTexel` array, or an
///      external file next to the model) is decoded through `IAssetService::DecodeImageBytes`
///      (`stb_image`) and written as `T_*.masset`;
///   3. every `aiMaterial` becomes an `M_*.masset` (`FMaterialAsset`) that references those textures BY
///      GUID -- never by path;
///   4. every `aiMesh` becomes an `SM_*.masset` (`FStaticMeshAsset`) carrying its AABB and its default
///      material guid;
///   5. the `aiNode` hierarchy becomes one `PF_*.masset` (`FPrefabAsset`) whose nodes carry local
///      transform values plus mesh / material guids.
///
/// It never creates an entity: an import is a FILE operation, and the caller decides when (and
/// whether) a prefab becomes part of a `World`.
///
/// Import table (verified with `dumpbin /DEPENDENTS`): `MahoCore.dll + CRT + KERNEL32.dll`. `assimp`
/// and `zlibstatic` are absorbed STATICALLY by this DLL, so no third-party DLL is ever loaded and no
/// cross-plugin `.lib` is imported. The whole plugin is `TYPE Editor`, so a `Runtime` configure never
/// compiles Assimp at all.

#include <AssimpImporter/IAssimpImporter.h>

#include <Asset/AssetContainer.h>
#include <Asset/IAsset.h>
#include <StandardAssets/StandardAssets.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Paths/IPaths.h>

#if defined(_MSC_VER)
#	pragma warning(push, 0)
#endif
#include <assimp/Importer.hpp>
#include <assimp/material.h>
#include <assimp/postprocess.h>
#include <assimp/scene.h>
#include <assimp/texture.h>
#if defined(_MSC_VER)
#	pragma warning(pop)
#endif

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{

/// @brief Builds a filesystem path from a UTF-8 view (the engine's ONE path encoding on the wire).
///
/// `std::filesystem::path(std::string)` would interpret the bytes in the ANSI code page on Windows and
/// mangle a CJK content root, so the `char8_t` range constructor is the only correct conversion here.
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Utf8)
{
	if (Utf8.empty())
	{
		return {};
	}
	const auto* Begin = reinterpret_cast<const char8_t*>(Utf8.data());
	return std::filesystem::path(Begin, Begin + Utf8.size());
}

/// @brief The inverse of `PathFromUtf8` (UTF-8 bytes, never the ANSI code page).
///
/// `IAssetService` speaks UTF-8 AND Assimp's `DefaultIOSystem` converts UTF-8 to `wchar_t` before
/// `_wfopen`, so this single spelling is what both sides expect.
[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief Turns any spelling of a file / folder name into a filesystem-safe asset-name fragment.
[[nodiscard]] std::string SanitizeName(std::string_view Text)
{
	std::string Clean;
	Clean.reserve(Text.size());
	for (const char Character : Text)
	{
		const bool bSafe = (Character >= 'a' && Character <= 'z')
			|| (Character >= 'A' && Character <= 'Z') || (Character >= '0' && Character <= '9')
			|| Character == '_' || Character == '-';
		Clean.push_back(bSafe ? Character : '_');
	}
	if (Clean.empty())
	{
		Clean = "Asset";
	}
	return Clean;
}

/// @brief Reads a whole file into memory (`false` when it cannot be opened / is empty).
[[nodiscard]] bool ReadFileBytes(const std::filesystem::path& PhysicalPath,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();

	std::ifstream File(PhysicalPath, std::ios::binary | std::ios::ate);
	if (!File.is_open())
	{
		return false;
	}
	const std::streamoff Size = File.tellg();
	if (Size <= 0)
	{
		return false;
	}
	OutBytes.resize(static_cast<std::size_t>(Size));
	File.seekg(0, std::ios::beg);
	File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Size));
	if (File.fail())
	{
		OutBytes.clear();
		return false;
	}
	return true;
}

/// @brief Converts one `aiTexture` into the engine's canonical RGBA8 image (compressed OR raw).
[[nodiscard]] bool ConvertAiTexture(const aiTexture& Texture,
	const Maho::IStandardAssetCodecService& Codecs, Maho::FTexture2DAsset& OutTexture)
{
	OutTexture = Maho::FTexture2DAsset{};

	// `mHeight == 0` means `pcData` is a COMPRESSED image of `mWidth` BYTES (jpg / png / ...): exactly
	// the buffer `stb_image` wants, so no temporary file is ever written.
	if (Texture.mHeight == 0)
	{
		if (Texture.pcData == nullptr || Texture.mWidth == 0)
		{
			return false;
		}
		const std::span<const std::byte> Bytes(reinterpret_cast<const std::byte*>(Texture.pcData),
			static_cast<std::size_t>(Texture.mWidth));

		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba8;
		if (!Codecs.DecodeImageBytes(Bytes, Width, Height, Rgba8))
		{
			return false;
		}
		OutTexture.Width  = Width;
		OutTexture.Height = Height;
		OutTexture.Rgba8  = std::move(Rgba8);
		return OutTexture.IsValid();
	}

	// Otherwise `pcData` is an array of raw `aiTexel` values (BGRA in memory) -- reorder to RGBA8.
	if (Texture.pcData == nullptr || Texture.mWidth == 0 || Texture.mHeight == 0)
	{
		return false;
	}

	OutTexture.Width  = Texture.mWidth;
	OutTexture.Height = Texture.mHeight;
	OutTexture.Rgba8.resize(static_cast<std::size_t>(Texture.mWidth) * Texture.mHeight * 4u);

	for (std::size_t Index = 0; Index < static_cast<std::size_t>(Texture.mWidth) * Texture.mHeight;
		++Index)
	{
		const aiTexel& Texel = Texture.pcData[Index];
		const std::size_t Offset = Index * 4u;
		OutTexture.Rgba8[Offset + 0] = static_cast<std::byte>(Texel.r);
		OutTexture.Rgba8[Offset + 1] = static_cast<std::byte>(Texel.g);
		OutTexture.Rgba8[Offset + 2] = static_cast<std::byte>(Texel.b);
		OutTexture.Rgba8[Offset + 3] = static_cast<std::byte>(Texel.a);
	}
	return OutTexture.IsValid();
}

} // namespace

namespace Maho
{

/// @brief The anonymous `AssimpImporter` module: `IModule` (install/uninstall) + the importer service.
class FAssimpImporterModule final : public IModule, public IAssimpImporterService
{
public:
	FAssimpImporterModule()           = default;
	~FAssimpImporterModule() override = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override
	{
		if (!ModuleContext.Services.Register<IAssimpImporterService>(
				static_cast<IAssimpImporterService*>(this)))
		{
			MAHO_LOG_ERROR("AssimpImporter", "IAssimpImporterService registration failed");
			return false;
		}
		MAHO_LOG_INFO("AssimpImporter",
			"editor DCC importer ready (static Assimp: glb/gltf/fbx/obj/stl/ply -> .masset)");
		return true;
	}

	void Shutdown(FModuleContext& ModuleContext) override
	{
		ModuleContext.Services.Unregister<IAssimpImporterService>(
			static_cast<IAssimpImporterService*>(this));
		MAHO_LOG_INFO("AssimpImporter", "editor DCC importer shut down");
	}

	// ── IAssimpImporterService ────────────────────────────────────────────────────────────

	FAssimpImportResult ImportModelToContent(std::string_view SourceDccPath,
		std::string_view OutputContentDir, const FAssimpImportOptions& Options) override;

	FAssimpImportResult ImportImageToContent(std::string_view SourceImagePath,
		std::string_view OutputContentDir) override;

	[[nodiscard]] std::vector<std::string> GetSupportedModelExtensions() const override
	{
		return { "glb", "gltf", "fbx", "obj", "stl", "ply" };
	}

	[[nodiscard]] std::vector<std::string> GetSupportedImageExtensions() const override
	{
		return { "png", "jpg", "jpeg", "tga", "bmp", "hdr" };
	}

private:
	/// @brief Writes one in-memory image as a `T_*.masset` and records the result.
	[[nodiscard]] bool WriteTextureAsset(IAssetService& Asset, const std::filesystem::path& Directory,
		const std::string& FileName, const FAssetGuid& Guid, const FTexture2DAsset& Texture,
		FAssimpImportResult& Result, std::vector<std::pair<FAssetExportHandle, std::string>>& Exports);
};

FAssimpImportResult FAssimpImporterModule::ImportModelToContent(std::string_view SourceDccPath,
	std::string_view OutputContentDir, const FAssimpImportOptions& Options)
{
	FAssimpImportResult Result;

	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr || !Asset->Initialize())
	{
		Result.ErrorMessage = "IAssetService is unavailable (Asset plugin not installed / not ready)";
		return Result;
	}
	// The concrete image format knowledge lives in `StandardAssets` (the Asset plugin is format-free).
	IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
	if (Codecs == nullptr)
	{
		Result.ErrorMessage =
			"IStandardAssetCodecService is unavailable (StandardAssets plugin not installed)";
		return Result;
	}
	if (SourceDccPath.empty() || OutputContentDir.empty())
	{
		Result.ErrorMessage = "ImportModelToContent needs a source file AND an output directory";
		return Result;
	}

	const std::filesystem::path SourcePath = PathFromUtf8(SourceDccPath);
	const std::filesystem::path OutputDirectory = PathFromUtf8(OutputContentDir);

	std::error_code ErrorCode;
	if (!std::filesystem::is_regular_file(SourcePath, ErrorCode) || ErrorCode)
	{
		Result.ErrorMessage = "the source model does not exist: " + ToUtf8(SourcePath);
		return Result;
	}
	std::filesystem::create_directories(OutputDirectory, ErrorCode);
	if (ErrorCode)
	{
		Result.ErrorMessage = "could not create the output directory: " + ToUtf8(OutputDirectory);
		return Result;
	}

	const std::string ModelName = SanitizeName(ToUtf8(SourcePath.stem()));
	const float       Scale     = (std::abs(Options.UniformScale) > 1.0e-6f) ? Options.UniformScale
																			: 1.0f;

	// ── 1) Parse ─────────────────────────────────────────────────────────────────────────────
	unsigned int Flags = static_cast<unsigned int>(aiProcess_Triangulate)
		| static_cast<unsigned int>(aiProcess_JoinIdenticalVertices)
		| static_cast<unsigned int>(aiProcess_GenBoundingBoxes)
		| static_cast<unsigned int>(aiProcess_SortByPType);
	if (Options.bMergeMeshes)
	{
		Flags |= static_cast<unsigned int>(aiProcess_PreTransformVertices);
	}
	if (Options.bFlipUVs)
	{
		Flags |= static_cast<unsigned int>(aiProcess_FlipUVs);
	}
	if (Options.bGenerateNormals)
	{
		Flags |= static_cast<unsigned int>(aiProcess_GenSmoothNormals);
	}
	if (Options.bCalcTangentSpace)
	{
		Flags |= static_cast<unsigned int>(aiProcess_CalcTangentSpace);
	}

	Assimp::Importer Importer;
	const aiScene*    Scene = Importer.ReadFile(ToUtf8(SourcePath), Flags);
	if (Scene == nullptr || Scene->mRootNode == nullptr)
	{
		Result.ErrorMessage = std::string("Assimp could not read the model: ")
			+ Importer.GetErrorString();
		return Result;
	}
	if (Scene->mNumMeshes == 0)
	{
		Result.ErrorMessage = "the model holds no mesh (an import needs at least one triangle)";
		return Result;
	}

	MAHO_LOG_INFO("AssimpImporter", "'{}': {} mesh(es), {} material(s), {} embedded texture(s)",
		ToUtf8(SourcePath.filename()), Scene->mNumMeshes, Scene->mNumMaterials,
		Scene->mNumTextures);

	std::vector<std::pair<FAssetExportHandle, std::string>> PendingExports;
	const auto Export = [&PendingExports](const FAssetExportHandle& Handle, const std::string& Path)
	{
		if (Handle.IsValid())
		{
			PendingExports.emplace_back(Handle, Path);
		}
	};

	// ── 2) Textures: the embedded `aiTexture` table, indexed exactly like a `*N` reference ────
	struct FTextureReference
	{
		FAssetGuid Guid{};
		bool       bValid = false;
	};
	std::vector<FTextureReference> EmbeddedTextures(Scene->mNumTextures);

	for (unsigned int Index = 0; Index < Scene->mNumTextures; ++Index)
	{
		FTexture2DAsset Texture;
		if (!ConvertAiTexture(*Scene->mTextures[Index], *Codecs, Texture))
		{
			MAHO_LOG_WARN("AssimpImporter", "'{}': embedded texture {} could not be decoded",
				ModelName, Index);
			continue;
		}

		const FAssetGuid Guid = MakeDeterministicGuid("masset/" + ModelName + "/T_" + std::to_string(Index));
		const std::string FileName = "T_" + ModelName + "_" + std::to_string(Index) + ".masset";
		const std::filesystem::path Destination = OutputDirectory / FileName;

		const FAssetExportHandle Handle = Asset->ExportMassetAsync<FTexture2DAsset>(
			ToUtf8(Destination), Guid, {}, Texture);
		if (!Handle.IsValid())
		{
			Result.ErrorMessage = "could not queue the texture asset " + FileName;
			return Result;
		}

		EmbeddedTextures[Index].Guid   = Guid;
		EmbeddedTextures[Index].bValid = true;
		Result.TextureGuids.push_back(Guid);
		Result.WrittenFiles.push_back(ToUtf8(Destination));
		Export(Handle, ToUtf8(Destination));
	}

	// External images are loaded at most once per path, and their guids are deterministic too.
	std::unordered_map<std::string, FAssetGuid> ExternalTextureGuids;
	const auto ImportExternalTexture = [&](const std::string& RelativePath) -> FAssetGuid
	{
		const auto Cached = ExternalTextureGuids.find(RelativePath);
		if (Cached != ExternalTextureGuids.end())
		{
			return Cached->second;
		}

		const std::filesystem::path TexturePath = SourcePath.parent_path() / RelativePath;
		std::vector<std::byte>      Bytes;
		if (!ReadFileBytes(TexturePath, Bytes))
		{
			MAHO_LOG_WARN("AssimpImporter", "'{}': external texture '{}' is unreadable", ModelName,
				ToUtf8(TexturePath));
			return {};
		}

		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba8;
		if (!Codecs->DecodeImageBytes(Bytes, Width, Height, Rgba8))
		{
			return {};
		}

		FTexture2DAsset Texture;
		Texture.Width  = Width;
		Texture.Height = Height;
		Texture.Rgba8  = std::move(Rgba8);

		const std::string Stem  = SanitizeName(ToUtf8(TexturePath.stem()));
		const FAssetGuid  Guid  = MakeDeterministicGuid("masset/" + ModelName + "/T_" + Stem);
		const std::string FileName = "T_" + ModelName + "_" + Stem + ".masset";
		const std::filesystem::path Destination = OutputDirectory / FileName;

		const FAssetExportHandle Handle = Asset->ExportMassetAsync<FTexture2DAsset>(
			ToUtf8(Destination), Guid, {}, Texture);
		if (!Handle.IsValid())
		{
			return {};
		}

		ExternalTextureGuids.emplace(RelativePath, Guid);
		Result.TextureGuids.push_back(Guid);
		Result.WrittenFiles.push_back(ToUtf8(Destination));
		Export(Handle, ToUtf8(Destination));
		return Guid;
	};

	// ── 3) Materials ─────────────────────────────────────────────────────────────────────────
	std::vector<FAssetGuid> MaterialGuids(Scene->mNumMaterials);

	for (unsigned int Index = 0; Index < Scene->mNumMaterials; ++Index)
	{
		const aiMaterial* Source = Scene->mMaterials[Index];
		if (Source == nullptr)
		{
			continue;
		}

		FMaterialAsset Material;
		const aiString MaterialName = Source->GetName();
		Material.Name = (MaterialName.length > 0)
			? std::string(MaterialName.C_Str())
			: ModelName + "_Mat" + std::to_string(Index);

		// PBR base colour first, the legacy diffuse colour as the fallback every importer fills.
		aiColor4D BaseColor(1.0f, 1.0f, 1.0f, 1.0f);
		if (Source->Get(AI_MATKEY_BASE_COLOR, BaseColor) != aiReturn_SUCCESS)
		{
			(void)Source->Get(AI_MATKEY_COLOR_DIFFUSE, BaseColor);
		}
		Material.BaseColor = FVec4{ BaseColor.r, BaseColor.g, BaseColor.b, BaseColor.a };

		aiColor3D Emissive(0.0f, 0.0f, 0.0f);
		if (Source->Get(AI_MATKEY_COLOR_EMISSIVE, Emissive) == aiReturn_SUCCESS)
		{
			Material.EmissiveColor = FVec3{ Emissive.r, Emissive.g, Emissive.b };
		}

		float Metallic = 0.0f;
		if (Source->Get(AI_MATKEY_METALLIC_FACTOR, Metallic) != aiReturn_SUCCESS)
		{
			(void)Source->Get(AI_MATKEY_REFLECTIVITY, Metallic);
		}
		Material.Metallic = (std::max)(0.0f, (std::min)(1.0f, Metallic));

		float Roughness = 0.5f;
		(void)Source->Get(AI_MATKEY_ROUGHNESS_FACTOR, Roughness);
		Material.Roughness = (std::max)(0.0f, (std::min)(1.0f, Roughness));

		int TwoSided = 0;
		if (Source->Get(AI_MATKEY_TWOSIDED, TwoSided) == aiReturn_SUCCESS)
		{
			Material.bDoubleSided = (TwoSided != 0);
		}

		float Opacity = 1.0f;
		if (Source->Get(AI_MATKEY_OPACITY, Opacity) == aiReturn_SUCCESS)
		{
			Material.bAlphaBlend = Opacity < 0.999f;
		}

		const auto ResolveTexture = [&](aiTextureType Type, unsigned int Slot) -> FAssetGuid
		{
			aiString Reference;
			if (Source->GetTexture(Type, Slot, &Reference) != aiReturn_SUCCESS)
			{
				return {};
			}
			const std::string ReferencePath = Reference.C_Str();
			if (ReferencePath.empty())
			{
				return {};
			}
			if (ReferencePath.front() == '*')
			{
				const long EmbeddedIndex = std::strtol(ReferencePath.c_str() + 1, nullptr, 10);
				if (EmbeddedIndex >= 0
					&& static_cast<std::size_t>(EmbeddedIndex) < EmbeddedTextures.size())
				{
					return EmbeddedTextures[static_cast<std::size_t>(EmbeddedIndex)].Guid;
				}
				return {};
			}
			return ImportExternalTexture(ReferencePath);
		};

		Material.AlbedoTextureGuid = ResolveTexture(aiTextureType_BASE_COLOR, 0);
		if (!Material.AlbedoTextureGuid.IsValid())
		{
			Material.AlbedoTextureGuid = ResolveTexture(aiTextureType_DIFFUSE, 0);
		}
		Material.NormalTextureGuid = ResolveTexture(aiTextureType_NORMALS, 0);
		Material.OrmTextureGuid    = ResolveTexture(aiTextureType_DIFFUSE_ROUGHNESS, 0);
		if (!Material.OrmTextureGuid.IsValid())
		{
			Material.OrmTextureGuid = ResolveTexture(aiTextureType_METALNESS, 0);
		}
		if (!Material.OrmTextureGuid.IsValid())
		{
			Material.OrmTextureGuid = ResolveTexture(aiTextureType_AMBIENT_OCCLUSION, 0);
		}

		std::vector<FAssetGuid> Dependencies;
		for (const FAssetGuid& TextureGuid :
			{ Material.AlbedoTextureGuid, Material.NormalTextureGuid, Material.OrmTextureGuid })
		{
			if (TextureGuid.IsValid())
			{
				Dependencies.push_back(TextureGuid);
			}
		}

		const FAssetGuid Guid = MakeDeterministicGuid(
			"masset/" + ModelName + "/M_" + std::to_string(Index));
		const std::string FileName = "M_" + ModelName + "_" + std::to_string(Index) + ".masset";
		const std::filesystem::path Destination = OutputDirectory / FileName;

		const FAssetExportHandle Handle = Asset->ExportMassetAsync<FMaterialAsset>(
			ToUtf8(Destination), Guid, std::move(Dependencies), Material);
		if (!Handle.IsValid())
		{
			Result.ErrorMessage = "could not queue the material asset " + FileName;
			return Result;
		}

		MaterialGuids[Index] = Guid;
		Result.MaterialGuids.push_back(Guid);
		Result.WrittenFiles.push_back(ToUtf8(Destination));
		Export(Handle, ToUtf8(Destination));
	}

	// ── 4) Meshes: SoA streams (positions / normals / TANGENTS / uv0) + indices + AABB + material ──
	std::vector<FAssetGuid> MeshGuids(Scene->mNumMeshes);

	for (unsigned int Index = 0; Index < Scene->mNumMeshes; ++Index)
	{
		const aiMesh* Source = Scene->mMeshes[Index];
		if (Source == nullptr || Source->mNumVertices == 0 || Source->mNumFaces == 0)
		{
			continue;
		}

		// `FStaticMeshAsset` is structure-of-arrays: every stream the `aiMesh` carries becomes one
		// contiguous CPU array, which the renderer then uploads as one GPU buffer with NO repacking.
		FStaticMeshAsset Mesh;
		Mesh.Positions.resize(Source->mNumVertices);
		if (Source->mNormals != nullptr)
		{
			Mesh.Normals.resize(Source->mNumVertices);
		}
		// The tangent channel is preserved, not dropped: Assimp's `aiProcess_CalcTangentSpace` (on by
		// default) fills `mTangents` + `mBitangents`, and the HANDEDNESS `w` derived from them is what
		// tells a normal-mapped shader whether the bitangent is `+cross(N, T)` or `-cross(N, T)`.
		// Normals are required too: a tangent frame is meaningless without the normal it is built around.
		const bool bHasTangents = (Source->mTangents != nullptr) && (Source->mBitangents != nullptr)
			&& (Source->mNormals != nullptr);
		if (bHasTangents)
		{
			Mesh.Tangents.resize(Source->mNumVertices);
		}
		const bool bHasUv0 = (Source->mTextureCoords[0] != nullptr)
			&& (Source->mNumUVComponents[0] >= 2);
		if (bHasUv0)
		{
			Mesh.UV0.resize(Source->mNumVertices);
		}

		for (unsigned int VertexIndex = 0; VertexIndex < Source->mNumVertices; ++VertexIndex)
		{
			const aiVector3D& Position = Source->mVertices[VertexIndex];
			Mesh.Positions[VertexIndex] = FVec3{ Position.x * Scale, Position.y * Scale,
				Position.z * Scale };

			if (Source->mNormals != nullptr)
			{
				const aiVector3D& Normal = Source->mNormals[VertexIndex];
				Mesh.Normals[VertexIndex] = FVec3{ Normal.x, Normal.y, Normal.z };
			}

			if (bHasTangents)
			{
				const aiVector3D& Tangent   = Source->mTangents[VertexIndex];
				const aiVector3D& Bitangent = Source->mBitangents[VertexIndex];
				const aiVector3D& Normal    = Source->mNormals[VertexIndex];

				// Orthonormalize the tangent against the normal before storing it: an importer may hand
				// back a tangent that is only approximately perpendicular, and a GPU frame built from a
				// skewed tangent would tilt every normal-mapped highlight.
				float TangentX = Tangent.x;
				float TangentY = Tangent.y;
				float TangentZ = Tangent.z;
				const float NormalDotTangent =
					Normal.x * TangentX + Normal.y * TangentY + Normal.z * TangentZ;
				TangentX -= Normal.x * NormalDotTangent;
				TangentY -= Normal.y * NormalDotTangent;
				TangentZ -= Normal.z * NormalDotTangent;
				const float TangentLength =
					std::sqrt(TangentX * TangentX + TangentY * TangentY + TangentZ * TangentZ);
				if (TangentLength > 1.0e-6f)
				{
					const float InverseLength = 1.0f / TangentLength;
					TangentX *= InverseLength;
					TangentY *= InverseLength;
					TangentZ *= InverseLength;
				}
				else
				{
					// Degenerate pair: fall back to a unit axis perpendicular to the normal.
					const bool  bUseX = std::abs(Normal.y) <= 0.9f;
					const float AxisX = bUseX ? 0.0f : 1.0f;
					const float AxisY = bUseX ? 1.0f : 0.0f;
					TangentX = AxisY * Normal.z - 0.0f * Normal.y;
					TangentY = 0.0f * Normal.x - AxisX * Normal.z;
					TangentZ = AxisX * Normal.y - AxisY * Normal.x;
					const float Length = std::sqrt(TangentX * TangentX + TangentY * TangentY
						+ TangentZ * TangentZ);
					if (Length > 1.0e-6f)
					{
						TangentX /= Length;
						TangentY /= Length;
						TangentZ /= Length;
					}
					else
					{
						TangentX = 1.0f;
						TangentY = 0.0f;
						TangentZ = 0.0f;
					}
				}

				// w = +1 when the stored bitangent agrees with `cross(N, T)`, -1 when the UV shell is
				// mirrored -- exactly the convention `B = w * cross(N, T)` every normal-map shader uses.
				const float CrossX = Normal.y * TangentZ - Normal.z * TangentY;
				const float CrossY = Normal.z * TangentX - Normal.x * TangentZ;
				const float CrossZ = Normal.x * TangentY - Normal.y * TangentX;
				const float HandednessDot = CrossX * Bitangent.x + CrossY * Bitangent.y
					+ CrossZ * Bitangent.z;
				const float Handedness = (HandednessDot < 0.0f) ? -1.0f : 1.0f;

				Mesh.Tangents[VertexIndex] = FVec4{ TangentX, TangentY, TangentZ, Handedness };
			}

			if (bHasUv0)
			{
				const aiVector3D& Uv = Source->mTextureCoords[0][VertexIndex];
				Mesh.UV0[VertexIndex] = FVec2{ Uv.x, Uv.y };
			}
		}

		Mesh.Indices.reserve(static_cast<std::size_t>(Source->mNumFaces) * 3u);
		for (unsigned int FaceIndex = 0; FaceIndex < Source->mNumFaces; ++FaceIndex)
		{
			const aiFace& Face = Source->mFaces[FaceIndex];
			// `aiProcess_Triangulate` guarantees three indices per face; a degenerate face is dropped
			// rather than fed to an index buffer.
			if (Face.mNumIndices != 3)
			{
				continue;
			}
			Mesh.Indices.push_back(Face.mIndices[0]);
			Mesh.Indices.push_back(Face.mIndices[1]);
			Mesh.Indices.push_back(Face.mIndices[2]);
		}
		if (Mesh.Indices.empty())
		{
			continue;
		}

		// `aiProcess_GenBoundingBoxes` fills `mAABB`; when an importer still leaves it empty the
		// vertex scan below is the authority.
		const bool bHasAabb = (Source->mAABB.mMin.x <= Source->mAABB.mMax.x)
			&& (Source->mAABB.mMin.y <= Source->mAABB.mMax.y)
			&& (Source->mAABB.mMin.z <= Source->mAABB.mMax.z);
		if (bHasAabb)
		{
			Mesh.BoundsMin = FVec3{ Source->mAABB.mMin.x * Scale, Source->mAABB.mMin.y * Scale,
				Source->mAABB.mMin.z * Scale };
			Mesh.BoundsMax = FVec3{ Source->mAABB.mMax.x * Scale, Source->mAABB.mMax.y * Scale,
				Source->mAABB.mMax.z * Scale };
		}
		else
		{
			UpdateMeshBounds(Mesh);
		}

		if (Source->mMaterialIndex < MaterialGuids.size())
		{
			Mesh.DefaultMaterialGuid = MaterialGuids[Source->mMaterialIndex];
		}

		const FAssetGuid Guid = MakeDeterministicGuid(
			"masset/" + ModelName + "/SM_" + std::to_string(Index));
		const std::string FileName = "SM_" + ModelName + "_" + std::to_string(Index) + ".masset";
		const std::filesystem::path Destination = OutputDirectory / FileName;

		std::vector<FAssetGuid> Dependencies;
		if (Mesh.DefaultMaterialGuid.IsValid())
		{
			Dependencies.push_back(Mesh.DefaultMaterialGuid);
		}

		const FAssetExportHandle Handle = Asset->ExportMassetAsync<FStaticMeshAsset>(
			ToUtf8(Destination), Guid, std::move(Dependencies), Mesh);
		if (!Handle.IsValid())
		{
			Result.ErrorMessage = "could not queue the mesh asset " + FileName;
			return Result;
		}

		MeshGuids[Index] = Guid;
		Result.MeshGuids.push_back(Guid);
		Result.WrittenFiles.push_back(ToUtf8(Destination));
		Export(Handle, ToUtf8(Destination));
	}

	if (Result.MeshGuids.empty())
	{
		Result.ErrorMessage = "the model produced no usable triangle mesh";
		return Result;
	}

	// ── 5) The node hierarchy: one flat, parent-indexed prefab ────────────────────────────────
	FPrefabAsset Prefab;
	Prefab.Name = ModelName;

	std::vector<FAssetGuid> PrefabDependencies;
	PrefabDependencies.insert(PrefabDependencies.end(), MeshGuids.begin(), MeshGuids.end());
	for (const FAssetGuid& MaterialGuid : MaterialGuids)
	{
		if (MaterialGuid.IsValid())
		{
			PrefabDependencies.push_back(MaterialGuid);
		}
	}

	std::function<std::int32_t(const aiNode*, std::int32_t)> Walk;
	Walk = [&](const aiNode* Node, std::int32_t ParentIndex) -> std::int32_t
	{
		if (Node == nullptr)
		{
			return ParentIndex;
		}

		// `FPrefabNode` stores the node's LOCAL transform (the parent index carries the hierarchy),
		// which is exactly what `aiNode::mTransformation` decomposes into. Assimp's own
		// `Decompose(scale, rotationEuler, position)` overload returns Euler angles in radians --
		// the engine's `FTransformComponent::RotationEuler` convention.
		aiVector3D NodeScale(1.0f, 1.0f, 1.0f);
		aiVector3D NodeRotationEuler(0.0f, 0.0f, 0.0f);
		aiVector3D NodeTranslation(0.0f, 0.0f, 0.0f);
		Node->mTransformation.Decompose(NodeScale, NodeRotationEuler, NodeTranslation);

		const FVec3 Position{ NodeTranslation.x * Scale, NodeTranslation.y * Scale,
			NodeTranslation.z * Scale };
		const FVec3 Rotation{ NodeRotationEuler.x, NodeRotationEuler.y, NodeRotationEuler.z };
		const FVec3 LocalScale{ NodeScale.x, NodeScale.y, NodeScale.z };

		const std::string NodeName = (Node->mName.length > 0) ? std::string(Node->mName.C_Str())
															  : Prefab.Name + "_Node";

		std::int32_t ThisIndex = ParentIndex;

		// A node with N meshes becomes N prefab records (each carrying the node's transform), so a
		// consumer can instantiate one entity per drawable without re-reading the node table.
		if (Node->mNumMeshes == 0)
		{
			FPrefabNode Record;
			Record.Name      = NodeName;
			Record.ParentIndex = ParentIndex;
			Record.LocalPosition    = Position;
			Record.LocalRotationEuler = Rotation;
			Record.LocalScale       = LocalScale;
			Prefab.Nodes.push_back(std::move(Record));
			ThisIndex = static_cast<std::int32_t>(Prefab.Nodes.size()) - 1;
		}
		else
		{
			for (unsigned int MeshSlot = 0; MeshSlot < Node->mNumMeshes; ++MeshSlot)
			{
				const unsigned int MeshIndex = Node->mMeshes[MeshSlot];
				if (MeshIndex >= MeshGuids.size() || !MeshGuids[MeshIndex].IsValid())
				{
					continue;
				}

				FPrefabNode Record;
				Record.Name = (Node->mNumMeshes > 1)
					? NodeName + "#" + std::to_string(MeshSlot)
					: NodeName;
				Record.ParentIndex        = ParentIndex;
				Record.LocalPosition      = Position;
				Record.LocalRotationEuler = Rotation;
				Record.LocalScale         = LocalScale;
				Record.MeshGuid           = MeshGuids[MeshIndex];
				Record.MaterialGuid       = (Scene->mMeshes[MeshIndex]->mMaterialIndex
						< MaterialGuids.size())
					? MaterialGuids[Scene->mMeshes[MeshIndex]->mMaterialIndex]
					: FAssetGuid{};
				Prefab.Nodes.push_back(std::move(Record));
				ThisIndex = static_cast<std::int32_t>(Prefab.Nodes.size()) - 1;
			}
		}

		for (unsigned int ChildIndex = 0; ChildIndex < Node->mNumChildren; ++ChildIndex)
		{
			(void)Walk(Node->mChildren[ChildIndex], ThisIndex);
		}
		return ThisIndex;
	};

	(void)Walk(Scene->mRootNode, -1);

	if (Prefab.Nodes.empty())
	{
		Result.ErrorMessage = "the model's node hierarchy holds no drawable node";
		return Result;
	}

	const FAssetGuid PrefabGuid = MakeDeterministicGuid("masset/" + ModelName + "/PF");
	const std::string PrefabFileName = "PF_" + ModelName + ".masset";
	const std::filesystem::path PrefabPath = OutputDirectory / PrefabFileName;

	const FAssetExportHandle PrefabHandle = Asset->ExportMassetAsync<FPrefabAsset>(
		ToUtf8(PrefabPath), PrefabGuid, std::move(PrefabDependencies), Prefab);
	if (!PrefabHandle.IsValid())
	{
		Result.ErrorMessage = "could not queue the prefab asset " + PrefabFileName;
		return Result;
	}
	Export(PrefabHandle, ToUtf8(PrefabPath));
	Result.PrefabGuid = PrefabGuid;
	Result.WrittenFiles.push_back(ToUtf8(PrefabPath));

	// ── 6) Drain the writes, verify them, then refresh the registry ──────────────────────────
	Asset->WaitForAll();
	for (const auto& [Handle, Path] : PendingExports)
	{
		if (Asset->GetExportState(Handle) != EAssetExportState::Succeeded)
		{
			Result.ErrorMessage = "the .masset write failed: " + Path;
			return Result;
		}
	}

	Asset->ScanContentRoot(ToUtf8(OutputDirectory));

	Result.bSucceeded = true;
	MAHO_LOG_INFO("AssimpImporter",
		"'{}' -> {} texture(s), {} material(s), {} mesh(es), 1 prefab ({} files)",
		ModelName, Result.TextureGuids.size(), Result.MaterialGuids.size(), Result.MeshGuids.size(),
		Result.WrittenFiles.size());
	return Result;
}

bool FAssimpImporterModule::WriteTextureAsset(IAssetService& Asset,
	const std::filesystem::path& Directory, const std::string& FileName, const FAssetGuid& Guid,
	const FTexture2DAsset& Texture, FAssimpImportResult& Result,
	std::vector<std::pair<FAssetExportHandle, std::string>>& Exports)
{
	const std::filesystem::path Destination = Directory / FileName;
	const FAssetExportHandle     Handle = Asset.ExportMassetAsync<FTexture2DAsset>(
		ToUtf8(Destination), Guid, {}, Texture);
	if (!Handle.IsValid())
	{
		return false;
	}
	Result.TextureGuids.push_back(Guid);
	Result.WrittenFiles.push_back(ToUtf8(Destination));
	Exports.emplace_back(Handle, ToUtf8(Destination));
	return true;
}

FAssimpImportResult FAssimpImporterModule::ImportImageToContent(std::string_view SourceImagePath,
	std::string_view OutputContentDir)
{
	FAssimpImportResult Result;

	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr || !Asset->Initialize())
	{
		Result.ErrorMessage = "IAssetService is unavailable (Asset plugin not installed / not ready)";
		return Result;
	}
	// The concrete image format knowledge lives in `StandardAssets` (the Asset plugin is format-free).
	IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
	if (Codecs == nullptr)
	{
		Result.ErrorMessage =
			"IStandardAssetCodecService is unavailable (StandardAssets plugin not installed)";
		return Result;
	}
	if (SourceImagePath.empty() || OutputContentDir.empty())
	{
		Result.ErrorMessage = "ImportImageToContent needs a source image AND an output directory";
		return Result;
	}

	const std::filesystem::path SourcePath = PathFromUtf8(SourceImagePath);
	const std::filesystem::path OutputDirectory = PathFromUtf8(OutputContentDir);

	std::error_code ErrorCode;
	if (!std::filesystem::is_regular_file(SourcePath, ErrorCode) || ErrorCode)
	{
		Result.ErrorMessage = "the source image does not exist: " + ToUtf8(SourcePath);
		return Result;
	}
	std::filesystem::create_directories(OutputDirectory, ErrorCode);
	if (ErrorCode)
	{
		Result.ErrorMessage = "could not create the output directory: " + ToUtf8(OutputDirectory);
		return Result;
	}

	std::vector<std::byte> Bytes;
	if (!ReadFileBytes(SourcePath, Bytes))
	{
		Result.ErrorMessage = "could not read the source image: " + ToUtf8(SourcePath);
		return Result;
	}

	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Rgba8;
	if (!Codecs->DecodeImageBytes(Bytes, Width, Height, Rgba8))
	{
		Result.ErrorMessage = "stb_image could not decode the image: " + ToUtf8(SourcePath);
		return Result;
	}

	FTexture2DAsset Texture;
	Texture.Width  = Width;
	Texture.Height = Height;
	Texture.Rgba8  = std::move(Rgba8);

	const std::string Stem     = SanitizeName(ToUtf8(SourcePath.stem()));
	const FAssetGuid  Guid     = MakeDeterministicGuid("masset/image/T_" + Stem);
	const std::string FileName = "T_" + Stem + ".masset";
	const std::filesystem::path Destination = OutputDirectory / FileName;

	std::vector<std::pair<FAssetExportHandle, std::string>> Exports;
	if (!WriteTextureAsset(*Asset, OutputDirectory, FileName, Guid, Texture, Result, Exports))
	{
		Result.ErrorMessage = "could not queue the texture asset " + FileName;
		return Result;
	}

	Asset->WaitForAll();
	for (const auto& [Handle, Path] : Exports)
	{
		if (Asset->GetExportState(Handle) != EAssetExportState::Succeeded)
		{
			Result.ErrorMessage = "the .masset write failed: " + Path;
			return Result;
		}
	}

	Asset->ScanContentRoot(ToUtf8(OutputDirectory));

	Result.bSucceeded = true;
	MAHO_LOG_INFO("AssimpImporter", "'{}' ({}x{}) -> {} ({})", ToUtf8(SourcePath.filename()), Width,
		Height, FileName, GuidToString(Guid));
	return Result;
}

} // namespace Maho

static constexpr const char* KAssimpImporterDependencies[] = { "Asset", "StandardAssets", "Paths", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::FAssimpImporterModule, "AssimpImporter", KAssimpImporterDependencies)