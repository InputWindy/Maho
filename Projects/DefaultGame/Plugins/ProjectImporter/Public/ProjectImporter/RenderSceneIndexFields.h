/// Published render inputs. No source paths, cache indices, runtime slots or handles.
/// Wire layout and scope follow docs/ue_distill/RenderSceneIndex.md.
#pragma once

#include <ProjectImporter/RenderAssetInputs.h>
#include <GeometryBuilder/GeometryPagesTypes.h>
#include <TextureBuilder/TextureFormat.h>

#include <type_traits>
#include <variant>

namespace Maho
{

inline constexpr std::uint64_t KMaxRenderSceneIndexBytes = FVirtualResourceLimits{}.MaxDirectoryBytes;

struct FRenderSceneResource
{
	FVirtualResourceId Identity;
	FContentHash256 DirectoryHash;
};

using FRenderSceneDirectory = std::variant<GeometryBuilder::Pages::FDirectory, TextureBuilder::FDirectory>;

struct FRenderSceneMesh
{
	FProjectMeshDesc Desc; // GlbPath always empty.
	FVirtualResourceId Resource;
	/// In primitive order. Validated against the exact GPAG before exposing this scene.
	std::vector<GeometryBuilder::FSection> Sections;
};

struct FRenderSceneTexture
{
	FProjectTextureDesc Desc; // PngPath always empty.
	bool bSrgbAuthored{};
	std::uint32_t Width{}, Height{};
	FContentHash256 SourceHash; // Decoded mip zero bytes, independent of role.
};

struct FRenderSceneTextureBinding
{
	std::string MaterialId;
	std::string RoleType;
	std::string TextureId;
	FVirtualResourceId Resource;
};

struct FRenderSceneIndex
{
	std::string WorldName;
	FRenderSceneInputEnvironment Environment;
	/// Sorted by full producer identity. Each resource is referenced at least once.
	std::vector<FRenderSceneResource> Resources;
	std::vector<FRenderAssetInstance> Instances;
	std::vector<FRenderSceneMesh> Meshes;
	std::vector<FProjectMaterialDesc> Materials;
	std::vector<FRenderSceneTexture> Textures;
	std::vector<FRenderSceneTextureBinding> TextureBindings;
};

namespace RenderSceneDetail
{
/// One v1 field order for the binary writer, reader and inspection JSON.
/// Adding, removing or reordering fields requires a format version decision.
template<class TObject, class TArchive>
void VisitFields(TObject& V, TArchive& A)
{
	using T = std::remove_const_t<TObject>;
	if constexpr (std::is_same_v<T, FRenderSceneIndex>)
	{
		A("worldName", V.WorldName);
		A("environment", V.Environment);
		A("resources", V.Resources);
		A("instances", V.Instances);
		A("meshes", V.Meshes);
		A("materials", V.Materials);
		A("textures", V.Textures);
		A("textureBindings", V.TextureBindings);
	}
	else if constexpr (std::is_same_v<T, FRenderSceneInputEnvironment>)
	{
		A("sceneId", V.SceneId);
		A("hasWorldBounds", V.bHasWorldBounds);
		A("boundsMin", V.BoundsMin);
		A("boundsMax", V.BoundsMax);
		A("hasSkyLight", V.bHasSkyLight);
		A("hasHeightFog", V.bHasHeightFog);
		A("hasPostProcess", V.bHasPostProcess);
		A("worldFx", V.WorldFx);
		A("benchmarkCameras", V.BenchmarkCameras);
		A("lights", V.Lights);
		A("reflectionCaptures", V.ReflectionCaptures);
	}
	else if constexpr (std::is_same_v<T, FProjectBenchmarkCameraDesc>)
	{
		A("cameraId", V.CameraId);
		A("name", V.Name);
		A("position", V.Position);
		A("target", V.Target);
		A("fovYRadians", V.FovYRadians);
		A("nearZ", V.NearZ);
		A("farZ", V.FarZ);
	}
	else if constexpr (std::is_same_v<T, FProjectLightDesc>)
	{
		A("lightId", V.LightId);
		A("name", V.Name);
		A("lightType", V.LightType);
		A("position", V.Position);
		A("direction", V.Direction);
		A("color", V.Color);
		A("intensity", V.Intensity);
		A("radius", V.Radius);
		A("sourceRadiusMeters", V.SourceRadiusMeters);
		A("innerConeDegrees", V.InnerConeDegrees);
		A("outerConeDegrees", V.OuterConeDegrees);
		A("castShadow", V.bCastShadow);
		A("intensityUnit", V.IntensityUnit);
		A("intensityUnitAuthored", V.bIntensityUnitAuthored);
		A("volumetricScatteringIntensity", V.VolumetricScatteringIntensity);
	}
	else if constexpr (std::is_same_v<T, FProjectReflectionCaptureDesc>)
	{
		A("captureId", V.CaptureId);
		A("name", V.Name);
		A("captureType", V.CaptureType);
		A("position", V.Position);
		A("rotationEuler", V.RotationEuler);
		A("scale", V.Scale);
		A("influenceRadiusMeters", V.InfluenceRadiusMeters);
		A("boxTransitionDistanceMeters", V.BoxTransitionDistanceMeters);
		A("brightness", V.Brightness);
		A("visible", V.bVisible);
	}
	else if constexpr (std::is_same_v<T, FProjectWorldFx>)
	{
		A("skyLightColor", V.SkyLightColor);
		A("skyLowerHemisphereColor", V.SkyLowerHemisphereColor);
		A("skyIntensityScale", V.SkyIntensityScale);
		A("fogColor", V.FogColor);
		A("fogDensity", V.FogDensity);
		A("fogHeightFalloff", V.FogHeightFalloff);
		A("fogStartDistance", V.FogStartDistance);
		A("volumetricFog", V.bVolumetricFog);
		A("exposureCompensation", V.ExposureCompensation);
		A("bloomIntensity", V.BloomIntensity);
		A("autoExposure", V.bAutoExposure);
		A("minEv100", V.MinEv100);
		A("maxEv100", V.MaxEv100);
		A("colorGradeAuthored", V.bColorGradeAuthored);
		A("colorSaturation", V.ColorSaturation);
		A("colorContrast", V.ColorContrast);
		A("colorGamma", V.ColorGamma);
		A("colorGain", V.ColorGain);
		A("whiteTempKelvin", V.WhiteTempKelvin);
		A("whiteTint", V.WhiteTint);
		A("vignetteIntensity", V.VignetteIntensity);
		A("filmCurveAuthored", V.bFilmCurveAuthored);
		A("filmSlope", V.FilmSlope);
		A("filmToe", V.FilmToe);
		A("filmShoulder", V.FilmShoulder);
		A("filmBlackClip", V.FilmBlackClip);
		A("filmWhiteClip", V.FilmWhiteClip);
		A("skyAtmosphereAuthored", V.bSkyAtmosphereAuthored);
		A("atmosphereRayleighScattering", V.AtmosphereRayleighScattering);
		A("atmosphereRayleighScaleHeightKm", V.AtmosphereRayleighScaleHeightKm);
		A("atmosphereMieScattering", V.AtmosphereMieScattering);
		A("atmosphereMieExtinction", V.AtmosphereMieExtinction);
		A("atmosphereMieAnisotropyG", V.AtmosphereMieAnisotropyG);
		A("atmosphereMieScaleHeightKm", V.AtmosphereMieScaleHeightKm);
		A("atmosphereOzoneAbsorption", V.AtmosphereOzoneAbsorption);
		A("atmosphereGroundAlbedo", V.AtmosphereGroundAlbedo);
		A("atmosphereGroundAlbedoAuthored", V.bAtmosphereGroundAlbedoAuthored);
		A("atmosphereCameraAltitudeKm", V.AtmosphereCameraAltitudeKm);
		A("atmospherePlanetRadiusKm", V.AtmospherePlanetRadiusKm);
		A("atmosphereRadiusKm", V.AtmosphereRadiusKm);
	}
	else if constexpr (std::is_same_v<T, FRenderSceneResource>)
	{
		A("producerType", V.Identity.ProducerType);
		A("producerVersion", V.Identity.ProducerVersion);
		A("buildKey", V.Identity.BuildKey);
		A("directoryHash", V.DirectoryHash);
	}
	else if constexpr (std::is_same_v<T, FVirtualResourceId>)
	{
		A("producerType", V.ProducerType);
		A("producerVersion", V.ProducerVersion);
		A("buildKey", V.BuildKey);
	}
	else if constexpr (std::is_same_v<T, FRenderAssetInstance>)
	{
		A("instanceId", V.Desc.InstanceId);
		A("entityId", V.EntityId);
		A("meshId", V.Desc.MeshId);
		A("name", V.Desc.Name);
		A("region", V.Desc.Region);
		A("position", V.Desc.Position);
		A("rotationEuler", V.Desc.RotationEuler);
		A("scale", V.Desc.Scale);
		A("castShadow", V.Desc.bCastShadow);
		A("blockout", V.Desc.bBlockout);
		A("backdrop", V.Desc.bBackdrop);
		A("materialIds", V.Desc.MaterialIds);
		A("instanceGuid", V.InstanceGuid);
		A("mirrored", V.bMirrored);
		A("bindings", V.Bindings);
	}
	else if constexpr (std::is_same_v<T, FRenderAssetBinding>)
	{
		A("materialSlotIndex", V.MaterialSlotIndex);
		A("materialId", V.MaterialId);
		A("slotGuid", V.SlotGuid);
	}
	else if constexpr (std::is_same_v<T, FRenderSceneMesh>)
	{
		A("meshId", V.Desc.MeshId);
		A("name", V.Desc.Name);
		A("backdrop", V.Desc.bBackdrop);
		A("vertexSlotBindings", V.Desc.VertexSlotBindings);
		A("resource", V.Resource);
		A("sections", V.Sections);
	}
	else if constexpr (std::is_same_v<T, FProjectVertexSlotBinding>)
	{
		A("slotIndex", V.SlotIndex);
		A("gltfAttribute", V.GltfAttribute);
		A("roleType", V.RoleType);
		A("interpolationType", V.InterpolationType);
		A("transformType", V.TransformType);
	}
	else if constexpr (std::is_same_v<T, GeometryBuilder::FSection>)
	{
		A("nodeIndex", V.NodeIndex);
		A("primitiveIndex", V.PrimitiveIndex);
		A("materialSlotIndex", V.MaterialSlotIndex);
		A("sourceFlags", V.SourceFlags);
		A("vertexCount", V.VertexCount);
		A("triangleCount", V.TriangleCount);
		A("streamMask", V.StreamMask);
		A("auxSlots", V.AuxSlots);
	}
	else if constexpr (std::is_same_v<T, GeometryBuilder::FAuxLayout>)
	{
		A("componentCount", V.ComponentCount);
		A("interpolationType", V.InterpolationType);
		A("transformType", V.TransformType);
	}
	else if constexpr (std::is_same_v<T, FProjectMaterialDesc>)
	{
		A("materialId", V.MaterialId);
		A("name", V.Name);
		A("baseColor", V.BaseColor);
		A("roughness", V.Roughness);
		A("metallic", V.Metallic);
		A("emissive", V.Emissive);
		A("albedoTextureId", V.AlbedoTextureId);
		A("normalTextureId", V.NormalTextureId);
		A("ormTextureId", V.OrmTextureId);
		A("shadingModelType", V.ShadingModelType);
		A("blendModeType", V.BlendModeType);
		A("alphaCutoff", V.AlphaCutoff);
		A("twoSided", V.bTwoSided);
		A("shadowTint", V.ShadowTint);
		A("directLightScale", V.DirectLightScale);
		A("shadowDirectLightScale", V.ShadowDirectLightScale);
		A("toonRampHardness", V.ToonRampHardness);
		A("uvTiling", V.UvTiling);
		A("blockoutMaterial", V.bBlockoutMaterial);
		A("uvSubRect", V.UvSubRect);
		A("opacityLevel", V.OpacityLevel);
		A("modulate", V.bModulate);
		A("emissiveTextureId", V.EmissiveTextureId);
		A("emissiveIntensity", V.EmissiveIntensity);
		A("roughnessTextureId", V.RoughnessTextureId);
		A("metallicTextureId", V.MetallicTextureId);
		A("ambientOcclusionTextureId", V.AmbientOcclusionTextureId);
		A("semanticSurfaceType", V.SemanticSurfaceType);
		A("rampTextureId", V.RampTextureId);
		A("vertexTintSlot", V.VertexTintSlot);
		A("tangentSlot", V.TangentSlot);
		A("tangentSlotAuthored", V.bTangentSlotAuthored);
		A("outlineNormalSlot", V.OutlineNormalSlot);
	}
	else if constexpr (std::is_same_v<T, FRenderSceneTexture>)
	{
		A("textureId", V.Desc.TextureId);
		A("srgb", V.Desc.bSrgb);
		A("srgbAuthored", V.bSrgbAuthored);
		A("normalMap", V.Desc.bNormalMap);
		A("width", V.Width);
		A("height", V.Height);
		A("sourceHash", V.SourceHash);
	}
	else if constexpr (std::is_same_v<T, FRenderSceneTextureBinding>)
	{
		A("materialId", V.MaterialId);
		A("roleType", V.RoleType);
		A("textureId", V.TextureId);
		A("resource", V.Resource);
	}
	else static_assert(!sizeof(T), "missing render scene record");
}
} // namespace RenderSceneDetail
} // namespace Maho
