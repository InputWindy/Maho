/// Shared TEX8 registration and graphics-queue transaction records.
/// Resource and Slot are zero-based. Page is the one-based MVRS page ID
/// for a specific (mip, tile, layer), never an address in the physical image.
#pragma once

#include <TextureBuilder/TextureFormat.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace Maho::TextureGpu
{
using U32 = std::uint32_t;
using U64 = std::uint64_t;

struct FPinnedPage
{
	U32 Page{};
	std::span<const std::byte> Data;
};

/// Owner keeps this revision immutable. Reusing a resource index in a later
/// revision requires a fresh generation. Pinned spans cover the complete tail
/// (all mips of a resident image) until the initial upload commits.
struct FStreamResource
{
	U64 Generation{};
	std::shared_ptr<const FVirtualResourceReader> Reader;
	std::shared_ptr<const TextureBuilder::FDirectory> Directory;
	std::vector<FPinnedPage> Pinned;
};

/// Empty Data withdraws the mapping. Otherwise the bytes remain valid through
/// the submit decision. Range is empty for pinned bytes and withdrawals.
/// LastUse and RetiredAt describe the last occupant before a slot is reused.
struct FPageChange
{
	U32 Resource{}, Page{}, Slot{};
	U64 SlotGeneration{};
	std::span<const std::byte> Data;
	FVirtualReadRange Range{};
	U64 LastUse{}, RetiredAt{};
};

/// One compact GPU record per distinct page sampled or requested. A miss
/// increments Requests and Misses on the requested page, Hits on the actual
/// page. Without a mapping the record has no physical slot or slot generation.
struct FFeedback
{
	U32 Resource{}, Page{}, Slot = UINT32_MAX;
	U64 Generation{}, SlotGeneration{};
	U32 Requests{}, Misses{}, Hits{};
};

/// Cold registration only. Verify the borrowed typed directory (including
/// every row-major lookup and layer) against the authenticated reader, with
/// no extra file access. Pinned bytes may arrive in any order.
[[nodiscard]] inline bool ValidResource(const FStreamResource& R)
{
	const auto* D = R.Reader ? R.Reader->GetDirectory() : nullptr;
	TextureBuilder::FDirectory T;
	if (!D || !R.Generation || !R.Directory || !TextureBuilder::DecodeDirectory(*D,T)) return false;
	const auto& A = *R.Directory;
	if (T.Identity != A.Identity || T.Width != A.Width || T.Height != A.Height ||
		T.StorageType != A.StorageType || T.TileSize != A.TileSize || T.BorderSize != A.BorderSize ||
		T.AddressU != A.AddressU || T.AddressV != A.AddressV || T.FirstResidentMip != A.FirstResidentMip ||
		T.Layers.size() != A.Layers.size() || T.Mips.size() != A.Mips.size() || T.Pages.size() != A.Pages.size())
		return false;
	for (std::size_t I=0; I<T.Layers.size(); ++I)
	{
		const auto& X = T.Layers[I];
		const auto& Y = A.Layers[I];
		if (X.SemanticType != Y.SemanticType || X.SourceHash != Y.SourceHash ||
			std::bit_cast<U32>(X.AlphaThreshold) != std::bit_cast<U32>(Y.AlphaThreshold)) return false;
	}
	for (std::size_t I=0; I<T.Mips.size(); ++I)
	{
		const auto& X = T.Mips[I];
		const auto& Y = A.Mips[I];
		if (X.Width != Y.Width || X.Height != Y.Height || X.TilesX != Y.TilesX ||
			X.TilesY != Y.TilesY || X.TileOffsets != Y.TileOffsets) return false;
	}
	for (std::size_t I=0; I<T.Pages.size(); ++I)
	{
		const auto& X = T.Pages[I];
		const auto& Y = A.Pages[I];
		if (X.PageId != Y.PageId || X.Layer != Y.Layer || X.Mip != Y.Mip ||
			X.TileX != Y.TileX || X.TileY != Y.TileY || X.Morton != Y.Morton ||
			X.PhysicalWidth != Y.PhysicalWidth || X.PhysicalHeight != Y.PhysicalHeight) return false;
	}
	const auto First = T.Mips[T.FirstResidentMip].TileOffsets.front();
	if (R.Pinned.size() != T.Pages.size()-First) return false;
	std::vector<bool> Seen(R.Pinned.size());
	for (const auto& P : R.Pinned)
	{
		if (P.Page <= First || P.Page > T.Pages.size() || Seen[P.Page-1-First]) return false;
		const auto& Page = D->Pages[P.Page-1];
		if (P.Data.size() != Page.LogicalBytes || ComputeSha256(P.Data) != Page.LogicalHash) return false;
		Seen[P.Page-1-First] = true;
	}
	return true;
}
} // namespace Maho::TextureGpu
