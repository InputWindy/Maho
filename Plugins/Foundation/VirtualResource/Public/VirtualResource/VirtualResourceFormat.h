/// @file Versioned, producer-neutral page directory. See docs/ue_distill/VirtualResourceStorage.md.
#pragma once

#include <Asset/AssetPackContainer.h>
#include <BinaryData/ByteStream.h>
#include <BinaryData/Checked.h>
#include <BinaryData/ContentHash.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <utility>
#include <vector>

namespace Maho
{

/// BuildKey is the caller's domain-separated derived key, including producer version and settings.
struct FVirtualResourceId
{
	std::uint32_t ProducerType = 0;
	std::uint32_t ProducerVersion = 0;
	FContentHash256 BuildKey;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return ProducerType != 0 && ProducerVersion != 0 && BuildKey.IsValid();
	}
	[[nodiscard]] bool operator==(const FVirtualResourceId&) const noexcept = default;
};

/// Application budgets, checked before allocation. A whole-chunk read holds the stored chunk and
/// the decoded pages. Each of those buffers is independently bounded by MaxChunkBytes.
struct FVirtualResourceLimits
{
	std::uint64_t MaxDirectoryBytes = 64ull << 20;
	std::uint64_t MaxChunkBytes = 256ull << 20;
	std::uint64_t MaxPageBytes = 64ull << 20;
	std::uint64_t MaxGpuPageBytes = 256ull << 20;
};

struct FVirtualPageInput
{
	std::uint64_t Id = 0; ///< Producer-defined, stable, unique within the resource. Zero is legal.
	std::uint64_t ChunkId = 0;
	std::uint64_t GpuBytes = 0;
	std::span<const std::byte> Payload; ///< Borrowed logical bytes, before storage compression.
	std::vector<std::uint64_t> Dependencies;
};

struct FVirtualResourceBuild
{
	FVirtualResourceId Identity;
	std::span<const std::byte> Metadata; ///< Opaque producer directory, e.g. hierarchy or tile map.
	std::vector<FVirtualPageInput> Pages;
};

struct FVirtualPage
{
	std::uint64_t Id = 0;
	std::uint64_t ChunkOffset = 0;
	std::uint64_t LogicalBytes = 0;
	std::uint64_t StoredBytes = 0;
	std::uint64_t GpuBytes = 0;
	EAssetPackCompressionType CompressionType = EAssetPackCompressionType::None;
	FContentHash256 StoredHash;
	FContentHash256 LogicalHash;
	std::vector<std::uint64_t> Dependencies;
	std::uint32_t ChunkIndex = 0; ///< Derived from the enclosing chunk on open.
};

struct FVirtualChunk
{
	std::uint64_t Id = 0;
	std::uint64_t FileOffset = 0;
	std::uint64_t StoredBytes = 0;
	std::uint32_t FirstPage = 0;
	std::uint32_t PageCount = 0;
	FContentHash256 StoredHash;
};

struct FVirtualResourceDirectory
{
	FVirtualResourceId Identity;
	FContentHash256 DirectoryHash;
	std::vector<std::byte> Metadata;
	std::vector<FVirtualChunk> Chunks;
	std::vector<FVirtualPage> Pages; ///< Physical order (chunk then page ID).
	std::vector<std::uint32_t> PageOrder; ///< Logical ID order, independent of packing.

	[[nodiscard]] const FVirtualPage* FindPage(std::uint64_t Id) const noexcept
	{
		const auto It = std::lower_bound(PageOrder.begin(), PageOrder.end(), Id,
			[this](std::uint32_t Index, std::uint64_t Key) { return Pages[Index].Id < Key; });
		return It != PageOrder.end() && Pages[*It].Id == Id ? &Pages[*It] : nullptr;
	}
};

