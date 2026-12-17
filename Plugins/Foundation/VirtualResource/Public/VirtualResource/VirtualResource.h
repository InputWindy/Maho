/// @file Deterministic offline page packing and range-only runtime reads.
#pragma once

#include <VirtualResource/VirtualResourceFormat.h>
#include <VFS/IVFS.h>

#include <filesystem>
#include <fstream>
#include <functional>
#include <tuple>

namespace Maho
{
namespace VirtualResourceDetail
{
inline void WriteDirectory(const FVirtualResourceDirectory& Dir, std::uint64_t Edges,
	std::span<const std::byte> Metadata, std::vector<std::byte>& Out)
{
	AppendU32(Out, Dir.Identity.ProducerType);
	AppendU32(Out, Dir.Identity.ProducerVersion);
	AppendHash(Out, Dir.Identity.BuildKey);
	AppendU64(Out, Metadata.size());
	AppendU32(Out, static_cast<std::uint32_t>(Dir.Chunks.size()));
	AppendU32(Out, static_cast<std::uint32_t>(Dir.Pages.size()));
	AppendU64(Out, Edges);
	for (const auto& Chunk : Dir.Chunks)
	{
		AppendU64(Out, Chunk.Id);
		AppendU64(Out, Chunk.FileOffset);
		AppendU64(Out, Chunk.StoredBytes);
		AppendU32(Out, Chunk.FirstPage);
		AppendU32(Out, Chunk.PageCount);
		AppendHash(Out, Chunk.StoredHash);
	}
	for (const auto& Page : Dir.Pages)
	{
		AppendU64(Out, Page.Id);
		AppendU64(Out, Page.ChunkOffset);
		AppendU64(Out, Page.LogicalBytes);
		AppendU64(Out, Page.StoredBytes);
		AppendU64(Out, Page.GpuBytes);
		AppendU32(Out, static_cast<std::uint32_t>(Page.CompressionType));
		AppendU32(Out, static_cast<std::uint32_t>(Page.Dependencies.size()));
		AppendHash(Out, Page.StoredHash);
		AppendHash(Out, Page.LogicalHash);
		for (const auto Id : Page.Dependencies)
		{
			AppendU64(Out, Id);
		}
	}
	Out.insert(Out.end(), Metadata.begin(), Metadata.end());
}

[[nodiscard]] inline bool DecodePage(const FVirtualPage& Page, std::span<const std::byte> Stored,
	std::vector<std::byte>& Out)
{
	if (Stored.size() != Page.StoredBytes || ComputeSha256(Stored) != Page.StoredHash)
	{
		return false;
	}
	if (Page.CompressionType == EAssetPackCompressionType::None)
	{
		Out.assign(Stored.begin(), Stored.end()); // Equal hashes proved by ParseDirectory.
		return true;
	}
	return AssetPackDetail::FastLzDecompress(Stored, static_cast<std::size_t>(Page.LogicalBytes), Out)
		&& ComputeSha256(Out) == Page.LogicalHash;
}
} // namespace VirtualResourceDetail

/// Offline only. Canonical chunk, page and dependency order makes worker completion order irrelevant.
/// A failed build leaves Out untouched.
[[nodiscard]] inline bool BuildVirtualResource(const FVirtualResourceBuild& Build,
	std::vector<std::byte>& Out, const FVirtualResourceLimits& Limits = {})
{
	using namespace VirtualResourceDetail;
	std::uint64_t DirectoryBytes = 0;
	if (!Build.Identity.IsValid()
		|| !DirectorySize(1, Build.Pages.size(), 0, Build.Metadata.size(), Limits, DirectoryBytes))
	{
		return false;
	}
	std::vector<const FVirtualPageInput*> Sorted;
	Sorted.reserve(Build.Pages.size());
	std::uint64_t Edges = 0;
	for (const auto& Input : Build.Pages)
	{
		if (Input.Payload.empty() || Input.Payload.size() > Limits.MaxPageBytes
			|| !Input.GpuBytes || Input.GpuBytes > Limits.MaxGpuPageBytes
			|| Input.Dependencies.size() >= Build.Pages.size()
			|| !CheckedAdd(Edges, Input.Dependencies.size(), Edges))
		{
			return false;
		}
		Sorted.push_back(&Input);
	}
	std::sort(Sorted.begin(), Sorted.end(), [](const auto* A, const auto* B)
	{
		return std::tie(A->ChunkId, A->Id) < std::tie(B->ChunkId, B->Id);
	});
	std::uint64_t ChunkCount = 1;
	for (std::size_t Index = 1; Index < Sorted.size(); ++Index)
	{
		if (Sorted[Index - 1]->ChunkId != Sorted[Index]->ChunkId)
		{
			++ChunkCount;
		}
	}
	std::uint64_t PayloadStart = 0;
	std::vector<std::byte> Image;
	if (!DirectorySize(ChunkCount, Sorted.size(), Edges, Build.Metadata.size(), Limits, DirectoryBytes)
		|| !CheckedAdd(KHeaderBytes, DirectoryBytes, PayloadStart) || PayloadStart > Image.max_size())
	{
		return false;
	}

	FVirtualResourceDirectory Dir;
	Dir.Identity = Build.Identity;
	Dir.Pages.reserve(Sorted.size());
	Dir.Chunks.reserve(static_cast<std::size_t>(ChunkCount));
	Image.resize(static_cast<std::size_t>(PayloadStart));
	std::vector<std::byte> Encoded;
	while (Dir.Pages.size() < Sorted.size())
	{
		auto& Chunk = Dir.Chunks.emplace_back();
		Chunk.Id = Sorted[Dir.Pages.size()]->ChunkId;
		Chunk.FileOffset = Image.size();
		Chunk.FirstPage = static_cast<std::uint32_t>(Dir.Pages.size());
		std::uint64_t Logical = 0;
		while (Dir.Pages.size() < Sorted.size() && Sorted[Dir.Pages.size()]->ChunkId == Chunk.Id)
		{
			const auto& Input = *Sorted[Dir.Pages.size()];
			if (!CheckedAdd(Logical, Input.Payload.size(), Logical) || Logical > Limits.MaxChunkBytes)
			{
				return false;
			}
			auto& Page = Dir.Pages.emplace_back();
			Page.Id = Input.Id;
			Page.ChunkOffset = Image.size() - Chunk.FileOffset;
			Page.Dependencies = Input.Dependencies;
			std::sort(Page.Dependencies.begin(), Page.Dependencies.end());
			Page.GpuBytes = Input.GpuBytes;
			Page.LogicalBytes = Input.Payload.size();
			Page.LogicalHash = ComputeSha256(Input.Payload);

			auto Stored = Input.Payload;
			if (AssetPackDetail::FastLzCompress(Input.Payload, Encoded) && Encoded.size() < Stored.size())
			{
				Page.CompressionType = EAssetPackCompressionType::FastLz;
				Stored = Encoded;
			}
			if (Stored.size() > Image.max_size() - Image.size())
			{
				return false;
			}
			Page.StoredBytes = Stored.size();
			Page.StoredHash = Stored.size() == Input.Payload.size() ? Page.LogicalHash : ComputeSha256(Stored);
			Image.insert(Image.end(), Stored.begin(), Stored.end());
			++Chunk.PageCount;
		}
		Chunk.StoredBytes = Image.size() - Chunk.FileOffset;
		Chunk.StoredHash = ComputeSha256(std::span<const std::byte>(Image).subspan(
			static_cast<std::size_t>(Chunk.FileOffset)));
	}
	if (!IndexDependencies(Dir))
	{
		return false;
	}
	std::vector<std::byte> Prefix;
	Prefix.reserve(static_cast<std::size_t>(PayloadStart));
	AppendU32(Prefix, KMagic);
	AppendU32(Prefix, KVersion);
	AppendU64(Prefix, Image.size());
	AppendU64(Prefix, DirectoryBytes);
	const auto HashOffset = Prefix.size();
	Prefix.resize(KHeaderBytes);
	WriteDirectory(Dir, Edges, Build.Metadata, Prefix);
	if (Prefix.size() != PayloadStart)
	{
		return false;
	}
	const auto Digest = ComputeSha256(std::span<const std::byte>(Prefix).subspan(KHeaderBytes));
	std::vector<std::byte> HashBytes;
	AppendHash(HashBytes, Digest);
	std::copy(HashBytes.begin(), HashBytes.end(), Prefix.begin() + static_cast<std::ptrdiff_t>(HashOffset));
	std::copy(Prefix.begin(), Prefix.end(), Image.begin());
	Out = std::move(Image);
	return true;
}

/// Generated object name shared by offline publication and runtime VFS resolution.
[[nodiscard]] inline std::string VirtualResourcePath(const FVirtualResourceId& Identity)
{
	if (!Identity.IsValid()) return {};
	const auto Key = Identity.BuildKey.ToHexString();
	return "mvrs-" + std::to_string(VirtualResourceDetail::KVersion)
		+ "/" + std::to_string(Identity.ProducerType) + "/" + std::to_string(Identity.ProducerVersion)
		+ "/" + Key.substr(0, 2) + "/" + Key + ".mvrs";
}

struct FVirtualPageData
{
	std::uint64_t Id = 0;
	std::vector<std::byte> Bytes;
};

/// Optional per-operation evidence. Count only bytes returned by successful range reads,
/// prior to decompression. The reader never captures the observer or grows a global log.
struct FVirtualReadRange
{
	std::uint64_t Offset;
	std::size_t Bytes;
};
using FVirtualReadTrace = std::vector<FVirtualReadRange>;

/// An open reader is immutable during concurrent reads. Close or replace only after joining readers.
/// Only the header and authenticated directory are fetched by Open. A failed reopen closes the reader.
class FVirtualResourceReader
{
public:
	[[nodiscard]] bool Open(FVFSRangeSource Source, FVirtualResourceId Expected,
		const FVirtualResourceLimits& Limits = {}, FVirtualReadTrace* Trace = nullptr)
	{
		const auto FileBytes = Source.GetSize();
		return OpenSource(FileBytes, Expected, Limits,
			[Source = std::move(Source)](auto Offset, auto Count, auto& Out)
			{
				return Source.ReadExact(Offset, Count, Out);
			}, Trace);
	}

