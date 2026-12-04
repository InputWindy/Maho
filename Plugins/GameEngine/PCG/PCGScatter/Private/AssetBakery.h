/// @file
/// @brief The offline PCG asset bakery behind `IPCGScatterService::BakePcgMeshToDisk`.
///
/// The production chain, in one call:
/// @code
///   FPCGMeshData (PCGGeom::MakeTree / MakeRock / MakeFantasyArch / MakeFantasyTower)
///        |                                   |
///        +--> FNanoMeshBuildInput            +--> FMeshSdfInput
///             (Position/Normal/UV0 +               (Position + Index,
///              Tangent + Color streams)            24^3 voxels by default)
///                 |                                   |
///      GetNanoMesh()->BuildClusterHierarchy     GetVoxelSDF()->BakeMeshSdf
///                 |                                   |
///          FNanoMeshAsset                       FMeshSdfAsset
///                 |                                   |
///   TAssetCodec<FNanoMeshAsset>::Encode   TAssetCodec<FMeshSdfAsset>::Encode
///                 |                                   |
///                 +----------> .masset images <-------+
///                                   |
///             GetVFS()->WriteFile (or a physical directory)
/// @endcode
///
/// Why this is the whole "zero external DCC" workflow:
///   - the two payloads are the ENGINE's own native `.masset` containers, so the runtime does not parse
///     an FBX / glTF / OBJ at load time and does not need an importer at all;
///   - the NanoMesh payload carries the streaming page directory in its HEADER, so the loader plans its
///     residency from the first few hundred bytes and then reads ONE page per
///     `VFS::ReadFileRange(Path, Page.FileOffset, Page.ByteSize, ...)` -- no scatter, no whole-file load;
///   - the MeshSDF payload is the exact distance block the particle / collision systems sphere-trace, so
///     a baked prop is immediately usable as a distance field without a second cook step;
///   - both guids are derived from the VIRTUAL PATH, so a re-bake of the same asset produces the same
///     identities and every existing reference survives it.
#pragma once

