#include "TestFramework.h"
#include "RenderAssetInputFixture.h"
#include "PlayerTestProcess.h"

#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/RenderSceneIndexBuilder.h>
#include <Runtime/EngineRuntime.h>

namespace
{
using namespace Maho;
using namespace Maho::Test;
namespace Fixture = Maho::RenderInputFixture;
using FBytes = std::vector<std::byte>;

struct FSelection
{
	PlayerProcess::FScopedTempDirectory Directory;
	FEngineRuntime Runtime;
	FRenderAssetInputs Inputs;
	FRenderAssetProducts Products;
	FRenderSceneIndex Scene;
	std::string Error;
	const std::filesystem::path Root = Directory.Get() / "native";

	bool Load(std::string_view Extra)
	{
		const auto Manifest = std::string(Fixture::Manifest).insert(1, Extra);
		return Fixture::SaveManifest(Root, Manifest)
			&& GetProjectImporter()->LoadRenderAssetInputs(Root, { false, { "B", "A" } }, Inputs, &Error);
	}

	bool Start(FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 1;
		Config.StartupModules = { "Paths", "Config", "Log", "Name", "Asset", "StandardAssets", "ProjectImporter" };
		return !Directory.Get().empty() && Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)
			&& GetProjectImporter() && Fixture::Write(Root)
			&& Load(R"("sceneId":"sample","worldBoundsMin":[-1,-2,-3],"worldBoundsMax":[3,2,1],
				"benchmarkCameras":[{"cameraId":"B","fovYRadians":0.05,"nearZ":0.0005,"farZ":0.6},
					{"cameraId":"A","target":[1,1,1]}],
				"lights":[{"lightId":"lamp","lightType":"Point","intensityUnit":"Candelas","intensity":4.75}],
				"worldFx":{"skyLight":{"color":[1,0.5,0.25]},"postProcess":{"filmSlope":0.87,"filmToe":0.61}},
				"reflectionCaptures":[{"captureId":"probe","brightness":2}],)")
			&& BuildRenderAssets(Inputs, Directory.Get() / "cache", Products, Error)
			&& BuildRenderSceneIndex(Inputs, Products, Scene, Error);
	}

	~FSelection() { Runtime.Shutdown(); }
};

void SceneRoundTrip(FCaseContext& Context)
{
	FSelection P;
	MAHO_TEST_REQUIRE_MSG(Context, P.Start(Context), P.Error);
	FBytes Original, Again;
	MAHO_TEST_REQUIRE_MSG(Context, EncodeRenderSceneIndex(P.Scene, Original, P.Error), P.Error);
	const std::string_view Raw(reinterpret_cast<const char*>(Original.data()), Original.size());
	MAHO_TEST_CHECK(Context, Raw.starts_with("MSI1") && Raw.find("mesh.glb") == Raw.npos && Raw.find("tint.png") == Raw.npos);
	FRenderSceneIndex Scene;
	MAHO_TEST_REQUIRE_MSG(Context, DecodeRenderSceneIndex(Original, Scene, P.Error), P.Error);
	MAHO_TEST_REQUIRE(Context, Scene.Instances.size() == 2 && Scene.Meshes.size() == 1
		&& Scene.Meshes[0].Sections.size() == 2 && Scene.Materials.size() == 1);
	MAHO_TEST_CHECK(Context, Scene.Instances[0].bMirrored && Scene.Instances[0].Bindings.size() == 1
		&& Scene.Instances[0].Desc.MaterialIds[0] == "Unused" && Scene.Materials[0].AlphaCutoff == 0.75f);
	MAHO_TEST_REQUIRE(Context, Scene.Resources.size() == 2 && Scene.TextureBindings.size() == 2);
	MAHO_TEST_CHECK(Context, Scene.TextureBindings[0].Resource == Scene.TextureBindings[1].Resource);
	MAHO_TEST_REQUIRE(Context, EncodeRenderSceneIndex(Scene, Again, P.Error) && Original == Again);

	std::reverse(P.Inputs.Instances.begin(), P.Inputs.Instances.end());
	std::reverse(P.Inputs.Meshes[0].Desc.VertexSlotBindings.begin(), P.Inputs.Meshes[0].Desc.VertexSlotBindings.end());
	std::reverse(P.Products.TextureBindings.begin(), P.Products.TextureBindings.end());
	MAHO_TEST_REQUIRE(Context, BuildRenderSceneIndex(P.Inputs, P.Products, Scene, P.Error)
		&& EncodeRenderSceneIndex(Scene, Again, P.Error) && Again == Original);
	P.Inputs.Instances[1].Desc.Position.Y += 1;
	MAHO_TEST_REQUIRE(Context, BuildRenderSceneIndex(P.Inputs, P.Products, Scene, P.Error)
		&& EncodeRenderSceneIndex(Scene, Again, P.Error) && Again != Original);
	P.Inputs.Meshes[0].Sections[0].Geometry.Positions[0].X += 1;
	MAHO_TEST_CHECK(Context, !BuildRenderSceneIndex(P.Inputs, P.Products, Scene, P.Error));
	P.Inputs.Meshes[0].Sections[0].Geometry.Positions[0].X -= 1;
	P.Inputs.Textures[0].Image.Rgba8[0] ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !BuildRenderSceneIndex(P.Inputs, P.Products, Scene, P.Error));
}

