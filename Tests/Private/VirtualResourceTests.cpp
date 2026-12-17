/// @file Independent byte, range and immutable cache contracts for virtual resources.
#include "TestFramework.h"

#include <BinaryData/DerivedKey.h>
#include <Runtime/EngineRuntime.h>
#include <VirtualResource/VirtualResourceCache.h>

#include <array>
#include <barrier>
#include <memory>
#include <thread>

namespace
{
using namespace Maho;
using FBytes = std::vector<std::byte>;

struct FFixture
{
	FBytes Root{std::byte{1}, std::byte{2}, std::byte{3}};
	FBytes Runs = FBytes(4096, std::byte{42});
	FBytes Tail{std::byte{8}, std::byte{9}};
	FBytes Metadata{std::byte{0}, std::byte{4}};
	FVirtualResourceBuild Build;
	FBytes Image;

	bool Initialize()
	{
		Build.Identity.ProducerType = 12;
		Build.Identity.ProducerVersion = 2;
		Build.Metadata = Metadata;
		Build.Pages = {{97, 21, 64, Tail, {88, 0}}, {88, 14, 8192, Runs, {0}}, {0, 14, 16, Root, {}}};
		FBytes Source = Root;
		Source.insert(Source.end(), Runs.begin(), Runs.end());
		Source.insert(Source.end(), Tail.begin(), Tail.end());
		return BinaryData::BuildDerivedKey({"VirtualResource.Tests", 2, "Pack.v1", "CPU",
			ComputeSha256(Source), ComputeSha256(Metadata), {}}, Build.Identity.BuildKey)
			&& BuildVirtualResource(Build, Image);
	}
};

/// A single-threaded adversarial backend. Whole-file reads fail and every requested range is visible.
class FTrackedBackend final : public IVFSBackend
{
public:
	FBytes Image;
	mutable std::vector<std::pair<std::uint64_t, std::size_t>> Ranges;
	mutable std::size_t WholeReads = 0;
	bool bShort = false;
	bool bError = false;
	bool bSizeError = false;
	std::uint64_t ZeroBegin = 0;
	std::uint64_t ZeroLength = 0;

