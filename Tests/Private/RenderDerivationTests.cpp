#include "TestFramework.h"
#include "RenderAssetInputFixture.h"

#include <ProjectImporter/RenderDerivation.h>
#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fs = std::filesystem;
namespace Fixture = Maho::RenderInputFixture;

void RenderDerivationUsage(FCaseContext& Context)
{
	using Semantic = TextureBuilder::ESemanticType;
	FRenderAssetTexture Texture;
	Texture.Desc.TextureId = "T";
	FProjectMaterialDesc Material;
	Material.AlbedoTextureId = Material.EmissiveTextureId = Texture.Desc.TextureId;
	Material.BlendModeType = 1;
	Material.BaseColor.W = 0.7f;
	Material.AlphaCutoff = (15.f / 255.f) * Material.BaseColor.W;
	Semantic Type{};
	float Threshold{};
	const auto Resolve = [&](std::string_view Field)
	{
		return DerivedRenderDetail::TextureUsage(Material, Field, Texture, Type, Threshold);
	};
	MAHO_TEST_REQUIRE(Context, Resolve("albedoTextureId"));
	MAHO_TEST_CHECK(Context, Type == Semantic::ColorSrgb && Threshold == 15.f / 255.f);
	MAHO_TEST_CHECK(Context, Resolve("emissiveTextureId") && Threshold == 15.f / 255.f);
	for (const float Multiplier : { 0.f, 0.1f, 0.5f, 0.7f, 0.97f, 1.f })
	{
		Material.BaseColor.W = Multiplier;
		for (int I = 0; I < 256; ++I)
		{
			Material.AlphaCutoff = (static_cast<float>(I) / 255.f) * Multiplier;
			MAHO_TEST_REQUIRE(Context, Resolve("albedoTextureId"));
			for (int J = 0; J < 256; ++J)
			{
				const float A = static_cast<float>(J) / 255.f;
				MAHO_TEST_REQUIRE(Context, (A * Multiplier >= Material.AlphaCutoff) == (A >= Threshold));
			}
		}
	}
	Material.BaseColor.W = 0.25f;
	Material.AlphaCutoff = 0.5f;
	MAHO_TEST_CHECK(Context, Resolve("albedoTextureId") && Threshold == 0);
	Material.BaseColor.W = -1;
	MAHO_TEST_CHECK(Context, !Resolve("albedoTextureId"));
	Material.BaseColor.W = 1;
	Material.AlphaCutoff = 2;
	MAHO_TEST_CHECK(Context, !Resolve("albedoTextureId"));
	Material.AlphaCutoff = 0.5f;
	Texture.bSrgbAuthored = true;
	MAHO_TEST_CHECK(Context, Resolve("albedoTextureId") && Type == Semantic::ColorLinear && Threshold == 0.5f);
	Texture.Desc.bSrgb = true;
	MAHO_TEST_CHECK(Context, Resolve("normalTextureId") && Type == Semantic::Normal && Threshold == 0);
	for (const auto* Field : { "ormTextureId", "metallicTextureId", "roughnessTextureId", "ambientOcclusionTextureId" })
		MAHO_TEST_CHECK(Context, Resolve(Field) && Type == Semantic::Data && Threshold == 0);
	MAHO_TEST_CHECK(Context, !Resolve("unsupported"));
}

