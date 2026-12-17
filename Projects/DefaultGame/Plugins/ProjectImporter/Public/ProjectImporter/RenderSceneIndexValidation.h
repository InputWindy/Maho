/// Reference closure for a single immutable scene revision.
#pragma once

#include <ProjectImporter/InstanceIdentity.h>
#include <ProjectImporter/RenderSceneIndexFields.h>
#include <ProjectImporter/RenderSceneIndexTexture.h>
#include <ProjectImporter/RenderSceneIndexSlots.h>
#include <GeometryBuilder/GeometryPagesFormat.h>

#include <map>
#include <set>

namespace Maho::RenderSceneDetail
{

inline auto Key(const FVirtualResourceId& Id)
{
	return std::tie(Id.ProducerType, Id.ProducerVersion, Id.BuildKey);
}

inline auto Role(const FRenderSceneTextureBinding& B)
{
	return std::pair<std::string_view, std::string_view>{ B.MaterialId, B.RoleType };
}

inline bool EnvironmentValid(const FRenderSceneInputEnvironment& E, std::string& Error)
{
	const auto Fail = [&](const std::string& Field)
	{
		Error = "invalid scene " + Field;
		return false;
	};
	const auto NonNegative = [](const FVec3& V){ return V.X >= 0 && V.Y >= 0 && V.Z >= 0; };
	if (E.BoundsMin.X > E.BoundsMax.X || E.BoundsMin.Y > E.BoundsMax.Y || E.BoundsMin.Z > E.BoundsMax.Z)
		return Fail("world bounds");
	const auto& F = E.WorldFx;
	if (!NonNegative(F.SkyLightColor) || !NonNegative(F.SkyLowerHemisphereColor) || F.SkyIntensityScale < 0
		|| F.FogDensity < 0 || F.FogHeightFalloff < 0 || F.FogStartDistance < 0 || F.WhiteTempKelvin <= 0
		|| F.FilmSlope <= 0 || F.FilmToe < 0 || F.FilmToe > 1 || F.FilmShoulder < 0 || F.FilmShoulder > 1
		|| F.FilmBlackClip < 0 || F.FilmBlackClip > 1 || F.FilmWhiteClip < 0 || F.FilmWhiteClip > 1
		|| !NonNegative(F.AtmosphereRayleighScattering) || !NonNegative(F.AtmosphereOzoneAbsorption)
		|| F.AtmosphereMieScattering < 0 || F.AtmosphereMieExtinction < F.AtmosphereMieScattering
		|| F.AtmosphereRayleighScaleHeightKm <= 0 || F.AtmosphereMieScaleHeightKm <= 0
		|| std::abs(F.AtmosphereMieAnisotropyG) >= 1 || F.AtmospherePlanetRadiusKm <= 0
		|| F.AtmosphereRadiusKm <= F.AtmospherePlanetRadiusKm || F.AtmosphereCameraAltitudeKm < 0
		|| !NonNegative(F.AtmosphereGroundAlbedo) || F.AtmosphereGroundAlbedo.X > 1
		|| F.AtmosphereGroundAlbedo.Y > 1 || F.AtmosphereGroundAlbedo.Z > 1)
		return Fail("worldFx");
	std::set<std::string_view> Ids;
	for (const auto& C : E.BenchmarkCameras)
	{
		if (C.CameraId.empty() || !Ids.insert(C.CameraId).second || !C.UeReferenceShot.empty()
			|| !(C.NearZ > 0 && C.FarZ > C.NearZ && C.FovYRadians > 0 && C.FovYRadians < KPi)
			|| (C.Position.X == C.Target.X && C.Position.Y == C.Target.Y && C.Position.Z == C.Target.Z))
			return Fail("camera " + C.CameraId);
	}
	Ids.clear();
	for (const auto& L : E.Lights)
	{
		using Unit = FProjectLightDesc::EIntensityUnit;
		if (L.LightId.empty() || !Ids.insert(L.LightId).second || L.LightType > 4 || L.IntensityUnit > Unit::Lux
			|| (!L.bIntensityUnitAuthored && L.IntensityUnit != Unit::Lumens)
			|| (L.IntensityUnit != Unit::Ev && L.Intensity < 0) || !NonNegative(L.Color)
			|| L.SourceRadiusMeters < 0 || L.VolumetricScatteringIntensity < 0
			|| (L.LightType >= 1 && L.LightType <= 3 && L.Radius <= 0)
			|| (L.LightType == 2 && (L.InnerConeDegrees < 0 || L.InnerConeDegrees > L.OuterConeDegrees
				|| L.OuterConeDegrees <= 0 || L.OuterConeDegrees >= 90))
			|| ((L.LightType == 0 || L.LightType == 2 || L.LightType == 3)
				&& L.Direction.X == 0 && L.Direction.Y == 0 && L.Direction.Z == 0))
			return Fail("light " + L.LightId);
	}
	Ids.clear();
	for (const auto& C : E.ReflectionCaptures)
		if (C.CaptureId.empty() || !Ids.insert(C.CaptureId).second || C.InfluenceRadiusMeters < 0
			|| C.BoxTransitionDistanceMeters < 0 || C.Brightness < 0) return Fail("capture " + C.CaptureId);
	return true;
}

template<class T, class TKey>
bool Ordered(const std::vector<T>& Table, TKey GetKey)
{
	for (std::size_t I = 1; I < Table.size(); ++I)
		if (!(GetKey(Table[I - 1]) < GetKey(Table[I]))) return false;
	return true;
}

inline bool SameSection(const GeometryBuilder::FSection& A, const GeometryBuilder::FSection& B)
{
	if (A.NodeIndex != B.NodeIndex || A.PrimitiveIndex != B.PrimitiveIndex
		|| A.MaterialSlotIndex != B.MaterialSlotIndex || A.SourceFlags != B.SourceFlags || A.StreamMask != B.StreamMask
		|| A.VertexCount != B.VertexCount || A.TriangleCount != B.TriangleCount) return false;
	for (std::size_t I = 0; I < A.AuxSlots.size(); ++I)
	{
		const auto& X = A.AuxSlots[I];
		const auto& Y = B.AuxSlots[I];
		if (X.ComponentCount != Y.ComponentCount || X.InterpolationType != Y.InterpolationType
			|| X.TransformType != Y.TransformType) return false;
	}
	return true;
}

/// Compute the common component availability of all sections using one material slot.
/// Per instance we then visit each binding just once regardless of section count.
struct FSlotRequirement
{
	std::uint32_t Slot;
	std::array<std::uint32_t, KStaticMeshMaxAuxSlots> Available{};

