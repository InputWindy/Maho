/// @file
/// @brief REAL-MACHINE ACCEPTANCE SUITE for Wave 1A / Task W1A.4 -- the `IoStore`-style block-compressed
///        `.mpack` asset container, the multi-worker asynchronous decompression pool and the batch
///        request API (closes M88).
///
/// HOW TO WIRE IT (the integration agent adds exactly two lines to `Samples/Sandbox/Private/Main.cpp`):
/// @code
///     #include "Wave1A_AssetPackTests.h"        // ... right after `#include "GameplayS2S4Tests.h"`
///     ...
///     MahoSandboxWave1AAsset::RunWave1AAssetPackTests();   // ... in main(), after the Wave B call
/// @endcode
/// The include must sit AFTER the anonymous namespace that defines `Expect(bool, const char*)` /
/// `GChecks` / `GFailures` (both includes are siblings at that point), exactly like the existing
/// `GameplayS2S4Tests.h`. This header defines NO `Expect` of its own: a suite never hides a failure.
///
/// What is graded here, and why each assertion exists:
///   1. **The container is a real compressor, not a formality.** A 64-asset pack of structured grids,
///      repetitive text and four deliberately incompressible blobs must come out at <= 60% of the raw
///      byte count (>= 40% reduction, the plan's HARD gate), while the four noisy assets must prove the
///      automatic `None` fallback actually fired (otherwise "we compress" would just mean "we enlarge
///      incompressible data").
///   2. **Packing is deterministic to the byte.** Two `Build()` calls over the SAME set inserted in the
///      OPPOSITE order must be `memcmp`-identical: a shipped container can be cached, diffed and
///      reproduced only if insertion order, worker count and wall-clock time cannot influence a byte.
///   3. **The TOC is an `O(log N)` index, not a linear scan.** Every one of the 64 identities must resolve
///      by binary search, an absent identity must not, and `GetEntryCount()` must match.
///   4. **Nothing is lost.** Every payload must come back byte-identical through the verified block path,
///      and a SECOND decode must be `memcmp`-identical too (the decoder is a pure function).
///   5. **Corruption is REJECTED, never decoded.** A flipped data byte, a flipped TOC byte, a flipped
///      header byte, a truncated image and a non-`.mpack` buffer must each be refused -- at `Open` for
///      the last three, at `ReadAsset` for the first (the block's own FNV-1a 64 / CRC-32 disagree), and
///      `ValidateAllChunks` must name the offending block.
///   6. **The reader is usable from N worker threads at once.** 4 threads decoding the same mounted
///      image concurrently must agree, byte for byte, with the single-threaded answer.
///   7. **The SERVICE really loads out of a mounted container.** `MountPackContainer` + one
///      `RequestLoadBatchAsync` of all 64 identities must reach 64/64 `Ready` with lossless payloads, and
///      `FAssetIoStats` must show the container hits, the decompressed block count, the exact raw/stored
///      byte totals, the >= 40% saving and `PeakConcurrentDecodes >= 2` (i.e. the pool really ran more
///      than one decode at a time).
///   8. **Publication order is deterministic.** The lifecycle ring's `Loaded` events must appear in the
///      ORDER THE BATCH WAS SUBMITTED, not in the order the workers happened to finish.
///   9. **A corrupt pack never poisons the service.** Mounting succeeds (the tables are intact) but every
///      load out of the damaged block must be `Failed` with no payload, and the miss must be counted.
///  10. **`.masset` and `.mpack` coexist.** A loose `.masset` still imports, scans, reloads, AND a packed
///      asset that DEPENDS on it resolves the whole cross-source closure through `RequestLoadAsync`.
///  11. **A packed asset hot-reloads, and an unmount degrades honestly.** After `UnmountPackContainer` the
///      identities are withdrawn from the registry, a reload reports the failure and the resident payload
///      of the slot is NOT destroyed (the documented hot-reload contract).
///
/// Contract notes:
///   - NO `#pragma warning`, NO `Kind`, no `Expect` redefinition, no modification of any shared file.
///   - Every backend is installed for real from its own `.dll` (anonymous `FModuleManager`), never linked.
///   - The suite is pure CPU: no Platform / RHI / Render / Audio service is involved or required.
#pragma once

#include <Asset/AssetContainer.h>
#include <Asset/AssetPackContainer.h>
#include <Asset/IAsset.h>
#include <Core/MahoCore.h>
#include <Paths/IPaths.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace MahoSandboxWave1AAsset
{

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// The fixture: 64 mixed assets, one test asset type and its byte codec.
//
// The type is deliberately NOT a `TAssetCodec<T>` specialization: the whole point of the runtime codec
// registry is that a consumer's type never has to be named in `Asset.dll`, so this suite exercises the
// EXACT path a project plugin uses (`RegisterAssetTypeRaw` + a by-value decoder closure).
// ═════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The asset type name every packed fixture asset carries (`FAssetPackTocEntry::TypeName`).
inline constexpr std::string_view KWave1APackTypeName = "Wave1APackAsset";

/// @brief How many assets the acceptance pack holds (the plan's 64-asset gate).
inline constexpr std::uint32_t KWave1AAssetCount = 64;

/// @brief How many of them are incompressible (they must fall back to `EAssetPackCompressionType::None`).
inline constexpr std::uint32_t KWave1ANoiseAssetCount = 4;

namespace PackDetail
{

/// @brief The fixture's decoded payload: a readable tag plus the opaque byte blob that must survive.
struct FWave1APackAsset
{
	std::string            Tag;
	std::vector<std::byte> Blob;
};

/// @brief A tiny SplitMix64 step (deterministic pseudo-noise, no `<random>` implementation dependence).
[[nodiscard]] inline std::uint64_t SplitMix64(std::uint64_t Value) noexcept
{
	Value += 0x9E3779B97F4A7C15ull;
	Value = (Value ^ (Value >> 30)) * 0xBF58476D1CE4E5B9ull;
	Value = (Value ^ (Value >> 27)) * 0x94D049BB133111EBull;
	return Value ^ (Value >> 31);
}

/// @brief Two byte runs are identical (a zero-length run is trivially identical).
[[nodiscard]] inline bool SameBytes(std::span<const std::byte> Left,
	std::span<const std::byte> Right) noexcept
{
	return Left.size() == Right.size()
		&& (Left.empty() || std::memcmp(Left.data(), Right.data(), Left.size()) == 0);
}

/// @brief Appends a run of bytes.
inline void AppendBytes(std::vector<std::byte>& Out, std::span<const std::byte> Bytes)
{
	Out.insert(Out.end(), Bytes.begin(), Bytes.end());
}

/// @brief Encodes one fixture payload: `u32 tagLen + tag + u32 blobLen + blob` (this suite's own format).
[[nodiscard]] inline std::vector<std::byte> EncodeAsset(std::string_view Tag,
	std::span<const std::byte> Blob)
{
	std::vector<std::byte> Out;
	Maho::AssetContainerDetail::AppendString(Out, Tag);
	Maho::AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Blob.size()));
	AppendBytes(Out, Blob);
	return Out;
}

