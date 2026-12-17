#include "ProjectImporterInternal.h"

#include <ProjectImporter/InstanceIdentity.h>

#include <limits>

namespace Maho::ProjectImportDetail
{
namespace fs = std::filesystem;

bool ResolveRenderInput(const fs::path& Root, const fs::path& Path, fs::path& Canonical, std::string& Relative)
{
	std::error_code Ec;
	Canonical = fs::canonical(Path, Ec);
	if (Ec || !fs::is_regular_file(Canonical, Ec) || Ec) return false;
	const auto Local = Canonical.lexically_relative(Root);
	if (Local.empty() || Local.has_root_path() || *Local.begin() == "..") return false;
	const auto Utf8 = Local.generic_u8string();
	Relative.assign(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	return true;
}

namespace
{
using FJson = MahoProjectImportJson::FJsonValue;

bool Numeric(const FJson& Value)
{
	return Value.IsNumber() && std::isfinite(Value.Number)
		&& std::abs(Value.Number) <= (std::numeric_limits<float>::max)();
}

bool ValidArray(const FJson& Object, std::string_view Name, std::size_t Count)
{
	const auto* Value = Object.Find(Name);
	return !Value || (Value->IsArray() && Value->Items.size() == Count
		&& std::all_of(Value->Items.begin(), Value->Items.end(), Numeric));
}

bool ValidSlot(const FJson& Value, bool bCanUnbind)
{
	return Numeric(Value) && Value.Number >= 0 && std::floor(Value.Number) == Value.Number
		&& (Value.Number < KStaticMeshMaxAuxSlots
			|| (bCanUnbind && Value.Number == ProjectImport::KUnboundVertexAuxSlot));
}

bool ValidFields(const FJson& Object, std::initializer_list<std::string_view> Flags,
	std::initializer_list<std::string_view> Strings)
{
	if (!Object.IsObject()) return false;
	for (const auto Name : Flags)
		if (const auto* V = Object.Find(Name); V && !V->IsBool()) return false;
	for (const auto Name : Strings)
		if (const auto* V = Object.Find(Name); V && !V->IsString()) return false;
	return true;
}

bool ValidMesh(const FJson& Object, const FProjectMeshDesc& Desc)
{
	if (!ValidFields(Object, { "isBackdrop" }, { "meshId", "glbPath" })) return false;
	const auto* Bindings = Object.Find("vertexSlotBindings");
	if (!Bindings) return true;
	if (!Bindings->IsArray() || Bindings->Items.size() != Desc.VertexSlotBindings.size()) return false;
	std::unordered_set<std::string> Names;
	for (const auto& Binding : Bindings->Items)
	{
		const auto* Slot = Binding.FindAny({ "slotIndex", "slot" });
		const auto* Name = Binding.FindAny({ "gltfAttribute", "attribute", "gltfAttributeName" });
		if (!Slot || !ValidSlot(*Slot, false) || !Name || !Name->IsString() || !Names.insert(Name->String).second
			|| !ValidFields(Binding, {}, { "interpolationType", "interpolation", "transformType", "transform",
				"roleType", "role", "semantic" })) return false;
	}
	return true;
}

bool ValidInstance(const FJson& Object, const FProjectInstanceDesc& Desc)
{
	const auto* Ids = Object.Find("materialIds");
	if (!Ids || !Ids->IsArray() || Ids->Items.size() != Desc.MaterialIds.size()
		|| !ValidFields(Object, { "castShadow", "isBlockout", "isBackdrop" }, { "instanceId", "entityId", "meshId" })) return false;
	for (const auto* Key : { "position", "translation", "rotationEuler", "scale" })
		if (!ValidArray(Object, Key, 3)) return false;
	if (const auto* Scale = Object.Find("scale"))
		for (const auto& V : Scale->Items)
			if (static_cast<float>(V.Number) == 0.0f) return false;
	return true;
}

// Legacy world import deliberately clamps several values for presentation.
// The CPU snapshot preserves the original numbers, including zero and negative UV tiling.
bool RestoreMaterial(const FJson& Object, FProjectMaterialDesc& Material)
{
	if (!ValidFields(Object, { "twoSided", "two_sided", "isTwoSided", "isBlockoutMaterial" },
		{ "materialId", "albedoTextureId", "baseColorTextureId", "normalTextureId", "normalMapTextureId",
		  "ormTextureId", "roughnessMetallicTextureId", "metallicRoughnessTextureId",
		  "roughnessTextureId", "roughnessMapTextureId", "metallicTextureId", "metallicMapTextureId",
		  "metalnessTextureId", "ambientOcclusionTextureId", "aoTextureId", "occlusionTextureId",
		  "emissiveTextureId", "emissiveMapTextureId", "rampTextureId", "rampLutTextureId",
		  "semanticSurfaceType", "mmatPath", "mmatinstPath" })
		|| !ValidArray(Object, "baseColorFactor", 4) || !ValidArray(Object, "emissiveFactor", 3)
		|| !ValidArray(Object, "shadowTint", 3) || !ValidArray(Object, "uvTiling", 2)
		|| !ValidArray(Object, "uvSubRect", 4)) return false;
	for (const auto* Key : { "vertexTintSlot", "vertexColorSlot", "outlineNormalSlot", "tangentSlot" })
		if (const auto* V = Object.Find(Key); V && !ValidSlot(*V, true)) return false;
	// The legacy parser returns ordinal zero on unknown names. Only the explicit
	// zero-valued names may produce that ordinal here.
	if (const auto* V = Object.FindAny({ "blendModeType", "blendMode" });
		V && (!V->IsString() || (!Material.BlendModeType && !MahoProjectImportGlb::Detail::EqualsNoCase(V->String, "Opaque"))))
		return false;
	if (const auto* V = Object.FindAny({ "shadingModelType", "shadingModel", "shadingModelName" });
		V && (!V->IsString() || (!Material.ShadingModelType && !MahoProjectImportGlb::Detail::EqualsNoCase(V->String, "DefaultLit"))))
		return false;
	const auto Scalar = [&Object](const char* Name, float& Out)
	{
		const auto* Value = Object.Find(Name);
		if (!Value) return true;
		if (!Numeric(*Value)) return false;
		Out = static_cast<float>(Value->Number);
		return true;
	};
	if (const auto* Tiling = Object.Find("uvTiling"))
		Material.UvTiling = { static_cast<float>(Tiling->Items[0].Number), static_cast<float>(Tiling->Items[1].Number) };
	if (const auto* Rect = Object.Find("uvSubRect"))
		Material.UvSubRect = { static_cast<float>(Rect->Items[0].Number), static_cast<float>(Rect->Items[1].Number),
			static_cast<float>(Rect->Items[2].Number), static_cast<float>(Rect->Items[3].Number) };
	return Scalar("roughnessFactor", Material.Roughness) && Scalar("metallicFactor", Material.Metallic)
		&& Scalar("alphaCutoff", Material.AlphaCutoff) && Scalar("opacityLevel", Material.OpacityLevel)
		&& Scalar("emissiveIntensity", Material.EmissiveIntensity) && Scalar("directLightScale", Material.DirectLightScale)
		&& Scalar("shadowDirectLightScale", Material.ShadowDirectLightScale)
		&& Scalar("toonRampHardness", Material.ToonRampHardness);
}

// The legacy parser supplies defaults and accepts partially specified records.
// Keep the A0 snapshot on that same document but never publish a silent repair.
bool NumericFields(const FJson& Object, std::initializer_list<std::string_view> Keys)
{
	for (const auto Key : Keys)
		if (const auto* Value = Object.Find(Key); Value && !Numeric(*Value)) return false;
	return true;
}

bool RestoreEnvironment(const FProjectManifest& Manifest, const FJson& Raw, FRenderSceneInputEnvironment& Env,
	std::string& Error)
{
	const auto Fail = [&](const std::string& Field)
	{
		Error = "invalid scene " + Field;
		return false;
	};
	if (!ValidFields(Raw, {}, { "sceneId", "worldName" })
		|| !ValidArray(Raw, "worldBoundsMin", 3) || !ValidArray(Raw, "worldBoundsMax", 3)
		|| (Raw.Find("worldBoundsMin") == nullptr) != (Raw.Find("worldBoundsMax") == nullptr))
		return Fail("identity or bounds");
	(void)Raw.GetString("sceneId", Env.SceneId);
	Env.bHasWorldBounds = Raw.Find("worldBoundsMin") != nullptr;
	Env.BoundsMin = Manifest.BoundsMin;
	Env.BoundsMax = Manifest.BoundsMax;
	Env.BenchmarkCameras = Manifest.BenchmarkCameras;
	Env.Lights = Manifest.Lights;
	Env.ReflectionCaptures = Manifest.ReflectionCaptures;
	Env.WorldFx = Manifest.WorldFx;
	const auto Complete = [&](const char* Name, std::size_t Count)
	{
		const auto* A = Raw.Find(Name);
		return A ? A->IsArray() && A->Items.size() == Count : Count == 0;
	};
	if (!Complete("benchmarkCameras", Env.BenchmarkCameras.size()) || !Complete("lights", Env.Lights.size())
		|| !Complete("reflectionCaptures", Env.ReflectionCaptures.size())) return Fail("environment array");
	for (std::size_t I = 0; I < Env.BenchmarkCameras.size(); ++I)
	{
		const auto& Node = Raw.Find("benchmarkCameras")->Items[I];
		auto& Camera = Env.BenchmarkCameras[I];
		const auto* Id = Node.FindAny({ "cameraId", "id" });
		if (!Id || !Id->IsString() || Id->String.empty() || !ValidFields(Node, {}, { "name", "cameraName" })
			|| !ValidArray(Node, "position", 3) || !ValidArray(Node, "target", 3)
			|| !NumericFields(Node, { "fovYRadians", "nearZ", "farZ" }))
			return Fail("camera " + std::to_string(I));
		(void)Node.GetFloat("fovYRadians", Camera.FovYRadians);
		(void)Node.GetFloat("nearZ", Camera.NearZ);
		(void)Node.GetFloat("farZ", Camera.FarZ);
		Camera.UeReferenceShot.clear();
	}
	for (std::size_t I = 0; I < Env.Lights.size(); ++I)
	{
		const auto& Node = Raw.Find("lights")->Items[I];
		const auto& Light = Env.Lights[I];
		if (!ValidFields(Node, { "castShadow" }, { "lightId", "id", "lightType", "type", "lightName", "name",
				"intensityUnit", "intensityUnits" })
			|| !ValidArray(Node, "position", 3) || !ValidArray(Node, "direction", 3) || !ValidArray(Node, "color", 3)
			|| !NumericFields(Node, { "intensity", "attenuationRadius", "sourceRadiusMeters", "innerConeAngle",
				"outerConeAngle", "volumetricScatteringIntensity" }))
			return Fail("light " + std::to_string(I));
		if (const auto* Type = Node.FindAny({ "lightType", "type" }); !Type
			|| (Light.LightType == 0 && Type->String != "Directional")) return Fail("lightType for " + Light.LightId);
		if (const auto* Unit = Node.FindAny({ "intensityUnit", "intensityUnits" }))
		{
			// Restrict suffix matching in the legacy parser to a whole enum name.
			auto Token = std::string_view(Unit->String);
			if (const auto Sep = Token.find_last_of(".:"); Sep != Token.npos) Token.remove_prefix(Sep + 1);
			constexpr std::string_view Units[] = { "lumens", "lumen", "candelas", "candela", "unitless",
				"ev", "exposurevalue", "lux", "luxes" };
			if (std::none_of(std::begin(Units), std::end(Units), [Token](auto Name)
				{ return MahoProjectImportGlb::Detail::EqualsNoCase(Token, Name); }))
				return Fail("intensityUnit for " + Light.LightId);
		}
	}
	for (std::size_t I = 0; I < Env.ReflectionCaptures.size(); ++I)
	{
		const auto& Node = Raw.Find("reflectionCaptures")->Items[I];
		auto& Capture = Env.ReflectionCaptures[I];
		if (!ValidFields(Node, { "bVisible" }, { "captureId", "id", "captureName", "name", "captureType", "type" })
			|| !ValidArray(Node, "position", 3) || !ValidArray(Node, "rotationEuler", 3) || !ValidArray(Node, "scale", 3)
			|| !NumericFields(Node, { "influenceRadiusMeters", "boxTransitionDistanceMeters", "brightness" }))
			return Fail("reflectionCapture " + std::to_string(I));
		(void)Node.GetFloat("influenceRadiusMeters", Capture.InfluenceRadiusMeters);
		(void)Node.GetFloat("brightness", Capture.Brightness);
	}
	const auto* Fx = Raw.Find("worldFx");
	if (!Fx) return true;
	if (Fx->IsArray() && Fx->Items.size() == 1) Fx = &Fx->Items.front();
	if (!Fx->IsObject()) return Fail("worldFx");
	if (const auto* Sky = Fx->Find("skyLight"))
	{
		Env.bHasSkyLight = true;
		if (!Sky->IsObject() || !ValidArray(*Sky, "color", 3) || !ValidArray(*Sky, "lowerHemisphereColor", 3)
			|| !NumericFields(*Sky, { "intensityScale" })) return Fail("skyLight");
	}
	if (const auto* Fog = Fx->Find("heightFog"))
	{
		Env.bHasHeightFog = true;
		if (!ValidFields(*Fog, { "bVolumetricFog" }, {}) || !ValidArray(*Fog, "fogInscatteringColor", 3)
			|| !NumericFields(*Fog, { "fogDensity", "fogHeightFalloff", "startDistanceMeters" })) return Fail("heightFog");
	}
	auto& F = Env.WorldFx;
	const auto Scalar = [](const FJson& Node, const char* Key, float& Destination)
	{
		const auto* Value = Node.Find(Key);
		return !Value || (Numeric(*Value) && Node.GetFloat(Key, Destination));
	};
	if (const auto* Air = Fx->Find("skyAtmosphere"))
	{
		const auto Vector = [Air](const char* Key, FVec3& Destination)
		{
			return !Air->Find(Key) || (ValidArray(*Air, Key, 3)
				&& Air->GetVector3(Key, Destination.X, Destination.Y, Destination.Z));
		};
		if (!Air->IsObject() || !Vector("rayleighScattering", F.AtmosphereRayleighScattering)
			|| !Vector("ozoneAbsorption", F.AtmosphereOzoneAbsorption) || !Vector("groundAlbedo", F.AtmosphereGroundAlbedo)
			|| !Scalar(*Air, "rayleighScaleHeightKm", F.AtmosphereRayleighScaleHeightKm)
			|| !Scalar(*Air, "mieScaleHeightKm", F.AtmosphereMieScaleHeightKm)
			|| !Scalar(*Air, "mieScattering", F.AtmosphereMieScattering)
			|| !Scalar(*Air, "mieExtinction", F.AtmosphereMieExtinction)
			|| !Scalar(*Air, "mieAnisotropyG", F.AtmosphereMieAnisotropyG)
			|| !Scalar(*Air, "cameraAltitudeKm", F.AtmosphereCameraAltitudeKm)
			|| !Scalar(*Air, "planetRadiusKm", F.AtmospherePlanetRadiusKm)
			|| !Scalar(*Air, "atmosphereRadiusKm", F.AtmosphereRadiusKm)) return Fail("skyAtmosphere");
	}
	if (const auto* Grade = Fx->Find("postProcess"))
	{
		Env.bHasPostProcess = true;
		if (!ValidFields(*Grade, { "bAutoExposure" }, {})
			|| !NumericFields(*Grade, { "exposureCompensation", "bloomIntensity", "minEv100", "maxEv100",
				"whiteTemp", "whiteTint", "vignetteIntensity" })
			|| !Scalar(*Grade, "filmSlope", F.FilmSlope) || !Scalar(*Grade, "filmToe", F.FilmToe)
			|| !Scalar(*Grade, "filmShoulder", F.FilmShoulder) || !Scalar(*Grade, "filmBlackClip", F.FilmBlackClip)
			|| !Scalar(*Grade, "filmWhiteClip", F.FilmWhiteClip)) return Fail("postProcess");
		for (const auto* Key : { "colorSaturation", "colorContrast", "colorGamma", "colorGain" })
			if (!ValidArray(*Grade, Key, 3) && !ValidArray(*Grade, Key, 4)) return Fail(Key);
	}
	return true;
}

struct FPayload
{
	fs::path Path;
	std::size_t Remaining = 0;
	std::size_t ReadIndex = 0;
	std::vector<std::byte> Bytes;
};

struct FInputReader
{
	const fs::path& Root;
	FRenderAssetInputs& Result;
	std::string& Error;
	std::unordered_map<std::string, FPayload> Payloads{};

	bool Fail(std::string Message)
	{
		Error = std::move(Message);
		return false;
	}

	// Group aliases before reading so a large, unshared GLB can be released as
	// soon as it has been decoded. Different mesh IDs can declare different aux layouts.
	bool Register(std::string_view Path, std::string& Key)
	{
		if (Path.empty() || Path.find('\0') != Path.npos || Path.find(':') != Path.npos) return false;
		const auto Local = ProjectImport::PathFromText(Path);
		if (Local.has_root_path()) return false;
		fs::path Canonical;
		if (!ResolveRenderInput(Root, Root / Local, Canonical, Key) || Key == Result.Reads.front().RelativePath)
			return false;
		auto& Payload = Payloads[Key];
		Payload.Path = std::move(Canonical);
		++Payload.Remaining;
		return true;
	}

	template<class TDecode>
	bool Load(const std::string& Key, std::size_t& ReadIndex, TDecode Decode)
	{
		auto& Payload = Payloads.at(Key);
		if (!Payload.ReadIndex)
		{
			if (!ProjectImport::ReadBinaryFile(Payload.Path, Payload.Bytes)) return Fail("payload read failed");
			Payload.ReadIndex = Result.Reads.size();
			Result.Reads.push_back({ Key, Payload.Bytes.size(), ComputeSha256(Payload.Bytes) });
			Result.TotalBytes += Payload.Bytes.size();
		}
		ReadIndex = Payload.ReadIndex;
		if (!Decode(std::span<const std::byte>(Payload.Bytes))) return false;
		if (--Payload.Remaining == 0) Payloads.erase(Key);
		return true;
	}

	bool Build(const FProjectManifest& Manifest, const FJson& Raw, const FRenderAssetSelection& Selection,
		std::unordered_set<std::string> Requested)
	{
		Result.WorldName = Manifest.WorldName;
		if (!RestoreEnvironment(Manifest, Raw, Result.Environment, Error)) return false;
		std::unordered_set<std::string> MeshIds;
		for (std::size_t I = 0; I < Manifest.Instances.size(); ++I)
		{
			const auto& Desc = Manifest.Instances[I];
			if (!Selection.bAllInstances && !Requested.erase(Desc.InstanceId)) continue;
			if (Desc.InstanceId.empty()) return Fail("selected instance has no stable instanceId");
			const auto& Node = Raw.Find("instances")->Items[I];
			if (!ValidInstance(Node, Desc))
				return Fail("instance " + Desc.InstanceId + ": invalid identity, transform or materialIds");
			auto& Instance = Result.Instances.emplace_back();
			Instance.Desc = Desc;
			(void)Node.GetString("entityId", Instance.EntityId);
			Instance.InstanceGuid = ProjectImport::DeriveInstanceGuid(Result.WorldName, Desc.InstanceId);
			Instance.bMirrored = ((Desc.Scale.X < 0) != (Desc.Scale.Y < 0)) != (Desc.Scale.Z < 0);
			MeshIds.insert(Desc.MeshId);
		}
		if (!Requested.empty()) return Fail("unknown instanceId " + *Requested.begin());
		if (Result.Instances.empty()) return Fail("selection contains no instances");

		std::unordered_map<std::string, std::size_t> MeshIndex;
		std::vector<std::string> Keys;
		for (std::size_t I = 0; I < Manifest.Meshes.size(); ++I)
		{
			const auto& Desc = Manifest.Meshes[I];
			if (!MeshIds.contains(Desc.MeshId)) continue;
			if (!ValidMesh(Raw.Find("meshes")->Items[I], Desc)) return Fail("mesh " + Desc.MeshId + ": invalid vertexSlotBindings");
			if (!Register(Desc.GlbPath, Keys.emplace_back()))
				return Fail("mesh " + Desc.MeshId + ": missing or unsafe path " + Desc.GlbPath);
			MeshIndex.emplace(Desc.MeshId, Result.Meshes.size());
			Result.Meshes.emplace_back().Desc = Desc;
		}
		for (std::size_t I = 0; I < Result.Meshes.size(); ++I)
		{
			auto& Mesh = Result.Meshes[I];
			if (!Load(Keys[I], Mesh.ReadIndex, [&](auto Bytes){ return DecodeRenderSections(Bytes, Mesh, Error); }))
				return Fail("mesh " + Mesh.Desc.MeshId + " (" + Keys[I] + "): " + Error);
		}

		std::unordered_map<std::string, std::unordered_set<const FRenderAssetSection*>> Consumers;
		for (auto& Instance : Result.Instances)
		{
			const auto& Desc = Instance.Desc;
			const auto Found = MeshIndex.find(Desc.MeshId);
			if (Found == MeshIndex.end()) return Fail("instance " + Desc.InstanceId + ": unknown mesh " + Desc.MeshId);
			std::unordered_set<std::uint32_t> Bound;
			for (const auto& Section : Result.Meshes[Found->second].Sections)
			{
				const auto Slot = Section.MaterialSlotIndex;
				if (!Section.bExplicitSlot && Desc.MaterialIds.size() != 1)
					return Fail("instance " + Desc.InstanceId + ": missing material index with no unique default");
				if (Slot >= Desc.MaterialIds.size() || Desc.MaterialIds[Slot].empty())
					return Fail("instance " + Desc.InstanceId + ": missing material for slot " + std::to_string(Slot));
				const auto& Id = Desc.MaterialIds[Slot];
				Consumers[Id].insert(&Section);
				if (!Bound.insert(Slot).second) continue;
				Instance.Bindings.push_back({ Slot, Id, ProjectImport::DeriveInstanceSlotGuid(Result.WorldName, Desc.InstanceId, Slot) });
			}
		}
		std::unordered_set<std::string> TextureIds;
		for (std::size_t I = 0; I < Manifest.Materials.size(); ++I)
		{
			const auto& Desc = Manifest.Materials[I];
			const auto Found = Consumers.find(Desc.MaterialId);
			if (Found == Consumers.end()) continue;
			auto& Material = Result.Materials.emplace_back(Desc);
			const auto& Node = Raw.Find("materials")->Items[I];
			if (!RestoreMaterial(Node, Material))
				return Fail("material " + Material.MaterialId + ": invalid factor, blend, shading model or slot");
			// A binding must be satisfied by every primitive that uses it. An omitted
			// legacy tangentSlot does not assert that a source tangent was present.
			for (const auto* Section : Found->second)
			{
				const auto Valid = [Section](std::uint8_t Slot, std::uint8_t Components)
				{
					if (Slot == ProjectImport::KUnboundVertexAuxSlot) return true;
					const auto& Aux = Section->Geometry.AuxSlots[Slot];
					return Aux.IsPopulated() && Aux.ComponentCount >= Components;
				};
				if (!Valid(Material.VertexTintSlot, 3) || !Valid(Material.OutlineNormalSlot, 3)
					|| (Node.Find("tangentSlot") && !Valid(Material.TangentSlot, 4)))
					return Fail("material " + Material.MaterialId + ": unavailable aux stream for primitive "
						+ std::to_string(Section->PrimitiveIndex) + " slot " + std::to_string(Section->MaterialSlotIndex));
			}
			Consumers.erase(Found);
			ForEachMaterialTextureId(Material, [&](std::string_view, const auto& Id){ TextureIds.insert(Id); });
		}
		if (!Consumers.empty()) return Fail("unknown material " + Consumers.begin()->first);

		Keys.clear();
		for (std::size_t I = 0; I < Manifest.Textures.size(); ++I)
		{
			const auto& Desc = Manifest.Textures[I];
			if (!TextureIds.erase(Desc.TextureId)) continue;
			const auto& Node = Raw.Find("textures")->Items[I];
			if (!ValidFields(Node, { "srgb", "isNormalMap" }, { "textureId", "pngPath" }))
				return Fail("texture " + Desc.TextureId + ": invalid texture declaration");
			if (!Register(Desc.PngPath, Keys.emplace_back()))
				return Fail("texture " + Desc.TextureId + ": missing or unsafe path " + Desc.PngPath);
			auto& Texture = Result.Textures.emplace_back();
			Texture.Desc = Desc;
			Texture.bSrgbAuthored = Node.Find("srgb") != nullptr;
		}
		if (!TextureIds.empty()) return Fail("unknown texture " + *TextureIds.begin());
		for (std::size_t I = 0; I < Result.Textures.size(); ++I)
		{
			auto& Texture = Result.Textures[I];
			const auto Decode = [&](std::span<const std::byte> Bytes)
			{
				if (ValidatePngStructure(Bytes, Error) != EProjectImportValidationType::None) return false;
				return TAssetCodec<FTexture2DAsset>::Decode(Bytes, Texture.Image) || Fail("StandardAssets PNG decode failed");
			};
			if (!Load(Keys[I], Texture.ReadIndex, Decode))
				return Fail("texture " + Texture.Desc.TextureId + " (" + Keys[I] + "): " + Error);
		}
		return true;
	}
};
} // namespace

bool FProjectImporterModule::LoadRenderAssetInputs(const fs::path& ProjectDir,
	const FRenderAssetSelection& Selection, FRenderAssetInputs& Out, std::string* OutError)
{
	Out = {};
	std::string Ignored;
	std::string& Error = OutError ? *OutError : Ignored;
	Error.clear();
	std::unordered_set<std::string> Requested;
	if (Selection.bAllInstances != Selection.InstanceIds.empty())
	{
		Error = "select either all instances or a nonempty instanceIds list";
		return false;
	}
	for (const auto& Id : Selection.InstanceIds)
	{
		if (Id.empty() || !Requested.insert(Id).second)
		{
			Error = "empty or repeated instanceId: " + Id;
			return false;
		}
	}
	std::error_code Ec;
	const auto Root = fs::canonical(ProjectDir, Ec);
	if (Ec || !fs::is_directory(Root, Ec) || Ec)
	{
		Error = "native project directory is unavailable";
		return false;
	}
	FProjectManifest Manifest;
	FRenderManifestSource Source;
	if (!ParseWorldManifest(Root, Manifest, &Error, &Source)) return false;
	FRenderAssetInputs Snapshot;
	Snapshot.TotalBytes = Source.Read.ByteCount;
	Snapshot.Reads.push_back(std::move(Source.Read));
	FInputReader Reader{ Root, Snapshot, Error };
	if (!Reader.Build(Manifest, Source.Root, Selection, std::move(Requested))) return false;
	Out = std::move(Snapshot);
	return true;
}

} // namespace Maho::ProjectImportDetail