	bool Accepts(std::uint8_t Index, std::uint32_t Components) const
	{
		return Index == ProjectImport::KUnboundVertexAuxSlot || (Index < Available.size() && Available[Index] >= Components);
	}
};

struct FMeshRequirements
{
	bool bUsed = false;
	bool bImplicit = false;
	std::vector<FSlotRequirement> Slots;

	bool Collect(const FRenderSceneMesh& Mesh)
	{
		const auto& Bindings = Mesh.Desc.VertexSlotBindings;
		if (Mesh.Desc.MeshId.empty() || !Mesh.Desc.GlbPath.empty() || Mesh.Sections.empty()
			|| !Ordered(Bindings, [](const auto& B){ return B.SlotIndex; })) return false;
		std::set<std::string_view> Names;
		for (const auto& B : Bindings)
			if (B.SlotIndex >= KStaticMeshMaxAuxSlots || B.GltfAttribute.empty()
				|| !Names.insert(B.GltfAttribute).second) return false;

		std::map<std::uint32_t, std::size_t> BySlot;
		for (const auto& S : Mesh.Sections)
		{
			if (!GeometryBuilder::Detail::Valid(S)) return false;
			if (!(S.SourceFlags & 16u)) bImplicit = true;
			for (const auto& B : Bindings)
			{
				const auto& A = S.AuxSlots[B.SlotIndex];
				auto I = A.InterpolationType;
				auto T = A.TransformType;
				if (!A.ComponentCount || (!B.InterpolationType.empty() && !ProjectImport::TryApplyDeclaredInterpolation(
						B.InterpolationType, static_cast<std::uint8_t>(A.ComponentCount), I))
					|| (!B.TransformType.empty() && !ProjectImport::TryApplyDeclaredTransform(B.TransformType, T))
					|| I != A.InterpolationType || T != A.TransformType) return false;
			}
			const auto [It, Inserted] = BySlot.try_emplace(S.MaterialSlotIndex, Slots.size());
			if (Inserted) Slots.push_back({ S.MaterialSlotIndex });
			auto& Counts = Slots[It->second].Available;
			for (std::size_t J = 0; J < Counts.size(); ++J)
				Counts[J] = Inserted ? S.AuxSlots[J].ComponentCount : (std::min)(Counts[J], S.AuxSlots[J].ComponentCount);
		}
		return true;
	}
};

inline bool ValidateGraph(const FRenderSceneIndex& S, std::span<const FRenderSceneDirectory> Directories, std::string& Error)
{
	const auto Fail = [&](std::string Message) { Error = std::move(Message); return false; };
	if (!EnvironmentValid(S.Environment, Error)) return false;
	if (S.Instances.empty() || S.Resources.empty() || S.WorldName.empty()
		|| (!Directories.empty() && Directories.size() != S.Resources.size())) return Fail("incomplete scene");
	if (!Ordered(S.Instances, [](const auto& I) -> std::string_view { return I.Desc.InstanceId; })
		|| !Ordered(S.Meshes, [](const auto& M) -> std::string_view { return M.Desc.MeshId; })
		|| !Ordered(S.Materials, [](const auto& M) -> std::string_view { return M.MaterialId; })
		|| !Ordered(S.Textures, [](const auto& T) -> std::string_view { return T.Desc.TextureId; })
		|| !Ordered(S.TextureBindings, Role)
		|| !Ordered(S.Resources, [](const auto& R) { return Key(R.Identity); }))
		return Fail("duplicate or unordered scene table");

	namespace Pages = GeometryBuilder::Pages;
	namespace Tex = TextureBuilder;
	const auto Geometry = [](const FVirtualResourceId& Id)
	{
		return Id.ProducerType == Pages::KProducerType && Id.ProducerVersion == Pages::KVersion;
	};
	for (const auto& R : S.Resources)
	{
		const auto& Id = R.Identity;
		if (!Id.IsValid() || !R.DirectoryHash.IsValid() || (!Geometry(Id)
			&& !(Id.ProducerType == Tex::Detail::KProducer && Id.ProducerVersion == Tex::Detail::KVersion)))
			return Fail("invalid resource " + Id.BuildKey.ToHexString());
	}
	std::vector<bool> Used(S.Resources.size());
	const auto Locate = [&](const FVirtualResourceId& Id)
	{
		const auto It = std::lower_bound(S.Resources.begin(), S.Resources.end(), Key(Id),
			[](const auto& R, const auto& K){ return Key(R.Identity) < K; });
		if (It == S.Resources.end() || It->Identity != Id) return S.Resources.size();
		const auto Index = static_cast<std::size_t>(It - S.Resources.begin());
		Used[Index] = true;
		return Index;
	};
	std::map<std::string_view, FMeshRequirements> Meshes;
	for (const auto& M : S.Meshes)
	{
		const auto Idx = Locate(M.Resource);
		if (Idx == Used.size() || !Geometry(M.Resource) || !Meshes[M.Desc.MeshId].Collect(M))
			return Fail("invalid mesh " + M.Desc.MeshId);
		if (!Directories.empty())
		{
			const auto* G = std::get_if<Pages::FDirectory>(&Directories[Idx]);
			if (!G || !std::ranges::equal(M.Sections, G->Layout.Sections, SameSection))
				return Fail("GPAG section mismatch for " + M.Desc.MeshId);
		}
	}
	std::map<std::string_view, const FRenderSceneTexture*> Textures;
	for (const auto& T : S.Textures)
	{
		if (T.Desc.TextureId.empty() || !T.Desc.PngPath.empty() || !T.Width || !T.Height || !T.SourceHash.IsValid())
			return Fail("invalid texture " + T.Desc.TextureId);
		Textures.emplace(T.Desc.TextureId, &T);
	}
	std::map<std::string_view, const FProjectMaterialDesc*> Materials;
	std::set<std::string_view> UsedTextures, UsedMaterials;
	std::size_t EdgeCount = 0;
	for (const auto& M : S.Materials)
	{
		if (M.MaterialId.empty() || !M.MmatPath.empty() || !M.MmatInstPath.empty() || M.ShadingModelType > 6
			|| M.BlendModeType > 4 || (M.bModulate && M.BlendModeType != 2)
			|| (!M.bTangentSlotAuthored && M.TangentSlot != 0)
			|| (M.BlendModeType == 1 && !(M.BaseColor.W >= 0 && M.BaseColor.W <= 1
				&& M.AlphaCutoff >= 0 && M.AlphaCutoff <= 1)))
			return Fail("invalid material " + M.MaterialId);
		Materials.emplace(M.MaterialId, &M);
		ForEachMaterialTextureId(M, [&](std::string_view Field, const std::string& TextureId)
		{
			if (!Error.empty()) return;
			++EdgeCount;
			const auto It = Textures.find(TextureId);
			const std::pair<std::string_view, std::string_view> RoleKey{ M.MaterialId, Field };
			const auto B = std::lower_bound(S.TextureBindings.begin(), S.TextureBindings.end(), RoleKey,
				[](const auto& Entry, const auto& K){ return Role(Entry) < K; });
			if (It == Textures.end() || B == S.TextureBindings.end() || Role(*B) != RoleKey || B->TextureId != TextureId)
			{
				Error = "invalid texture reference " + M.MaterialId + "." + std::string(Field);
				return;
			}
			UsedTextures.emplace(TextureId);
			const auto Idx = Locate(B->Resource);
			const auto& T = *It->second;
			Tex::ESemanticType Semantic{};
			float Cutoff{};
			const auto Invalid = [&]{ Error = "wrong texture variant " + M.MaterialId + "." + B->RoleType + " -> " + TextureId; };
			if (Idx == Used.size() || Geometry(B->Resource)
				|| !DerivedRenderDetail::TextureUsage(M, Field, T, Semantic, Cutoff)) return Invalid();
			if (Directories.empty()) return;
			const auto* D = std::get_if<Tex::FDirectory>(&Directories[Idx]);
			const auto Policy = DerivedRenderDetail::TextureSettings(T.Width, T.Height);
			if (!D || D->Layers.size() != 1 || D->Layers[0].SourceHash != T.SourceHash
				|| D->Layers[0].SemanticType != Semantic || D->Layers[0].AlphaThreshold != Cutoff
				|| D->Width != T.Width || D->Height != T.Height || D->StorageType != Policy.StorageType
				|| D->AddressU != Policy.AddressU || D->AddressV != Policy.AddressV
				|| (D->StorageType == Tex::EStorageType::Virtual
					&& (D->TileSize != Policy.TileSize || D->BorderSize != Policy.BorderSize))) Invalid();
		});
		if (!Error.empty()) return false;
	}
	if (UsedTextures.size() != Textures.size() || EdgeCount != S.TextureBindings.size()
		|| std::find(Used.begin(), Used.end(), false) != Used.end()) return Fail("unreachable texture, role or resource");

	std::set<FEntityGuid> Guids;
	for (const auto& I : S.Instances)
	{
		const auto& D = I.Desc;
		const auto& V = D.Scale;
		const auto Found = Meshes.find(D.MeshId);
		if (D.InstanceId.empty() || Found == Meshes.end() || V.X == 0 || V.Y == 0 || V.Z == 0
			|| I.bMirrored != (((V.X < 0) != (V.Y < 0)) != (V.Z < 0))
			|| I.InstanceGuid != ProjectImport::DeriveInstanceGuid(S.WorldName, D.InstanceId)
			|| !Guids.emplace(I.InstanceGuid).second)
			return Fail("invalid instance " + D.InstanceId + " -> " + D.MeshId);
		auto& Mesh = Found->second;
		Mesh.bUsed = true;
		if ((Mesh.bImplicit && D.MaterialIds.size() != 1) || I.Bindings.size() != Mesh.Slots.size())
			return Fail("missing material slot for " + D.InstanceId);
		for (std::size_t J = 0; J < Mesh.Slots.size(); ++J)
		{
			const auto& Requirement = Mesh.Slots[J];
			const auto Slot = Requirement.Slot;
			const auto& B = I.Bindings[J];
			const auto Mat = Materials.find(B.MaterialId);
			if (Slot >= D.MaterialIds.size() || B.MaterialSlotIndex != Slot || D.MaterialIds[Slot] != B.MaterialId
				|| Mat == Materials.end() || B.SlotGuid != ProjectImport::DeriveInstanceSlotGuid(S.WorldName, D.InstanceId, Slot)
				|| !Guids.emplace(B.SlotGuid).second)
				return Fail("invalid slot " + D.InstanceId + "." + std::to_string(Slot) + " -> " + B.MaterialId);
			const auto& M = *Mat->second;
			if (!Requirement.Accepts(M.VertexTintSlot, 3) || !Requirement.Accepts(M.OutlineNormalSlot, 3)
				|| (M.bTangentSlotAuthored && !Requirement.Accepts(M.TangentSlot, 4)))
				return Fail("missing vertex stream for " + D.InstanceId + " -> " + B.MaterialId);
			UsedMaterials.emplace(B.MaterialId);
		}
	}
	for (const auto& [Id, Mesh] : Meshes) if (!Mesh.bUsed) return Fail("unused mesh " + std::string(Id));
	return UsedMaterials.size() == Materials.size() || Fail("unused material");
}
} // namespace Maho::RenderSceneDetail