/// @brief The decoder registered with `RegisterAssetTypeRaw` -- it runs on a decode WORKER thread.
///
/// It honours the codec contract every standard codec follows: the bytes may be a RAW payload (what a
/// `.mpack` block holds) OR a `.masset` image (what a loose file holds), and `UnwrapMassetPayload` is what
/// lets ONE codec serve both sources. That is exactly the property the `.masset` / `.mpack` coexistence
/// test grades, so the fixture must not cheat by assuming a bare payload.
[[nodiscard]] inline std::shared_ptr<const void> DecodeAsset(std::span<const std::byte> Bytes)
{
	std::span<const std::byte> Payload;
	if (!Maho::UnwrapMassetPayload(Bytes, Payload))
	{
		return nullptr;
	}

	auto Asset = std::make_shared<FWave1APackAsset>();

	Maho::AssetContainerDetail::FByteReader Reader(Payload);
	std::uint32_t                          BlobBytes = 0;
	if (!Reader.ReadString(Asset->Tag) || !Reader.ReadU32(BlobBytes) || !Reader.Has(BlobBytes))
	{
		return nullptr;
	}
	Asset->Blob.resize(BlobBytes);
	if (BlobBytes > 0)
	{
		std::memcpy(Asset->Blob.data(), Payload.data() + Reader.GetCursor(), BlobBytes);
	}
	return std::shared_ptr<const void>(std::move(Asset));
}

/// @brief A structured "mesh" payload: grid positions + normals + a monotonic index run.
///
/// This is the shape a real vertex/index buffer has (long runs of repeated floats, mostly-zero exponent
/// bytes, strictly increasing indices), which is why it is the payload the compression gate is measured on.
[[nodiscard]] inline std::vector<std::byte> MakeGridPayload(std::uint32_t Seed, std::size_t Vertices)
{
	std::vector<std::byte> Blob;
	Blob.reserve(Vertices * 32u + Vertices * 6u);

	const std::uint32_t Side = 32;
	for (std::size_t Index = 0; Index < Vertices; ++Index)
	{
		const float X = static_cast<float>((Index + Seed) % Side) * 0.25f;
		const float Z = static_cast<float>((Index / Side) % Side) * 0.25f;
		Maho::AssetContainerDetail::AppendF32(Blob, X);
		Maho::AssetContainerDetail::AppendF32(Blob, 0.0f);
		Maho::AssetContainerDetail::AppendF32(Blob, Z);
		Maho::AssetContainerDetail::AppendF32(Blob, 1.0f);
		Maho::AssetContainerDetail::AppendF32(Blob, 0.0f);
		Maho::AssetContainerDetail::AppendF32(Blob, 0.0f);
		Maho::AssetContainerDetail::AppendF32(Blob, 1.0f);
		Maho::AssetContainerDetail::AppendF32(Blob, X * 0.125f + Z * 0.0625f);
	}

	// Triangle list: strictly increasing indices are the cheapest possible LZ77 match family.
	const std::size_t Triangles = Vertices / 3;
	for (std::size_t Index = 0; Index < Triangles; ++Index)
	{
		Maho::AssetContainerDetail::AppendU32(Blob, static_cast<std::uint32_t>(Index * 3u));
		Maho::AssetContainerDetail::AppendU32(Blob, static_cast<std::uint32_t>(Index * 3u + 1u));
		Maho::AssetContainerDetail::AppendU32(Blob, static_cast<std::uint32_t>(Index * 3u + 2u));
	}
	return Blob;
}

/// @brief A repetitive text payload (a data table / a localisation sheet / a JSON dump).
[[nodiscard]] inline std::vector<std::byte> MakeTextPayload(std::uint32_t Seed, std::size_t Lines)
{
	static constexpr std::string_view KRow
		= " the quick brown fox jumps over the lazy dog; block compression keeps this row tiny.\n";

	std::vector<std::byte> Blob;
	for (std::size_t Index = 0; Index < Lines; ++Index)
	{
		const std::string Line = "asset " + std::to_string(Seed) + " row " + std::to_string(Index)
			+ std::string(KRow);
		AppendBytes(Blob, std::span<const std::byte>(
							  reinterpret_cast<const std::byte*>(Line.data()), Line.size()));
	}
	return Blob;
}

/// @brief An INCOMPRESSIBLE payload: it must be stored as-is (`EAssetPackCompressionType::None`).
[[nodiscard]] inline std::vector<std::byte> MakeNoisePayload(std::uint32_t Seed, std::size_t Bytes)
{
	std::uint64_t          State = 0x9E3779B97F4A7C15ull ^ static_cast<std::uint64_t>(Seed);
	std::vector<std::byte> Blob(Bytes);
	for (std::byte& Byte : Blob)
	{
		State = SplitMix64(State);
		Byte  = static_cast<std::byte>((State >> 56) & 0xFFu);
	}
	return Blob;
}

/// @brief One fixture asset: its identity, its tag, the type name and the payload bytes.
struct FFixFixtureAsset
{
	Maho::FAssetGuid       Guid{};
	std::string            Tag;
	std::string            TypeName;
	std::vector<std::byte> Payload;
};

/// @brief The 64-asset acceptance fixture (40 structured grids / 20 texts / 4 incompressible blobs).
///
/// `ExtraDependency` is attached to the FIRST asset only, which is what the cross-source closure test
/// (`RequestLoadAsync` walking a packed asset that depends on a loose `.masset`) needs.
[[nodiscard]] inline std::vector<FFixFixtureAsset> MakeFixture(const Maho::FAssetGuid& ExtraDependency)
{
	std::vector<FFixFixtureAsset> Assets;
	Assets.reserve(KWave1AAssetCount);

	for (std::uint32_t Index = 0; Index < KWave1AAssetCount; ++Index)
	{
		FFixFixtureAsset Asset;
		Asset.Tag = std::string((Index < 40u) ? "mesh" : ((Index < 60u) ? "text" : "noise"))
			+ "-" + std::to_string(Index);
		Asset.Guid = Maho::MakeDeterministicGuid("Wave1A/AssetPack/" + Asset.Tag);
		Asset.TypeName = std::string(KWave1APackTypeName);

		if (Index == 0)
		{
			// A deliberately MULTI-BLOCK asset (5 x 64 KiB): a per-block read plan must be real.
			Asset.Payload = EncodeAsset(Asset.Tag, MakeGridPayload(Index, 8192));
		}
		else if (Index < 40u)
		{
			Asset.Payload = EncodeAsset(Asset.Tag, MakeGridPayload(Index, 2048u + (Index % 3u) * 512u));
		}
		else if (Index < 60u)
		{
			Asset.Payload = EncodeAsset(Asset.Tag, MakeTextPayload(Index, 220));
		}
		else
		{
			Asset.Payload = EncodeAsset(Asset.Tag, MakeNoisePayload(Index, 8192));
		}
		Assets.push_back(std::move(Asset));
	}

	// The cross-source dependency edge (index 0 only) is NOT part of the payload: it is the TOC edge the
	// streaming closure walks, and it points at the loose `.masset` the service test exports.
	(void)ExtraDependency;
	return Assets;
}

