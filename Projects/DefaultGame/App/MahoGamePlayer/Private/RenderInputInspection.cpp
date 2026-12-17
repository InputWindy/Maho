/// @file
/// @brief CLI adapter for the project importer's CPU-only source and derived data contracts.
#include "RenderInputInspection.h"

#include "InspectionHost.h"
#include "RenderDerivationInspection.h"
#include "RenderSceneInspection.h"

#include <ProjectImporter/DerivedRenderInputs.h>
#include <ProjectImporter/IProjectImporter.h>

#include <algorithm>
#include <chrono>
#include <format>
#include <unordered_set>

namespace Maho::Inspection
{
namespace RenderInputDetail
{

/// FCommandLine coalesces repeated keys. Require one raw token per supported option and
/// exact bare switches. A stable ID is taken verbatim, including any internal whitespace.
[[nodiscard]] inline bool SelectionFromArgs(int Argc, char** Argv, const FCommandLine& Args,
	FRenderAssetSelection& Out)
{
	const auto Bare = [Argc, Argv](std::string_view Flag)
	{
		return std::any_of(Argv + 1, Argv + Argc, [Flag](const char* Value) { return Value && Value == Flag; });
	};
	const bool All = Args.Has("all-instances");
	const bool Cache = Args.Has("derived-cache");
	const bool Build = Args.Has("build-render-assets");
	const bool Publish = Args.Has("publish-render-scene");
	if (!Bare(Publish ? "--publish-render-scene" : Build ? "--build-render-assets" : "--inspect-render-inputs")
		|| ((Build || Publish) && !Cache)
		|| (Publish && Args.Get("scene-dir").find_first_not_of(" \t\r\n") == std::string::npos)
		|| !Args.GetPositionals().empty()
		|| Argc != (Publish ? 6 : Cache ? 5 : 4) || Args.OptionCount() != static_cast<std::size_t>(Argc - 1)
		|| Args.Get("content-dir").find_first_not_of(" \t\r\n") == std::string::npos
		|| (Cache && Args.Get("derived-cache").find_first_not_of(" \t\r\n") == std::string::npos)
		|| All == Args.Has("instance-ids") || (All && !Bare("--all-instances")))
	{
		return false;
	}
	Out.bAllInstances = All;
	if (All)
	{
		return true;
	}
	const auto Ids = Args.Get("instance-ids");
	std::string_view Remaining(Ids);
	std::unordered_set<std::string_view> Seen;
	for (;;)
	{
		const auto Comma = Remaining.find(',');
		const auto Id = Remaining.substr(0, Comma);
		if (Id.find_first_not_of(" \t\r\n") == std::string_view::npos || !Seen.insert(Id).second)
		{
			return false;
		}
		Out.InstanceIds.emplace_back(Id);
		if (Comma == std::string_view::npos)
		{
			return true;
		}
		Remaining.remove_prefix(Comma + 1);
	}
}

/// Compare actual ancestors so directory aliases, junctions and case folding cannot bypass
/// input protection. All filesystem errors except a not-yet-created cache suffix fail closed.
[[nodiscard]] inline bool SeparateRoots(std::filesystem::path& Source, std::filesystem::path& Cache)
{
	namespace Fs = std::filesystem;
	std::error_code Ec;
	Source = Fs::canonical(Source, Ec);
	if (Ec || !Fs::is_directory(Source, Ec) || Ec)
	{
		return false;
	}
	Cache = Fs::absolute(Cache, Ec);
	if (Ec)
	{
		return false;
	}
	Cache = Fs::weakly_canonical(Cache, Ec);
	if (Ec || Cache.empty())
	{
		return false;
	}
	const auto Outside = [&Ec](Fs::path Path, const Fs::path& Root)
	{
		for (;;)
		{
			if (Fs::exists(Path, Ec))
			{
				if (Fs::equivalent(Path, Root, Ec) || Ec)
				{
					return false;
				}
			}
			else if (Ec)
			{
				return false;
			}
			if (Path == Path.parent_path())
			{
				return true;
			}
			Path = Path.parent_path();
		}
	};
	if (!Outside(Cache, Source))
	{
		return false;
	}
	return Fs::exists(Cache, Ec) ? (Fs::is_directory(Cache, Ec) && !Ec && Outside(Source, Cache)) : !Ec;
}

template <typename TItems, typename TJson>
[[nodiscard]] inline std::string Array(const TItems& Items, TJson ToJson)
{
	std::string Result = "[";
	for (const auto& Item : Items)
	{
		if (Result.size() != 1)
		{
			Result += ',';
		}
		Result += ToJson(Item);
	}
	return Result + "]";
}

[[nodiscard]] inline std::string SectionJson(const FRenderAssetSection& S)
{
	const auto& G = S.Geometry;
	std::string Aux = "[";
	for (std::size_t I = 0; I < G.AuxSlots.size(); ++I)
	{
		const auto& Slot = G.AuxSlots[I];
		if (Slot.IsPopulated())
		{
			if (Aux.size() > 1)
			{
				Aux += ',';
			}
			Aux += std::format(R"({{"slot":{},"components":{},"count":{}}})", I, Slot.ComponentCount, Slot.Values.size());
		}
	}
	return std::format(
		R"({{"node":{},"primitive":{},"slot":{},"explicitSlot":{},"mirrored":{},)"
		R"("vertices":{},"indices":{},"triangles":{},"sourceIndices":{},"sourceNormals":{},)"
		R"("sourceTangents":{},"sourceUv0":{},"tangentCount":{},"aux":{}]}})",
		S.NodeIndex, S.PrimitiveIndex, S.MaterialSlotIndex, S.bExplicitSlot, S.bMirrored,
		G.Positions.size(), G.Indices.size(), G.Indices.size() / 3, S.bHasIndices, S.bHasNormals,
		S.bHasTangents, S.bHasUv0, G.Tangents.size(), Aux);
}

[[nodiscard]] inline std::string MaterialJson(const FProjectMaterialDesc& M)
{
	std::string Roles = "{";
	ForEachMaterialTextureId(M, [&](std::string_view Field, const std::string& Id)
	{
		if (Roles.size() > 1)
		{
			Roles += ',';
		}
		Roles += JsonQuoted(Field) + ":" + JsonQuoted(Id);
	});
	Roles += "}";
	return std::format(
		R"({{"materialId":{},"shadingModelType":{},"blendModeType":{},"twoSided":{},"alphaCutoff":{},)"
		R"("baseColor":[{},{},{},{}],"roughness":{},"metallic":{},"emissive":[{},{},{}],"emissiveIntensity":{},)"
		R"("opacityLevel":{},"uvTiling":[{},{}],"shadowTint":[{},{},{}],"directLightScale":{},)"
		R"("shadowDirectLightScale":{},"toonRampHardness":{},"vertexTintSlot":{},"tangentSlot":{},)"
		R"("outlineNormalSlot":{},"semanticSurfaceType":{},"modulate":{},"uvSubRect":[{},{},{},{}],"textureRoles":{}}})",
		JsonQuoted(M.MaterialId), M.ShadingModelType, M.BlendModeType, M.bTwoSided, M.AlphaCutoff,
		M.BaseColor.X, M.BaseColor.Y, M.BaseColor.Z, M.BaseColor.W, M.Roughness, M.Metallic,
		M.Emissive.X, M.Emissive.Y, M.Emissive.Z, M.EmissiveIntensity, M.OpacityLevel, M.UvTiling.X, M.UvTiling.Y,
		M.ShadowTint.X, M.ShadowTint.Y, M.ShadowTint.Z, M.DirectLightScale, M.ShadowDirectLightScale,
		M.ToonRampHardness, M.VertexTintSlot, M.TangentSlot, M.OutlineNormalSlot, JsonQuoted(M.SemanticSurfaceType),
		M.bModulate, M.UvSubRect.X, M.UvSubRect.Y, M.UvSubRect.Z, M.UvSubRect.W, Roles);
}

[[nodiscard]] inline std::string ResourceJson(const FDerivedRenderResource& Resource)
{
	const auto& Dir = Resource.Directory;
	const auto& Id = Dir.Identity;
	std::uint64_t Stored{}, Logical{}, GpuPayload{}, Dependencies{};
	for (const auto& Page : Dir.Pages)
	{
		Stored += Page.StoredBytes;
		Logical += Page.LogicalBytes;
		GpuPayload += Page.GpuBytes;
		Dependencies += Page.Dependencies.size();
	}
	std::string Example = "null";
	if (!Dir.Pages.empty())
	{
		const auto& Page = Dir.Pages.back();
		Example = std::format(
			R"({{"pageId":"{}","logicalBytes":{},"storedBytes":{},"sha256":"{}"}})",
			Page.Id, Page.LogicalBytes, Page.StoredBytes, Page.LogicalHash.ToHexString());
	}
	return std::format(
		R"({{"assetIds":{},"texture":{},"resource":{},"producerType":{},"producerVersion":{},)"
		R"("buildKey":"{}","directoryHash":"{}","cacheHit":{},"published":{},"pageCount":{},"example":{},)"
		R"("chunkCount":{},"dependencies":{},"directoryBytes":{},"storedPayloadBytes":{},)"
		R"("logicalPayloadBytes":{},"gpuPayloadBytes":{}}})",
		JsonStringArray(Resource.AssetIds), Resource.bTexture, JsonQuoted(Resource.RelativePath),
		Id.ProducerType, Id.ProducerVersion, Id.BuildKey.ToHexString(), Dir.DirectoryHash.ToHexString(),
		Resource.bCacheHit, Resource.bPublished, Dir.Pages.size(), Example, Dir.Chunks.size(), Dependencies,
		Dir.Chunks.front().FileOffset, Stored, Logical, GpuPayload);
}

[[nodiscard]] inline std::string Report(const FRenderAssetInputs& Inputs,
	const std::vector<FDerivedRenderResource>& Resources, double ImportMs, double CacheMs,
	std::string_view ProductFields)
{
	const auto Hits = static_cast<std::size_t>(std::count_if(Resources.begin(), Resources.end(),
		[](const auto& Resource) { return Resource.bCacheHit; }));
	const auto Published = std::count_if(Resources.begin(), Resources.end(),
		[](const auto& Resource) { return Resource.bPublished; });
	std::string Json = std::format(
		R"({{"ok":true,"version":1,"world":{},"sourceBytes":{},"importMs":{},"cacheMs":{},)"
		R"("cacheHits":{},"rebuilt":{},"published":{},"resources":{},)",
		JsonQuoted(Inputs.WorldName), Inputs.TotalBytes, ImportMs, CacheMs, Hits, Resources.size() - Hits,
		Published, Array(Resources, ResourceJson));
	Json += R"("instances":)" + Array(Inputs.Instances, [](const FRenderAssetInstance& I)
	{
		const auto& D = I.Desc;
		return std::format(
			R"({{"instanceId":{},"meshId":{},"mirrored":{},"castShadow":{},"instanceGuid":"{}",)"
			R"("position":[{},{},{}],"rotationEuler":[{},{},{}],"scale":[{},{},{}],"bindings":{}}})",
			JsonQuoted(D.InstanceId), JsonQuoted(D.MeshId), I.bMirrored, D.bCastShadow, I.InstanceGuid.ToString(),
			D.Position.X, D.Position.Y, D.Position.Z, D.RotationEuler.X, D.RotationEuler.Y, D.RotationEuler.Z,
			D.Scale.X, D.Scale.Y, D.Scale.Z,
			Array(I.Bindings, [](const FRenderAssetBinding& B)
			{
				return std::format(R"({{"slot":{},"materialId":{},"slotGuid":"{}"}})",
					B.MaterialSlotIndex, JsonQuoted(B.MaterialId), B.SlotGuid.ToString());
			}));
	});
	Json += R"(,"meshes":)" + Array(Inputs.Meshes, [](const FRenderAssetMesh& M)
	{
		return std::format(R"({{"meshId":{},"readIndex":{},"auxBindings":{},"sections":{}}})",
			JsonQuoted(M.Desc.MeshId), M.ReadIndex, Array(M.Desc.VertexSlotBindings, [](const auto& B)
			{
				return std::format(R"({{"slot":{},"attribute":{},"roleType":{}}})",
					B.SlotIndex, JsonQuoted(B.GltfAttribute), JsonQuoted(B.RoleType));
			}), Array(M.Sections, SectionJson));
	});
	Json += R"(,"materials":)" + Array(Inputs.Materials, MaterialJson);
	Json += R"(,"textures":)" + Array(Inputs.Textures, [](const FRenderAssetTexture& T)
	{
		return std::format(
			R"({{"textureId":{},"readIndex":{},"width":{},"height":{},"srgb":{},"normalMap":{},"srgbAuthored":{}}})",
			JsonQuoted(T.Desc.TextureId), T.ReadIndex, T.Image.Width, T.Image.Height, T.Desc.bSrgb, T.Desc.bNormalMap,
			T.bSrgbAuthored);
	});
	Json += R"(,"reads":)" + Array(Inputs.Reads, [](const FRenderAssetRead& R)
	{
		return std::format(R"({{"path":{},"bytes":{},"sha256":"{}"}})",
			JsonQuoted(R.RelativePath), R.ByteCount, R.Sha256.ToHexString());
	});
	Json += ProductFields;
	return Json + "}";
}

} // namespace RenderInputDetail

[[nodiscard]] int RunRenderInputInspection(int Argc, char** Argv, const FCommandLine& CommandLine,
	const std::filesystem::path& ProgramDirectory)
{
	using namespace RenderInputDetail;
	using Clock = std::chrono::steady_clock;
	FRenderAssetSelection Selection;
	if (!SelectionFromArgs(Argc, Argv, CommandLine, Selection))
	{
		return Fail("CliInvalidSelection");
	}
	auto Source = ProjectImport::PathFromText(CommandLine.Get("content-dir"));
	std::filesystem::path Cache;
	if (CommandLine.Has("derived-cache"))
	{
		Cache = ProjectImport::PathFromText(CommandLine.Get("derived-cache"));
		if (!SeparateRoots(Source, Cache))
		{
			return Fail("InvalidDerivedCacheRoot");
		}
	}

	const bool Publish = CommandLine.Has("publish-render-scene");
	std::filesystem::path Deployment;
	if (Publish)
	{
		Deployment = ProjectImport::PathFromText(CommandLine.Get("scene-dir"));
		if (!SeparateRoots(Source, Deployment)) return Fail("InvalidSceneRoot");
		// Recheck physical ancestry after creating the empty roots. This covers
		// differing case, short names and aliases even when neither existed before.
		std::error_code Ec;
		std::filesystem::create_directories(Cache, Ec);
		if (Ec || !SeparateRoots(Source, Cache) || !SeparateRoots(Cache, Deployment))
			return Fail("OverlappingSceneRoots");
		std::filesystem::create_directories(Deployment, Ec);
		if (Ec || !SeparateRoots(Source, Deployment) || !SeparateRoots(Cache, Deployment))
			return Fail("OverlappingSceneRoots");
	}

	FEngineRuntime Runtime;
	if (!Initialize(Runtime, Argc, Argv, ProgramDirectory,
		{ "Paths", "Config", "Log", "Name", "Asset", "StandardAssets", "ProjectImporter" })
		|| !GetProjectImporter())
	{
		return Fail("RenderInputRuntimeFailed");
	}
	std::string Error;
	FRenderAssetInputs Inputs;
	const auto Start = Clock::now();
	if (!GetProjectImporter()->LoadRenderAssetInputs(Source, Selection, Inputs, &Error))
	{
		return Fail(Error);
	}
	const auto Imported = Clock::now();
	FRenderAssetProducts Products;
	FDerivationReport ProductReport;
	const bool Build = CommandLine.Has("build-render-assets");
	if (Publish)
	{
		if (!BuildRenderAssets(Inputs, Cache, Products, Error)) return Fail(Error);
	}
	else if (Build)
	{
		if (!BuildRenderAssets(Inputs, Cache, Products, Error, ProductReport.Observer())) return Fail(Error);
	}
	else if (!Cache.empty() && !BuildDerivedRenderInputs(Inputs, Cache, Products.Resources, &Error))
	{
		return Fail(Error);
	}
	using Milliseconds = std::chrono::duration<double, std::milli>;
	const double CacheMs = Cache.empty() ? 0.0 : Milliseconds(Clock::now() - Imported).count();
	std::string Fields;
	if (Publish)
	{
		if (!PublishScene(Inputs, Products, Cache, Deployment, Fields, Error)) return Fail(Error);
	}
	else if (Build) Fields = ProductReport.Fields(Products.TextureBindings);
	return WriteJson(Report(Inputs, Products.Resources, Milliseconds(Imported - Start).count(), CacheMs, Fields), 0);
}

} // namespace Maho::Inspection