void SceneFields(FCaseContext& Context)
{
	FSelection P;
	MAHO_TEST_REQUIRE_MSG(Context, P.Start(Context), P.Error);
	FRenderSceneIndex S;
	FBytes Original;
	MAHO_TEST_REQUIRE(Context, EncodeRenderSceneIndex(P.Scene, Original, P.Error)
		&& DecodeRenderSceneIndex(Original, S, P.Error));
	auto& E = S.Environment;
	MAHO_TEST_REQUIRE(Context, E.BenchmarkCameras.size() == 2 && E.Lights.size() == 1 && E.ReflectionCaptures.size() == 1);
	const auto& C = E.BenchmarkCameras[0];
	MAHO_TEST_CHECK(Context, E.SceneId == "sample" && C.CameraId == "B" && C.FovYRadians == 0.05f
		&& C.NearZ == 0.0005f && C.FarZ == 0.6f && E.ReflectionCaptures[0].Brightness == 2);
	MAHO_TEST_CHECK(Context, E.Lights[0].IntensityUnit == FProjectLightDesc::EIntensityUnit::Candelas
		&& E.Lights[0].bIntensityUnitAuthored && E.Lights[0].Intensity == 4.75f
		&& E.WorldFx.SkyLightColor.Z == 0.25f && E.WorldFx.FilmSlope == 0.87f && E.WorldFx.FilmToe == 0.61f);
	for (const auto* Extra : { R"("lights":[null],)", R"("lights":[{"lightId":"L","lightType":"typo"}],)",
		R"("lights":[{"lightId":"L","lightType":"Point","intensityUnit":"mystery"}],)",
		R"("benchmarkCameras":[false],)", R"("benchmarkCameras":[{"cameraId":"C","nearZ":"bad"}],)",
		R"("worldFx":{"skyLight":{"color":[0,0]}},)" })
		MAHO_TEST_CHECK(Context, !P.Load(Extra) && !P.Error.empty() && P.Inputs.Reads.empty());
	E.BenchmarkCameras[1].CameraId = "B";
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(S, Original, P.Error));
	E.BenchmarkCameras[1].CameraId = "A";
	E.Lights[0].LightType = 99;
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(S, Original, P.Error));
	E.Lights[0].LightType = 1;
	E.BenchmarkCameras[0].NearZ = C.FarZ;
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(S, Original, P.Error));
}

void SceneReferences(FCaseContext& Context)
{
	FSelection P;
	MAHO_TEST_REQUIRE_MSG(Context, P.Start(Context), P.Error);
	auto S = P.Scene;
	std::vector<const FVirtualResourceDirectory*> D;
	for (const auto& R : S.Resources)
		for (const auto& V : P.Products.Resources)
			if (V.Directory.Identity == R.Identity) D.push_back(&V.Directory);
	std::vector<FRenderSceneDirectory> Tables;
	const auto Validate = [&]{ return ValidateRenderSceneResources(S, D, Tables, P.Error); };
	MAHO_TEST_REQUIRE(Context, Validate() && Tables.size() == 2);
	std::swap(D[0], D[1]);
	MAHO_TEST_CHECK(Context, !Validate() && Tables.size() == 2);
	std::swap(D[0], D[1]);
	S.Resources[0].DirectoryHash.Words[2] ^= 1;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Meshes[0].Sections[0].PrimitiveIndex++;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Materials[0].AlphaCutoff = 0.5f;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Materials[0].TangentSlot = 2;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Meshes[0].Desc.VertexSlotBindings[0].InterpolationType = "Discrete";
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.TextureBindings[0].Resource = S.Meshes[0].Resource;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.TextureBindings.pop_back();
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Instances[0].Bindings.clear();
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Instances[0].Bindings[0].SlotGuid.Low ^= 1;
	MAHO_TEST_CHECK(Context, !Validate());
	S = P.Scene;
	S.Instances[1] = S.Instances[0];
	MAHO_TEST_CHECK(Context, !Validate());
}