#include <Log/ILog.h>
#include <NanoMesh/NanoMeshCodec.h>
#include <PCGScatter/IPCGScatter.h>
#include <VFS/IVFS.h>
#include <VoxelSDF/VoxelSDFCodec.h>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace Maho::PCGScatter::Detail
{

/// @brief The suffix of the two baked assets (`"AncientTree.nanomesh.masset"` / `"....meshsdf.masset"`).
inline constexpr std::string_view KNanoMeshAssetSuffix = ".nanomesh.masset";
inline constexpr std::string_view KMeshSdfAssetSuffix = ".meshsdf.masset";

/// @brief The lowest / highest SDF resolution the bakery accepts (a hostile value is clamped, not trusted).
inline constexpr std::uint32_t KMinBakeSdfResolution = 8u;
inline constexpr std::uint32_t KMaxBakeSdfResolution = 256u;

/// @brief A canonical virtual directory: `'/'`-rooted, no trailing `'/'`, no empty segments.
///
/// The VFS rejects anything else, so the bakery normalizes instead of failing: an empty directory becomes
/// `"/"`, a trailing slash is dropped and a relative path is rooted.
[[nodiscard]] inline std::string NormalizeVirtualDirectory(std::string_view Directory)
{
	std::string Out;
	Out.reserve(Directory.size() + 1u);
	Out.push_back('/');
	bool bLastWasSlash = true;
	for (const char Character : Directory)
	{
		if (Character == '\\')
		{
			if (!bLastWasSlash)
			{
				Out.push_back('/');
				bLastWasSlash = true;
			}
			continue;
		}
		if (Character == '/')
		{
			if (!bLastWasSlash)
			{
				Out.push_back('/');
				bLastWasSlash = true;
			}
			continue;
		}
		Out.push_back(Character);
		bLastWasSlash = false;
	}
	while (Out.size() > 1u && Out.back() == '/')
	{
		Out.pop_back();
	}
	return Out;
}

/// @brief Joins a canonical virtual directory and a file name into one canonical virtual path.
[[nodiscard]] inline std::string JoinVirtualPath(std::string_view Directory, std::string_view FileName)
{
	std::string Out = NormalizeVirtualDirectory(Directory);
	if (Out.size() > 1u)
	{
		Out.push_back('/');
	}
	Out.append(FileName);
	return Out;
}

/// @brief The base name after sanitizing (`/`, `\` and an empty name never reach the VFS).
[[nodiscard]] inline std::string SanitizeAssetBaseName(std::string_view BaseName)
{
	std::string Out;
	Out.reserve(BaseName.size());
	for (const char Character : BaseName)
	{
		const bool bSeparator = Character == '/' || Character == '\\' || Character == ':';
		Out.push_back(bSeparator ? '_' : Character);
	}
	if (Out.empty())
	{
		Out = "PCGAsset";
	}
	return Out;
}

/// @brief Writes one `.masset` image through `VFS::WriteFile` or, failing that, to a physical directory.
///
/// @param VirtualPath      Canonical destination path used for the VFS write AND the guid seed.
/// @param PhysicalDirectory The fallback directory (empty == "no fallback").
/// @param FileName         The bare file name inside the physical directory.
/// @param Bytes            The complete `.masset` image.
/// @param bOutThroughVfs   `true` when the VFS accepted the file.
/// @param OutPhysicalPath  The physical path actually written (empty on the VFS path).
/// @return `false` when neither destination accepted the bytes.
[[nodiscard]] inline bool WriteAssetFile(std::string_view VirtualPath, std::string_view PhysicalDirectory,
	std::string_view FileName, std::span<const std::byte> Bytes, bool& bOutThroughVfs,
	std::string& OutPhysicalPath)
{
	bOutThroughVfs = false;
	OutPhysicalPath.clear();
	if (Bytes.empty())
	{
		return false;
	}

	if (IVirtualFileSystem* Vfs = GetVFS())
	{
		if (Vfs->WriteFile(VirtualPath, Bytes))
		{
			bOutThroughVfs = true;
			return true;
		}
	}

	if (PhysicalDirectory.empty())
	{
		return false;
	}

	std::error_code Error;
	const std::filesystem::path Directory{ std::string(PhysicalDirectory) };
	std::filesystem::create_directories(Directory, Error);
	const std::filesystem::path Destination = Directory / std::filesystem::path(std::string(FileName));

	std::ofstream Stream(Destination, std::ios::binary | std::ios::trunc);
	if (!Stream.is_open())
	{
		return false;
	}
	Stream.write(reinterpret_cast<const char*>(Bytes.data()),
		static_cast<std::streamsize>(Bytes.size()));
	Stream.close();
	if (!Stream)
	{
		return false;
	}
	OutPhysicalPath = Destination.string();
	return true;
}

/// @brief Bakes one procedural mesh into a paged NanoMesh `.masset` plus a MeshSDF `.masset`.
///
/// Every failure path clears `OutResult` first, so a caller never reads a half-filled result. The two
/// services it needs are resolved ANONYMOUSLY (`GetNanoMesh()` / `GetVoxelSDF()`), which is why the
/// plugin declares no runtime dependency on either DLL: a process that installed none of them gets a
/// clean `false` instead of a load-time failure.
///
/// @param Request   The mesh, the destination and the two cook knobs.
/// @param OutResult Replaced with the identities, paths, DAG shape and payload sizes.
/// @return `OutResult.bSucceeded`.
[[nodiscard]] inline bool BakePcgMeshToDisk(const FPCGBakeRequest& Request, FPCGBakeResult& OutResult)
{
	OutResult = FPCGBakeResult{};

	if (!Request.SourceMesh.IsValid())
	{
		MAHO_LOG_ERROR("PCGScatter", "bake refused: the source mesh is not a valid FPCGMeshData");
		return false;
	}

	INanoMeshService* NanoMesh = GetNanoMesh();
	if (NanoMesh == nullptr)
	{
		MAHO_LOG_ERROR("PCGScatter", "bake refused: no INanoMeshService (NanoMesh.dll) is installed");
		return false;
	}
	IVoxelSDFService* VoxelSdf = GetVoxelSDF();
	if (VoxelSdf == nullptr)
	{
		MAHO_LOG_ERROR("PCGScatter", "bake refused: no IVoxelSDFService (VoxelSDF.dll) is installed");
		return false;
	}

	const FPCGMeshData& Mesh = Request.SourceMesh;
	const std::string  Directory = NormalizeVirtualDirectory(Request.VirtualOutputDir);
	const std::string  BaseName = SanitizeAssetBaseName(Request.AssetBaseName);

	// ── 1) The attribute streams: `Tangent` (xyz + handedness) and `Color` (RGBA), when present ────────
	//
	// They are packed into vertex-major float arrays because that is the exact layout
	// `FNanoAttributeStreamView` borrows. The arrays outlive `BuildClusterHierarchy`, which is the whole
	// borrow contract.
	std::vector<float>           TangentData;
	std::vector<float>           ColorData;
	std::vector<FNanoAttributeStreamView> ExtraAttributes;

	const bool bHasTangents = Mesh.Tangents.size() == Mesh.Positions.size() && !Mesh.Tangents.empty();
	const bool bHasColors = Mesh.Colors.size() == Mesh.Positions.size() && !Mesh.Colors.empty();

	if (bHasTangents)
	{
		TangentData.resize(Mesh.Tangents.size() * 4u);
		for (std::size_t Vertex = 0; Vertex < Mesh.Tangents.size(); ++Vertex)
		{
			const FVec4& Tangent = Mesh.Tangents[Vertex];
			TangentData[Vertex * 4u + 0u] = Tangent.X;
			TangentData[Vertex * 4u + 1u] = Tangent.Y;
			TangentData[Vertex * 4u + 2u] = Tangent.Z;
			TangentData[Vertex * 4u + 3u] = (Tangent.W < 0.0f) ? -1.0f : 1.0f;
		}
		FNanoAttributeStreamView Stream{};
		Stream.AttributeType = ENanoAttributeType::Tangent;
		Stream.InterpolationType = ENanoInterpolationType::TangentVec4;
		Stream.ComponentCount = 4u;
		Stream.Data = std::span<const float>(TangentData.data(), TangentData.size());
		ExtraAttributes.push_back(Stream);
	}
	if (bHasColors)
	{
		ColorData.resize(Mesh.Colors.size() * 4u);
		for (std::size_t Vertex = 0; Vertex < Mesh.Colors.size(); ++Vertex)
		{
			const FVec4& Color = Mesh.Colors[Vertex];
			ColorData[Vertex * 4u + 0u] = Color.X;
			ColorData[Vertex * 4u + 1u] = Color.Y;
			ColorData[Vertex * 4u + 2u] = Color.Z;
			ColorData[Vertex * 4u + 3u] = Color.W;
		}
		FNanoAttributeStreamView Stream{};
		Stream.AttributeType = ENanoAttributeType::Color;
		Stream.InterpolationType = ENanoInterpolationType::Linear;
		Stream.ComponentCount = 4u;
		Stream.Data = std::span<const float>(ColorData.data(), ColorData.size());
		ExtraAttributes.push_back(Stream);
	}

	// ── 2) The Cluster-LOD DAG ────────────────────────────────────────────────────────────────────────
	FNanoMeshBuildInput Input{};
	Input.Positions = std::span<const FVec3>(Mesh.Positions.data(), Mesh.Positions.size());
	Input.Normals = std::span<const FVec3>(Mesh.Normals.data(), Mesh.Normals.size());
	Input.UV0 = std::span<const FVec2>(Mesh.UV0.data(), Mesh.UV0.size());
	Input.Indices = std::span<const std::uint32_t>(Mesh.Indices.data(), Mesh.Indices.size());
	Input.DebugName = std::string_view(BaseName);
	Input.ExtraAttributes = std::span<const FNanoAttributeStreamView>(ExtraAttributes.data(),
		ExtraAttributes.size());

	FNanoMeshAsset NanoAsset;
	if (!NanoMesh->BuildClusterHierarchy(Input, Request.NanoOptions, NanoAsset))
	{
		MAHO_LOG_ERROR("PCGScatter", "BuildClusterHierarchy refused '{}' ({} verts / {} indices)",
			BaseName, Mesh.Positions.size(), Mesh.Indices.size());
		return false;
	}

	// ── 3) The exact mesh SDF block ───────────────────────────────────────────────────────────────────
	const std::uint32_t SdfResolution = (std::max)(KMinBakeSdfResolution,
		(std::min)(KMaxBakeSdfResolution, Request.SdfResolution));

	FMeshSdfInput SdfInput{};
	SdfInput.Positions = std::span<const FVec3>(Mesh.Positions.data(), Mesh.Positions.size());
	SdfInput.Indices = std::span<const std::uint32_t>(Mesh.Indices.data(), Mesh.Indices.size());
	SdfInput.Resolution = SdfResolution;
	SdfInput.BoundsMargin = (Request.SdfBoundsMargin >= 0.0f) ? Request.SdfBoundsMargin : 0.25f;
	SdfInput.DebugName = BaseName.c_str();

	FMeshSdfAsset SdfAsset;
	if (!VoxelSdf->BakeMeshSdf(SdfInput, SdfAsset))
	{
		MAHO_LOG_ERROR("PCGScatter", "BakeMeshSdf refused '{}' at resolution {}", BaseName, SdfResolution);
		return false;
	}

	// ── 4) The two `.masset` images ───────────────────────────────────────────────────────────────────
	std::vector<std::byte> NanoBytes;
	std::vector<std::byte> SdfBytes;
	if (!TAssetCodec<FNanoMeshAsset>::Encode(NanoAsset, NanoBytes))
	{
		MAHO_LOG_ERROR("PCGScatter", "TAssetCodec<FNanoMeshAsset>::Encode refused '{}'", BaseName);
		return false;
	}
	if (!TAssetCodec<FMeshSdfAsset>::Encode(SdfAsset, SdfBytes))
	{
		MAHO_LOG_ERROR("PCGScatter", "TAssetCodec<FMeshSdfAsset>::Encode refused '{}'", BaseName);
		return false;
	}

	// ── 5) The destinations and the deterministic identities ──────────────────────────────────────────
	const std::string NanoFileName = BaseName + std::string(KNanoMeshAssetSuffix);
	const std::string SdfFileName = BaseName + std::string(KMeshSdfAssetSuffix);
	const std::string NanoPath = JoinVirtualPath(Directory, NanoFileName);
	const std::string SdfPath = JoinVirtualPath(Directory, SdfFileName);

	bool        bNanoThroughVfs = false;
	bool        bSdfThroughVfs = false;
	std::string NanoPhysicalPath;
	std::string SdfPhysicalPath;
	const bool  bNanoWritten = WriteAssetFile(NanoPath, Request.PhysicalOutputDir, NanoFileName,
		 std::span<const std::byte>(NanoBytes.data(), NanoBytes.size()), bNanoThroughVfs,
		 NanoPhysicalPath);
	const bool bSdfWritten = WriteAssetFile(SdfPath, Request.PhysicalOutputDir, SdfFileName,
		std::span<const std::byte>(SdfBytes.data(), SdfBytes.size()), bSdfThroughVfs, SdfPhysicalPath);

	if (!bNanoWritten || !bSdfWritten)
	{
		MAHO_LOG_ERROR("PCGScatter",
			"bake of '{}' could not be written (VFS writable mount: {}, physical dir: '{}')", BaseName,
			(GetVFS() != nullptr) ? "present" : "absent", Request.PhysicalOutputDir);
		return false;
	}

	OutResult.NanoMeshGuid = MakeDeterministicGuid(NanoPath);
	OutResult.MeshSdfGuid = MakeDeterministicGuid(SdfPath);
	OutResult.NanoMeshVirtualPath = bNanoThroughVfs ? NanoPath : std::string{};
	OutResult.MeshSdfVirtualPath = bSdfThroughVfs ? SdfPath : std::string{};
	OutResult.NanoMeshPhysicalPath = NanoPhysicalPath;
	OutResult.MeshSdfPhysicalPath = SdfPhysicalPath;
	OutResult.ClusterCount = static_cast<std::uint32_t>(NanoAsset.Clusters.size());
	OutResult.GroupCount = static_cast<std::uint32_t>(NanoAsset.Groups.size());
	OutResult.LodCount = NanoAsset.LodCount;
	OutResult.PageCount = static_cast<std::uint32_t>(NanoAsset.Pages.size());
	OutResult.VertexCount = static_cast<std::uint32_t>(NanoAsset.Positions.size());
	OutResult.TriangleCount = static_cast<std::uint32_t>(NanoAsset.Indices.size() / 3u);
	OutResult.NanoMeshBytes = static_cast<std::uint64_t>(NanoBytes.size());
	OutResult.SdfBytes = static_cast<std::uint64_t>(SdfBytes.size());
	OutResult.bWroteThroughVfs = bNanoThroughVfs && bSdfThroughVfs;
	OutResult.bSucceeded = true;
	return true;
}

} // namespace Maho::PCGScatter::Detail