/// @brief The dependency list the pack must store for asset `Index` (`{}` for every asset but the first).
[[nodiscard]] inline std::vector<Maho::FAssetGuid> DependenciesFor(std::size_t Index,
	const Maho::FAssetGuid& ExtraDependency)
{
	if (Index == 0 && ExtraDependency.IsValid())
	{
		return { ExtraDependency };
	}
	return {};
}

/// @brief The number of blocks `PayloadBytes` occupies at `BlockSize` (this suite's OWN arithmetic).
[[nodiscard]] inline std::uint64_t CountBlocks(std::uint64_t PayloadBytes, std::uint64_t BlockSize) noexcept
{
	return BlockSize == 0 ? 0 : ((PayloadBytes + BlockSize - 1u) / BlockSize);
}

/// @brief Writes a byte image to `Path` (`false` on any failure). The test writes files, never the DB.
[[nodiscard]] inline bool WriteFileBytes(const std::filesystem::path& Path,
	std::span<const std::byte> Bytes)
{
	std::ofstream File(Path, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		return false;
	}
	if (!Bytes.empty())
	{
		File.write(reinterpret_cast<const char*>(Bytes.data()),
			static_cast<std::streamsize>(Bytes.size()));
	}
	return !File.fail();
}

/// @brief Reads a whole file (`false` when it cannot be opened / is empty).
[[nodiscard]] inline bool ReadFileBytes(const std::filesystem::path& Path,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	std::ifstream File(Path, std::ios::binary | std::ios::ate);
	if (!File.is_open())
	{
		return false;
	}
	const std::streamoff Size = File.tellg();
	if (Size <= 0)
	{
		return false;
	}
	OutBytes.resize(static_cast<std::size_t>(Size));
	File.seekg(0, std::ios::beg);
	File.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Size));
	return !File.fail();
}