void RenderDerivationBatch(FCaseContext& Context)
{
	FScopedTempDirectory Scratch;
	MAHO_TEST_REQUIRE(Context, !Scratch.Get().empty());
	FRenderAssetInputs Inputs;
	FRenderAssetMesh Mesh;
	auto& G = Mesh.Sections.emplace_back().Geometry;
	G.Positions = { { 0, 0, 0 }, { 1, 0, 0 }, { 0, 1, 0 } };
	G.Indices = { 0, 1, 2 };
	FRenderAssetTexture Texture;
	Texture.Image.Width = 129;
	Texture.Image.Height = 3;
	Texture.Image.Rgba8.resize(129 * 3 * 4, std::byte{128});
	for (const auto* Alias : { "First", "Second" })
	{
		Mesh.Desc.MeshId = Alias;
		Inputs.Meshes.push_back(Mesh);
		Texture.Desc.TextureId = Alias;
		Inputs.Textures.push_back(Texture);
		auto& M = Inputs.Materials.emplace_back();
		M.MaterialId = M.AlbedoTextureId = Alias;
		M.BlendModeType = 1;
		M.AlphaCutoff = 0.5f;
	}
	FRenderAssetProducts Products;
	std::string Error;
	FRenderDerivationInspection Observer;
	std::size_t Meshes{}, Images{}, Hierarchies{}, Pages{};
	Observer.Geometry = [&](auto, const auto&, const auto&) { ++Meshes; return true; };
	Observer.Hierarchy = [&](const FDerivedGeometryBinding& Binding, const auto& H)
	{
		++Hierarchies;
		return Binding.LeafResourceIndex == 0 && H.Groups.empty() && H.Roots.size() == 1
			&& H.Clusters.size() == 1 && H.Clusters.front().Triangles.size() == 1;
	};
	Observer.Pages = [&](const FDerivedGeometryBinding& Binding, const auto& H, const auto& D)
	{
		++Pages;
		return Binding.LeafResourceIndex == 0 && Binding.PageResourceIndex == Binding.HierarchyResourceIndex + 1
			&& D.Pages.size() == 1 && D.RootPageCount == 1 && D.RootClusterCount == H.Roots.size()
			&& D.Groups.empty() && D.Clusters.size() == 1 && D.Pages.front().Clusters == H.Roots;
	};
	Observer.Mip = [&](auto, const auto& Dir, const auto&, auto Level, auto Bytes)
	{
		if (Level == 0)
		{
			++Images;
			return Dir.StorageType == TextureBuilder::EStorageType::Virtual && Dir.FirstResidentMip == 1
				&& Dir.Mips[0].TilesX == 2 && std::ranges::equal(Bytes, Texture.Image.Rgba8);
		}
		return !Bytes.empty();
	};
	const auto Build = [&] { return BuildRenderAssets(Inputs, Scratch.Get(), Products, Error, Observer); };
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_REQUIRE(Context, Meshes == 1 && Images == 1 && Hierarchies == 1 && Pages == 1
		&& Products.Resources.size() == 4);
	MAHO_TEST_CHECK(Context, Products.Resources[0].AssetIds.size() == 2 && Products.Resources[1].AssetIds.size() == 2);
	MAHO_TEST_REQUIRE(Context, Products.GeometryBindings.size() == 1);
	MAHO_TEST_REQUIRE(Context, Products.GeometryBindings.front().LeafResourceIndex == 0
		&& Products.GeometryBindings.front().HierarchyResourceIndex == 2
		&& Products.GeometryBindings.front().PageResourceIndex == 3);
	MAHO_TEST_CHECK(Context, Products.Resources[2].AssetIds == Products.Resources[0].AssetIds);
	MAHO_TEST_CHECK(Context, Products.Resources[3].AssetIds == Products.Resources[0].AssetIds);
	const auto Id = Products.Resources[2].Directory.Identity;
	FVirtualResourceId Expected;
	MAHO_TEST_CHECK(Context, GeometryBuilder::Hierarchy::Identity(Products.Resources[0].Directory.Identity, Expected)
		&& Id == Expected);
	const auto PageId = Products.Resources[3].Directory.Identity;
	MAHO_TEST_CHECK(Context, GeometryBuilder::Pages::Identity(Id, Expected) && PageId == Expected);
	// Deploy the geometry binding by itself. Neither build input is available
	// next to the runtime asset, and no source geometry is passed to its reader.
	{
		const auto& Payload = Products.Resources[Products.GeometryBindings.front().PageResourceIndex];
		const auto Path = Scratch.Get() / "deployed" / "mesh.mvrs";
		std::error_code Ec;
		MAHO_TEST_REQUIRE(Context, Fs::create_directory(Path.parent_path(), Ec));
		MAHO_TEST_REQUIRE(Context, Fs::copy_file(Scratch.Get() / Payload.RelativePath, Path, Ec));
		FVirtualResourceReader Reader;
		GeometryBuilder::Pages::FDirectory D;
		std::vector<std::byte> Bytes;
		std::vector<GeometryBuilder::FCluster> Clusters;
		MAHO_TEST_REQUIRE(Context, Reader.OpenPhysical(Path, PageId)
			&& GeometryBuilder::Pages::DecodeDirectory(*Reader.GetDirectory(), D));
		MAHO_TEST_REQUIRE(Context, D.DagId == Id && D.Layout.Pages.empty() && D.Pages.size() == 1
			&& Reader.ReadPage(1, Bytes) && GeometryBuilder::Pages::DecodePage(D, 0, Bytes, Clusters));
		MAHO_TEST_REQUIRE(Context, Clusters.size() == 1 && Clusters[0].Triangles.size() == 1);
		const auto& Face = Clusters[0].Triangles[0];
		for (std::size_t I = 0; I < Face.Indices.size(); ++I)
			MAHO_TEST_CHECK(Context, Clusters[0].Vertices[Face.Indices[I]].SourceVertex == G.Indices[I]);
	}
	MAHO_TEST_REQUIRE(Context, Products.TextureBindings.size() == 2);
	MAHO_TEST_CHECK(Context, Products.TextureBindings[0].ResourceIndex == Products.TextureBindings[1].ResourceIndex);
	Inputs.Materials[1].AlphaCutoff = 0.75f;
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_REQUIRE(Context, Products.Resources.size() == 5 && Products.TextureBindings.size() == 2);
	MAHO_TEST_REQUIRE(Context, Products.GeometryBindings.size() == 1
		&& Products.GeometryBindings.front().HierarchyResourceIndex == 3
		&& Products.GeometryBindings.front().PageResourceIndex == 4);
	MAHO_TEST_CHECK(Context, Products.Resources[3].bCacheHit && Products.Resources[3].Directory.Identity == Id);
	MAHO_TEST_CHECK(Context, Products.Resources[4].bCacheHit && Products.Resources[4].Directory.Identity == PageId);
	MAHO_TEST_CHECK(Context, Products.Resources[0].bCacheHit && Products.Resources[1].bCacheHit
		&& Products.Resources[2].bPublished && Products.TextureBindings[0].ResourceIndex != Products.TextureBindings[1].ResourceIndex);
	// Veto the second texture after other products have already passed readback.
	Observer.Mip = [](auto Index, const auto&, const auto&, auto, auto) { return Index != 2; };
	MAHO_TEST_CHECK(Context, !Build() && !Error.empty() && Products.Resources.empty() && Products.TextureBindings.empty());
	Observer = {};
	Observer.Hierarchy = [](const auto&, const auto&) { return false; };
	MAHO_TEST_CHECK(Context, !Build() && !Error.empty() && Products.Resources.empty()
		&& Products.TextureBindings.empty() && Products.GeometryBindings.empty());
	Observer = {};
	Observer.Pages = [](const auto&, const auto&, const auto&) { return false; };
	MAHO_TEST_CHECK(Context, !Build() && !Error.empty() && Products.Resources.empty()
		&& Products.TextureBindings.empty() && Products.GeometryBindings.empty());
	Observer = {};
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_CHECK(Context, Products.Resources.size() == 5
		&& std::ranges::all_of(Products.Resources, [](const auto& R) { return R.bCacheHit; }));
	// A changed geometry stream invalidates its leaves, hierarchy and deployment pages.
	Inputs.Meshes[1].Sections[0].Geometry.Positions[2].Y = 2;
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_REQUIRE(Context, Products.Resources.size() == 8 && Products.GeometryBindings.size() == 2);
	MAHO_TEST_CHECK(Context, Products.Resources[0].bCacheHit && Products.Resources[1].bPublished
		&& Products.Resources[2].bCacheHit && Products.Resources[3].bCacheHit
		&& Products.Resources[4].bCacheHit && Products.Resources[5].bCacheHit
		&& Products.Resources[6].bPublished && Products.Resources[7].bPublished);
	MAHO_TEST_CHECK(Context, Products.GeometryBindings[1].LeafResourceIndex == 1
		&& Products.GeometryBindings[1].HierarchyResourceIndex == 6 && Products.GeometryBindings[1].PageResourceIndex == 7
		&& Products.Resources[4].Directory.Identity == Id && Products.Resources[6].Directory.Identity != Id
		&& Products.Resources[5].Directory.Identity == PageId && Products.Resources[7].Directory.Identity != PageId);
	for (auto Index : { 7, 6 })
	{
		const auto Path = Scratch.Get() / Products.Resources[Index].RelativePath;
		const auto Original = ReadFileBytes(Path);
		MAHO_TEST_REQUIRE(Context, !Original.empty());
		auto Damaged = Original;
		Damaged.back() ^= std::byte{ 1 };
		MAHO_TEST_REQUIRE(Context, Fixture::Save(Path, Damaged));
		MAHO_TEST_CHECK(Context, !Build() && !Error.empty() && Products.Resources.empty()
			&& Products.GeometryBindings.empty() && Products.TextureBindings.empty() && ReadFileBytes(Path) == Damaged);
		MAHO_TEST_REQUIRE(Context, Fixture::Save(Path, Original));
		MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
		MAHO_TEST_REQUIRE(Context, Products.Resources.size() == 8);
	}
}

