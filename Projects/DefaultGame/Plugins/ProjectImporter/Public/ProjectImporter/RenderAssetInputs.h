#pragma once

#include <BinaryData/ContentHash.h>
#include <ProjectImporter/ProjectImporterTypes.h>
#include <StandardAssets/StandardAssets.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief Visits every texture-slot field a material authors (`FieldName`, `TextureId`).
///
/// ONE list of the eight slots, used by both the pre-filter and the upload step: a new texture slot must be
/// added HERE (and the compiler then shows every consumer that has to learn about it) instead of being
/// appended to two hand-written loops that would drift apart.
template <typename TSink>
void ForEachMaterialTextureId(const Maho::FProjectMaterialDesc& Material, TSink&& Sink)
{
	// A slot the material left empty binds nothing, so it is not a reference and never reaches `Sink`.
	const auto Visit = [&Sink](std::string_view FieldName, const std::string& TextureId)
	{
		if (!TextureId.empty())
		{
			Sink(FieldName, TextureId);
		}
	};
	Visit("albedoTextureId", Material.AlbedoTextureId);
	Visit("normalTextureId", Material.NormalTextureId);
	Visit("ormTextureId", Material.OrmTextureId);
	Visit("emissiveTextureId", Material.EmissiveTextureId);
	Visit("rampTextureId", Material.RampTextureId);
	Visit("roughnessTextureId", Material.RoughnessTextureId);
	Visit("metallicTextureId", Material.MetallicTextureId);
	Visit("ambientOcclusionTextureId", Material.AmbientOcclusionTextureId);
}

/// Exactly one of an explicit all request or a nonempty list of unique stable IDs.
struct FRenderAssetSelection
{
	bool bAllInstances = false;
	std::vector<std::string> InstanceIds;
};

struct FRenderAssetRead
{
	std::string RelativePath;
	std::uint64_t ByteCount = 0;
	FContentHash256 Sha256{};
};

/// One source primitive in scene traversal order. Geometry is in mesh space, with
/// node transforms, winding and tangent parity already applied once. Instance
/// transforms remain separate. Source flags distinguish generated streams.
struct FRenderAssetSection
{
	std::uint32_t MaterialSlotIndex = 0;
	std::uint32_t NodeIndex = 0;
	std::uint32_t PrimitiveIndex = 0;
	bool bExplicitSlot = false;
	bool bHasIndices = false;
	bool bHasNormals = false;
	bool bHasTangents = false;
	bool bHasUv0 = false;
	bool bMirrored = false;
	FMat4 NodeToMesh = FMat4::Identity();
	/// Missing UV0 is zero-filled. Tangent W == 0 denotes an undefined frame.
	FStaticMeshAsset Geometry;

	/// Shared by the source-stream and clustered-geometry producer descriptors.
	[[nodiscard]] std::uint32_t SourceFlags() const noexcept
	{
		return (bHasNormals ? 1u : 0u) | (bHasTangents ? 2u : 0u) | (bHasUv0 ? 4u : 0u)
			| (bHasIndices ? 8u : 0u) | (bExplicitSlot ? 16u : 0u) | (bMirrored ? 32u : 0u);
	}
};

struct FRenderAssetMesh
{
	FProjectMeshDesc Desc;
	std::size_t ReadIndex = 0;
	std::vector<FRenderAssetSection> Sections;
};

struct FRenderAssetTexture
{
	/// The declared transfer function and normal-map intent travel with this ID.
	FProjectTextureDesc Desc;
	std::size_t ReadIndex = 0;
	/// Original unpremultiplied bytes, no gamma conversion or channel packing.
	FTexture2DAsset Image;
	/// Unspecified colour maps use the project's sRGB default. Explicit false is linear.
	bool bSrgbAuthored = false;
};

struct FRenderAssetBinding
{
	std::uint32_t MaterialSlotIndex = 0;
	std::string MaterialId;
	FEntityGuid SlotGuid{};
};

struct FRenderAssetInstance
{
	FProjectInstanceDesc Desc;
	/// Optional project entity link. Multiple instances can refer to one entity.
	/// A legacy entityId-only record also supplies Desc.InstanceId via the manifest parser.
	std::string EntityId;
	FEntityGuid InstanceGuid{};
	bool bMirrored = false;
	/// Unique used slots in first-occurrence order. Desc retains the authored table.
	std::vector<FRenderAssetBinding> Bindings;
};

/// In the same read as the selected instances. The camera order carries the
/// default view, lights retain their source order for directional selection.
struct FRenderSceneInputEnvironment
{
	std::string SceneId;
	FVec3 BoundsMin{}, BoundsMax{};
	bool bHasWorldBounds = false;
	bool bHasSkyLight = false;
	bool bHasHeightFog = false;
	bool bHasPostProcess = false;
	FProjectWorldFx WorldFx;
	std::vector<FProjectBenchmarkCameraDesc> BenchmarkCameras;
	std::vector<FProjectLightDesc> Lights;
	std::vector<FProjectReflectionCaptureDesc> ReflectionCaptures;
};

/// Owned CPU snapshot. Ordering is deterministic for any ordering of the same selection.
struct FRenderAssetInputs
{
	std::string WorldName;
	FRenderSceneInputEnvironment Environment;
	std::vector<FRenderAssetInstance> Instances;
	std::vector<FRenderAssetMesh> Meshes;
	std::vector<FProjectMaterialDesc> Materials;
	std::vector<FRenderAssetTexture> Textures;
	/// Manifest first, then each distinct consumed payload once.
	std::vector<FRenderAssetRead> Reads;
	std::uint64_t TotalBytes = 0;
};

} // namespace Maho