	EVFSMountType GetBackendType() const noexcept override { return EVFSMountType::Custom; }
	bool IsReadOnly() const noexcept override { return true; }
	bool Exists(std::string_view Path) const override { return Path == "resource"; }
	bool ReadFile(std::string_view, FBytes&) const override { ++WholeReads; return false; }
	bool ReadFileRange(std::string_view Path, std::uint64_t Offset, std::size_t Count, FBytes& Out) const override
	{
		Ranges.emplace_back(Offset, Count);
		if (ZeroLength && Offset >= ZeroBegin)
		{
			if (Offset - ZeroBegin < ZeroLength)
			{
				if (Count > ZeroLength - (Offset - ZeroBegin))
				{
					return false;
				}
				Out.assign(Count, std::byte{0});
				return true;
			}
			Offset -= ZeroLength;
		}
		if (!Exists(Path) || Offset > Image.size() || Count > Image.size() - Offset)
		{
			return false;
		}
		const auto View = std::span<const std::byte>(Image).subspan(static_cast<std::size_t>(Offset), Count);
		Out.assign(View.begin(), View.end());
		if (bShort && !Out.empty())
		{
			Out.pop_back();
		}
		return !bError;
	}
	bool WriteFile(std::string_view, std::span<const std::byte>) override { return false; }
	bool DeleteFile(std::string_view) override { return false; }
	bool GetFileSize(std::string_view Path, std::uint64_t& Out) const override
	{
		Out = Image.size() + ZeroLength;
		return !bSizeError && Exists(Path);
	}
	void EnumerateFiles(std::string_view, bool, std::vector<std::string>&) const override {}
};

struct FScratch
{
	std::filesystem::path Path;
	bool Create()
	{
		std::error_code Error;
		const auto Root = std::filesystem::temp_directory_path(Error);
		if (Error)
		{
			return false;
		}
		const auto Dir = Root / ("MahoVirtual-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		if (!std::filesystem::create_directory(Dir, Error))
		{
			return false;
		}
		Path = Dir;
		return true;
	}
	~FScratch()
	{
		std::error_code Ignored;
		if (!Path.empty())
		{
			std::filesystem::remove_all(Path, Ignored);
		}
	}
};

std::string Utf8(const std::filesystem::path& Path)
{
	const auto Text = Path.u8string();
	return {reinterpret_cast<const char*>(Text.data()), Text.size()};
}

/// A sparse source with 4096 independently hashed 1 MiB zero pages, then two bytes above 4 GiB.
/// Reuse the zero digest, without allocating or validating four gigabytes to test one range.
void CheckLargeOffset(Test::FCaseContext& Context, const FFixture& Fixture)
{
	constexpr std::uint32_t LargePages = 4096;
	constexpr std::uint64_t Unit = 1u << 20;
	constexpr std::uint64_t DirectoryBytes = 64 + (LargePages + 1) * (64 + 112); // External format MVRS v1
	constexpr std::uint64_t Start = 56 + DirectoryBytes; // External format MVRS v1
	const auto ZeroHash = ComputeSha256(FBytes(Unit));
	FVirtualResourceDirectory Dir;
	Dir.Identity = Fixture.Build.Identity;
	for (std::uint32_t Index = 0; Index <= LargePages; ++Index)
	{
		const bool bLast = Index == LargePages;
		const auto Size = bLast ? Fixture.Tail.size() : Unit;
		const auto Hash = bLast ? ComputeSha256(Fixture.Tail) : ZeroHash;
		Dir.Chunks.push_back({Index, Start + Index * Unit, Size, Index, 1, Hash});
		Dir.Pages.push_back({Index, 0, Size, Size, Size, EAssetPackCompressionType::None, Hash, Hash, {}, Index});
	}
	FBytes IndexBytes;
	VirtualResourceDetail::WriteDirectory(Dir, 0, {}, IndexBytes);
	MAHO_TEST_REQUIRE(Context, IndexBytes.size() == DirectoryBytes);
	auto Backend = std::make_shared<FTrackedBackend>();
	Backend->ZeroBegin = Start;
	Backend->ZeroLength = LargePages * Unit;
	const auto FileBytes = Start + Backend->ZeroLength + Fixture.Tail.size();
	auto& Image = Backend->Image;
	BinaryData::AppendU32(Image, VirtualResourceDetail::KMagic);
	BinaryData::AppendU32(Image, VirtualResourceDetail::KVersion);
	BinaryData::AppendU64(Image, FileBytes);
	BinaryData::AppendU64(Image, DirectoryBytes);
	VirtualResourceDetail::AppendHash(Image, ComputeSha256(IndexBytes));
	Image.insert(Image.end(), IndexBytes.begin(), IndexBytes.end());
	Image.insert(Image.end(), Fixture.Tail.begin(), Fixture.Tail.end());
	FVirtualResourceReader Reader;
	MAHO_TEST_REQUIRE(Context, Reader.Open({Backend, "resource", FileBytes}, Dir.Identity));
	FBytes Logical;
	MAHO_TEST_CHECK(Context, Reader.ReadPage(LargePages, Logical) && Logical == Fixture.Tail);
	MAHO_TEST_REQUIRE(Context, Backend->Ranges.size() == 3);
	MAHO_TEST_CHECK(Context, Backend->Ranges.back().first == (1ull << 32) + Start
		&& Backend->Ranges.back().second == Fixture.Tail.size() && Backend->WholeReads == 0);
}

void CheckStorage(Test::FCaseContext& Context)
{
	FFixture F;
	MAHO_TEST_REQUIRE(Context, F.Initialize());
	CheckLargeOffset(Context, F);
	auto Backend = std::make_shared<FTrackedBackend>();
	Backend->Image = F.Image;
	FVFSRangeSource Source(Backend, "resource", F.Image.size());
	FVirtualResourceReader Reader;
	const auto Identity = F.Build.Identity;
	MAHO_TEST_REQUIRE(Context, Reader.Open(Source, Identity));
	const auto* Dir = Reader.GetDirectory();
	MAHO_TEST_REQUIRE(Context, Dir && Dir->Chunks.size() == 2 && Dir->Pages.size() == 3);
	MAHO_TEST_CHECK(Context, Dir->Metadata == F.Metadata && Dir->FindPage(999) == nullptr);
	const auto* Runs = Dir->FindPage(88);
	MAHO_TEST_REQUIRE(Context, Runs != nullptr);
	MAHO_TEST_CHECK(Context, Runs->LogicalBytes == 4096 && Runs->GpuBytes == 8192 && Runs->StoredBytes < 4096);
	MAHO_TEST_CHECK(Context, Runs->CompressionType == EAssetPackCompressionType::FastLz);
	MAHO_TEST_CHECK(Context, Dir->Pages.front().CompressionType == EAssetPackCompressionType::None);
	MAHO_TEST_CHECK(Context, Dir->Pages.back().Dependencies == std::vector<std::uint64_t>({0, 88}));
	const auto Start = Dir->Chunks.front().FileOffset;
	MAHO_TEST_REQUIRE(Context, Backend->Ranges.size() == 2);
	MAHO_TEST_CHECK(Context, Backend->Ranges[0].first == 0 && Backend->Ranges[0].second == 56);
	MAHO_TEST_CHECK(Context, Backend->Ranges[1].first == 56 && Backend->Ranges[1].second == Start - 56);
	FBytes Output;
	MAHO_TEST_CHECK(Context, Reader.ReadPage(97, Output) && Output == F.Tail);
	MAHO_TEST_CHECK(Context, Backend->Ranges.back().first == F.Image.size() - F.Tail.size());
	MAHO_TEST_CHECK(Context, Reader.ReadPage(88, Output) && Output == F.Runs);
	MAHO_TEST_CHECK(Context, Backend->Ranges.back().first == Start + F.Root.size()
		&& Backend->Ranges.back().second == Runs->StoredBytes);
	MAHO_TEST_CHECK(Context, Reader.ReadPage(0, Output) && Output == F.Root);
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(2, Output) && Output.empty());
	MAHO_TEST_CHECK(Context, Backend->Ranges.size() == 5 && Backend->WholeReads == 0);
	std::vector<FVirtualPageData> Batch;
	MAHO_TEST_REQUIRE(Context, Reader.ReadChunk(14, Batch) && Batch.size() == 2);
	MAHO_TEST_CHECK(Context, Batch[0].Id == 0 && Batch[0].Bytes == F.Root && Batch[1].Bytes == F.Runs);
	MAHO_TEST_CHECK(Context, Backend->Ranges.size() == 6 && Backend->Ranges.back().first == Start
		&& Backend->Ranges.back().second == F.Root.size() + Runs->StoredBytes);
	MAHO_TEST_CHECK(Context, Reader.VerifyAll());
	Backend->Image[Start + F.Root.size()] ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(88, Output) && Output.empty());
	MAHO_TEST_CHECK(Context, !Reader.ReadChunk(14, Batch) && Batch.empty());
	MAHO_TEST_CHECK(Context, Reader.ReadPage(0, Output) && Output == F.Root && !Reader.VerifyAll());
	Backend->Image = F.Image;
	Backend->bShort = true;
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(0, Output) && Output.empty());
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity) && !Reader.GetDirectory());
	Backend->bShort = false;
	MAHO_TEST_CHECK(Context, !Source.ReadExact(UINT64_MAX, 1, Output));
	MAHO_TEST_CHECK(Context, !Source.ReadExact(1, SIZE_MAX, Output));
	auto Wrong = Identity;
	++Wrong.ProducerVersion;
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Wrong));
	Wrong = Identity;
	Wrong.BuildKey.Words[1] ^= 1;
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Wrong));

	FVirtualResourceLimits Limits;
	Limits.MaxDirectoryBytes = Start - 57;
	Backend->Ranges.clear();
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity, Limits) && Backend->Ranges.size() == 1);
	Limits = {};
	Limits.MaxPageBytes = 4095;
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity, Limits));
	Limits = {};
	Limits.MaxChunkBytes = 4096;
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity, Limits));

	// Independent MVRS v1 byte positions. Recompute directory SHA after each structural mutation
	// so rejection cannot be explained by the outer hash alone.
	const auto Reseal = [&]()
	{
		const auto Hash = ComputeSha256(std::span<const std::byte>(Backend->Image).subspan(56, Start - 56));
		FBytes Digest;
		for (auto Word : Hash.Words)
		{
			BinaryData::AppendU64(Digest, Word);
		}
		std::copy(Digest.begin(), Digest.end(), Backend->Image.begin() + 24);
	};
	const auto Invalid = [&](std::size_t At, std::uint64_t Value)
	{
		Backend->Image = F.Image;
		FBytes Bytes;
		BinaryData::AppendU64(Bytes, Value);
		std::copy(Bytes.begin(), Bytes.end(), Backend->Image.begin() + static_cast<std::ptrdiff_t>(At));
		Reseal();
		MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity) && Reader.GetDirectory() == nullptr);
	};
	constexpr std::size_t Chunk = 56 + 64; // External format MVRS v1
	constexpr std::size_t Page = Chunk + 2 * 64; // External format MVRS v1
	Invalid(56 + 56, UINT64_MAX); // dependency count overflow
	Invalid(Chunk + 8, UINT64_MAX); // absolute file offset
	Invalid(Chunk + 64 + 8, Start); // chunk overlap
	Invalid(Page + 112 + 8, 0); // page overlap
	Invalid(Page + 112 + 16, UINT64_MAX); // decoded length
	Invalid(Page + 112 + 112, 97); // 88 -> 97 -> 88
	Invalid(Page + 112 + 112, 123); // missing prerequisite
	Invalid(Page + 112 + 112 + 8, 88); // duplicate ID across chunks
	for (const auto At : {0u, 4u, 8u, 16u, 24u, 56u})
	{
		Backend->Image = F.Image;
		Backend->Image[At] ^= std::byte{1};
		MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity));
	}
	Backend->Image = F.Image;
	Backend->Image[Page + 112 + 80] ^= std::byte{1}; // valid stored hash, wrong logical digest
	Reseal();
	MAHO_TEST_REQUIRE(Context, Reader.Open(Source, Identity));
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(88, Output) && Output.empty());
	MAHO_TEST_CHECK(Context, !Reader.ReadChunk(14, Batch) && Batch.empty());

	auto Build = F.Build;
	std::reverse(Build.Pages.begin(), Build.Pages.end());
	std::reverse(Build.Pages.back().Dependencies.begin(), Build.Pages.back().Dependencies.end());
	MAHO_TEST_CHECK(Context, BuildVirtualResource(Build, Output) && Output == F.Image);
	for (const auto Bad : {0ull, 97ull, 100ull})
	{
		Build.Pages.front().Dependencies = {Bad};
		MAHO_TEST_CHECK(Context, !BuildVirtualResource(Build, Output) && Output == F.Image);
	}
	Build = F.Build;
	Build.Pages.front().Dependencies = {88, 88};
	MAHO_TEST_CHECK(Context, !BuildVirtualResource(Build, Output));
	Build = F.Build;
	Build.Pages.front().Id = 0;
	MAHO_TEST_CHECK(Context, !BuildVirtualResource(Build, Output));
}

