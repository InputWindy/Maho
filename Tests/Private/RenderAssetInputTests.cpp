#include "TestFramework.h"
#include "RenderAssetInputFixture.h"

#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/DerivedRenderInputs.h>
#include <ProjectImporter/InstanceIdentity.h>
#include <GameWorld/IGameWorld.h>
#include <Runtime/EngineRuntime.h>

#include <chrono>

namespace
{
using namespace Maho;
namespace Fixture = Maho::RenderInputFixture;
namespace fs = std::filesystem;

struct FTestPackage
{
	FEngineRuntime Runtime;
	fs::path Directory;
	fs::path Native;

	bool Start(Test::FCaseContext& Context)
	{
		FEngineConfig Config;
		Config.NumWorkers = 1;
		Config.StartupModules = { "Paths", "Config", "Log", "Name", "Asset", "StandardAssets",
			"ProjectImporter" };
		if (!Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config) || !GetProjectImporter()) return false;
		std::error_code Ec;
		const auto Temp = fs::temp_directory_path(Ec);
		if (Ec) return false;
		const auto Name = "maho-render-input-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
		if (!fs::create_directory(Temp / Name, Ec) || Ec) return false;
		Directory = Temp / Name;
		Native = Directory / "native";
		return Fixture::Write(Native);
	}

	~FTestPackage()
	{
		Runtime.Shutdown();
		std::error_code Ec;
		if (!Directory.empty()) fs::remove_all(Directory, Ec);
	}
};

std::string Changed(std::string_view Original, std::string_view Find, std::string_view Replacement)
{
	const auto Offset = Original.find(Find);
	if (Offset == Original.npos) return {};
	return std::string(Original).replace(Offset, Find.size(), Replacement);
}