namespace VirtualResourceDetail
{
// External format. All integers, including the four SHA words in digest order, are little endian.
// Header = magic, version, file length, directory length, SHA-256(directory).
// Directory = producer type/version, build key, metadata length, chunk/page/dependency counts,
// chunk table, pages each followed by dependency IDs, then the opaque metadata.
// Payload = concatenated chunks with independently compressed pages, no gaps or aliases.
inline constexpr std::uint32_t KMagic = 0x5352564Du; // MVRS
inline constexpr std::uint32_t KVersion = 1;
inline constexpr std::uint64_t KHeaderBytes = 56; // 外部格式 MVRS v1 file header
inline constexpr std::uint64_t KDirectoryPrefixBytes = 64; // 外部格式 MVRS v1 index prefix
inline constexpr std::uint64_t KChunkBytes = 64; // 外部格式 MVRS v1 chunk record
inline constexpr std::uint64_t KPageBytes = 112; // 外部格式 MVRS v1 page before dependency IDs

using BinaryData::AppendU32;
using BinaryData::AppendU64;
using BinaryData::CheckedAdd;
using BinaryData::CheckedMultiply;
using BinaryData::FByteReader;

inline void AppendHash(std::vector<std::byte>& Out, const FContentHash256& Hash)
{
	for (const auto Word : Hash.Words)
	{
		AppendU64(Out, Word);
	}
}

[[nodiscard]] inline bool ReadHash(FByteReader& Reader, FContentHash256& Hash)
{
	for (auto& Word : Hash.Words)
	{
		if (!Reader.ReadU64(Word))
		{
			return false;
		}
	}
	return Hash.IsValid();
}

[[nodiscard]] inline bool DirectorySize(std::uint64_t Chunks, std::uint64_t Pages,
	std::uint64_t Edges, std::uint64_t MetadataBytes, const FVirtualResourceLimits& Limits,
	std::uint64_t& Size)
{
	std::uint64_t Bytes = 0;
	return Chunks > 0 && Pages >= Chunks && Pages <= (std::numeric_limits<std::uint32_t>::max)()
		&& CheckedAdd(KDirectoryPrefixBytes, MetadataBytes, Size)
		&& CheckedMultiply(Chunks, KChunkBytes, Bytes) && CheckedAdd(Size, Bytes, Size)
		&& CheckedMultiply(Pages, KPageBytes, Bytes) && CheckedAdd(Size, Bytes, Size)
		&& CheckedMultiply(Edges, 8, Bytes) && CheckedAdd(Size, Bytes, Size)
		&& Size <= Limits.MaxDirectoryBytes;
}

[[nodiscard]] inline bool IndexDependencies(FVirtualResourceDirectory& Directory)
{
	const auto& Pages = Directory.Pages;
	auto& Order = Directory.PageOrder;
	Order.resize(Pages.size());
	for (std::size_t Index = 0; Index < Pages.size(); ++Index)
	{
		Order[Index] = static_cast<std::uint32_t>(Index);
	}
	std::sort(Order.begin(), Order.end(), [&](auto A, auto B) { return Pages[A].Id < Pages[B].Id; });
	for (std::size_t Index = 1; Index < Order.size(); ++Index)
	{
		if (Pages[Order[Index - 1]].Id == Pages[Order[Index]].Id)
		{
			return false;
		}
	}

	// Kahn's algorithm on child -> prerequisite edges. Count users instead of building a second
	// adjacency list. A deep chain in an untrusted file must never recurse on the native stack.
	std::vector<std::uint32_t> Users(Pages.size(), 0);
	for (const auto& Page : Pages)
	{
		const auto& Deps = Page.Dependencies;
		for (std::size_t Index = 0; Index < Deps.size(); ++Index)
		{
			const auto* Parent = Directory.FindPage(Deps[Index]);
			if (!Parent || (Index > 0 && Deps[Index - 1] >= Deps[Index]))
			{
				return false;
			}
			++Users[static_cast<std::size_t>(Parent - Pages.data())];
		}
	}
	std::vector<std::uint32_t> Ready;
	for (const auto Index : Order)
	{
		if (Users[Index] == 0)
		{
			Ready.push_back(Index);
		}
	}
	for (std::size_t Next = 0; Next < Ready.size(); ++Next)
	{
		for (const auto Id : Pages[Ready[Next]].Dependencies)
		{
			const auto Parent = static_cast<std::uint32_t>(Directory.FindPage(Id) - Pages.data());
			if (--Users[Parent] == 0)
			{
				Ready.push_back(Parent);
			}
		}
	}
	return Ready.size() == Pages.size();
}

[[nodiscard]] inline bool ParseDirectory(std::span<const std::byte> Bytes, std::uint64_t FileBytes,
	const FVirtualResourceId& Expected, const FVirtualResourceLimits& Limits, FVirtualResourceDirectory& Dir)
{
	FByteReader Reader(Bytes);
	std::uint64_t MetadataBytes = 0;
	std::uint64_t Edges = 0;
	std::uint64_t ExpectedSize = 0;
	std::uint32_t Chunks = 0;
	std::uint32_t Pages = 0;
	if (!Reader.ReadU32(Dir.Identity.ProducerType) || !Reader.ReadU32(Dir.Identity.ProducerVersion)
		|| !ReadHash(Reader, Dir.Identity.BuildKey) || Dir.Identity != Expected
		|| !Reader.ReadU64(MetadataBytes) || !Reader.ReadU32(Chunks) || !Reader.ReadU32(Pages)
		|| !Reader.ReadU64(Edges) || !DirectorySize(Chunks, Pages, Edges, MetadataBytes, Limits, ExpectedSize)
		|| ExpectedSize != Bytes.size())
	{
		return false;
	}

	std::uint64_t Offset = KHeaderBytes + ExpectedSize;
	std::uint32_t First = 0;
	Dir.Chunks.resize(Chunks);
	for (std::size_t Index = 0; Index < Chunks; ++Index)
	{
		auto& Chunk = Dir.Chunks[Index];
		if (!Reader.ReadU64(Chunk.Id) || (Index > 0 && Dir.Chunks[Index - 1].Id >= Chunk.Id)
			|| !Reader.ReadU64(Chunk.FileOffset) || Chunk.FileOffset != Offset
			|| !Reader.ReadU64(Chunk.StoredBytes) || !Chunk.StoredBytes || Chunk.StoredBytes > Limits.MaxChunkBytes
			|| !Reader.ReadU32(Chunk.FirstPage) || Chunk.FirstPage != First
			|| !Reader.ReadU32(Chunk.PageCount) || !Chunk.PageCount || Chunk.PageCount > Pages - First
			|| !ReadHash(Reader, Chunk.StoredHash) || !CheckedAdd(Offset, Chunk.StoredBytes, Offset))
		{
			return false;
		}
		First += Chunk.PageCount;
	}
	if (Offset != FileBytes || First != Pages)
	{
		return false;
	}

	Dir.Pages.resize(Pages);
	for (std::uint32_t Index = 0; Index < Chunks; ++Index)
	{
		const auto& Chunk = Dir.Chunks[Index];
		std::uint64_t Stored = 0;
		std::uint64_t Logical = 0;
		for (std::uint32_t Local = 0; Local < Chunk.PageCount; ++Local)
		{
			auto& Page = Dir.Pages[Chunk.FirstPage + Local];
			Page.ChunkIndex = Index;
			std::uint32_t Codec = 0;
			std::uint32_t Count = 0;
			if (!Reader.ReadU64(Page.Id) || (Local > 0 && Dir.Pages[Chunk.FirstPage + Local - 1].Id >= Page.Id)
				|| !Reader.ReadU64(Page.ChunkOffset) || Page.ChunkOffset != Stored
				|| !Reader.ReadU64(Page.LogicalBytes) || !Page.LogicalBytes || Page.LogicalBytes > Limits.MaxPageBytes
				|| !Reader.ReadU64(Page.StoredBytes) || !Page.StoredBytes || Page.StoredBytes > Page.LogicalBytes
				|| !Reader.ReadU64(Page.GpuBytes) || !Page.GpuBytes || Page.GpuBytes > Limits.MaxGpuPageBytes
				|| !Reader.ReadU32(Codec) || Codec > static_cast<std::uint32_t>(EAssetPackCompressionType::FastLz)
				|| !Reader.ReadU32(Count) || Count >= Pages || Count > Edges
				|| !ReadHash(Reader, Page.StoredHash) || !ReadHash(Reader, Page.LogicalHash)
				|| !CheckedAdd(Stored, Page.StoredBytes, Stored) || Stored > Chunk.StoredBytes
				|| !CheckedAdd(Logical, Page.LogicalBytes, Logical) || Logical > Limits.MaxChunkBytes)
			{
				return false;
			}
			Page.CompressionType = static_cast<EAssetPackCompressionType>(Codec);
			const bool bRaw = Page.CompressionType == EAssetPackCompressionType::None;
			if (bRaw != (Page.StoredBytes == Page.LogicalBytes)
				|| (bRaw && Page.StoredHash != Page.LogicalHash))
			{
				return false;
			}
			Page.Dependencies.resize(Count);
			Edges -= Count;
			for (auto& Id : Page.Dependencies)
			{
				if (!Reader.ReadU64(Id))
				{
					return false;
				}
			}
		}
		if (Stored != Chunk.StoredBytes)
		{
			return false;
		}
	}
	std::span<const std::byte> Metadata;
	if (Edges || !Reader.ReadBytes(static_cast<std::size_t>(MetadataBytes), Metadata)
		|| Reader.Remaining() != 0 || !IndexDependencies(Dir))
	{
		return false;
	}
	Dir.Metadata.assign(Metadata.begin(), Metadata.end());
	return true;
}
} // namespace VirtualResourceDetail
} // namespace Maho