void SceneWire(FCaseContext& Context)
{
	FSelection P;
	MAHO_TEST_REQUIRE_MSG(Context, P.Start(Context), P.Error);
	FBytes Bytes;
	MAHO_TEST_REQUIRE(Context, EncodeRenderSceneIndex(P.Scene, Bytes, P.Error));
	FRenderSceneIndex S;
	S.WorldName = "keep";
	const auto Refused = [&](std::span<const std::byte> B)
	{
		return !DecodeRenderSceneIndex(B, S, P.Error) && !P.Error.empty() && S.WorldName == "keep";
	};
	for (std::size_t I = 0; I < Bytes.size(); ++I)
		MAHO_TEST_REQUIRE(Context, Refused(std::span(Bytes).first(I)));
	for (std::size_t Offset : { 0u, 4u, 11u, 12u })
	{
		auto Bad = Bytes;
		Bad[Offset] = std::byte{0xff};
		MAHO_TEST_CHECK(Context, Refused(Bad));
	}
	Bytes.push_back(std::byte{0});
	MAHO_TEST_CHECK(Context, Refused(Bytes));
	// Stable instance IDs need not be entity IDs. Legacy entity-only B
	// supplies the same logical ID and GUID as the earlier explicit B.
	MAHO_TEST_CHECK(Context, P.Scene.Instances[0].EntityId.empty());
	std::string Manifest(Fixture::Manifest);
	const auto Replace = [&](std::string_view Before, std::string_view After)
	{
		const auto Offset = Manifest.find(Before);
		if (Offset == Manifest.npos) return false;
		Manifest.replace(Offset, Before.size(), After);
		return true;
	};
	MAHO_TEST_REQUIRE(Context, Replace(R"("instanceId":"A")", R"("instanceId":"A","entityId":"B")")
		&& Replace(R"("instanceId":"B")", R"("entityId":"B")") && Fixture::SaveManifest(P.Root, Manifest));
	MAHO_TEST_REQUIRE(Context, GetProjectImporter()->LoadRenderAssetInputs(P.Root, { false, { "A", "B" } }, P.Inputs, &P.Error)
		&& BuildRenderSceneIndex(P.Inputs, P.Products, S, P.Error) && EncodeRenderSceneIndex(S, Bytes, P.Error)
		&& DecodeRenderSceneIndex(Bytes, S, P.Error) && S.Instances.size() == 2);
	for (std::size_t I = 0; I < S.Instances.size(); ++I)
	{
		MAHO_TEST_CHECK(Context, S.Instances[I].EntityId == "B"
			&& S.Instances[I].Desc.InstanceId == P.Scene.Instances[I].Desc.InstanceId
			&& S.Instances[I].InstanceGuid == P.Scene.Instances[I].InstanceGuid);
	}
	P.Scene.Materials[0].Metallic = std::numeric_limits<float>::infinity();
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(P.Scene, Bytes, P.Error));
	P.Scene.Materials[0].Metallic = 0;
	P.Scene.Instances[0].Desc.Region = std::string("A\0B", 3);
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(P.Scene, Bytes, P.Error));
	P.Scene.Instances[0].Desc.Region = std::string("\xed\xa0\x80");
	MAHO_TEST_CHECK(Context, !EncodeRenderSceneIndex(P.Scene, Bytes, P.Error));
}
} // namespace

MAHO_TEST_CASE("Importer.RenderSceneIndex", SceneRoundTrip)
MAHO_TEST_CASE("Importer.RenderSceneIndexFields", SceneFields)
MAHO_TEST_CASE("Importer.RenderSceneIndexReferences", SceneReferences)
MAHO_TEST_CASE("Importer.RenderSceneIndexWire", SceneWire)
