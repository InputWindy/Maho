/// Adapts a validated MSI1 revision once. Runtime resource ordinals are local to the
/// lifetime of this registration, never stored back into the deployment.
/// See docs/ue_distill/RenderGpuScene.md and docs/RENDER_SCENE_DEPLOYMENT.md.
#pragma once

#include <GpuScene/IGpuScene.h>
#include <ProjectImporter/RenderSceneLoading.h>

#include <algorithm>
#include <map>

namespace Maho
{
/// An additional legal assignment within one revision. The destination keeps
/// its instance and slot identities. Only material references come from the source.
struct FRenderGpuSceneBinding
{
	std::uint32_t Instance{}, SourceInstance{};
};

namespace RenderSceneDetail
{
inline GpuScene::ETextureRoleType TextureRole(std::string_view Field)
{
	using RoleType = GpuScene::ETextureRoleType;
	if (Field == "albedoTextureId") return RoleType::Albedo;
	if (Field == "normalTextureId") return RoleType::Normal;
	if (Field == "ormTextureId") return RoleType::Orm;
	if (Field == "emissiveTextureId") return RoleType::Emissive;
	if (Field == "roughnessTextureId") return RoleType::Roughness;
	if (Field == "metallicTextureId") return RoleType::Metallic;
	if (Field == "ambientOcclusionTextureId") return RoleType::AmbientOcclusion;
	if (Field == "rampTextureId") return RoleType::Ramp;
	return RoleType::Count;
}
} // namespace RenderSceneDetail

/// Precondition: Scene was opened by OpenRenderScene. No source or page reads.
/// Geometry and texture residency each filter Resources in original order.
/// Pass the same fresh generation to both registrations. Each resource key
/// contains its registration-local ordinal as well as this generation.
[[nodiscard]] inline bool BuildRenderGpuSceneCatalog(const FLoadedRenderScene& Scene,
	std::uint64_t Generation, std::span<const FRenderGpuSceneBinding> Extra, GpuScene::FCatalog& Out, std::string& Error)
{
	using namespace RenderSceneDetail;
	using U32 = std::uint32_t;
	const auto& Index = Scene.Index;
	const auto Fail = [&](std::string Reason) { Error = std::move(Reason); return false; };
	Error.clear();
	// The load result is movable and public. Refuse mixed deployment revisions
	// before producing any runtime references or modifying a world.
	if (!Generation || !Scene.Revision.IsValid() || Index.Resources.size() != Scene.Resources.size())
		return Fail("incomplete GPU scene registration");
	{
		std::vector<std::byte> Bytes;
		if (!EncodeRenderSceneIndex(Index, Bytes, Error)) return false;
		if (Bytes.size() != Scene.IndexBytes || ComputeSha256(Bytes) != Scene.Revision)
			return Fail("GPU scene index revision mismatch");
	}
	if (Extra.size() > UINT32_MAX - Index.Instances.size()) return Fail("GPU scene binding count overflow");

	GpuScene::FCatalog Result;
	std::vector<U32> Local(Scene.Resources.size());
	U32 TextureCount = 0;
	for (std::size_t I = 0; I < Scene.Resources.size(); ++I)
	{
		const auto& Resource = Scene.Resources[I];
		const auto& Expected = Index.Resources[I];
		const auto* Directory = Resource.Reader.GetDirectory();
		if (!Directory || Directory->Identity != Expected.Identity || Directory->DirectoryHash != Expected.DirectoryHash)
			return Fail("GPU scene resource mismatch at " + std::to_string(I));
		if (Expected.Identity.ProducerType == GeometryBuilder::Pages::KProducerType)
		{
			const auto* Layout = std::get_if<GeometryBuilder::Pages::FDirectory>(&Resource.Directory);
			if (!Layout) return Fail("expected GPAG directory");
			Local[I] = static_cast<U32>(Result.Geometries.size());
			auto& G = Result.Geometries.emplace_back();
			G.Generation = Generation;
			for (const auto& Section : Layout->Layout.Sections) G.SectionSlots.push_back(Section.MaterialSlotIndex);
		}
		else
		{
			const auto* Layout = std::get_if<TextureBuilder::FDirectory>(&Resource.Directory);
			if (!Layout || Layout->Layers.size() != 1) return Fail("expected single-layer MSI1 texture");
			Local[I] = TextureCount++;
		}
	}

	// EncodeRenderSceneIndex validated the complete closure and its strict order.
	const auto Ordinal = [&](const FVirtualResourceId& Id)
	{
		const auto It = std::lower_bound(Index.Resources.begin(), Index.Resources.end(), Key(Id),
			[](const auto& R, const auto& K) { return Key(R.Identity) < K; });
		return static_cast<std::size_t>(It - Index.Resources.begin());
	};
	std::map<std::string_view, U32> GeometryIds, MaterialIds;
	for (const auto& Mesh : Index.Meshes)
	{
		const auto I = Ordinal(Mesh.Resource);
		const auto& Dir = std::get<GeometryBuilder::Pages::FDirectory>(Scene.Resources[I].Directory);
		if (!std::ranges::equal(Mesh.Sections, Dir.Layout.Sections, SameSection))
			return Fail("GPU scene section mismatch for " + Mesh.Desc.MeshId);
		GeometryIds.emplace(Mesh.Desc.MeshId, Local[I]);
	}
	for (const auto& M : Index.Materials)
	{
		MaterialIds.emplace(M.MaterialId, static_cast<U32>(Result.Materials.size()));
		auto& Raster = Result.Materials.emplace_back();
		Raster.BlendModeType = M.BlendModeType;
		Raster.TwoSided = M.bTwoSided;
		Raster.Modulate = M.bModulate;
		Raster.AlphaCutoff = M.AlphaCutoff;
		Raster.OpacityLevel = M.OpacityLevel;
		Raster.BaseColor = M.BaseColor;
		Raster.UvTiling = M.UvTiling;
		Raster.UvSubRect = M.UvSubRect;
		Raster.VertexTintSlot = M.VertexTintSlot;
		Raster.TangentSlot = M.TangentSlot;
		Raster.TangentSlotAuthored = M.bTangentSlotAuthored;
		Raster.OutlineNormalSlot = M.OutlineNormalSlot;
		// PBR scalar surface. Specular keeps its engine default (0.5 -> F0 0.04).
		Raster.Roughness = M.Roughness;
		Raster.Metallic = M.Metallic;
		Raster.Emissive = M.Emissive;
		Raster.EmissiveIntensity = M.EmissiveIntensity;
		Raster.ShadingModelType = M.ShadingModelType;
		if (M.ShadingModelType == 2u)
		{
			// SubsurfaceFoliage transmits its own base color. OpacityLevel is
			// the authored subsurface coverage (ProjectImporterTypes.h:350-351).
			Raster.SubsurfaceColor = {M.BaseColor.X, M.BaseColor.Y, M.BaseColor.Z};
			Raster.SubsurfaceOpacity = M.OpacityLevel;
		}
	}
	for (const auto& B : Index.TextureBindings)
	{
		const auto Type = TextureRole(B.RoleType);
		if (Type == GpuScene::ETextureRoleType::Count) return Fail("unsupported texture role " + B.RoleType);
		const auto I = Ordinal(B.Resource);
		auto& Ref = Result.Materials[MaterialIds.at(B.MaterialId)].Textures[static_cast<U32>(Type)];
		Ref = { Local[I], 0, Generation };
	}
	Result.BindingSets.reserve(Index.Instances.size() + Extra.size());
	for (const auto& Instance : Index.Instances)
	{
		Result.Instances.push_back({ Instance.InstanceGuid.High, Instance.InstanceGuid.Low });
		auto& Set = Result.BindingSets.emplace_back();
		Set.Geometry = GeometryIds.at(Instance.Desc.MeshId);
		for (const auto& B : Instance.Bindings)
			Set.Bindings.push_back({ B.MaterialSlotIndex, MaterialIds.at(B.MaterialId), { B.SlotGuid.High, B.SlotGuid.Low } });
		// MSI1 stores first occurrence order. The device indexes by original
		// slot number, even for repeated sections and holes in the authored array.
		std::ranges::sort(Set.Bindings, {}, &GpuScene::FBinding::MaterialSlotIndex);
	}
	for (const auto& Request : Extra)
	{
		if (Request.Instance >= Index.Instances.size() || Request.SourceInstance >= Index.Instances.size())
			return Fail("invalid GPU scene binding owner");
		const auto& Source = Result.BindingSets[Request.SourceInstance];
		auto Set = Result.BindingSets[Request.Instance];
		// Identical GPAG implies the same section and auxiliary-stream requirements.
		if (Source.Geometry != Set.Geometry || Source.Bindings.size() != Set.Bindings.size())
			return Fail("incompatible GPU scene binding geometry");
		for (std::size_t I = 0; I < Set.Bindings.size(); ++I)
		{
			if (Set.Bindings[I].MaterialSlotIndex != Source.Bindings[I].MaterialSlotIndex)
				return Fail("incompatible GPU scene material slot");
			Set.Bindings[I].Material = Source.Bindings[I].Material;
		}
		Result.BindingSets.push_back(std::move(Set));
	}
	Out = std::move(Result);
	return true;
}
} // namespace Maho