void CheckRangeSource(Test::FCaseContext& Context)
{
	FFixture F;
	FScratch Scratch;
	MAHO_TEST_REQUIRE(Context, F.Initialize() && Scratch.Create());
	struct FRuntimeScope
	{
		FEngineRuntime Runtime;
		~FRuntimeScope() { Runtime.Shutdown(); }
	} Scope;
	FEngineConfig Config;
	Config.NumWorkers = 1;
	Config.StartupModules = {"VFS"};
	MAHO_TEST_REQUIRE(Context, Scope.Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config));
	auto* Vfs = GetVFS();
	MAHO_TEST_REQUIRE(Context, Vfs != nullptr);
	const auto Identity = F.Build.Identity;
	FVFSRangeSource Source;
	FVirtualResourceReader Reader;
	FBytes Output;
	MAHO_TEST_REQUIRE(Context, Vfs->MountMemory("/Virtual").IsValid());
	MAHO_TEST_REQUIRE(Context, Vfs->WriteFile("/Virtual/resource", F.Image));
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Virtual/resource", Source));
	MAHO_TEST_CHECK(Context, Reader.Open(Source, Identity) && Reader.VerifyAll());
	auto Patch = std::make_shared<FTrackedBackend>();
	Patch->Image = F.Image;
	const auto Handle = Vfs->MountBackend("/Virtual", Patch, 1);
	MAHO_TEST_REQUIRE(Context, Handle.IsValid());
	Patch->bSizeError = true;
	MAHO_TEST_CHECK(Context, !Vfs->OpenRangeSource("/Virtual/resource", Source));
	FVFSFileInfo Info;
	MAHO_TEST_CHECK(Context, !Vfs->GetFileInfo("/Virtual/resource", Info));
	Patch->bSizeError = false;
	Patch->bError = true;
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Virtual/resource", Source));
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity));
	MAHO_TEST_CHECK(Context, !Vfs->ReadFile("/Virtual/resource", Output) && Output.empty());
	MAHO_TEST_CHECK(Context, !Vfs->ReadFileRange("/Virtual/resource", 0, 1, Output) && Output.empty());
	Patch->bError = false;
	MAHO_TEST_REQUIRE(Context, Reader.Open(Source, Identity));
	MAHO_TEST_REQUIRE(Context, Vfs->Unmount(Handle));
	Patch->Image.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(97, Output) && Output.empty());
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Virtual/resource", Source));
	MAHO_TEST_CHECK(Context, Reader.Open(Source, Identity) && Reader.ReadPage(97, Output) && Output == F.Tail);
	MAHO_TEST_CHECK(Context, !Vfs->OpenRangeSource("/Virtual/../resource", Source));

	MAHO_TEST_REQUIRE(Context, Vfs->MountPhysical("/Disk", Utf8(Scratch.Path)).IsValid());
	MAHO_TEST_REQUIRE(Context, Vfs->WriteFile("/Disk/resource", F.Image));
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Disk/resource", Source));
	MAHO_TEST_CHECK(Context, Reader.Open(Source, Identity) && Reader.VerifyAll());
	MAHO_TEST_REQUIRE(Context, Vfs->WriteFile("/Disk/resource", Patch->Image));
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(97, Output) && Output.empty());
	Patch->Image.pop_back();
	MAHO_TEST_REQUIRE(Context, Vfs->WriteFile("/Disk/resource", Patch->Image));
	MAHO_TEST_CHECK(Context, !Reader.ReadPage(0, Output) && Output.empty());

	// Place a three-byte raw page on both sides of the 64 KiB boundary in a real disk file.
	F.Metadata.resize(65535 - (56 + 64 + 2 * 64 + 3 * 112 + 3 * 8)); // External format MVRS v1
	F.Build.Metadata = F.Metadata;
	MAHO_TEST_REQUIRE(Context, BuildVirtualResource(F.Build, F.Image));
	MAHO_TEST_REQUIRE(Context, Vfs->WriteFile("/Disk/crossing", F.Image));
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Disk/crossing", Source));
	MAHO_TEST_REQUIRE(Context, Reader.Open(Source, Identity));
	MAHO_TEST_CHECK(Context, Reader.GetDirectory()->Chunks[0].FileOffset == 65535);
	MAHO_TEST_CHECK(Context, Reader.ReadPage(0, Output) && Output == F.Root);

	const auto Archive = Utf8(Scratch.Path / "pages.mpak");
	const std::array<FVFSPakEntryInput, 1> Files{{{"resource", F.Image}}};
	MAHO_TEST_REQUIRE(Context, Vfs->BuildPakFile(Archive, Files));
	MAHO_TEST_REQUIRE(Context, Vfs->MountPak("/Pak", Archive).IsValid());
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/Pak/resource", Source));
	MAHO_TEST_CHECK(Context, Reader.Open(Source, Identity) && Reader.VerifyAll());
	FBytes MemoryPak;
	MAHO_TEST_REQUIRE(Context, Vfs->BuildPakBytes(Files, MemoryPak));
	auto ExcessToc = MemoryPak;
	ExcessToc.resize(ExcessToc.size() + 2048);
	ExcessToc[25] ^= std::byte{8}; // External format MPAK v1. Impossible size for one TOC entry.
	MAHO_TEST_CHECK(Context, !Vfs->MountPakFromBytes("/Excess", std::move(ExcessToc)).IsValid());
	const auto Payload = std::search(MemoryPak.begin(), MemoryPak.end(), F.Image.begin(), F.Image.end());
	MAHO_TEST_REQUIRE(Context, Payload != MemoryPak.end());
	*Payload ^= std::byte{1};
	{
		std::ofstream Tamper(Scratch.Path / "pages.mpak", std::ios::binary | std::ios::trunc);
		Tamper.write(reinterpret_cast<const char*>(MemoryPak.data()), static_cast<std::streamsize>(MemoryPak.size()));
		MAHO_TEST_REQUIRE(Context, Tamper.good());
	}
	MAHO_TEST_CHECK(Context, !Reader.Open(Source, Identity));
	*Payload ^= std::byte{1};
	MAHO_TEST_REQUIRE(Context, Vfs->MountPakFromBytes("/InMemory", std::move(MemoryPak)).IsValid());
	MAHO_TEST_REQUIRE(Context, Vfs->OpenRangeSource("/InMemory/resource", Source));
	MAHO_TEST_CHECK(Context, Reader.Open(Source, Identity) && Reader.VerifyAll());
}