void RenderDerivationCli(FCaseContext& Context)
{
	FScopedTempDirectory Scratch;
	const auto& Root = Scratch.Get();
	MAHO_TEST_REQUIRE(Context, !Root.empty());
	const auto Cpu = Root / "offline";
	const auto Package = Root / L"场景 package";
	const auto Cache = Root / L"派生 cache";
	const auto Bin = GetExecutableDirectory();
	std::error_code Ec;
	MAHO_TEST_REQUIRE(Context, !Bin.empty() && Fs::create_directory(Cpu, Ec));
	for (const auto* File : { "MahoGamePlayer.exe", "MahoRuntime.dll", "MahoCore.dll", "Paths.dll",
		"Config.dll", "Log.dll", "Name.dll", "Asset.dll", "StandardAssets.dll", "ProjectImporter.dll" })
		MAHO_TEST_REQUIRE_MSG(Context, Fs::copy_file(Bin / File, Cpu / File, Ec), File);
	MAHO_TEST_REQUIRE(Context, Fixture::Write(Package));

	const std::string Build = "--build-render-assets";
	const std::string Source = "--content-dir=" + WideToUtf8(Package.wstring());
	const std::string Storage = "--derived-cache=" + WideToUtf8(Cache.wstring());
	const std::string Select = "--instance-ids=B,A";
	const auto Execute = [&](const std::vector<std::string>& Args, std::string_view Tag, bool Expected)
	{
		const auto Child = RunChildProcess(Cpu / "MahoGamePlayer.exe", Args, Root, Tag, 30000);
		MAHO_TEST_CHECK_MSG(Context, Child.bStarted && !Child.bTimedOut && Child.Succeeded() == Expected, Child.Combined());
		MAHO_TEST_CHECK(Context, Child.StdOut.starts_with("{") && Child.StdOut.ends_with("\n")
			&& std::count(Child.StdOut.begin(), Child.StdOut.end(), '\n') == 1);
		bool Ok{};
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonBool(Child.StdOut, "ok", Ok) && Ok == Expected, Child.Combined());
		return Child.StdOut;
	};
	const auto Run = [&](std::string_view Tag, bool Expected = true)
	{
		return Execute({ Build, Source, Storage, Select }, Tag, Expected);
	};
	Execute({ Build, Source, Select }, "no-cache", false);
	Execute({ Build, Source, Storage, Select, "--inspect-render-inputs" }, "two-commands", false);
	Execute({ Build, Source, Select, "--derived-cache=" + WideToUtf8((Package / "cache").wstring()) }, "nested", false);
	MAHO_TEST_CHECK(Context, !Fs::exists(Package / "cache") && !Fs::exists(Cache));
	const auto Cold = Run("cold");
	for (const auto* Token : { R"("cacheHits":0,"rebuilt":4,"published":4)",
		R"("geometryProducts":[{"resourceIndex":0,"sections":2,"vertices":6,"positions":3,"triangles":2)",
		R"("hierarchyProducts":[{"resourceIndex":2,"leafResourceIndex":0,"clusters":1,"groups":0,"roots":[0],"rootTriangles":2)",
		R"("cutReplayed":true,"reductions":[],"levels":[{"level":0,"clusters":1,"triangles":2)",
		R"("pageProducts":[{"resourceIndex":3,"leafResourceIndex":0,"hierarchyResourceIndex":2,"clusters":1,"groups":0)",
		R"("rootClusters":1,"rootPages":1,"streamPages":0,"parts":1,"traversalNodes":1)",
		R"("installReference":[{"prefixPages":1,"expandedGroups":0,"activeClusters":1,"activeTriangles":2}])",
		R"("requestPageCounts":[])",
		R"("pages":[{"index":0,"pinned":true,"gpuBytes":)",
		R"("clusterCount":1,"clusters":[0],"dependencies":[],"parts":[{"group":null,"firstCluster":0,"clusterCount":1)",
		R"("textureProducts":[{"resourceIndex":1,"storageType":"Resident","semanticType":"ColorSrgb")",
		R"("addressU":"Repeat","addressV":"Repeat","sampleFilterType":"Bilinear")",
		R"("alphaThreshold":0.75,"firstResidentMip":0)", R"("coveredTexels":1,"sampleUV":[0.5,0.5])",
		R"("roleType":"albedoTextureId","textureId":"Tint","resourceIndex":1)",
		R"("roleType":"emissiveTextureId","textureId":"Tint","resourceIndex":1)" })
		MAHO_TEST_CHECK_MSG(Context, Cold.find(Token) != Cold.npos, Token);
	std::string Relative;
	MAHO_TEST_REQUIRE(Context, TryReadJsonString(Cold, "resource", Relative) && !Relative.empty());
	const auto Hot = Execute({ Build, Source, Storage, "--instance-ids=A" }, "hot", true);
	MAHO_TEST_CHECK(Context, Hot.find(R"("cacheHits":4,"rebuilt":0,"published":0)") != Hot.npos);
	const auto Change = [&](std::string_view Before, std::string_view After)
	{
		auto Text = std::string(Fixture::Manifest);
		const auto At = Text.find(Before);
		return At != Text.npos && Fixture::SaveManifest(Package, Text.replace(At, Before.size(), After));
	};
	MAHO_TEST_REQUIRE(Context, Change(R"("srgb":true,)", ""));
	const auto Implicit = Run("implicit");
	MAHO_TEST_CHECK(Context, Implicit.find(R"("srgbAuthored":false)") != Implicit.npos
		&& Implicit.find(R"("cacheHits":4,)") != Implicit.npos);
	MAHO_TEST_REQUIRE(Context, Change(R"("srgb":true)", R"("srgb":false)"));
	const auto Linear = Run("linear");
	MAHO_TEST_CHECK(Context, Linear.find(R"("semanticType":"ColorLinear")") != Linear.npos
		&& Linear.find(R"("cacheHits":3,"rebuilt":1,)") != Linear.npos);
	MAHO_TEST_REQUIRE(Context, Change(R"("srgb":true)", R"("srgb":"true")"));
	Run("malformed", false);
	MAHO_TEST_REQUIRE(Context, Change(R"("emissiveTextureId":"Tint")",
		R"("emissiveTextureId":"Tint","normalTextureId":"Tint","ormTextureId":"Tint","roughnessTextureId":"Tint")"));
	const auto Roles = Run("roles");
	for (const auto* Token : { R"("cacheHits":4,"rebuilt":2,"published":2)",
		R"("semanticType":"Normal")", R"("semanticType":"Data")",
		R"("roleType":"normalTextureId","textureId":"Tint","resourceIndex":2)",
		R"("roleType":"ormTextureId","textureId":"Tint","resourceIndex":3)",
		R"("roleType":"roughnessTextureId","textureId":"Tint","resourceIndex":3)" })
		MAHO_TEST_CHECK_MSG(Context, Roles.find(Token) != Roles.npos, Token);
	MAHO_TEST_REQUIRE(Context, Change(R"("alphaCutoff":0.75)", R"("alphaCutoff":0.5)"));
	const auto Cutoff = Run("cutoff");
	MAHO_TEST_CHECK(Context, Cutoff.find(R"("cacheHits":3,"rebuilt":1,)") != Cutoff.npos);
	auto Damaged = ReadFileBytes(Cache / Relative);
	MAHO_TEST_REQUIRE(Context, !Damaged.empty());
	Damaged.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Fixture::Save(Cache / Relative, Damaged));
	const auto Failed = Run("damaged", false);
	MAHO_TEST_CHECK(Context, Failed.find(R"("resources")") == Failed.npos && Damaged == ReadFileBytes(Cache / Relative));
	MAHO_TEST_CHECK(Context, !Fs::exists(Cpu / "Saved" / "Logs" / "Maho.log"));
}
} // namespace

MAHO_TEST_CASE("Importer.RenderDerivationUsage", RenderDerivationUsage)
MAHO_TEST_CASE("Importer.RenderDerivationBatch", RenderDerivationBatch)
MAHO_TEST_CASE("GamePlayer.RenderDerivation", RenderDerivationCli)