	/// Physical cache files are also available to offline producers with no VFS module installed.
	[[nodiscard]] bool OpenPhysical(const std::filesystem::path& Path, FVirtualResourceId Expected,
		const FVirtualResourceLimits& Limits = {})
	{
		std::error_code Error;
		const auto FileBytes = std::filesystem::file_size(Path, Error);
		if (Error || FileBytes > static_cast<std::uint64_t>((std::numeric_limits<std::streamoff>::max)()))
		{
			*this = {};
			return false;
		}
		return OpenSource(FileBytes, Expected, Limits, [Path, FileBytes](auto Offset, auto Count, auto& Out)
		{
			std::ifstream File(Path, std::ios::binary | std::ios::ate);
			if (!File || File.tellg() != static_cast<std::streamoff>(FileBytes)
				|| Offset > FileBytes || Count > FileBytes - Offset)
			{
				return false;
			}
			Out.resize(Count);
			File.seekg(static_cast<std::streamoff>(Offset));
			return static_cast<bool>(File.read(reinterpret_cast<char*>(Out.data()), static_cast<std::streamsize>(Count)));
		});
	}

	[[nodiscard]] const FVirtualResourceDirectory* GetDirectory() const noexcept
	{
		return Read ? &Directory : nullptr;
	}

	[[nodiscard]] bool ReadPage(std::uint64_t Id, std::vector<std::byte>& Out,
		FVirtualReadTrace* Trace = nullptr) const
	{
		Out.clear();
		const auto* Page = Directory.FindPage(Id);
		if (!Read || !Page)
		{
			return false;
		}
		const auto& Chunk = Directory.Chunks[Page->ChunkIndex];
		std::vector<std::byte> Stored;
		std::vector<std::byte> Logical;
		if (!ReadRange(Read, Chunk.FileOffset + Page->ChunkOffset, static_cast<std::size_t>(Page->StoredBytes), Stored, Trace)
			|| !VirtualResourceDetail::DecodePage(*Page, Stored, Logical))
		{
			return false;
		}
		Out = std::move(Logical);
		return true;
	}