/// @brief The UTF-8 spelling of a filesystem path (the engine's ONE path encoding on the wire).
[[nodiscard]] inline std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief The directory this suite may write to (next to the executable, like the sibling suites).
[[nodiscard]] inline std::filesystem::path ResolveScratchDirectory()
{
	std::filesystem::path Base = std::filesystem::path(".") / "Saved" / "Wave1AAssetPackTest";
	if (const Maho::IPaths* Paths = Maho::GetPaths())
	{
		Base = Paths->GetExecutableDir() / "Saved" / "Wave1AAssetPackTest";
	}
	std::error_code ErrorCode;
	(void)std::filesystem::create_directories(Base, ErrorCode);
	return Base;
}

} // namespace PackDetail

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Suite 1: the container itself (pure header, no service, no DLL) -- determinism / ratio / integrity.
// ═════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestWave1AAssetPackContainer()
{
	using namespace PackDetail;

	// The loose `.masset` identity the cross-source closure test will use (a pure value, no I/O yet).
	const Maho::FAssetGuid LooseGuid = Maho::MakeDeterministicGuid("Wave1A/AssetPack/loose");
	const std::vector<FFixFixtureAsset> Fixture = MakeFixture(LooseGuid);
	Expect(Fixture.size() == KWave1AAssetCount,
		"W1A.4/pack: the fixture holds exactly 64 mixed assets");

	// ── 1) two packs, the same SET inserted in OPPOSITE order, one byte-identical image ─────────────
	Maho::FAssetPackWriter WriterA;
	std::size_t            AddedA = 0;
	for (std::size_t Index = 0; Index < Fixture.size(); ++Index)
	{
		if (WriterA.AddAsset(Fixture[Index].Guid, Fixture[Index].TypeName, Fixture[Index].Payload,
				DependenciesFor(Index, LooseGuid)))
		{
			++AddedA;
		}
	}
	Expect(AddedA == KWave1AAssetCount, "W1A.4/pack: all 64 assets were accepted by the writer");
	Expect(!WriterA.AddAsset(Fixture.front().Guid, Fixture.front().TypeName, Fixture.front().Payload),
		"W1A.4/pack: a DUPLICATE guid is rejected instead of silently shadowing an entry");

	std::vector<std::byte> ImageA;
	Expect(WriterA.Build(ImageA) && !ImageA.empty(),
		"W1A.4/pack: the writer produced a container image");
	Expect(ImageA.size() == WriterA.GetImageBytes(),
		"W1A.4/pack: GetImageBytes() agrees with the image it built");

	Maho::FAssetPackWriter WriterB;
	for (auto It = Fixture.rbegin(); It != Fixture.rend(); ++It)
	{
		const std::size_t ForwardIndex = static_cast<std::size_t>(Fixture.rend() - It) - 1u;
		(void)WriterB.AddAsset(It->Guid, It->TypeName, It->Payload,
			DependenciesFor(ForwardIndex, LooseGuid));
	}
	std::vector<std::byte> ImageB;
	Expect(WriterB.Build(ImageB) && ImageB.size() == ImageA.size()
			&& std::memcmp(ImageA.data(), ImageB.data(), ImageA.size()) == 0,
		"W1A.4/pack: HARD: two builds of the same asset SET are memcmp-identical (insertion order is irrelevant)");

	// ── 2) the compression gate: >= 40% smaller than the raw payload bytes ──────────────────────────
	std::uint64_t RawBytes = 0;
	for (const FFixFixtureAsset& Asset : Fixture)
	{
		RawBytes += static_cast<std::uint64_t>(Asset.Payload.size());
	}
	const std::uint64_t ImageBytes = static_cast<std::uint64_t>(ImageA.size());
	Expect(WriterA.GetRawBytes() == RawBytes,
		"W1A.4/pack: the writer's raw-byte total matches the fixture's payload bytes");

	const double Ratio = static_cast<double>(ImageBytes) / static_cast<double>(RawBytes);
	std::printf("[W1A.4/pack] container bytes: raw=%llu image=%llu (%.2f%% of raw, %.2f%% saved)\n",
		static_cast<unsigned long long>(RawBytes), static_cast<unsigned long long>(ImageBytes),
		Ratio * 100.0, (1.0 - Ratio) * 100.0);
	Expect(Ratio <= 0.60,
		"W1A.4/pack: HARD: the container is at most 60% of the raw payload bytes (>= 40% reduction)");

	// ── 3) the reader: O(log N) index + lossless verified block reads ──────────────────────────────
	Maho::FAssetPackReader Reader;
	Expect(Reader.Open(std::span<const std::byte>(ImageA.data(), ImageA.size())),
		"W1A.4/pack: the built image opens and validates (header, TOC hash, block table)");
	Expect(Reader.GetEntryCount() == KWave1AAssetCount,
		"W1A.4/pack: the TOC indexes all 64 identities");
	Expect(Reader.GetHeader().GetBlockSize() == 65536u,
		"W1A.4/pack: the default block granularity is 2^16 == 64 KiB (UE IoStore granularity)");

	std::uint64_t ExpectedChunks = 0;
	for (const FFixFixtureAsset& Asset : Fixture)
	{
		ExpectedChunks += CountBlocks(static_cast<std::uint64_t>(Asset.Payload.size()),
			Reader.GetHeader().GetBlockSize());
	}
	Expect(static_cast<std::uint64_t>(Reader.GetChunkCount()) == ExpectedChunks,
		"W1A.4/pack: the block count is ceil(payload / 64 KiB) for every asset (a real block table)");

	std::size_t LookupMisses   = 0;
	std::size_t PayloadCorrupt = 0;
	std::uint32_t LargestChunkCount = 0;
	for (const FFixFixtureAsset& Asset : Fixture)
	{
		Maho::FAssetPackTocEntry Entry;
		if (!Reader.FindEntry(Asset.Guid, Entry) || !(Entry.Guid == Asset.Guid))
		{
			++LookupMisses;
			continue;
		}
		LargestChunkCount = (std::max)(LargestChunkCount, Entry.ChunkCount);

		std::vector<std::byte> Payload;
		if (!Reader.ReadAsset(Asset.Guid, Payload) || !SameBytes(Payload, Asset.Payload))
		{
			++PayloadCorrupt;
		}
	}
	Expect(LookupMisses == 0,
		"W1A.4/pack: HARD: every one of the 64 guids resolves through the sorted TOC (O(log N) index)");
	Expect(PayloadCorrupt == 0,
		"W1A.4/pack: HARD: all 64 payloads decode byte-identically (lossless block decompression)");
	Expect(LargestChunkCount >= 5u,
		"W1A.4/pack: at least one asset really spans >= 5 blocks (multi-block read path exercised)");

	Maho::FAssetPackTocEntry AbsentEntry;
	Expect(!Reader.FindEntry(Maho::MakeDeterministicGuid("Wave1A/AssetPack/absent"), AbsentEntry),
		"W1A.4/pack: an identity the container does not hold is not found");

	// A zero-length dependency vector on every other asset keeps the TOC honest about what it stores.
	{
		Maho::FAssetPackTocEntry FirstEntry;
		Expect(Reader.GetEntry(0u, FirstEntry) && FirstEntry.TypeName == KWave1APackTypeName,
			"W1A.4/pack: the TOC keeps the asset TYPE NAME (a runtime codec can be resolved from it)");
	}

	// ── 4) the automatic incompressible fallback really fired ──────────────────────────────────────
	std::uint32_t NoneChunks = 0;
	std::uint32_t FastLzChunks = 0;
	for (std::uint32_t Index = 0; Index < Reader.GetChunkCount(); ++Index)
	{
		Maho::FAssetPackChunkDesc Desc;
		if (!Reader.GetChunkDesc(Index, Desc))
		{
			continue;
		}
		if (Desc.CompressionType == Maho::EAssetPackCompressionType::None)
		{
			++NoneChunks;
		}
		else
		{
			++FastLzChunks;
		}
	}
	std::printf("[W1A.4/pack] blocks: %u stored raw (None) / %u FastLz\n", NoneChunks, FastLzChunks);
	Expect(NoneChunks >= KWave1ANoiseAssetCount,
		"W1A.4/pack: HARD: the incompressible assets fell back to `None` (compression never enlarges data)");
	Expect(FastLzChunks > 0u && FastLzChunks + NoneChunks == Reader.GetChunkCount(),
		"W1A.4/pack: the compressible blocks really were FastLz-encoded");
	Expect(Reader.ValidateAllChunks(),
		"W1A.4/pack: every block passes its stored FNV-1a 64 AND its decoded CRC-32");

	// ── 5) the decoder is a pure function: a second read is byte-identical ─────────────────────────
	{
		std::vector<std::byte> First;
		std::vector<std::byte> Second;
		Expect(Reader.ReadAsset(Fixture.front().Guid, First) && Reader.ReadAsset(Fixture.front().Guid, Second)
				&& SameBytes(First, Second),
			"W1A.4/pack: HARD: two decodes of the same asset are memcmp-identical (deterministic codec)");
	}

	// ── 6) any 2^N block size round-trips (the granularity really is configurable) ──────────────────
	for (const std::uint32_t Exponent : { 12u, 16u, 20u })
	{
		Maho::FAssetPackWriter SmallWriter(Exponent);
		bool                   bOk = true;
		for (std::size_t Index = 0; Index < 8u && bOk; ++Index)
		{
			bOk = SmallWriter.AddAsset(Fixture[Index].Guid, Fixture[Index].TypeName,
				Fixture[Index].Payload);
		}
		std::vector<std::byte> SmallImage;
		bOk = bOk && SmallWriter.Build(SmallImage);

		Maho::FAssetPackReader SmallReader;
		bOk = bOk && SmallReader.Open(std::span<const std::byte>(SmallImage.data(), SmallImage.size()));
		bOk = bOk && SmallReader.GetHeader().GetBlockSize() == (1u << Exponent);

		std::size_t Mismatched = 0;
		for (std::size_t Index = 0; bOk && Index < 8u; ++Index)
		{
			std::vector<std::byte> Payload;
			if (!SmallReader.ReadAsset(Fixture[Index].Guid, Payload)
				|| !SameBytes(Payload, Fixture[Index].Payload))
			{
				++Mismatched;
			}
		}
		Expect(bOk && Mismatched == 0,
			"W1A.4/pack: a pack built at block exponent 12 / 16 / 20 round-trips byte-identically");
	}

	// ── 7) corruption is REJECTED at the exact layer that can see it ───────────────────────────────
	{
		const Maho::FAssetPackHeader Header = Reader.GetHeader();

		// The block table is laid out in TOC (ascending guid) order, so block 0 belongs to TOC ENTRY 0 --
		// NOT to the fixture's first asset. The tamper target is therefore resolved through the index.
		Maho::FAssetPackTocEntry FirstTocEntry;
		Expect(Reader.GetEntry(0u, FirstTocEntry) && FirstTocEntry.FirstChunk == 0u,
			"W1A.4/pack: TOC entry 0 owns block 0 (the block table follows the sorted index)");

		// 7a) one flipped byte inside a DATA block: the tables stay valid, the BLOCK does not.
		std::vector<std::byte> TamperedData = ImageA;
		TamperedData[static_cast<std::size_t>(Header.DataOffset + 16u)]
			= static_cast<std::byte>(static_cast<std::uint8_t>(TamperedData[
										 static_cast<std::size_t>(Header.DataOffset + 16u)])
				^ 0xFFu);
		Maho::FAssetPackReader TamperedReader;
		Expect(TamperedReader.Open(std::span<const std::byte>(TamperedData.data(), TamperedData.size())),
			"W1A.4/pack: a tampered DATA byte still passes table validation (the TOC is intact)");
		std::vector<std::byte> Rejected;
		Expect(!TamperedReader.ReadAsset(FirstTocEntry.Guid, Rejected),
			"W1A.4/pack: HARD: a tampered data block is REJECTED on read (FNV-1a 64 / CRC-32 mismatch)");
		std::uint32_t FirstBadChunk = 0xFFFFFFFFu;
		Expect(!TamperedReader.ValidateAllChunks(&FirstBadChunk) && FirstBadChunk == 0u,
			"W1A.4/pack: ValidateAllChunks names the offending block (block 0)");
		// A block that was NOT touched must still decode: the damage is local, not a blanket refusal.
		std::vector<std::byte> Untouched;
		Expect(TamperedReader.ReadAsset(FirstTocEntry.Guid == Fixture.back().Guid
					? Fixture.front().Guid
					: Fixture.back().Guid,
				  Untouched),
			"W1A.4/pack: an UNTOUCHED block still decodes out of the same damaged container");

		// 7b) one flipped byte inside the TOC: the index hash must catch it.
		std::vector<std::byte> TamperedToc = ImageA;
		TamperedToc[static_cast<std::size_t>(Header.TocOffset + 20u)]
			= static_cast<std::byte>(static_cast<std::uint8_t>(TamperedToc[
										 static_cast<std::size_t>(Header.TocOffset + 20u)])
				^ 0x01u);
		Expect(!Maho::FAssetPackReader{}.Open(
				   std::span<const std::byte>(TamperedToc.data(), TamperedToc.size())),
			"W1A.4/pack: HARD: a tampered TOC byte is rejected on open (the index is hash-pinned)");

		// 7c) one flipped byte inside the fixed header.
		std::vector<std::byte> TamperedHeader = ImageA;
		TamperedHeader[9] = static_cast<std::byte>(
			static_cast<std::uint8_t>(TamperedHeader[9]) ^ 0x01u);
		Expect(!Maho::FAssetPackReader{}.Open(
				   std::span<const std::byte>(TamperedHeader.data(), TamperedHeader.size())),
			"W1A.4/pack: HARD: a tampered header byte is rejected on open (header FNV-1a 64)");

		// 7d) a truncated image and 7e) a buffer that is not a container at all.
		std::vector<std::byte> Truncated(ImageA.begin(),
			ImageA.begin() + static_cast<std::ptrdiff_t>(ImageA.size() / 2u));
		Expect(!Maho::FAssetPackReader{}.Open(
				   std::span<const std::byte>(Truncated.data(), Truncated.size())),
			"W1A.4/pack: a truncated image is rejected (no out-of-bounds block can be handed out)");
		const std::vector<std::byte> NotAPack = MakeNoisePayload(7u, 4096u);
		Expect(!Maho::FAssetPackReader{}.Open(
				   std::span<const std::byte>(NotAPack.data(), NotAPack.size())),
			"W1A.4/pack: a buffer without the MPAK magic is rejected");
	}

	// ── 8) 4 concurrent readers on the SAME mounted image (the decode-pool usage pattern) ──────────
	{
		constexpr std::size_t KReaderThreads = 4;
		std::atomic<std::size_t> Mismatches{ 0 };
		std::vector<std::thread> Threads;
		Threads.reserve(KReaderThreads);
		for (std::size_t ThreadIndex = 0; ThreadIndex < KReaderThreads; ++ThreadIndex)
		{
			Threads.emplace_back([&Reader, &Fixture, &Mismatches, ThreadIndex]()
			{
				for (std::size_t Index = ThreadIndex; Index < Fixture.size(); Index += KReaderThreads)
				{
					std::vector<std::byte> Payload;
					if (!Reader.ReadAsset(Fixture[Index].Guid, Payload)
						|| !SameBytes(Payload, Fixture[Index].Payload))
					{
						Mismatches.fetch_add(1, std::memory_order_relaxed);
					}
				}
			});
		}
		for (std::thread& Thread : Threads)
		{
			Thread.join();
		}
		Expect(Mismatches.load() == 0,
			"W1A.4/pack: HARD: 4 threads decoding the same image concurrently agree byte for byte");
	}

	Reader.Close();
	Expect(!Reader.IsOpen() && Reader.GetEntryCount() == 0,
		"W1A.4/pack: Close() forgets the image (the reader owns no bytes)");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Suite 2: the SERVICE end to end -- mount, batch async load, stats, corruption, `.masset` coexistence,
// hot reload and unmount, all through `IAssetService` across the DLL boundary.
// ═════════════════════════════════════════════════════════════════════════════════════════════════

inline void TestWave1AAssetPackService()
{
	using namespace PackDetail;

	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetAssetService() == nullptr,
		"W1A.4/service: no IAssetService exists before Asset.dll is installed");

	const std::array<std::string_view, 5> Batch{ "Asset", "Log", "Name", "Paths", "Config" };
	Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("Asset"),
		"W1A.4/service: Asset.dll installed anonymously (no .lib, no cross-plugin import)");
	Expect(Modules.InstalledCount() > 0u,
		"W1A.4/service: the batch really installed the plugins it was asked for");

	Maho::IAssetService* Asset = Maho::GetAssetService();
	Expect(Asset != nullptr, "W1A.4/service: GetAssetService() resolved across the DLL boundary");
	if (Asset == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(Asset->Initialize(), "W1A.4/service: Initialize() started the IO submitter + decode pool");
	{
		const Maho::FAssetIoStats Idle = Asset->GetIoStats();
		Expect(Idle.DecodeWorkerCount >= 2u,
			"W1A.4/service: the decode pool runs >= 2 workers (clamp(hw/2, 2, 4) floor)");
		Expect(Idle.MountedContainerCount == 0 && Idle.DecompressedChunkCount == 0,
			"W1A.4/service: nothing is mounted and nothing was decompressed yet");
	}

	// The runtime codec registration is the SAME call a project plugin makes: `Asset.dll` never learns the
	// C++ type, it just holds this closure and runs it on a decode worker.
	Expect(Asset->RegisterAssetTypeRaw(KWave1APackTypeName, Maho::MakeAssetTypeDesc<FWave1APackAsset>(),
			  &DecodeAsset),
		"W1A.4/service: the runtime codec is registered under the container's type name");

	const std::filesystem::path Scratch     = ResolveScratchDirectory();
	const std::filesystem::path PackPath    = Scratch / "Wave1AAssetPack.mpack";
	const std::filesystem::path CorruptPath = Scratch / "Wave1AAssetPackCorrupt.mpack";
	const std::filesystem::path LoosePath   = Scratch / "Wave1ALoose.masset";

	// ── 1) build + write the 64-asset container (an offline tool's job, done here in-memory) ─────────
	const Maho::FAssetGuid              LooseGuid = Maho::MakeDeterministicGuid("Wave1A/AssetPack/loose");
	const std::vector<FFixFixtureAsset> Fixture   = MakeFixture(LooseGuid);

	Maho::FAssetPackWriter Writer;
	std::uint64_t          RawBytes = 0;
	for (std::size_t Index = 0; Index < Fixture.size(); ++Index)
	{
		(void)Writer.AddAsset(Fixture[Index].Guid, Fixture[Index].TypeName, Fixture[Index].Payload,
			DependenciesFor(Index, LooseGuid));
		RawBytes += static_cast<std::uint64_t>(Fixture[Index].Payload.size());
	}
	std::vector<std::byte> Image;
	Expect(Writer.Build(Image) && WriteFileBytes(PackPath, std::span<const std::byte>(Image.data(), Image.size())),
		"W1A.4/service: the 64-asset .mpack was built and written next to the executable");
	Expect(std::filesystem::exists(PackPath),
		"W1A.4/service: the container file exists on disk");

	std::uint64_t ExpectedChunks = 0;
	for (const FFixFixtureAsset& FixtureAsset : Fixture)
	{
		ExpectedChunks += CountBlocks(static_cast<std::uint64_t>(FixtureAsset.Payload.size()), 65536u);
	}

	// ── 2) mount: ONE read, ONE validated index, every identity published ───────────────────────────
	const std::string PackUtf8 = ToUtf8(PackPath);
	Expect(Asset->MountPackContainer(PackUtf8),
		"W1A.4/service: HARD: the .mpack mounted (header / TOC hash / block table validated)");
	Expect(Asset->MountPackContainer(PackUtf8),
		"W1A.4/service: mounting the same path twice is idempotent (no second read)");
	Expect(Asset->GetIoStats().MountedContainerCount == 1,
		"W1A.4/service: exactly one container is mounted");
	Expect(!Asset->MountPackContainer(ToUtf8(Scratch / "DoesNotExist.mpack")),
		"W1A.4/service: a missing container file is refused, not crashed on");

	{
		Maho::FAssetRegistryEntry PackEntry;
		Expect(Asset->FindRegistryEntry(Fixture.front().Guid, PackEntry),
			"W1A.4/service: HARD: mounting published the identities into the content-root registry");
		Expect(PackEntry.TypeName == KWave1APackTypeName,
			"W1A.4/service: the registry entry carries the container's type name");
		Expect(PackEntry.PhysicalPath.rfind("mpack://", 0) == 0,
			"W1A.4/service: a packed identity is addressed by an `mpack://<container>/<guid>` source path");
		Expect(PackEntry.Dependencies.size() == 1u,
			"W1A.4/service: the TOC's dependency edge survived into the registry entry");
	}

	// ── 3) ONE batch request for all 64 identities ──────────────────────────────────────────────────
	std::vector<Maho::FAssetGuid> Guids;
	Guids.reserve(Fixture.size());
	for (const FFixFixtureAsset& FixtureAsset : Fixture)
	{
		Guids.push_back(FixtureAsset.Guid);
	}

	const Maho::FAssetRequestHandle Request = Asset->RequestLoadBatchAsync(Guids);
	Expect(Request.IsValid(), "W1A.4/service: RequestLoadBatchAsync(64 guids) returned a live request");
	Asset->WaitForAll();

	const Maho::FAssetRequestProgress Progress = Asset->GetRequestProgress(Request);
	Expect(Progress.TotalCount == KWave1AAssetCount && Progress.ReadyCount == KWave1AAssetCount
			&& Progress.FailedCount == 0u && Progress.bComplete && Progress.bSucceeded,
		"W1A.4/service: HARD: the 64-asset batch is 64/64 Ready with 0 failures");

	std::size_t BadPayloads = 0;
	for (const FFixFixtureAsset& FixtureAsset : Fixture)
	{
		const Maho::FAssetHandle Handle = Asset->ResolveGuidHandle(FixtureAsset.Guid);
		const std::shared_ptr<const FWave1APackAsset> Loaded =
			Asset->Get<FWave1APackAsset>(Handle);
		if (Loaded == nullptr
			|| !SameBytes(EncodeAsset(Loaded->Tag, Loaded->Blob), FixtureAsset.Payload))
		{
			++BadPayloads;
		}
	}
	Expect(BadPayloads == 0,
		"W1A.4/service: HARD: all 64 payloads came out of the container byte-identical (lossless)");

	// ── 4) `FAssetIoStats` proves the container path and the CONCURRENCY actually ran ───────────────
	const Maho::FAssetIoStats Stats = Asset->GetIoStats();
	std::printf(
		"[W1A.4/service] io stats: workers=%u peak=%u hits=%llu blocks=%llu stored=%llu raw=%llu "
		"saved=%.2f%%\n",
		Stats.DecodeWorkerCount, Stats.PeakConcurrentDecodes,
		static_cast<unsigned long long>(Stats.ContainerHitCount),
		static_cast<unsigned long long>(Stats.DecompressedChunkCount),
		static_cast<unsigned long long>(Stats.EncodedBytesRead),
		static_cast<unsigned long long>(Stats.RawBytesProduced),
		Stats.GetCompressionSavingRatio() * 100.0);
	Expect(Stats.ContainerHitCount == KWave1AAssetCount,
		"W1A.4/service: every one of the 64 loads was served out of a mounted container");
	Expect(Stats.DecompressedChunkCount == ExpectedChunks,
		"W1A.4/service: the pool decompressed exactly ceil(payload/64KiB) blocks per asset");
	Expect(Stats.RawBytesProduced == RawBytes,
		"W1A.4/service: the decoded byte total is the fixture's raw byte total (nothing dropped / doubled)");
	Expect(Stats.EncodedBytesRead > 0 && Stats.EncodedBytesRead < static_cast<std::uint64_t>(Image.size()),
		"W1A.4/service: the container read less than the whole image (a per-block read, not a bulk copy)");
	Expect(Stats.GetCompressionSavingRatio() >= 0.40,
		"W1A.4/service: HARD: the payload-level compression saving is >= 40%");
	Expect(Stats.PeakConcurrentDecodes >= 2u,
		"W1A.4/service: HARD: more than one decode really ran at the same time (multi-worker pool)");
	Expect(Stats.BatchRequestCount == 1 && Stats.BatchAssetCount == KWave1AAssetCount,
		"W1A.4/service: the batch counters recorded one request over 64 assets");
	Expect(Stats.ContainerMissCount == 0,
		"W1A.4/service: no container read was refused while the image was intact");

	// ── 5) publication order is the SUBMISSION order, not the workers' finishing order ──────────────
	{
		std::uint64_t                          Cursor = 0;
		std::vector<Maho::FAssetLifecycleEvent> Events;
		Asset->ReadLifecycleEvents(Cursor, Events);

		std::vector<Maho::FAssetGuid> LoadedOrder;
		for (const Maho::FAssetLifecycleEvent& Event : Events)
		{
			if (Event.Type == Maho::EAssetLifecycleEventType::Loaded)
			{
				LoadedOrder.push_back(Event.Guid);
			}
		}
		Expect(LoadedOrder.size() == KWave1AAssetCount,
			"W1A.4/service: exactly 64 Loaded events were published for the batch");
		Expect(LoadedOrder == Guids,
			"W1A.4/service: HARD: the 64 Loaded events are published in the SUBMITTED order "
			"(the mailbox is deterministically re-sorted, not worker-ordered)");
	}

	// ── 6) a second batch over resident assets reads ZERO container bytes ───────────────────────────
	{
		const std::uint64_t Before = Asset->GetIoStats().ContainerHitCount;
		const Maho::FAssetRequestHandle Repeat = Asset->RequestLoadBatchAsync(Guids);
		Expect(Repeat.IsValid(), "W1A.4/service: a repeated batch is accepted");
		Asset->WaitForAll();
		Expect(Asset->GetRequestProgress(Repeat).ReadyCount == KWave1AAssetCount,
			"W1A.4/service: the repeated batch finds every asset resident");
		Expect(Asset->GetIoStats().ContainerHitCount == Before,
			"W1A.4/service: HARD: a batch over resident assets performs NO second container read");
		Expect(Asset->ReleaseLoadRequest(Repeat),
			"W1A.4/service: the repeated request released its own pins");
	}

	// ── 7) a CORRUPT pack mounts (its tables are intact) but refuses every load ─────────────────────
	{
		Maho::FAssetPackWriter CorruptWriter;
		std::vector<Maho::FAssetGuid> CorruptGuids;
		for (std::uint32_t Index = 0; Index < 4u; ++Index)
		{
			const Maho::FAssetGuid Guid = Maho::MakeDeterministicGuid(
				"Wave1A/AssetPack/corrupt/" + std::to_string(Index));
			CorruptGuids.push_back(Guid);
			(void)CorruptWriter.AddAsset(Guid, KWave1APackTypeName,
				EncodeAsset("corrupt-" + std::to_string(Index), MakeGridPayload(Index, 1024u)));
		}
		std::vector<std::byte> CorruptImage;
		Expect(CorruptWriter.Build(CorruptImage),
			"W1A.4/service: the corruption fixture pack was built");

		Maho::FAssetPackReader Probe;
		Expect(Probe.Open(std::span<const std::byte>(CorruptImage.data(), CorruptImage.size())),
			"W1A.4/service: the corruption fixture pack validates before it is damaged");
		Expect(Probe.GetChunkCount() == 4u,
			"W1A.4/service: the corruption fixture holds one block per asset (4 blocks)");

		// Damage EVERY block (one byte in the middle of each): the point is that no damaged block can ever
		// become a payload, so a single spared block would make the assertion below vacuous.
		for (std::uint32_t ChunkIndex = 0; ChunkIndex < Probe.GetChunkCount(); ++ChunkIndex)
		{
			Maho::FAssetPackChunkDesc Desc;
			if (!Probe.GetChunkDesc(ChunkIndex, Desc))
			{
				continue;
			}
			const std::size_t Target
				= static_cast<std::size_t>(Desc.DataOffset + static_cast<std::uint64_t>(Desc.EncodedBytes / 2u));
			CorruptImage[Target] = static_cast<std::byte>(
				static_cast<std::uint8_t>(CorruptImage[Target]) ^ 0xFFu);
		}
		Expect(!Probe.ValidateAllChunks(),
			"W1A.4/service: the damaged image fails its own block verification (FNV-1a 64)");

		Expect(WriteFileBytes(CorruptPath, std::span<const std::byte>(CorruptImage.data(), CorruptImage.size())),
			"W1A.4/service: the damaged container was written to disk");

		const std::string CorruptUtf8 = ToUtf8(CorruptPath);
		Expect(Asset->MountPackContainer(CorruptUtf8),
			"W1A.4/service: a pack whose damage is inside a block still mounts (the index is intact)");
		Expect(Asset->GetIoStats().MountedContainerCount == 2,
			"W1A.4/service: two containers are mounted at this point");

		const Maho::FAssetRequestHandle CorruptRequest = Asset->RequestLoadBatchAsync(CorruptGuids);
		Expect(CorruptRequest.IsValid(),
			"W1A.4/service: the batch over the damaged container was accepted");
		Asset->WaitForAll();

		const Maho::FAssetRequestProgress CorruptProgress = Asset->GetRequestProgress(CorruptRequest);
		Expect(CorruptProgress.ReadyCount == 0u && CorruptProgress.FailedCount == 4u
				&& CorruptProgress.bComplete,
			"W1A.4/service: HARD: every load out of the damaged block reports FAILED (never Ready)");

		std::size_t BadBlockPayloads = 0;
		for (const Maho::FAssetGuid& Guid : CorruptGuids)
		{
			if (Asset->Get<FWave1APackAsset>(Asset->ResolveGuidHandle(Guid)) != nullptr)
			{
				++BadBlockPayloads;
			}
		}
		Expect(BadBlockPayloads == 0,
			"W1A.4/service: HARD: a rejected block never becomes a payload (no garbage is handed out)");
		Expect(Asset->GetIoStats().ContainerMissCount >= 4,
			"W1A.4/service: the refused block reads are counted in `ContainerMissCount`");

		(void)Asset->ReleaseLoadRequest(CorruptRequest);
		Expect(Asset->UnmountPackContainer(CorruptUtf8),
			"W1A.4/service: the damaged container was unmounted cleanly");
		Expect(Asset->GetIoStats().MountedContainerCount == 1,
			"W1A.4/service: only the good container remains mounted");
	}

	// ── 8) `.masset` coexistence: a loose asset still imports AND a packed asset can depend on it ────
	{
		const std::vector<std::byte> LoosePayload
			= EncodeAsset("loose-masset", MakeGridPayload(999u, 512u));
		Maho::FMassetHeader LooseHeader;
		LooseHeader.Guid     = LooseGuid;
		LooseHeader.TypeName = std::string(KWave1APackTypeName);

		const Maho::FAssetExportHandle LooseExport
			= Asset->ExportMassetRawAsync(ToUtf8(LoosePath), LooseHeader, LoosePayload);
		Expect(LooseExport.IsValid(), "W1A.4/service: the loose .masset export was queued");
		Asset->WaitForAll();
		Expect(Asset->GetExportState(LooseExport) == Maho::EAssetExportState::Succeeded
				&& std::filesystem::exists(LoosePath),
			"W1A.4/service: the loose .masset was written (hot-reload / legacy path untouched)");
		Expect(Asset->ScanContentRoot(ToUtf8(Scratch)) >= 1u,
			"W1A.4/service: the loose .masset is still indexed by ScanContentRoot (header-only read)");

		// The packed asset #0 declares a dependency on the loose identity: ONE request, TWO sources.
		const std::span<const Maho::FAssetGuid> RootSpan(&Fixture.front().Guid, 1u);
		const Maho::FAssetRequestHandle   ClosureRequest = Asset->RequestLoadAsync(RootSpan);
		Expect(ClosureRequest.IsValid(),
			"W1A.4/service: RequestLoadAsync opened a closure over the packed root");
		Asset->WaitForAll();

		const Maho::FAssetRequestProgress ClosureProgress = Asset->GetRequestProgress(ClosureRequest);
		Expect(ClosureProgress.TotalCount == 2u && ClosureProgress.ReadyCount == 2u
				&& ClosureProgress.bSucceeded,
			"W1A.4/service: HARD: the closure resolved BOTH sources -- a packed asset and its loose "
			".masset dependency (the registry is one index over both)");

		const std::shared_ptr<const FWave1APackAsset> Loose
			= Asset->Get<FWave1APackAsset>(Asset->ResolveGuidHandle(LooseGuid));
		Expect(Loose != nullptr && Loose->Tag == "loose-masset",
			"W1A.4/service: the loose asset's payload came back through the same runtime codec");
		Expect(Asset->ReleaseLoadRequest(ClosureRequest),
			"W1A.4/service: the closure request released its pins");
	}

	// ── 9) a packed asset hot-reloads through its container ────────────────────────────────────────
	const Maho::FAssetHandle PackedHandle = Asset->ResolveGuidHandle(Fixture[3].Guid);
	Expect(PackedHandle.IsValid(),
		"W1A.4/service: the packed asset has a live handle to hot-reload");
	{
		std::uint64_t                          Before = 0;
		std::vector<Maho::FAssetLifecycleEvent> Drained;
		Asset->ReadLifecycleEvents(Before, Drained);

		Expect(Asset->ReloadAssetAsync(PackedHandle),
			"W1A.4/service: HARD: a packed asset hot-reloads (re-read out of the container)");
		Asset->WaitForAll();
		Expect(Asset->GetState(PackedHandle) == Maho::EAssetLoadState::Ready,
			"W1A.4/service: the reloaded packed asset is Ready again");

		std::uint64_t                          After = 0;
		std::vector<Maho::FAssetLifecycleEvent> Reloaded;
		Asset->ReadLifecycleEvents(After, Reloaded);
		std::size_t ReloadedEvents = 0;
		for (const Maho::FAssetLifecycleEvent& Event : Reloaded)
		{
			if (Event.Type == Maho::EAssetLifecycleEventType::Reloaded && Event.Guid == Fixture[3].Guid)
			{
				++ReloadedEvents;
			}
		}
		Expect(ReloadedEvents == 1u,
			"W1A.4/service: exactly one `Reloaded` event was published for the packed slot");

		const std::shared_ptr<const FWave1APackAsset> StillExact = Asset->Get<FWave1APackAsset>(PackedHandle);
		Expect(StillExact != nullptr
				&& SameBytes(EncodeAsset(StillExact->Tag, StillExact->Blob), Fixture[3].Payload),
			"W1A.4/service: the reloaded payload is byte-identical to the packed original");
	}

	// ── 10) unmount withdraws the identities, and a reload degrades without destroying the payload ───
	{
		Expect(Asset->UnmountPackContainer(PackUtf8),
			"W1A.4/service: the good container was unmounted");
		Expect(!Asset->UnmountPackContainer(PackUtf8),
			"W1A.4/service: a second unmount of the same path reports it is gone");
		Expect(Asset->GetIoStats().MountedContainerCount == 0,
			"W1A.4/service: no container is mounted any more");

		Maho::FAssetRegistryEntry Withdrawn;
		Expect(!Asset->FindRegistryEntry(Fixture[5].Guid, Withdrawn),
			"W1A.4/service: HARD: unmounting withdraws the identities it published (no stale index)");
		Expect(Asset->FindRegistryEntry(LooseGuid, Withdrawn),
			"W1A.4/service: the loose .masset's identity is untouched by the unmount");

		Expect(Asset->ReloadAssetAsync(PackedHandle),
			"W1A.4/service: a reload of the now-unmounted pack asset is still queued (honest failure path)");
		Asset->WaitForAll();
		Expect(Asset->GetState(PackedHandle) == Maho::EAssetLoadState::Ready,
			"W1A.4/service: HARD: a failed reload keeps the OLD payload (a frame never sees the asset vanish)");
		const std::shared_ptr<const FWave1APackAsset> Survived = Asset->Get<FWave1APackAsset>(PackedHandle);
		Expect(Survived != nullptr && Survived->Tag == Fixture[3].Tag,
			"W1A.4/service: the resident payload of the unmounted asset is still readable");
	}

	// ── 11) teardown ───────────────────────────────────────────────────────────────────────────────
	Expect(Asset->ReleaseLoadRequest(Request), "W1A.4/service: the original batch released its pins");
	Expect(Asset->UnregisterAssetType(KWave1APackTypeName),
		"W1A.4/service: the runtime codec was unregistered (the documented unload order)");
	Asset->Shutdown();
	Expect(Asset->GetIoStats().DecodeWorkerCount == 0u && Asset->GetIoStats().MountedContainerCount == 0u,
		"W1A.4/service: Shutdown joined the decode workers and dropped every mounted image");

	Modules.UninstallAll();
	Expect(Maho::GetAssetService() == nullptr && Modules.InstalledCount() == 0,
		"W1A.4/service: UninstallAll withdrew IAssetService -- zero dangling service pointers");
}

// ═════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point: `Main.cpp` calls it from `main()` (one line, right after the Wave B physics suite).
// ═════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave1AAssetPackTests()
{
	std::printf("[W1A.4] .mpack container + decode-pool acceptance suite starting "
				"(previous checks=%d failures=%d)\n",
		GChecks, GFailures);
	std::fflush(stdout);

	TestWave1AAssetPackContainer();
	std::printf("[W1A.4] container suite done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	TestWave1AAssetPackService();
	std::printf("[W1A.4] service suite done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);

	std::printf("[W1A.4] asset pack acceptance suite finished (checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave1AAsset

