#include "TestFramework.h"
#include "RenderAssetInputFixture.h"

#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/RenderSceneIndexBuilder.h>
#include <ProjectImporter/RenderSceneDeployment.h>
#include <Runtime/EngineRuntime.h>

#include <barrier>
#include <thread>
#include "PlayerTestProcess.h"

namespace
{
using namespace Maho;
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fs = std::filesystem;
namespace Fixture = Maho::RenderInputFixture;

void RenderSceneDeployment(FCaseContext& Context)
{
	FScopedTempDirectory Scratch;
	const auto& Root = Scratch.Get();
	MAHO_TEST_REQUIRE(Context, !Root.empty() && Fixture::Write(Root / "input"));
	FEngineRuntime Runtime;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = { "VFS", "Paths", "Config", "Log", "Name", "Asset", "StandardAssets", "ProjectImporter" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config)
		&& GetVFS() && GetProjectImporter());
	FRenderAssetInputs Inputs;
	std::string Error;
	MAHO_TEST_REQUIRE_MSG(Context, GetProjectImporter()->LoadRenderAssetInputs(Root / "input", {false, {"A", "B"}},
		Inputs, &Error), Error);
	// An odd rectangle: two independent parents in mip one, complete one-tile tail from mip two.
	auto& Image = Inputs.Textures.front().Image;
	Image.Width = 513;
	Image.Height = 3;
	Image.Rgba8.resize(513 * 3 * 4, std::byte{155});
	const auto Cache = Root / "build";
	const auto Deployment = Root / "publish";
	FRenderAssetProducts Products;
	FRenderSceneIndex Index;
	MAHO_TEST_REQUIRE_MSG(Context, BuildRenderAssets(Inputs, Cache, Products, Error)
		&& BuildRenderSceneIndex(Inputs, Products, Index, Error), Error);
	MAHO_TEST_REQUIRE(Context, Index.Resources.size() == 2);
	FRenderScenePublication Publication;
	const FVirtualResourceCache Source(Cache);
	const auto Publish = [&] { return PublishRenderScene(Index, Source, Deployment, Publication, Error); };
	MAHO_TEST_REQUIRE_MSG(Context, Publish(), Error);
	MAHO_TEST_CHECK(Context, Publication.bPublishedIndex && Publication.PublishedResources == 2);
	const auto Old = Publication.Revision;
	MAHO_TEST_REQUIRE_MSG(Context, Publish(), Error);
	MAHO_TEST_CHECK(Context, !Publication.bPublishedIndex && Publication.PublishedResources == 0
		&& Publication.Revision == Old);
	auto* Vfs = GetVFS();
	const auto Handle = Vfs->MountPhysical("/Scene", WideToUtf8(Deployment.wstring()), 0, true);
	MAHO_TEST_REQUIRE(Context, Handle.IsValid());
	FLoadedRenderScene Active;
	FRenderSceneOpenTrace Trace;
	const auto Open = [&](const FContentHash256& Revision)
	{
		return OpenRenderScene(*Vfs, "/Scene", Revision, Active, Error, &Trace);
	};
	MAHO_TEST_REQUIRE_MSG(Context, Open(Old), Error);
	MAHO_TEST_REQUIRE(Context, Active.Resources.size() == 2 && Trace.Resources.size() == 2
		&& Trace.Index.Bytes == Publication.IndexBytes && Trace.Index.Offset == 0);
	const std::size_t T = std::holds_alternative<TextureBuilder::FDirectory>(Active.Resources[0].Directory) ? 0 : 1;
	const auto& Resource = Active.Resources[T];
	const auto& Texture = std::get<TextureBuilder::FDirectory>(Resource.Directory);
	MAHO_TEST_REQUIRE(Context, Texture.FirstResidentMip == 2 && Texture.Pages.size() > 7
		&& Resource.Pinned.size() == Texture.Mips.size() - 2 && Active.Resources[1 - T].Pinned.size() == 1);
	MAHO_TEST_REQUIRE(Context, Trace.Resources[T].size() == 2 + Resource.Pinned.size()
		&& Trace.Resources[1 - T].size() == 3);
	const auto& Directory = *Resource.Reader.GetDirectory();
	const auto& Ranges = Trace.Resources[T];
	MAHO_TEST_CHECK(Context, Ranges[0].Offset == 0 && Ranges[0].Bytes == 56
		&& Ranges[1].Offset == 56 && Ranges[1].Offset + Ranges[1].Bytes == Directory.Chunks.front().FileOffset);
	for (std::size_t I = 0; I < Resource.Pinned.size(); ++I)
	{
		const auto& Page = Resource.Pinned[I];
		const auto& Packed = Directory.Pages[Directory.Pages.size() - I - 1];
		MAHO_TEST_CHECK(Context, Page.Id == Packed.Id && ComputeSha256(Page.Bytes) == Packed.LogicalHash
			&& Ranges[I+2].Offset == Directory.Chunks[Packed.ChunkIndex].FileOffset + Packed.ChunkOffset
			&& Ranges[I+2].Bytes == Packed.StoredBytes);
	}
	const auto Name = VirtualResourcePath(Directory.Identity);
	const auto File = Deployment / Name;
	const auto Original = ReadFileBytes(File);
	MAHO_TEST_REQUIRE(Context, !Original.empty() && Original == ReadFileBytes(Cache / Name));
	// Deploying by linking directly back into the build cache would poison this copy.
	std::error_code Ec;
	MAHO_TEST_CHECK(Context, !Fs::equivalent(File, Cache / Name, Ec) && !Ec);
	const auto First = Directory.Chunks.front().FileOffset;
	std::vector<std::byte> Bytes;
	auto Damaged = Original;
	Damaged[First] ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Fixture::Save(File, Damaged));
	MAHO_TEST_REQUIRE_MSG(Context, Open(Old), Error);
	MAHO_TEST_CHECK(Context, !Active.Resources[T].Reader.ReadPage(1, Bytes) && Bytes.empty());
	MAHO_TEST_CHECK(Context, Active.Resources[T].Reader.ReadPage(2, Bytes) && !Bytes.empty());

	// A damaged object blocks the next entry point, even when its only fault is a stream page.
	Index.Instances.back().Desc.Position.X += 1;
	std::vector<std::byte> NextImage;
	MAHO_TEST_REQUIRE_MSG(Context, EncodeRenderSceneIndex(Index, NextImage, Error), Error);
	const auto Next = ComputeSha256(NextImage);
	MAHO_TEST_REQUIRE(Context, Next != Old && !Publish() && !Error.empty()
		&& !Fs::exists(Deployment / RenderScenePath(Next)) && ReadFileBytes(File) == Damaged);
	MAHO_TEST_CHECK(Context, !Open(Next) && Active.Revision == Old && Publication.Revision == Old);

	// A bad required page prevents replacing a previously returned complete snapshot.
	Damaged = Original;
	Damaged.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Fixture::Save(File, Damaged));
	const auto Retained = Active.Resources[T].Pinned.front().Bytes;
	MAHO_TEST_CHECK(Context, !Open(Old) && Error.find(Name) != Error.npos && Active.Revision == Old
		&& Active.Resources[T].Pinned.front().Bytes == Retained);
	MAHO_TEST_REQUIRE(Context, Fixture::Save(File, Original));
	MAHO_TEST_REQUIRE_MSG(Context, Publish(), Error);
	MAHO_TEST_CHECK(Context, Publication.bPublishedIndex && Publication.PublishedResources == 0
		&& Publication.Revision == Next);
	MAHO_TEST_REQUIRE_MSG(Context, Open(Old), Error);
	const auto PreviousX = Active.Index.Instances.back().Desc.Position.X;
	MAHO_TEST_REQUIRE_MSG(Context, Open(Next), Error);
	MAHO_TEST_CHECK(Context, Active.Index.Instances.back().Desc.Position.X == PreviousX + 1);
	// A valid but different directory under the same build identity must also fail.
	FVirtualResourceBuild Replacement;
	Replacement.Identity = Index.Resources[T].Identity;
	Replacement.Pages.push_back({ 1, 1, 4, std::span<const std::byte>(Retained).first(4), {} });
	MAHO_TEST_REQUIRE(Context, BuildVirtualResource(Replacement, Damaged) && Fixture::Save(File, Damaged));
	FVirtualResourceReader Wrong;
	MAHO_TEST_REQUIRE(Context, Wrong.OpenPhysical(File, Replacement.Identity) && Wrong.VerifyAll());
	MAHO_TEST_CHECK(Context, !Open(Old) && Error.find(Name) != Error.npos && Active.Revision == Next);
	MAHO_TEST_CHECK(Context, !Publish() && Error.find("conflict") != Error.npos && ReadFileBytes(File) == Damaged);
	MAHO_TEST_REQUIRE(Context, Fixture::Save(File, Original) && Vfs->Unmount(Handle));
	MAHO_TEST_CHECK(Context, !Open(Old) && Active.Revision == Next
		&& Active.Resources[T].Reader.ReadPage(1, Bytes) && !Bytes.empty());
}

