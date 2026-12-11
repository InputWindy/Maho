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
#include <Material/IMaterial.h>
#include <StandardAssets/SkeletalAssetBuild.h>
#include <StandardAssets/SkeletalAssets.h>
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

/// @brief Writes one codec payload to disk (`false` on any I/O failure).
///
/// This is the Stage-4 `.mmat` / `.mmatinst` counterpart of `ExportMassetAsync`: those two formats are
/// plain documents produced by `IMaterialService`'s codecs, not `FAssetHeader`-framed `.masset` files,
/// so they are written here directly instead of going through the asset workspace.
[[nodiscard]] bool WriteCodecBytes(const std::filesystem::path& PhysicalPath,
	const std::vector<std::byte>& Bytes)
{
	std::ofstream File(PhysicalPath, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		return false;
	}
	if (!Bytes.empty())
	{
		File.write(reinterpret_cast<const char*>(Bytes.data()),
			static_cast<std::streamsize>(Bytes.size()));
	}
	File.flush();
	return File.good();
}

/// @brief Appends one declared parameter to a Master Material's schema.
/// @param DefaultValue  The numeric default (ignored for a texture-typed parameter).
/// @param DefaultTexture The texture default (`DefaultTextureGuid`), for a `Texture2D` parameter.
inline void AddMaterialParam(Maho::FMaterialAsset& Master, std::string_view Name,
	Maho::EMaterialParamType Type, const Maho::FVec4& DefaultValue,
	const Maho::FAssetGuid& DefaultTexture = {})
{
	Maho::FMaterialParamDesc Param;
	Param.Name               = std::string(Name);
	Param.Type               = Type;
	Param.DefaultFloat4      = DefaultValue;
	Param.DefaultTextureGuid = DefaultTexture;
	Master.Params.push_back(std::move(Param));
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

/// @brief Converts Assimp's row-major affine matrix into Maho's column-major `FMat4`.
///
/// `aiMatrix4x4` is ALWAYS row major (`matrix4x4.h`), and `operator[]` returns a row, so the element at
/// row `r`, column `c` is `Source[r][c]` and belongs at `FMat4::At(c, r)`. Translation therefore lands in
/// column 3, exactly where `FMat4` expects it.
[[nodiscard]] Maho::FMat4 ToMahoMatrix(const aiMatrix4x4& Source)
{
	Maho::FMat4 Result;
	for (int Row = 0; Row < 4; ++Row)
	{
		for (int Col = 0; Col < 4; ++Col)
		{
			Result.At(Col, Row) = Source[Row][Col];
		}
	}
	return Result;
}

/// @brief Extracts the local TRS of one Assimp node (Assimp's own `Decompose`, which handles the
///        negative-determinant/mirroring sign the same way the engine's matrix decoder does).
void DecomposeAiMatrix(const aiMatrix4x4& Source, Maho::FVec3& OutPosition,
	Maho::FQuat& OutRotation, Maho::FVec3& OutScale)
{
	aiVector3D     Scale(1.0f, 1.0f, 1.0f);
	aiQuaternion   Rotation;
	aiVector3D     Position(0.0f, 0.0f, 0.0f);
	Source.Decompose(Scale, Rotation, Position);
	OutPosition = Maho::FVec3{ Position.x, Position.y, Position.z };
	OutRotation = Maho::FQuat{ Rotation.x, Rotation.y, Rotation.z, Rotation.w };
	OutScale    = Maho::FVec3{ Scale.x, Scale.y, Scale.z };
}

/// @brief Orthonormalises an Assimp tangent against the normal and derives the handedness `w`.
///
/// This is the same arithmetic the static path performs inline (`Mesh.Tangents[...] = ...`): project the
/// tangent onto the plane perpendicular to `N`, normalise, and set `w = sign(dot(cross(N, T), B))`. It is
/// factored out for the skeletal path only; the static path's byte output is intentionally left alone.
[[nodiscard]] Maho::FVec4 BuildSkeletalTangentFrame(const aiVector3D& Tangent,
	const aiVector3D& Bitangent, const aiVector3D& Normal)
{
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
		const bool  bUseX = std::abs(Normal.y) <= 0.9f;
		const float AxisX = bUseX ? 0.0f : 1.0f;
		const float AxisY = bUseX ? 1.0f : 0.0f;
		TangentX = AxisY * Normal.z - 0.0f * Normal.y;
		TangentY = 0.0f * Normal.x - AxisX * Normal.z;
		TangentZ = AxisX * Normal.y - AxisY * Normal.x;
		const float Length =
			std::sqrt(TangentX * TangentX + TangentY * TangentY + TangentZ * TangentZ);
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

	const float CrossX = Normal.y * TangentZ - Normal.z * TangentY;
	const float CrossY = Normal.z * TangentX - Normal.x * TangentZ;
	const float CrossZ = Normal.x * TangentY - Normal.y * TangentX;
	const float HandednessDot =
		CrossX * Bitangent.x + CrossY * Bitangent.y + CrossZ * Bitangent.z;
	return Maho::FVec4{ TangentX, TangentY, TangentZ, (HandednessDot < 0.0f) ? -1.0f : 1.0f };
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
	/// Stage 4: the SAME values, kept so the typed `.mmat` / `.mmatinst` bridge below can seed them
	/// without re-reading the Assimp material (which would duplicate 80 lines of extraction logic).
	std::vector<FLegacyMaterialAsset> LegacyMaterials(Scene->mNumMaterials);

	for (unsigned int Index = 0; Index < Scene->mNumMaterials; ++Index)
	{
		const aiMaterial* Source = Scene->mMaterials[Index];
		if (Source == nullptr)
		{
			continue;
		}

		FLegacyMaterialAsset Material;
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

		const FAssetExportHandle Handle = Asset->ExportMassetAsync<FLegacyMaterialAsset>(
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
		LegacyMaterials[Index] = Material; // keeps the typed-material bridge below a pure mapping
	}

	// ── 3b) Stage 4: the `.mmat` + `.mmatinst` bridge (OPTIONAL: only when `Material.dll` is up) ──
	//
	// The legacy `M_*.masset` path above is COMPLETE on its own and stays byte-for-byte unchanged; a
	// missing `Material` plugin simply leaves this block out. What it adds is the TYPED half the 3A
	// pipeline drives: one Master Material per `aiMaterial` (a `DefaultLit` schema seeded from the DCC
	// values, so the material is immediately usable and editable through `MahoMCP`'s `material.update`)
	// plus a zero-recompile `.mmatinst` on top of it, which is what
	// `FMeshRenderComponent::MaterialSlotGuids` binds.
	//
	// Every failure here is a WARNING: a full material table, a sandbox rejection or a failed write
	// must never turn a working `.masset` import into an error.
	std::vector<FAssetGuid> MaterialInstanceGuids(Scene->mNumMaterials);
	if (Maho::IMaterialService* MaterialService = Maho::GetMaterialService())
	{
		for (unsigned int Index = 0; Index < Scene->mNumMaterials; ++Index)
		{
			if (Index >= LegacyMaterials.size() || !MaterialGuids[Index].IsValid())
			{
				continue;
			}
			const FLegacyMaterialAsset& Source = LegacyMaterials[Index];
			const std::string           Suffix = ModelName + "_" + std::to_string(Index);

			// The schema is the DCC material's own PBR vocabulary: an Agent can then drive every one
			// of these names through `material.patch_instance` with 0 recompiles.
			FMaterialAsset Master;
			Master.Name         = "MM_" + Suffix;
			Master.Guid         = MakeDeterministicGuid("material/" + ModelName + "/MM_"
				+ std::to_string(Index));
			Master.Domain       = EMaterialDomainType::Surface;
			Master.ShadingModel = EShadingModelType::DefaultLit;
			Master.BlendMode    = Source.bAlphaBlend ? EMaterialBlendModeType::Translucent
													 : EMaterialBlendModeType::Opaque;
			Master.bTwoSided    = Source.bDoubleSided;
			Master.bDepthWrite  = !Source.bAlphaBlend;

			AddMaterialParam(Master, "BaseColor", EMaterialParamType::Float4, Source.BaseColor);
			AddMaterialParam(Master, "Metallic", EMaterialParamType::Float,
				FVec4{ Source.Metallic, 0.0f, 0.0f, 0.0f });
			AddMaterialParam(Master, "Roughness", EMaterialParamType::Float,
				FVec4{ Source.Roughness, 0.0f, 0.0f, 0.0f });
			AddMaterialParam(Master, "Emissive", EMaterialParamType::Float3,
				FVec4{ Source.EmissiveColor.X, Source.EmissiveColor.Y, Source.EmissiveColor.Z, 0.0f });
			AddMaterialParam(Master, "AlbedoTexture", EMaterialParamType::Texture2D, FVec4{},
				Source.AlbedoTextureGuid);
			AddMaterialParam(Master, "NormalTexture", EMaterialParamType::Texture2D, FVec4{},
				Source.NormalTextureGuid);
			AddMaterialParam(Master, "OrmTexture", EMaterialParamType::Texture2D, FVec4{},
				Source.OrmTextureGuid);

			FMaterialCompileDiagnostic Diagnostic;
			const FMaterialHandle      MasterHandle = MaterialService->RegisterMaterial(Master,
				&Diagnostic);
			if (!MasterHandle.IsValid())
			{
				MAHO_LOG_WARN("AssimpImporter",
					"'{}': the Master Material bridge skipped material {} ({}: {} line {})", ModelName,
					Index, Diagnostic.Section, Diagnostic.Message, Diagnostic.Line);
				continue;
			}

			// `.mmat`: JSON (diff-able in git, directly editable by an Agent) next to the `.masset` set.
			const std::filesystem::path MasterPath = OutputDirectory / ("MM_" + Suffix + ".mmat");
			std::vector<std::byte>      MasterBytes;
			if (MaterialService->SerializeMaterialAsset(Master, EMaterialCodecFormat::Json, MasterBytes)
				&& WriteCodecBytes(MasterPath, MasterBytes))
			{
				Result.WrittenFiles.push_back(ToUtf8(MasterPath));
			}
			else
			{
				MAHO_LOG_WARN("AssimpImporter", "'{}': {} could not be written", ModelName,
					ToUtf8(MasterPath));
			}

			// `.mmatinst`: VALUES only -- the instance never recompiles, which is what makes a
			// per-object material cheap enough to bind to every sub-mesh.
			FMaterialInstanceAsset InstanceDesc;
			InstanceDesc.Name                 = "MI_" + Suffix;
			InstanceDesc.Guid                 = MakeDeterministicGuid("material/" + ModelName + "/MI_"
				+ std::to_string(Index));
			InstanceDesc.ParentGuid           = Master.Guid;
			InstanceDesc.ParentMaterialHandle = MasterHandle;

			FMaterialVectorOverride BaseColorOverride;
			BaseColorOverride.Name  = "BaseColor";
			BaseColorOverride.Value = Source.BaseColor;
			InstanceDesc.VectorOverrides.push_back(std::move(BaseColorOverride));

			FMaterialScalarOverride MetallicOverride;
			MetallicOverride.Name  = "Metallic";
			MetallicOverride.Value = Source.Metallic;
			InstanceDesc.ScalarOverrides.push_back(std::move(MetallicOverride));

			FMaterialScalarOverride RoughnessOverride;
			RoughnessOverride.Name  = "Roughness";
			RoughnessOverride.Value = Source.Roughness;
			InstanceDesc.ScalarOverrides.push_back(std::move(RoughnessOverride));

			const FAssetGuid TextureSlots[3] = { Source.AlbedoTextureGuid, Source.NormalTextureGuid,
				Source.OrmTextureGuid };
			const char* const TextureNames[3] = { "AlbedoTexture", "NormalTexture", "OrmTexture" };
			for (int Slot = 0; Slot < 3; ++Slot)
			{
				if (!TextureSlots[Slot].IsValid())
				{
					continue;
				}
				FMaterialTextureOverride TextureOverride;
				TextureOverride.Name        = TextureNames[Slot];
				TextureOverride.TextureGuid = TextureSlots[Slot];
				InstanceDesc.TextureOverrides.push_back(std::move(TextureOverride));
			}

			if (!MaterialService->CreateInstance(InstanceDesc).IsValid())
			{
				MAHO_LOG_WARN("AssimpImporter", "'{}': the instance of material {} was refused",
					ModelName, Index);
				continue;
			}

			const std::filesystem::path InstancePath = OutputDirectory
				/ ("MI_" + Suffix + ".mmatinst");
			std::vector<std::byte> InstanceBytes;
			if (MaterialService->SerializeInstanceAsset(InstanceDesc, EMaterialCodecFormat::Json,
					InstanceBytes)
				&& WriteCodecBytes(InstancePath, InstanceBytes))
			{
				Result.WrittenFiles.push_back(ToUtf8(InstancePath));
			}
			else
			{
				MAHO_LOG_WARN("AssimpImporter", "'{}': {} could not be written", ModelName,
					ToUtf8(InstancePath));
			}

			MaterialInstanceGuids[Index] = InstanceDesc.Guid;
			Result.MaterialInstanceGuids.push_back(InstanceDesc.Guid);
		}
	}

	// ── 3c) WAVE A / P0: automatic skeletal detection ────────────────────────────────────────
	//
	// The static path below is byte-for-byte unchanged. A model takes the skeletal path ONLY when it
	// carries skinning (`aiMesh::mNumBones > 0`) or animation (`aiScene::mNumAnimations > 0`), which is
	// the one branch predicate the execution plan §2.6 allows.
	bool bSkeletalModel = false;
	for (unsigned int Index = 0; Index < Scene->mNumMeshes && !bSkeletalModel; ++Index)
	{
		if (Scene->mMeshes[Index] != nullptr && Scene->mMeshes[Index]->mNumBones > 0)
		{
			bSkeletalModel = true;
		}
	}
	if (Scene->mNumAnimations > 0)
	{
		bSkeletalModel = true;
	}

	if (bSkeletalModel)
	{
		if (Options.bMergeMeshes)
		{
			Result.ErrorMessage =
				"a skeletal import cannot use bMergeMeshes (aiProcess_PreTransformVertices bakes the "
				"node hierarchy and destroys the skin); import with bMergeMeshes=false";
			return Result;
		}

		Result.bSkeletal = true;
		MAHO_LOG_INFO("AssimpImporter", "'{}': skeletal path (UniformScale={})", ModelName, Scale);
		Result.Warnings.push_back("applied UniformScale=" + std::to_string(Scale)
			+ " (metres; glTF's default is 1.0, an FBX in centimetres must pass 0.01 explicitly)");

		const auto AppendWarnings = [&Result](const std::vector<std::string>& Warnings)
		{
			Result.Warnings.insert(Result.Warnings.end(), Warnings.begin(), Warnings.end());
		};

		// ── 3c-1) Flatten the node graph: DFS order, local TRS and world matrix ──────────────
		struct FSkeletalNodeRecord
		{
			const aiNode* Node = nullptr;
			std::int32_t  Parent = -1;
			Maho::FVec3   LocalPosition { 0.0f, 0.0f, 0.0f };
			Maho::FQuat   LocalRotation { 0.0f, 0.0f, 0.0f, 1.0f };
			Maho::FVec3   LocalScale { 1.0f, 1.0f, 1.0f };
			Maho::FMat4   Local;
			Maho::FMat4   World;
		};
		std::vector<FSkeletalNodeRecord>              SkeletalNodes;
		std::unordered_map<const aiNode*, std::uint32_t> NodeToRecord;
		std::function<void(const aiNode*, std::int32_t)> WalkNodes;
		WalkNodes = [&](const aiNode* Node, std::int32_t ParentRecord)
		{
			if (Node == nullptr)
			{
				return;
			}
			FSkeletalNodeRecord Record;
			Record.Node   = Node;
			Record.Parent = ParentRecord;
			DecomposeAiMatrix(Node->mTransformation, Record.LocalPosition, Record.LocalRotation,
				Record.LocalScale);
			Record.Local = ToMahoMatrix(Node->mTransformation);
			// `FMat4` is COLUMN-vector (`p' = M * p`), so a world matrix is `parent * local`; the
			// row-vector order (`local * parent`) would apply the parent transform AFTER the child one.
			// This world is what the DCC inverse binds are re-expressed against (`Offset *
			// Inverse(MeshWorld)`), so the composition has to be exactly the one the rest of the engine
			// uses (`ComposeRefPoseMatrices`, `AnimationTypes.h:1840-1842`).
			const Maho::FMat4 ParentWorld = (ParentRecord < 0)
				? Maho::FMat4::Identity()
				: SkeletalNodes[static_cast<std::size_t>(ParentRecord)].World;
			Record.World = ParentWorld * Record.Local;
			const std::uint32_t This = static_cast<std::uint32_t>(SkeletalNodes.size());
			SkeletalNodes.push_back(Record);
			NodeToRecord.emplace(Node, This);
			for (unsigned int Child = 0; Child < Node->mNumChildren; ++Child)
			{
				WalkNodes(Node->mChildren[Child], static_cast<std::int32_t>(This));
			}
		};
		WalkNodes(Scene->mRootNode, -1);

		if (SkeletalNodes.empty())
		{
			Result.ErrorMessage = "the skeletal import found no usable node hierarchy";
			return Result;
		}

		// The node that owns each mesh: its world matrix converts that mesh's DCC inverse binds into
		// skeleton space (`Offset * Inverse(MeshWorld)`, see 3c-4).
		std::vector<std::uint32_t> MeshNodeRecord(Scene->mNumMeshes, 0xFFFFFFFFu);
		for (std::uint32_t Record = 0; Record < SkeletalNodes.size(); ++Record)
		{
			const aiNode* Node = SkeletalNodes[Record].Node;
			for (unsigned int MeshSlot = 0; MeshSlot < Node->mNumMeshes; ++MeshSlot)
			{
				const unsigned int MeshIndex = Node->mMeshes[MeshSlot];
				if (MeshIndex < MeshNodeRecord.size() && MeshNodeRecord[MeshIndex] == 0xFFFFFFFFu)
				{
					MeshNodeRecord[MeshIndex] = Record;
				}
			}
		}

		// ── 3c-2) Which nodes are bones? Every node referenced by an `aiBone`, plus its ancestors ──
		//
		// The node graph is indexed by NAME as well, because `aiBone::mNode` is NOT guaranteed to be
		// filled: only the OPTIONAL `aiProcess_PopulateArmatureData` step sets it (`ArmaturePopulate.cpp:96`),
		// and the glTF2 importer creates its `aiBone` records straight from `skin.joints` without ever
		// touching that pointer (`glTF2Importer.cpp:1190-1218`). Identity by name is the same key that
		// post-process uses, minus its "a node that owns a mesh can never be a bone" limitation, so a
		// glTF/GLB character resolves to its real joints instead of silently degenerating into "the whole
		// node hierarchy is the skeleton" + every vertex rigidly bound to bone 0.
		std::unordered_map<std::string, std::uint32_t> NodeNameToRecord;
		for (std::uint32_t Record = 0; Record < SkeletalNodes.size(); ++Record)
		{
			const std::string Name = (SkeletalNodes[Record].Node->mName.length > 0)
				? std::string(SkeletalNodes[Record].Node->mName.C_Str())
				: std::string();
			if (!Name.empty())
			{
				NodeNameToRecord.emplace(Name, Record); // first occurrence wins; bone names are unique
			}
		}

		/// @brief The flattened node a bone drives: `aiBone::mNode` when Assimp filled it (FBX / COLLADA),
		///        otherwise the node with the bone's own name (glTF / GLB, where the pointer stays null).
		const auto FindBoneRecord = [&NodeToRecord, &NodeNameToRecord](const aiBone* Bone) -> std::uint32_t
		{
			if (Bone == nullptr)
			{
				return 0xFFFFFFFFu;
			}
			if (Bone->mNode != nullptr)
			{
				const auto Found = NodeToRecord.find(Bone->mNode);
				if (Found != NodeToRecord.end())
				{
					return Found->second;
				}
			}
			const auto ByName = NodeNameToRecord.find(std::string(Bone->mName.C_Str()));
			return (ByName != NodeNameToRecord.end()) ? ByName->second : 0xFFFFFFFFu;
		};

		std::vector<bool> IsSkinBone(SkeletalNodes.size(), false);
		bool              bHasSkinBone = false;
		for (unsigned int MeshIndex = 0; MeshIndex < Scene->mNumMeshes; ++MeshIndex)
		{
			const aiMesh* Source = Scene->mMeshes[MeshIndex];
			if (Source == nullptr)
			{
				continue;
			}
			for (unsigned int Bone = 0; Bone < Source->mNumBones; ++Bone)
			{
				const std::uint32_t BoneRecord = FindBoneRecord(Source->mBones[Bone]);
				if (BoneRecord != 0xFFFFFFFFu)
				{
					IsSkinBone[BoneRecord] = true;
					bHasSkinBone           = true;
				}
			}
		}

		// An animation-only model has no `aiBone`: fall back to the whole node hierarchy so the clip can
		// still be expressed against a real skeleton instead of being dropped.
		std::vector<bool> IsBone = IsSkinBone;
		if (!bHasSkinBone)
		{
			for (std::size_t Record = 0; Record < SkeletalNodes.size(); ++Record)
			{
				IsBone[Record] = true;
			}
			Result.Warnings.push_back("the model has animations but no skin; the node hierarchy was used "
									  "as the skeleton");
		}
		else
		{
			// Ancestors are needed so every bone's parent is inside the same skeleton. Reverse DFS order
			// guarantees a child is processed before its parent.
			for (std::size_t Record = SkeletalNodes.size(); Record-- > 0u;)
			{
				if (IsBone[Record] && SkeletalNodes[Record].Parent >= 0)
				{
					IsBone[static_cast<std::size_t>(SkeletalNodes[Record].Parent)] = true;
				}
			}
		}

		std::vector<std::uint32_t>      RecordToBone(SkeletalNodes.size(), 0xFFFFFFFFu);
		std::vector<Maho::FImportedBone> ImportedBones;
		std::vector<Maho::FImportedNode> ImportedNodes(SkeletalNodes.size());
		for (std::uint32_t Record = 0; Record < SkeletalNodes.size(); ++Record)
		{
			const FSkeletalNodeRecord& Node = SkeletalNodes[Record];
			Maho::FImportedNode&       Imported = ImportedNodes[Record];
			Imported.Name        = (Node.Node->mName.length > 0) ? std::string(Node.Node->mName.C_Str())
																: std::string();
			Imported.ParentIndex = (Node.Parent >= 0) ? static_cast<std::uint32_t>(Node.Parent)
													  : Maho::KInvalidSkeletalBoneIndex;
			Imported.LocalPosition = Node.LocalPosition;
			Imported.LocalRotation = Node.LocalRotation;
			Imported.LocalScale    = Node.LocalScale;

			if (!IsBone[Record])
			{
				continue;
			}
			Maho::FImportedBone Bone;
			Bone.Name = Imported.Name.empty()
				? "Bone_" + std::to_string(Record)
				: Imported.Name; // an unnamed node gets a deterministic name; a DUPLICATE is rejected later
			Bone.ParentIndex = (Node.Parent >= 0 && RecordToBone[static_cast<std::size_t>(Node.Parent)] != 0xFFFFFFFFu)
				? RecordToBone[static_cast<std::size_t>(Node.Parent)]
				: Maho::KInvalidSkeletalBoneIndex;
			Bone.P = Node.LocalPosition;
			Bone.R = Node.LocalRotation;
			Bone.S = Node.LocalScale;
			RecordToBone[Record] = static_cast<std::uint32_t>(ImportedBones.size());
			Imported.BoneIndex   = RecordToBone[Record];
			ImportedBones.push_back(std::move(Bone));
		}

		// ── 3c-3) Sockets (`SOCKET_<Name>` on a bone) ───────────────────────────────────────────
		std::vector<Maho::FSkeletalSocketAsset> ImportedSockets;
		Maho::FSkeletalBuildDiagnostics         SocketDiagnostics;
		if (!Maho::ExtractSocketsFromImportedNodes(ImportedNodes, ImportedBones, Scale, ImportedSockets,
				SocketDiagnostics))
		{
			Result.ErrorMessage = SocketDiagnostics.ErrorMessage;
			AppendWarnings(SocketDiagnostics.Warnings);
			return Result;
		}
		AppendWarnings(SocketDiagnostics.Warnings);

		// ── 3c-4) DCC inverse binds + skeleton asset (DCC bind wins, ref pose is the fallback) ──
		//
		// Assimp's `aiBone::mOffsetMatrix` is the mesh-space -> bone-space map (`Vertex_bone =
		// Offset * Vertex_mesh`): glTF stores `skins[].inverseBindMatrices` there verbatim
		// (glTF2Importer.cpp:1204-1205) and FBX stores `Inverse(Cluster TransformLink) * mesh offset`
		// (FBXConverter.cpp:1671-1679). The asset's inverse bind is expressed against SKELETON space
		// instead (`BuildSkeletonAsset` / `BuildSkinningMatrices` consume it as
		// `Composed * InvBind * Vertex`), and the `aiMesh` vertices below are copied VERBATIM -- mesh
		// local, never premultiplied by the mesh node's world -- so the mesh node's world is divided out
		// exactly once:
		//
		//     InvBind_skeleton_raw = Offset * Inverse(MeshWorld)
		//
		// which IS `Inverse(Composed_bind)` for a DCC whose bind pose agrees with the node graph. The unit
		// conversion (`UniformScale`) is applied later, inside `BuildSkeletonAsset`
		// (`ScaleInverseBindMatrix`), because this table is still in raw DCC units.
		//
		// Nuance that is deliberately NOT special-cased: a glTF `inverseBindMatrices` entry is already
		// root-relative (the spec ignores a skinned mesh node's transform), while FBX stores the mesh
		// offset inside `mOffsetMatrix`. Every real exporter therefore keeps the skinned mesh node at the
		// identity, where `Inverse(MeshWorld)` is the identity too and both readings coincide; for a file
		// that breaks that convention the Assimp contract above is the authoritative one. The
		// DCC-vs-ref-pose probe further down reports a file whose matrices are expressed in a third space.
		struct FDccInverseBind
		{
			bool        bCollected = false;
			Maho::FMat4 Matrix = Maho::FMat4::Identity();
		};
		std::vector<FDccInverseBind> DccInverseBinds(ImportedBones.size());
		std::size_t                  DccConflicts = 0;
		std::size_t                  DccUnusable  = 0;
		for (unsigned int MeshIndex = 0; MeshIndex < Scene->mNumMeshes; ++MeshIndex)
		{
			const aiMesh* Mesh = Scene->mMeshes[MeshIndex];
			if (Mesh == nullptr || Mesh->mNumBones == 0)
			{
				continue;
			}
			Maho::FMat4         MeshWorldInverse = Maho::FMat4::Identity();
			const std::uint32_t MeshNode         = MeshNodeRecord[MeshIndex];
			if (MeshNode != 0xFFFFFFFFu
				&& !Maho::SkeletalInvertMatrix4x4(SkeletalNodes[MeshNode].World, MeshWorldInverse))
			{
				// A singular mesh-node world makes "mesh space" ambiguous; those bind matrices are not
				// usable, while the (finite) ref pose still is.
				++DccUnusable;
				continue;
			}
			for (unsigned int Bone = 0; Bone < Mesh->mNumBones; ++Bone)
			{
				const std::uint32_t BoneRecord = FindBoneRecord(Mesh->mBones[Bone]);
				if (BoneRecord == 0xFFFFFFFFu)
				{
					continue;
				}
				const std::uint32_t BoneIndex = RecordToBone[BoneRecord];
				if (BoneIndex == 0xFFFFFFFFu)
				{
					continue;
				}
				const Maho::FMat4 SkeletonSpace =
					ToMahoMatrix(Mesh->mBones[Bone]->mOffsetMatrix) * MeshWorldInverse;
				FDccInverseBind& Entry = DccInverseBinds[BoneIndex];
				if (!Entry.bCollected)
				{
					Entry.bCollected = true;
					Entry.Matrix     = SkeletonSpace;
					continue;
				}
				// One bone may appear in several meshes: an AGREEING matrix is reused as-is (the common
				// case for a character split into body / cloth / hair meshes); a disagreeing one keeps the
				// first mesh's matrix and is reported once below.
				if (Maho::SkeletalAssetDetail::IsFinite(Entry.Matrix)
					&& Maho::SkeletalAssetDetail::IsFinite(SkeletonSpace)
					&& !Maho::CompareDccInverseBind(Entry.Matrix, SkeletonSpace))
				{
					++DccConflicts;
				}
			}
		}
		for (std::size_t Bone = 0; Bone < ImportedBones.size(); ++Bone)
		{
			if (!DccInverseBinds[Bone].bCollected)
			{
				continue;
			}
			ImportedBones[Bone].bHasDccInverseBind = true;
			ImportedBones[Bone].DccInverseBind    = DccInverseBinds[Bone].Matrix;
		}
		if (DccUnusable > 0u)
		{
			Result.Warnings.push_back(std::to_string(DccUnusable)
				+ " mesh(es) have a singular node world; their DCC inverse binds were not used and the "
				  "ref-pose-derived matrices apply");
		}
		if (DccConflicts > 0u)
		{
			Result.Warnings.push_back(std::to_string(DccConflicts)
				+ " bone(s) appear in several meshes with DIFFERENT DCC inverse binds; the first mesh's "
				  "matrix was kept");
		}

		// A DCC bind pose that differs from the node rest pose is LEGAL (a T-pose bind on A-pose nodes)
		// and is exactly the case the DCC matrix exists to fix, so it is ONE diagnostic line, never a
		// per-bone warning. `CompareDccInverseBind` stays a PROBE; it never decides adoption.
		{
			std::vector<Maho::FMat4> RawComposedRefPose;
			if (Maho::ComposeRefPoseMatrices(ImportedBones, RawComposedRefPose))
			{
				std::size_t DccDiffersFromRefPose = 0;
				for (std::size_t Bone = 0; Bone < ImportedBones.size(); ++Bone)
				{
					if (!ImportedBones[Bone].bHasDccInverseBind)
					{
						continue;
					}
					Maho::FMat4 DerivedInverseBind;
					if (!Maho::SkeletalInvertMatrix4x4(RawComposedRefPose[Bone], DerivedInverseBind))
					{
						continue;
					}
					if (!Maho::CompareDccInverseBind(ImportedBones[Bone].DccInverseBind,
							DerivedInverseBind))
					{
						++DccDiffersFromRefPose;
					}
				}
				if (DccDiffersFromRefPose > 0u)
				{
					Result.Warnings.push_back(std::to_string(DccDiffersFromRefPose)
						+ " bone(s) carry a DCC bind pose that differs from the node ref pose (A-pose "
						  "nodes / T-pose bind); the DCC matrices are ADOPTED, which is what keeps such "
						  "a character undistorted");
				}
			}
		}

		Maho::FSkeletonAsset             Skeleton;
		Maho::FSkeletalBuildDiagnostics  SkeletonDiagnostics;
		if (!Maho::BuildSkeletonAsset(ImportedBones, ImportedSockets, Scale, Skeleton,
				SkeletonDiagnostics))
		{
			Result.ErrorMessage = SkeletonDiagnostics.ErrorMessage;
			AppendWarnings(SkeletonDiagnostics.Warnings);
			return Result;
		}
		AppendWarnings(SkeletonDiagnostics.Warnings);

		const Maho::FAssetGuid SkeletonGuid =
			Maho::MakeDeterministicGuid("masset/" + ModelName + "/SK");
		const std::string SkeletonFileName = "SK_" + ModelName + ".masset";
		const std::filesystem::path SkeletonPath = OutputDirectory / SkeletonFileName;
		const FAssetExportHandle SkeletonHandle = Asset->ExportMassetAsync<Maho::FSkeletonAsset>(
			ToUtf8(SkeletonPath), SkeletonGuid, {}, Skeleton);
		if (!SkeletonHandle.IsValid())
		{
			Result.ErrorMessage = "could not queue the skeleton asset " + SkeletonFileName;
			return Result;
		}
		Result.SkeletonGuid = SkeletonGuid;
		Result.WrittenFiles.push_back(ToUtf8(SkeletonPath));
		Export(SkeletonHandle, ToUtf8(SkeletonPath));

		// ── 3c-5) One `SKM_<name>_<material>` per material group (same-material meshes merged) ──
		std::vector<std::uint32_t>              GroupMaterialIndex;
		std::vector<std::vector<unsigned int>>  GroupMeshes;
		for (unsigned int MeshIndex = 0; MeshIndex < Scene->mNumMeshes; ++MeshIndex)
		{
			const aiMesh* Mesh = Scene->mMeshes[MeshIndex];
			if (Mesh == nullptr || Mesh->mNumVertices == 0 || Mesh->mNumFaces == 0)
			{
				continue;
			}
			const std::uint32_t MaterialIndex = Mesh->mMaterialIndex;
			std::size_t Group = 0;
			while (Group < GroupMaterialIndex.size() && GroupMaterialIndex[Group] != MaterialIndex)
			{
				++Group;
			}
			if (Group == GroupMaterialIndex.size())
			{
				GroupMaterialIndex.push_back(MaterialIndex);
				GroupMeshes.emplace_back();
			}
			GroupMeshes[Group].push_back(MeshIndex);
		}

		std::size_t SkeletalMeshCount = 0;
		for (std::size_t Group = 0; Group < GroupMeshes.size(); ++Group)
		{
			Maho::FImportedSkinMesh ImportedMesh;
			ImportedMesh.Bones = ImportedBones;

			for (const unsigned int MeshIndex : GroupMeshes[Group])
			{
				const aiMesh* Mesh = Scene->mMeshes[MeshIndex];
				const std::uint32_t VertexBase = static_cast<std::uint32_t>(ImportedMesh.Vertices.size());
				const std::uint32_t GroupBase  = 0u; // one section per file, so the section starts at 0

				const bool bHasTangents = (Mesh->mTangents != nullptr) && (Mesh->mBitangents != nullptr)
					&& (Mesh->mNormals != nullptr);
				const bool bHasUv0 = (Mesh->mTextureCoords[0] != nullptr)
					&& (Mesh->mNumUVComponents[0] >= 2);

				for (unsigned int VertexIndex = 0; VertexIndex < Mesh->mNumVertices; ++VertexIndex)
				{
					Maho::FImportedVertex Vertex;
					const aiVector3D& Position = Mesh->mVertices[VertexIndex];
					Vertex.Position = Maho::FVec3{ Position.x, Position.y, Position.z };
					Vertex.Normal = (Mesh->mNormals != nullptr)
						? Maho::FVec3{ Mesh->mNormals[VertexIndex].x, Mesh->mNormals[VertexIndex].y,
							  Mesh->mNormals[VertexIndex].z }
						: Maho::FVec3{ 0.0f, 1.0f, 0.0f };
					if (bHasTangents)
					{
						Vertex.Tangent = BuildSkeletalTangentFrame(Mesh->mTangents[VertexIndex],
							Mesh->mBitangents[VertexIndex], Mesh->mNormals[VertexIndex]);
					}
					else
					{
						Vertex.Tangent = Maho::MakeSkeletalFallbackTangent(Vertex.Normal);
					}
					if (bHasUv0)
					{
						Vertex.UV0 = Maho::FVec2{ Mesh->mTextureCoords[0][VertexIndex].x,
							Mesh->mTextureCoords[0][VertexIndex].y };
					}
					ImportedMesh.Vertices.push_back(Vertex);
				}

				for (unsigned int FaceIndex = 0; FaceIndex < Mesh->mNumFaces; ++FaceIndex)
				{
					const aiFace& Face = Mesh->mFaces[FaceIndex];
					if (Face.mNumIndices != 3)
					{
						continue;
					}
					for (unsigned int Corner = 0; Corner < 3u; ++Corner)
					{
						ImportedMesh.Indices.push_back(VertexBase - GroupBase + Face.mIndices[Corner]);
					}
				}

				for (unsigned int Bone = 0; Bone < Mesh->mNumBones; ++Bone)
				{
					const aiBone*       SourceBone = Mesh->mBones[Bone];
					const std::uint32_t BoneRecord = FindBoneRecord(SourceBone);
					if (BoneRecord == 0xFFFFFFFFu)
					{
						continue;
					}
					const std::uint32_t BoneIndex = RecordToBone[BoneRecord];
					if (BoneIndex == 0xFFFFFFFFu)
					{
						continue;
					}
					for (unsigned int Weight = 0; Weight < SourceBone->mNumWeights; ++Weight)
					{
						const aiVertexWeight& Pair = SourceBone->mWeights[Weight];
						if (Pair.mVertexId >= Mesh->mNumVertices)
						{
							Result.ErrorMessage = "a bone weight references vertex "
								+ std::to_string(Pair.mVertexId) + " of a mesh with only "
								+ std::to_string(Mesh->mNumVertices) + " vertices";
							return Result;
						}
						Maho::FImportedInfluence Influence;
						Influence.VertexIndex = VertexBase + Pair.mVertexId;
						Influence.BoneIndex   = BoneIndex;
						Influence.Weight      = Pair.mWeight;
						ImportedMesh.Influences.push_back(Influence);
					}
				}
			}

			ImportedMesh.SectionFirstIndex.push_back(0u);
			ImportedMesh.SectionFirstVertex.push_back(0u);
			ImportedMesh.SectionVertexCount.push_back(
				static_cast<std::uint32_t>(ImportedMesh.Vertices.size()));
			ImportedMesh.SectionMaterialSlot.push_back(0u);
			if (ImportedMesh.Vertices.empty() || ImportedMesh.Indices.empty())
			{
				continue;
			}

			Maho::FSkeletalBuildDiagnostics WeightDiagnostics;
			if (!Maho::NormalizeImportedInfluences(ImportedMesh.Influences,
					static_cast<std::uint32_t>(ImportedMesh.Vertices.size()), WeightDiagnostics))
			{
				Result.ErrorMessage = WeightDiagnostics.ErrorMessage;
				AppendWarnings(WeightDiagnostics.Warnings);
				return Result;
			}
			AppendWarnings(WeightDiagnostics.Warnings);

			const std::uint32_t SourceMaterialIndex = GroupMaterialIndex[Group];
			std::vector<Maho::FAssetGuid> MaterialSlotGuids(1);
			if (SourceMaterialIndex < MaterialGuids.size())
			{
				MaterialSlotGuids[0] = MaterialGuids[SourceMaterialIndex];
			}

			Maho::FSkeletalMeshAsset        MeshAsset;
			Maho::FSkeletalBuildDiagnostics MeshDiagnostics;
			if (!Maho::BuildSkeletalMeshAsset(ImportedMesh, Skeleton, SkeletonGuid, MaterialSlotGuids,
					Scale, MeshAsset, MeshDiagnostics))
			{
				Result.ErrorMessage = MeshDiagnostics.ErrorMessage;
				AppendWarnings(MeshDiagnostics.Warnings);
				return Result;
			}
			AppendWarnings(MeshDiagnostics.Warnings);

			const std::string Suffix = ModelName + "_" + std::to_string(SkeletalMeshCount);
			const std::string FileName = "SKM_" + Suffix + ".masset";
			const std::filesystem::path Destination = OutputDirectory / FileName;
			const Maho::FAssetGuid MeshGuid =
				Maho::MakeDeterministicGuid("masset/" + ModelName + "/SKM_"
					+ std::to_string(SkeletalMeshCount));

			std::vector<Maho::FAssetGuid> Dependencies = { SkeletonGuid };
			if (MaterialSlotGuids[0].IsValid())
			{
				Dependencies.push_back(MaterialSlotGuids[0]);
			}
			const FAssetExportHandle MeshHandle = Asset->ExportMassetAsync<Maho::FSkeletalMeshAsset>(
				ToUtf8(Destination), MeshGuid, std::move(Dependencies), MeshAsset);
			if (!MeshHandle.IsValid())
			{
				Result.ErrorMessage = "could not queue the skeletal mesh asset " + FileName;
				return Result;
			}
			Result.SkeletalMeshGuids.push_back(MeshGuid);
			Result.WrittenFiles.push_back(ToUtf8(Destination));
			Export(MeshHandle, ToUtf8(Destination));
			++SkeletalMeshCount;
		}

		if (Result.SkeletalMeshGuids.empty())
		{
			Result.ErrorMessage = "the skeletal import produced no usable skinned mesh";
			return Result;
		}

		// ── 3c-6) Animations: ticks -> seconds, node name -> bone, then the pure bake ─────────────
		// `NodeNameToRecord` was built once with the bone resolution in 3c-2 ("first occurrence wins;
		// bone names are unique"), so an animation channel and its `aiBone` always agree on the node.
		std::size_t AnimIndexOut = 0;
		for (unsigned int AnimIndex = 0; AnimIndex < Scene->mNumAnimations; ++AnimIndex)
		{
			const aiAnimation* Source = Scene->mAnimations[AnimIndex];
			if (Source == nullptr)
			{
				continue;
			}
			const double TicksPerSecond =
				(Source->mTicksPerSecond > 0.0) ? Source->mTicksPerSecond : 25.0;
			Maho::FImportedAnimation ImportedAnimation;
			ImportedAnimation.Name = (Source->mName.length > 0) ? std::string(Source->mName.C_Str())
				: ("Anim" + std::to_string(AnimIndex));
			ImportedAnimation.DurationSeconds =
				static_cast<float>(Source->mDuration / TicksPerSecond);
			ImportedAnimation.bLooping = false;

			for (unsigned int ChannelIndex = 0; ChannelIndex < Source->mNumChannels; ++ChannelIndex)
			{
				const aiNodeAnim* Channel = Source->mChannels[ChannelIndex];
				if (Channel == nullptr)
				{
					continue;
				}
				const auto NodeFound = NodeNameToRecord.find(std::string(Channel->mNodeName.C_Str()));
				if (NodeFound == NodeNameToRecord.end() || RecordToBone[NodeFound->second] == 0xFFFFFFFFu)
				{
					continue; // a non-bone node contributes no track
				}
				Maho::FImportedAnimChannel ImportedChannel;
				ImportedChannel.NodeIndex = NodeFound->second;
				for (unsigned int Key = 0; Key < Channel->mNumPositionKeys; ++Key)
				{
					ImportedChannel.PositionTimes.push_back(
						static_cast<float>(Channel->mPositionKeys[Key].mTime / TicksPerSecond));
					ImportedChannel.Positions.push_back(Maho::FVec3{
						Channel->mPositionKeys[Key].mValue.x, Channel->mPositionKeys[Key].mValue.y,
						Channel->mPositionKeys[Key].mValue.z });
				}
				for (unsigned int Key = 0; Key < Channel->mNumRotationKeys; ++Key)
				{
					ImportedChannel.RotationTimes.push_back(
						static_cast<float>(Channel->mRotationKeys[Key].mTime / TicksPerSecond));
					ImportedChannel.Rotations.push_back(Maho::FQuat{
						Channel->mRotationKeys[Key].mValue.x, Channel->mRotationKeys[Key].mValue.y,
						Channel->mRotationKeys[Key].mValue.z, Channel->mRotationKeys[Key].mValue.w });
				}
				for (unsigned int Key = 0; Key < Channel->mNumScalingKeys; ++Key)
				{
					ImportedChannel.ScaleTimes.push_back(
						static_cast<float>(Channel->mScalingKeys[Key].mTime / TicksPerSecond));
					ImportedChannel.Scales.push_back(Maho::FVec3{
						Channel->mScalingKeys[Key].mValue.x, Channel->mScalingKeys[Key].mValue.y,
						Channel->mScalingKeys[Key].mValue.z });
				}
				ImportedAnimation.Channels.push_back(std::move(ImportedChannel));
			}

			Maho::FAnimSequenceAsset         Sequence;
			Maho::FSkeletalBuildDiagnostics  AnimDiagnostics;
			// An animation that carries only morph / scene-node channels cannot be expressed as a
			// bone-track sequence; skip it with a warning instead of failing the whole character.
			if (ImportedAnimation.Channels.empty())
			{
				Result.Warnings.push_back("animation '" + ImportedAnimation.Name
					+ "' has no channel that maps to a bone; skipped");
				continue;
			}
			if (!(ImportedAnimation.DurationSeconds > 0.0f))
			{
				Result.Warnings.push_back("animation '" + ImportedAnimation.Name
					+ "' has a non-positive duration; skipped");
				continue;
			}
			if (!Maho::BakeAnimSequenceAsset(ImportedAnimation, RecordToBone, Skeleton, SkeletonGuid,
					Scale, Sequence, AnimDiagnostics))
			{
				Result.ErrorMessage = AnimDiagnostics.ErrorMessage;
				AppendWarnings(AnimDiagnostics.Warnings);
				return Result;
			}
			AppendWarnings(AnimDiagnostics.Warnings);

			const std::string FileName = "AN_" + ModelName + "_" + std::to_string(AnimIndexOut)
				+ ".masset";
			const std::filesystem::path Destination = OutputDirectory / FileName;
			const Maho::FAssetGuid AnimGuid =
				Maho::MakeDeterministicGuid("masset/" + ModelName + "/AN_"
					+ std::to_string(AnimIndexOut));
			const FAssetExportHandle AnimHandle = Asset->ExportMassetAsync<Maho::FAnimSequenceAsset>(
				ToUtf8(Destination), AnimGuid, { SkeletonGuid }, Sequence);
			if (!AnimHandle.IsValid())
			{
				Result.ErrorMessage = "could not queue the animation asset " + FileName;
				return Result;
			}
			Result.AnimSequenceGuids.push_back(AnimGuid);
			Result.WrittenFiles.push_back(ToUtf8(Destination));
			Export(AnimHandle, ToUtf8(Destination));
			++AnimIndexOut;
		}

		// ── 3c-7) Drain the writes, verify them, then refresh the registry ─────────────────────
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
			"'{}' -> skeletal: 1 skeleton, {} mesh(es), {} animation(s), {} texture(s), {} material(s), "
			"{} warning(s) ({} files)",
			ModelName, Result.SkeletalMeshGuids.size(), Result.AnimSequenceGuids.size(),
			Result.TextureGuids.size(), Result.MaterialGuids.size(), Result.Warnings.size(),
			Result.WrittenFiles.size());
		return Result;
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

		// Stage 4: the sub-mesh -> material-slot record (the `FMeshRenderComponent::MaterialSlotGuids`
		// table a consumer fills from). A model with one material still produces one entry, so the
		// mapping is total and a caller never has to special-case the single-material case.
		FAssimpMaterialSlotBinding SlotBinding;
		SlotBinding.MeshIndex = Index;
		if (Source->mMaterialIndex < MaterialGuids.size())
		{
			SlotBinding.MaterialIndex = Source->mMaterialIndex;
			SlotBinding.MaterialGuid  = MaterialGuids[Source->mMaterialIndex];
			if (Source->mMaterialIndex < MaterialInstanceGuids.size())
			{
				SlotBinding.MaterialInstanceGuid = MaterialInstanceGuids[Source->mMaterialIndex];
			}
		}
		Result.MaterialSlots.push_back(SlotBinding);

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