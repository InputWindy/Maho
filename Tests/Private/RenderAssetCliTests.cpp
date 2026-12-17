#include "TestFramework.h"
#include "PlayerTestProcess.h"
#include "RenderAssetInputFixture.h"

#include <BinaryData/ContentHash.h>

namespace
{
using namespace Maho::Test;
using namespace Maho::Test::PlayerProcess;
namespace Fs = std::filesystem;

void TestRenderInputCli(FCaseContext& Context)
{
	FScopedTempDirectory Scratch;
	const auto& Root = Scratch.Get();
	MAHO_TEST_REQUIRE(Context, !Root.empty());
	const auto Cpu = Root / "CPU only";
	const auto Package = Root / L"场景 package";
	const auto Cache = Root / L"派生 cache";
	const auto Bin = GetExecutableDirectory();
	std::error_code Ec;
	MAHO_TEST_REQUIRE(Context, !Bin.empty() && Fs::create_directory(Cpu, Ec));
	// A host that tries to install world, renderer or shader modules cannot run in this folder.
	for (const auto* File : { "MahoGamePlayer.exe", "MahoRuntime.dll", "MahoCore.dll", "Paths.dll",
		"Config.dll", "Log.dll", "Name.dll", "Asset.dll", "StandardAssets.dll", "ProjectImporter.dll", "VFS.dll" })
	{
		MAHO_TEST_REQUIRE_MSG(Context, Fs::copy_file(Bin / File, Cpu / File, Ec), File);
	}
	MAHO_TEST_REQUIRE(Context, Maho::RenderInputFixture::Write(Package));
	const auto Run = [&](const std::vector<std::string>& Args, std::string_view Tag, bool Success)
	{
		const auto Child = RunChildProcess(Cpu / "MahoGamePlayer.exe", Args, Root, Tag, 30000);
		MAHO_TEST_CHECK_MSG(Context, Child.bStarted && !Child.bTimedOut && Child.Succeeded() == Success, Child.Combined());
		MAHO_TEST_CHECK_MSG(Context, Child.StdOut.starts_with("{") && Child.StdOut.ends_with("\n")
			&& std::count(Child.StdOut.begin(), Child.StdOut.end(), '\n') == 1, Child.Combined());
		bool Ok = false;
		MAHO_TEST_CHECK_MSG(Context, TryReadJsonBool(Child.StdOut, "ok", Ok) && Ok == Success, Child.Combined());
		return Child.StdOut;
	};
	const std::string Inspect = "--inspect-render-inputs";
	const std::string Content = "--content-dir=" + WideToUtf8(Package.wstring());
	const std::string Storage = "--derived-cache=" + WideToUtf8(Cache.wstring());
	const std::string Select = "--instance-ids=B,A";
	const auto Report = Run({ Inspect, Content, Select }, "input", true);
	for (const auto* Token : { R"("instanceId":"A")", R"("instanceId":"B")", R"("slot":1,"materialId":"Leaf")",
		R"("sourceTangents":false)", R"("attribute":"COLOR_0")", R"("metallic":0)", R"("blendModeType":1)",
		R"("alphaCutoff":0.75)", R"("albedoTextureId":"Tint")", R"("emissiveTextureId":"Tint")",
		R"("width":2,"height":2,"srgb":true)", R"("triangles":1)", R"("resources":[])" })
	{
		MAHO_TEST_CHECK_MSG(Context, Report.find(Token) != std::string::npos, Token);
	}
	MAHO_TEST_CHECK(Context, Report.find("broken.glb") == std::string::npos && !Fs::exists(Cache));
	std::int64_t SourceBytes = 0;
	std::int64_t ExpectedBytes = 0;
	for (const auto* File : { "world_scene_manifest.json", "mesh.glb", "tint.png" })
	{
		const auto Bytes = ReadFileBytes(Package / File);
		ExpectedBytes += static_cast<std::int64_t>(Bytes.size());
		MAHO_TEST_CHECK(Context, Report.find(Maho::ComputeSha256(Bytes).ToHexString()) != std::string::npos);
	}
	MAHO_TEST_CHECK(Context, TryReadJsonNumber(Report, "sourceBytes", SourceBytes) && SourceBytes == ExpectedBytes);

	const auto Collision = Run({ Inspect, Content, Select, "--all-instances" }, "collision", false);
	MAHO_TEST_CHECK(Context, Collision.find("CliInvalidSelection") != std::string::npos);
	Run({ Inspect, Content, "--instance-ids=" }, "empty", false);
	Run({ Inspect, Content, "--instance-ids=A," }, "trailing", false);
	Run({ Inspect, Content, "--instance-ids=A,A" }, "repeated-id", false);
	Run({ Inspect, Content, "--instance-ids=unknown" }, "unknown-id", false);
	Run({ Inspect, Content, "--all-instances" }, "damaged-mesh", false);
	Run({ Inspect, Content, Select, "--frames=1" }, "playback-option", false);
	Run({ Inspect, Content, Select, Select }, "repeated-option", false);
	Run({ Inspect, Content, Select, "--derived-cache=" + WideToUtf8((Package / "cache").wstring()) }, "nested", false);
	Run({ Inspect, Content, Select, "--derived-cache=" + WideToUtf8(Root.wstring()) }, "ancestor", false);
	MAHO_TEST_CHECK(Context, !Fs::exists(Package / "cache"));

	const auto Cold = Run({ Inspect, Content, Select, Storage }, "cold", true);
	const auto Hot = Run({ Inspect, Content, "--instance-ids=A", Storage }, "hot", true);
	MAHO_TEST_CHECK(Context, Cold.find(R"("cacheHits":0,"rebuilt":2,"published":2)") != std::string::npos);
	MAHO_TEST_CHECK(Context, Hot.find(R"("cacheHits":2,"rebuilt":0,"published":0)") != std::string::npos);
	std::string Relative, Key, Id, Digest;
	std::int64_t Producer = 0;
	std::int64_t Version = 0;
	std::int64_t StoredBytes = 0;
	MAHO_TEST_REQUIRE(Context, TryReadJsonString(Cold, "resource", Relative) && !Relative.empty());
	MAHO_TEST_REQUIRE(Context, TryReadJsonString(Cold, "buildKey", Key) && Key.size() == 64);
	MAHO_TEST_REQUIRE(Context, TryReadJsonNumber(Cold, "producerType", Producer));
	MAHO_TEST_REQUIRE(Context, TryReadJsonNumber(Cold, "producerVersion", Version));
	MAHO_TEST_REQUIRE(Context, TryReadJsonString(Cold, "pageId", Id));
	MAHO_TEST_REQUIRE(Context, TryReadJsonString(Cold, "sha256", Digest) && Digest.size() == 64);
	MAHO_TEST_REQUIRE(Context, TryReadJsonNumber(Cold, "storedBytes", StoredBytes));

	// A new process gets only the derived address. Take the source out of reach.
	Fs::rename(Package, Root / "unmounted", Ec);
	MAHO_TEST_REQUIRE(Context, !Ec);
	std::vector<std::string> Args{ "--inspect-virtual-page", "--content-dir=" + WideToUtf8(Cache.wstring()),
		"--resource=" + Relative, "--producer-type=" + std::to_string(Producer),
		"--producer-version=" + std::to_string(Version), "--build-key=" + Key, "--page-id=" + Id };
	const auto Page = Run(Args, "read-page", true);
	std::string Actual;
	std::int64_t Size = 0;
	std::int64_t Header = 0;
	MAHO_TEST_CHECK(Context, TryReadJsonString(Page, "sha256", Actual) && Actual == Digest);
	MAHO_TEST_CHECK(Context, TryReadJsonNumber(Page, "storedBytes", Size) && Size == StoredBytes);
	MAHO_TEST_REQUIRE(Context, TryReadJsonNumber(Page, "directoryBytes", Header) && Header > 0);
	MAHO_TEST_CHECK(Context, static_cast<std::uint64_t>(Header + Size) < Fs::file_size(Cache / Relative));
	for (const auto* Value : { "", "-1", "18446744073709551615", "18446744073709551616" })
	{
		Args.back() = std::string("--page-id=") + Value;
		Run(Args, "invalid-page", false);
	}
	Args.back() = "--page-id=" + Id;
	Args.push_back("--pak=x");
	Run(Args, "two-page-sources", false);
	Args.pop_back();
	Args[2] = "--resource=../x";
	Run(Args, "escaping-page-path", false);
	Args[2] = "--resource=" + Relative;
	Args[5] = "--build-key=" + std::string(64, 'f');
	Run(Args, "wrong-key", false);
	MAHO_TEST_CHECK(Context, !Fs::exists(Cpu / "Saved" / "Logs" / "Maho.log"));
}
} // namespace

MAHO_TEST_CASE("GamePlayer.RenderAssetCli", TestRenderInputCli)