void CheckCache(Test::FCaseContext& Context)
{
	using EResult = EVirtualResourcePublication;
	FFixture F;
	FScratch Scratch;
	MAHO_TEST_REQUIRE(Context, F.Initialize() && Scratch.Create());
	const auto Identity = F.Build.Identity;
	FVirtualResourceCache Cache(Scratch.Path);
	FVirtualResourceReader Reader;
	MAHO_TEST_CHECK(Context, !Cache.OpenVerified(Identity, Reader));
	auto Bad = F.Image;
	Bad.back() ^= std::byte{1};
	MAHO_TEST_CHECK(Context, Cache.Publish(Identity, Bad) == EResult::InvalidInput);
	MAHO_TEST_CHECK(Context, !std::filesystem::exists(Cache.GetPath(Identity)));
	std::array<EResult, 6> Results{};
	std::barrier Gate(static_cast<std::ptrdiff_t>(Results.size()));
	std::vector<std::jthread> Workers;
	for (std::size_t Index = 0; Index < Results.size(); ++Index)
	{
		Workers.emplace_back([&, Index]
		{
			Gate.arrive_and_wait();
			Results[Index] = Cache.Publish(Identity, F.Image);
		});
	}
	Workers.clear();
	MAHO_TEST_CHECK(Context, std::count(Results.begin(), Results.end(), EResult::Published) == 1);
	MAHO_TEST_CHECK(Context, std::count(Results.begin(), Results.end(), EResult::AlreadyPresent) == 5);
	MAHO_TEST_REQUIRE(Context, Cache.OpenVerified(Identity, Reader));
	const auto Hash = Reader.GetDirectory()->DirectoryHash;
	MAHO_TEST_CHECK(Context, Cache.Publish(Identity, F.Image) == EResult::AlreadyPresent);
	F.Metadata.front() ^= std::byte{1};
	FBytes Conflict;
	MAHO_TEST_REQUIRE(Context, BuildVirtualResource(F.Build, Conflict));
	MAHO_TEST_CHECK(Context, Cache.Publish(Identity, Conflict) == EResult::Conflict);
	MAHO_TEST_REQUIRE(Context, Cache.OpenVerified(Identity, Reader));
	MAHO_TEST_CHECK(Context, Reader.GetDirectory()->DirectoryHash == Hash);
	auto Other = Identity;
	Other.BuildKey.Words.back() ^= 1;
	MAHO_TEST_CHECK(Context, Cache.Publish(Other, F.Image) == EResult::InvalidInput);
	MAHO_TEST_CHECK(Context, !Cache.OpenVerified(Other, Reader) && Reader.GetDirectory() == nullptr);
	const auto Path = Cache.GetPath(Identity);
	{
		std::ofstream File(Path, std::ios::binary | std::ios::trunc);
		File.write(reinterpret_cast<const char*>(Bad.data()), static_cast<std::streamsize>(Bad.size()));
		MAHO_TEST_REQUIRE(Context, File.good());
	}
	MAHO_TEST_CHECK(Context, !Cache.OpenVerified(Identity, Reader) && Reader.GetDirectory() == nullptr);
	MAHO_TEST_CHECK(Context, Cache.Publish(Identity, F.Image) == EResult::Failed);
	MAHO_TEST_CHECK(Context, !Cache.OpenVerified(Identity, Reader));
	for (const auto& Entry : std::filesystem::directory_iterator(Path.parent_path()))
	{
		MAHO_TEST_CHECK(Context, Entry.path() == Path);
	}
}
} // namespace

MAHO_TEST_CASE("VirtualResource.Storage", CheckStorage)
MAHO_TEST_CASE("VirtualResource.RangeSource", CheckRangeSource)
MAHO_TEST_CASE("VirtualResource.Cache", CheckCache)