	/// Exactly one range, published only after both the chunk and all decoded pages verify.
	[[nodiscard]] bool ReadChunk(std::uint64_t Id, std::vector<FVirtualPageData>& Out) const
	{
		Out.clear();
		const auto& Chunks = Directory.Chunks;
		const auto It = std::lower_bound(Chunks.begin(), Chunks.end(), Id,
			[](const auto& Chunk, auto Key) { return Chunk.Id < Key; });
		if (!Read || It == Chunks.end() || It->Id != Id)
		{
			return false;
		}
		std::vector<std::byte> Stored;
		if (!Read(It->FileOffset, static_cast<std::size_t>(It->StoredBytes), Stored)
			|| ComputeSha256(Stored) != It->StoredHash)
		{
			return false;
		}
		std::vector<FVirtualPageData> Pages(It->PageCount);
		for (std::uint32_t Index = 0; Index < It->PageCount; ++Index)
		{
			const auto& Page = Directory.Pages[It->FirstPage + Index];
			Pages[Index].Id = Page.Id;
			const auto Bytes = std::span<const std::byte>(Stored).subspan(
				static_cast<std::size_t>(Page.ChunkOffset), static_cast<std::size_t>(Page.StoredBytes));
			if (!VirtualResourceDetail::DecodePage(Page, Bytes, Pages[Index].Bytes))
			{
				return false;
			}
		}
		Out = std::move(Pages);
		return true;
	}