void RenderSceneDeploymentCli(FCaseContext& Context)
{
	FScopedTempDirectory Scratch;
	const auto& Root = Scratch.Get();
	const auto Host = Root / "runtime";
	const auto Native = Root / L"原生 source";
	const auto Cache = Root / L"缓存 cache";
	const auto Deploy = Root / L"部署 data";
	const auto Bin = GetExecutableDirectory();
	std::error_code Ec;
	MAHO_TEST_REQUIRE(Context, !Root.empty() && !Bin.empty() && Fs::create_directory(Host, Ec) && Fixture::Write(Native));
	for (const auto* Name : { "MahoGamePlayer.exe", "MahoRuntime.dll", "MahoCore.dll", "VFS.dll" })
		MAHO_TEST_REQUIRE_MSG(Context, Fs::copy_file(Bin / Name, Host / Name, Ec), Name);
	const std::string Publish = "--publish-render-scene", Inspect = "--inspect-render-scene";
	const std::string Input = "--content-dir=" + WideToUtf8(Native.wstring());
	const std::string Storage = "--derived-cache=" + WideToUtf8(Cache.wstring());
	const std::string Output = "--scene-dir=" + WideToUtf8(Deploy.wstring());
	const std::string Select = "--instance-ids=B,A";
	const auto Run = [&](const std::vector<std::string>& Args, std::string Tag, bool Expected)
	{
		const auto Child = RunChildProcess((Args.front() == Publish ? Bin : Host) / "MahoGamePlayer.exe",
			Args, Root, Tag, 30000);
		bool Ok = false;
		MAHO_TEST_CHECK_MSG(Context, Child.bStarted && !Child.bTimedOut && Child.Succeeded() == Expected
			&& TryReadJsonBool(Child.StdOut, "ok", Ok) && Ok == Expected, Child.Combined());
		MAHO_TEST_CHECK(Context, std::count(Child.StdOut.begin(), Child.StdOut.end(), '\n') == 1);
		return Child.StdOut;
	};
	Run({ Publish, Input, Storage, Select }, "missing", false);
	Run({ Publish, Input, Storage, Select, "--scene-dir=" + WideToUtf8((Native / "derived").wstring()) }, "nested", false);
	Run({ Publish, Input, Storage, Select, "--scene-dir=" + WideToUtf8((Cache / "nested").wstring()) }, "mixed", false);
	MAHO_TEST_CHECK(Context, !Fs::exists(Native / "derived") && !Fs::exists(Cache / "nested"));
	std::array<FChildResult, 2> Publishers;
	std::barrier Gate(2);
	{
		std::vector<std::jthread> Threads;
		for (std::size_t I = 0; I < Publishers.size(); ++I)
			Threads.emplace_back([&, I]
			{
				Gate.arrive_and_wait();
				Publishers[I] = RunChildProcess(Bin / "MahoGamePlayer.exe", { Publish, Input, Storage, Select, Output },
					Root, "race" + std::to_string(I), 30000);
			});
	}
	int Winners = 0;
	std::string Revision;
	for (const auto& Child : Publishers)
	{
		bool Published = false;
		std::string Sha;
		MAHO_TEST_REQUIRE_MSG(Context, Child.Succeeded() && TryReadJsonString(Child.StdOut, "sceneRevision", Sha)
			&& TryReadJsonBool(Child.StdOut, "indexPublished", Published), Child.Combined());
		if (Revision.empty()) Revision = Sha;
		MAHO_TEST_CHECK(Context, Sha == Revision && Sha.size() == 64);
		if (Published) ++Winners;
	}
	MAHO_TEST_CHECK(Context, Winners == 1);
	const auto Hot = Run({ Publish, Input, Storage, "--instance-ids=A,B", Output }, "hot", true);
	MAHO_TEST_CHECK(Context, Hot.find(Revision) != Hot.npos && Hot.find(R"("indexPublished":false)") != Hot.npos
		&& Hot.find(R"("cacheHits":4)") != Hot.npos && Hot.find(R"("deployedResources":2,"deployedNew":0)") != Hot.npos);
	std::size_t Files = 0;
	for (const auto& Item : Fs::recursive_directory_iterator(Deploy))
		if (Item.is_regular_file()) ++Files;
	MAHO_TEST_REQUIRE(Context, Files == 3);
	const auto Entry = Deploy / "scenes" / (Revision + ".mrsi");
	auto Contents = ReadFileBytes(Entry);
	MAHO_TEST_REQUIRE(Context, !Contents.empty() && ComputeSha256(Contents).ToHexString() == Revision);
	const std::string Key = "--scene-revision=" + Revision;
	Run({ Inspect, Output, "--scene-revision=../" + Revision }, "traversal", false);
	Run({ Inspect, Output, Key, Key }, "duplicate", false);
	Run({ Inspect, Output, Key, Input }, "source-leak", false);
	Contents.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Fixture::Save(Entry, Contents));
	Run({ Inspect, Output, Key }, "bad-hash", false);
	Run({ Publish, Input, Storage, Select, Output }, "collision", false);
	MAHO_TEST_CHECK(Context, ReadFileBytes(Entry) == Contents);
	Contents.back() ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Fixture::Save(Entry, Contents));
	Fs::rename(Native, Root / "withdrawn", Ec);
	MAHO_TEST_REQUIRE(Context, !Ec);
	Fs::rename(Cache, Root / "unavailable", Ec);
	MAHO_TEST_REQUIRE(Context, !Ec);
	const auto Opened = Run({ Inspect, Key, Output }, "runtime", true);
	for (const auto* Token : { R"("pinnedPages":3)", R"("worldName":"Fixture")", R"("instanceId":"A")",
		R"("instanceId":"B")", R"("alphaCutoff":0.75)", R"("ranges":[{"offset":0,"bytes":56})" })
		MAHO_TEST_CHECK_MSG(Context, Opened.find(Token) != Opened.npos, Token);
	MAHO_TEST_CHECK(Context, Opened.find(".glb") == Opened.npos && Opened.find(".png") == Opened.npos);
}
} // namespace

MAHO_TEST_CASE("Importer.RenderSceneDeployment", RenderSceneDeployment)
MAHO_TEST_CASE("GamePlayer.RenderSceneDeployment", RenderSceneDeploymentCli)