void RunRenderAssetInputs(Test::FCaseContext& Context)
{
	FTestPackage Package;
	MAHO_TEST_REQUIRE(Context, Package.Start(Context));
	const auto& Native = Package.Native;
	auto& Importer = *GetProjectImporter();
	FRenderAssetInputs Result;
	std::string Error;
	MAHO_TEST_REQUIRE(Context, GetGameWorld() == nullptr && GetECSService() == nullptr);
	FProjectImportConfig WorldConfig;
	WorldConfig.ProjectDir = Native;
	WorldConfig.bSimulationOnly = true;
	FProjectImportResult WorldResult;
	MAHO_TEST_CHECK(Context, !Importer.ImportWorld(WorldConfig, WorldResult, &Error)
		&& Error.find("not installed") != Error.npos && !Importer.IsWorldImported());
	Importer.ReleaseWorld();
	const FRenderAssetSelection Both{ false, { "B", "A" } };
	const auto Load = [&](const FRenderAssetSelection& Selection)
	{
		return Importer.LoadRenderAssetInputs(Native, Selection, Result, &Error);
	};
	const auto Refused = [&](const FRenderAssetSelection& Selection)
	{
		return !Load(Selection) && !Error.empty() && Result.Instances.empty() && Result.Meshes.empty()
			&& Result.Materials.empty() && Result.Textures.empty() && Result.Reads.empty() && !Result.TotalBytes;
	};
	MAHO_TEST_REQUIRE_MSG(Context, Load(Both), Error);
	MAHO_TEST_CHECK(Context, !Importer.IsWorldImported());
	MAHO_TEST_REQUIRE(Context, Result.Instances.size() == 2 && Result.Meshes.size() == 1 && Result.Textures.size() == 1
		&& Result.Materials.size() == 1 && Result.Reads.size() == 3);
	MAHO_TEST_CHECK(Context, Result.Instances[0].Desc.InstanceId == "A" && Result.Instances[0].bMirrored
		&& !Result.Instances[1].bMirrored && Result.Instances[1].Desc.Position.Y == 2);
	const auto& A = Result.Instances[0];
	MAHO_TEST_REQUIRE(Context, A.Bindings.size() == 1 && A.Bindings[0].MaterialSlotIndex == 1);
	MAHO_TEST_CHECK(Context, A.InstanceGuid == ProjectImport::DeriveInstanceGuid("Fixture", "A")
		&& A.Bindings[0].SlotGuid == ProjectImport::DeriveInstanceSlotGuid("Fixture", "A", 1));
	const auto& Material = Result.Materials.front();
	MAHO_TEST_CHECK(Context, Material.MaterialId == "Leaf" && Material.bTwoSided && Material.BlendModeType == 1
		&& Material.Metallic == 0 && Material.Roughness == 0 && Material.AlphaCutoff == 0.75f
		&& Material.TangentSlot == 255 && Material.VertexTintSlot == 255
		&& Material.AlbedoTextureId == "Tint" && Material.EmissiveTextureId == "Tint");
	const auto& Texture = Result.Textures[0];
	MAHO_TEST_REQUIRE(Context, Texture.Image.IsValid() && Texture.Image.Width == 2 && Texture.Image.Height == 2);
	MAHO_TEST_CHECK(Context, Texture.Desc.bSrgb && Texture.Image.Rgba8[3] == std::byte{17}
		&& Texture.Image.Rgba8[11] == std::byte{128} && Texture.ReadIndex == 2);
	const auto& Mesh = Result.Meshes[0];
	MAHO_TEST_REQUIRE(Context, Mesh.Sections.size() == 2 && Mesh.ReadIndex == 1);
	const auto& First = Mesh.Sections[0];
	const auto& Next = Mesh.Sections[1];
	MAHO_TEST_CHECK(Context, First.bExplicitSlot && First.MaterialSlotIndex == 1 && Next.MaterialSlotIndex == 1
		&& First.bHasIndices && !Next.bHasIndices && First.PrimitiveIndex == 0 && Next.PrimitiveIndex == 1);
	MAHO_TEST_REQUIRE(Context, First.Geometry.IsValid() && First.Geometry.Positions.size() == 3
		&& First.Geometry.Indices.size() == 3 && Next.Geometry.Tangents.size() == 3);
	MAHO_TEST_CHECK(Context, First.bMirrored && First.Geometry.Positions[1].X == 1
		&& First.Geometry.Indices[1] == 2 && First.Geometry.Indices[2] == 1);
	MAHO_TEST_CHECK(Context, !First.bHasNormals && First.Geometry.Normals[0].Z == 1 && !First.bHasTangents
		&& First.Geometry.Tangents[0].W == -1 && !Next.bHasUv0 && Next.Geometry.Tangents[0].W == 0);
	MAHO_TEST_REQUIRE(Context, First.Geometry.AuxSlots[1].Values.size() == 3 && First.Geometry.AuxSlots[2].Values.size() == 3);
	MAHO_TEST_CHECK(Context, First.Geometry.AuxSlots[1].Values[0].X == 1 && First.Geometry.AuxSlots[2].Values[2].Y == 1);
	std::uint64_t Total = 0;
	for (const auto& Read : Result.Reads)
	{
		std::vector<std::byte> Bytes;
		MAHO_TEST_REQUIRE(Context, ProjectImport::ReadBinaryFile(Native / Read.RelativePath, Bytes));
		MAHO_TEST_CHECK(Context, Bytes.size() == Read.ByteCount && ComputeSha256(Bytes) == Read.Sha256);
		Total += Read.ByteCount;
	}
	MAHO_TEST_CHECK(Context, Total == Result.TotalBytes);
	MAHO_TEST_CHECK(Context, Refused({}));
	MAHO_TEST_CHECK(Context, Refused({ false, { "unknown" } }));
	MAHO_TEST_CHECK(Context, Refused({ false, { "A", "A" } }));
	MAHO_TEST_CHECK(Context, Refused({ true, { "A" } }));
	MAHO_TEST_CHECK(Context, Refused({ true, {} }) && Error.find("Unused") != Error.npos);

	const auto BadManifest = [&](std::string_view From, std::string_view To)
	{
		const auto Text = Changed(Fixture::Manifest, From, To);
		return !Text.empty() && Fixture::SaveManifest(Native, Text) && Refused(Both);
	};
	MAHO_TEST_CHECK(Context, BadManifest(R"("slotIndex":1)", R"("slotIndex":1.5)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("slotIndex":2)", R"("slotIndex":1)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("slotIndex":2)", R"("slotIndex":5)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("tangentSlot":255)", R"("tangentSlot":9)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("tangentSlot":255)", R"("tangentSlot":0)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("vertexTintSlot":255)", R"("vertexTintSlot":2)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("outlineNormalSlot":255)", R"("outlineNormalSlot":3)"));
	MAHO_TEST_CHECK(Context, BadManifest("Masked", "Unexpected"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("alphaCutoff":0.75)", R"("alphaCutoff":1e)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("alphaCutoff":0.75)", R"("alphaCutoff":1,"alphaCutoff":0)"));
	MAHO_TEST_CHECK(Context, BadManifest("[-1,1,1]", "[0,0,0]"));
	MAHO_TEST_CHECK(Context, BadManifest("[-1,1,1]", "[1,1,1e100]"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("alphaCutoff":0.75)", R"("alphaCutoff":1e100)"));
	MAHO_TEST_CHECK(Context, BadManifest(R"("emissiveTextureId":"Tint")", R"("emissiveTextureId":"Unknown")"));
	MAHO_TEST_CHECK(Context, BadManifest(R"(["Unused","Leaf"])", R"(["Leaf"])"));
	MAHO_TEST_REQUIRE(Context, Fixture::Save(Package.Directory / "escape.glb", Fixture::BuildGlb()));
	MAHO_TEST_CHECK(Context, BadManifest("mesh.glb", "../escape.glb"));
	MAHO_TEST_REQUIRE(Context, Fixture::SaveManifest(Native, Fixture::Manifest));
	const auto BadGlb = [&](std::string_view From, std::string_view To)
	{
		const auto Text = Changed(Fixture::Glb, From, To);
		return !Text.empty() && Fixture::Save(Native / "mesh.glb", Fixture::BuildGlb(Text)) && Refused(Both);
	};
	MAHO_TEST_CHECK(Context, BadGlb(R"("material":1)", R"("material":32)"));
	MAHO_TEST_CHECK(Context, BadGlb(R"(,"material":1)", ""));
	MAHO_TEST_CHECK(Context, BadGlb(R"("COLOR_0":1)", R"("COLOR_0":3)"));
	MAHO_TEST_CHECK(Context, BadGlb(R"("indices":3)", R"("indices":999)"));
	MAHO_TEST_CHECK(Context, BadGlb(R"("count":3)", R"("count":4294967295)"));
	auto Bytes = Fixture::BuildGlb();
	Bytes[Bytes.size() - 4] = std::byte{3};
	MAHO_TEST_CHECK(Context, Fixture::Save(Native / "mesh.glb", Bytes) && Refused(Both));
	Bytes = Fixture::BuildGlb();
	Bytes[Bytes.size() - 74] = std::byte{0xc0};
	Bytes[Bytes.size() - 73] = std::byte{0x7f};
	MAHO_TEST_CHECK(Context, Fixture::Save(Native / "mesh.glb", Bytes) && Refused(Both));
	MAHO_TEST_REQUIRE(Context, Fixture::Write(Native));
	MAHO_TEST_REQUIRE(Context, Fixture::Save(Native / "tint.png", Bytes));
	MAHO_TEST_CHECK(Context, Refused(Both) && !Importer.IsWorldImported());
}

void RunDerivedRenderInputs(Test::FCaseContext& Context)
{
	FTestPackage Package;
	MAHO_TEST_REQUIRE(Context, Package.Start(Context));
	const auto CacheRoot = Package.Directory / "cache";
	FRenderAssetInputs Inputs;
	std::string Error;
	const FRenderAssetSelection Selection{ false, { "A", "B" } };
	MAHO_TEST_REQUIRE_MSG(Context,
		GetProjectImporter()->LoadRenderAssetInputs(Package.Native, Selection, Inputs, &Error), Error);
	std::vector<FDerivedRenderResource> Resources;
	const auto Build = [&] { return BuildDerivedRenderInputs(Inputs, CacheRoot, Resources, &Error); };
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_REQUIRE(Context, Resources.size() == 2 && !Resources[0].bTexture && Resources[1].bTexture);
	const auto MeshId = Resources[0].Directory.Identity;
	const auto ImageId = Resources[1].Directory.Identity;
	for (const auto& Resource : Resources)
	{
		MAHO_TEST_CHECK(Context, Resource.bPublished && !Resource.bCacheHit);
		FVirtualResourceReader Reader;
		MAHO_TEST_REQUIRE(Context, Reader.OpenPhysical(CacheRoot / Resource.RelativePath, Resource.Directory.Identity));
		std::vector<FRenderInputRange> Ranges;
		MAHO_TEST_REQUIRE(Context, ReadRenderInputRanges(*Reader.GetDirectory(), Ranges));
		MAHO_TEST_CHECK(Context, Ranges.size() == (Resource.bTexture ? 1u : 14u));
		bool bChosen = false;
		for (const auto& Range : Ranges)
		{
			using EStream = ERenderInputStreamType;
			std::vector<std::byte> Bytes;
			if (Range.StreamType == EStream::Rgba8)
			{
				MAHO_TEST_REQUIRE(Context, Reader.ReadPage(Range.PageId, Bytes));
				MAHO_TEST_CHECK(Context, Range.Width == 2 && Range.Count == 2 && Range.Stride == 8
					&& Range.SourceFlags == 1 && Bytes == Inputs.Textures.front().Image.Rgba8);
				bChosen = true;
			}
			else if (Range.SectionIndex == 1 && Range.StreamType == EStream::Aux2)
			{
				MAHO_TEST_REQUIRE(Context, Reader.ReadPage(Range.PageId, Bytes));
				MAHO_TEST_CHECK(Context, Range.MaterialSlotIndex == 1 && Range.Count == 3 && Range.Stride == 16
					&& Range.SourceComponents == 2 && Range.Attribute == "TEXCOORD_1");
				BinaryData::FByteReader Values(Bytes);
				float V{};
				MAHO_TEST_CHECK(Context, Values.Skip(2 * Range.Stride + 4) && Values.ReadF32(V) && V == 1);
				bChosen = true;
			}
			else if (Range.SectionIndex == 0 && Range.StreamType == EStream::Index)
			{
				MAHO_TEST_REQUIRE(Context, Reader.ReadPage(Range.PageId, Bytes));
				BinaryData::FByteReader Values(Bytes);
				std::uint32_t Index{};
				MAHO_TEST_CHECK(Context, Values.Skip(4) && Values.ReadU32(Index) && Index == 2);
			}
		}
		MAHO_TEST_CHECK(Context, bChosen);
		if (!Resource.bTexture)
		{
			// Construct an otherwise consistent directory with a missing normal
			// stream or a different normal count. Validate without the original GLB.
			const auto RejectBadStreams = [&](bool bRemove)
			{
				auto Altered = *Reader.GetDirectory();
				Altered.Pages.clear();
				Altered.Metadata.clear();
				BinaryData::AppendU32(Altered.Metadata, 2);
				for (auto Row : Ranges)
				{
					if (Row.SectionIndex == 0 && Row.StreamType == ERenderInputStreamType::Normal)
					{
						if (bRemove) continue;
						--Row.Total;
						--Row.Count;
					}
					auto Page = Reader.GetDirectory()->Pages[static_cast<std::size_t>(Row.PageId - 1)];
					Page.Id = Row.PageId = Altered.Pages.size() + 1;
					Page.GpuBytes = Page.LogicalBytes = std::uint64_t{ Row.Count } * Row.Stride;
					Altered.Pages.push_back(Page);
					DerivedRenderDetail::Encode(Row, Altered.Metadata);
				}
				std::vector<FRenderInputRange> Rejected;
				return !ReadRenderInputRanges(Altered, Rejected) && Rejected.empty();
			};
			MAHO_TEST_CHECK(Context, RejectBadStreams(true));
			MAHO_TEST_CHECK(Context, RejectBadStreams(false));
		}
		auto Corrupt = *Reader.GetDirectory();
		Corrupt.Metadata.pop_back();
		MAHO_TEST_CHECK(Context, !ReadRenderInputRanges(Corrupt, Ranges) && Ranges.empty());
	}
	Inputs.Materials[0].Metallic = 1;
	Inputs.Instances[0].Desc.Position.X = 42;
	auto Alias = Inputs.Textures.front();
	Alias.Desc.TextureId = "Other";
	Inputs.Textures.push_back(std::move(Alias));
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_REQUIRE(Context, Resources.size() == 2 && Resources[1].AssetIds.size() == 2);
	MAHO_TEST_CHECK(Context, Resources[0].bCacheHit && !Resources[0].bPublished && Resources[1].bCacheHit
		&& Resources[0].Directory.Identity == MeshId && Resources[1].Directory.Identity == ImageId);
	Inputs.Textures.pop_back();
	Inputs.Meshes[0].Desc.VertexSlotBindings[0].RoleType = "Changed";
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_CHECK(Context, Resources[0].bPublished && Resources[0].Directory.Identity != MeshId && Resources[1].bCacheHit);
	Inputs.Textures[0].Desc.bSrgb = false;
	MAHO_TEST_REQUIRE_MSG(Context, Build(), Error);
	MAHO_TEST_CHECK(Context, Resources[0].bCacheHit && Resources[1].bPublished && Resources[1].Directory.Identity != ImageId);
	// A different decoded result under an unchanged source key must never reuse or overwrite a winner.
	Inputs.Textures[0].Image.Rgba8[0] ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !Build() && Resources.empty() && Error.find("conflict") != Error.npos);
}

} // namespace

MAHO_TEST_CASE("Importer.RenderAssetInputs", RunRenderAssetInputs)
MAHO_TEST_CASE("Importer.DerivedRenderInputs", RunDerivedRenderInputs)