	/// Full verification is explicit and belongs to offline publication / cache validation.
	[[nodiscard]] bool VerifyAll() const
	{
		std::vector<FVirtualPageData> Batch;
		for (const auto& Chunk : Directory.Chunks)
		{
			if (!ReadChunk(Chunk.Id, Batch))
			{
				return false;
			}
		}
		return static_cast<bool>(Read);
	}

private:
	using FRead = std::function<bool(std::uint64_t, std::size_t, std::vector<std::byte>&)>;
	FRead Read;
	FVirtualResourceDirectory Directory;

	[[nodiscard]] static bool ReadRange(const FRead& Source, std::uint64_t Offset, std::size_t Count,
		std::vector<std::byte>& Out, FVirtualReadTrace* Trace)
	{
		if (!Source(Offset, Count, Out)) return false;
		if (Trace) Trace->push_back({ Offset, Out.size() });
		return true;
	}

	[[nodiscard]] bool OpenSource(std::uint64_t FileBytes, FVirtualResourceId Expected,
		const FVirtualResourceLimits& Limits, FRead Source, FVirtualReadTrace* Trace = nullptr)
	{
		using namespace VirtualResourceDetail;
		*this = {};
		std::vector<std::byte> Header;
		if (!Expected.IsValid() || FileBytes < KHeaderBytes || !ReadRange(Source, 0, KHeaderBytes, Header, Trace))
		{
			return false;
		}
		FByteReader Cursor(Header);
		std::uint32_t Magic = 0;
		std::uint32_t Version = 0;
		std::uint64_t Size = 0;
		std::uint64_t IndexBytes = 0;
		FVirtualResourceDirectory Candidate;
		if (!Cursor.ReadU32(Magic) || Magic != KMagic || !Cursor.ReadU32(Version) || Version != KVersion
			|| !Cursor.ReadU64(Size) || Size != FileBytes || !Cursor.ReadU64(IndexBytes)
			|| IndexBytes < KDirectoryPrefixBytes || IndexBytes > FileBytes - KHeaderBytes
			|| IndexBytes > Limits.MaxDirectoryBytes || !ReadHash(Cursor, Candidate.DirectoryHash))
		{
			return false;
		}
		std::vector<std::byte> Bytes;
		if (!ReadRange(Source, KHeaderBytes, static_cast<std::size_t>(IndexBytes), Bytes, Trace)
			|| ComputeSha256(Bytes) != Candidate.DirectoryHash
			|| !ParseDirectory(Bytes, FileBytes, Expected, Limits, Candidate))
		{
			return false;
		}
		Directory = std::move(Candidate);
		Read = std::move(Source);
		return true;
	}
};
} // namespace Maho
