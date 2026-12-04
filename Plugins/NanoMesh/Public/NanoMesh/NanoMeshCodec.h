/// @file
/// @brief `TAssetCodec<FNanoMeshAsset>`: the NATIVE `.masset` payload of a cooked Cluster-LOD DAG and the
///        matching decoder, so a NanoMesh asset survives a save / load cycle, an export, a content-root
///        scan and a guid-addressed streaming load.
///
/// Why this lives in its OWN header (and not in `<NanoMesh/INanoMesh.h>`):
///   - `INanoMesh.h` is the PURE COMPUTATION contract (`Math` + `Core` only). A caller that merely wants
///     to build / select a cut must not be forced to see `<Asset/AssetContainer.h>`.
///   - This header is the PERSISTENCE adapter: it is the only place in the plugin that names a `.masset`
///     container, and it uses nothing but the two value headers (`INanoMesh.h` + `AssetContainer.h`), so
///     it stays inside the same red lines: zero RHI, zero Render, zero platform, zero third-party.
///   - `NanoMesh.dll` therefore does NOT declare `"Asset"` as a module dependency. `NanoMeshModule.cpp`
///     probes `GetAssetService()` at run time and registers / withdraws this codec when -- and only
///     when -- the Hub happens to be installed.
///
/// Payload layout (little endian, written field by field in exactly this order, version 2):
/// @code
/// u32 Magic = 0x48534D4E ("NMSH")
/// u32 Version = 2
/// u32 LodCount
/// f32 TotalBounds.Center.X, .Y, .Z, TotalBounds.Radius
/// u32 VertexCount
/// u32 IndexCount
/// u32 ClusterCount
/// u32 GroupCount
/// u32 AttributeStreamCount
/// u32 PageCount                (>= 1: Page 0 is ALWAYS the Root Page)
/// u32 RootPageCount            (>= 1)
/// u32 Reserved0                (must be 0)
/// Page[PageCount]:             PageIndex, FirstCluster, ClusterCount, FirstIndex, IndexCount,
///                              FirstVertex, VertexCount, MinLodLevel, MaxLodLevel, bIsRootPage (10 x u32),
///                              FileOffset (u64), ByteSize (u64)                    == 56 B
/// FVec3[VertexCount]          Positions      (raw bulk, zero-parse memcpy)
/// u32[IndexCount]             Indices        (raw bulk)
/// Cluster[ClusterCount]:      FirstIndex, IndexCount, VertexOffset, LodLevel, GroupId,
///                             GeneratingGroupId, Bounds(4: xyz+radius),
///                             ParentBounds(4), SelfError, ParentError,
///                             NormalCone(4: axis xyz + cutoff)          == 80 B
/// Group[GroupCount]:          FirstCluster, ClusterCount, LodLevel,
///                             Bounds(4), MaxParentError                == 32 B
/// Stream[AttributeStreamCount]: u8 AttributeType, u8 InterpolationType, u16 Reserved(0),
///                             u32 ComponentCount, f32[VertexCount*ComponentCount] Data
/// @endcode
///
/// Why the page directory sits in the HEADER (and not at the end of the file): `DecodePageDirectory` must
/// be able to answer from the first few hundred bytes, so a streaming loader can plan its residency
/// without reading a 300 k-vertex payload. Every page's `FileOffset` is therefore an ABSOLUTE byte offset
/// into the payload: `KPayloadHeaderBytes + PageCount * KPageRecordBytes + VertexCount * 12 +
/// Page.FirstIndex * 4`, and `ByteSize == Page.IndexCount * 4`. Because the builder emits the page table in
/// page order, `Indices[FirstIndex .. FirstIndex + IndexCount)` is one contiguous byte run -- exactly what
/// `VFS::ReadFileRange(VirtualPath, Page.FileOffset, Page.ByteSize, Bytes)` needs to read ONE page.

///
/// Why the cluster / group records are written FIELD BY FIELD while `Positions` / `Indices` / the stream
/// data are a raw `memcpy`:
///   - the bulk arrays are the ones that are large (a 300 k-vertex DAG), and their element types
///     (`FVec3`, `u32`, `float`) have exactly the memory image the file wants, so a copy is the whole
///     decode step -- that is the "zero-parse" property this codec exists for;
///   - the records are a handful of small structs whose layout a compiler is free to pad, so writing
///     them by name keeps the file format independent of `sizeof(FNanoCluster)` and of the field order
///     an implementer happens to choose.
///
/// `Normals` / `UV0` are NOT stored: they are pure MIRRORS of the `Normal` / `UV0` attribute streams
/// (see `FNanoMeshAsset`), so the decoder rebuilds them from those streams. That keeps the payload
/// canonical -- two assets that differ only in a stale mirror encode to the same bytes -- and it makes a
/// loaded asset byte-identical to the asset `BuildClusterHierarchy` produced.
///
/// Hostile input: every count is bounded against the bytes that are ACTUALLY there BEFORE anything is
/// resized, so a 4 GiB vertex count in a 200-byte file is a clean `false` instead of a 48 GiB
/// allocation. Magic, version, counts, cluster ranges, index bounds, group ranges, attribute types,
/// interpolation/width pairing, duplicate semantics and the reserved word are all verified.
#pragma once

#include <Asset/AssetContainer.h>
#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

namespace NanoMeshCodecDetail
{

/// @brief The 4-byte payload magic `"NMSH"`, read as a little-endian `u32` (`'N' | 'M' << 8 | ...`).
inline constexpr std::uint32_t KNanoMeshPayloadMagic = 0x48534D4Eu;

/// @brief Hard bound on the serialized stream count (one slot per `ENanoAttributeType` value).
inline constexpr std::uint32_t KNanoMeshMaxSerializedStreams = 8u;

/// @brief Hard bound on the serialized page count (a hostile `PageCount` cannot allocate unboundedly).
inline constexpr std::uint32_t KNanoMeshMaxPageCount = 1u << 20;

/// @brief Bytes of one serialized cluster record (6 x u32 + 4 f32 + 4 f32 + 2 f32 + 4 f32).
inline constexpr std::uint64_t KClusterRecordBytes = 80u;

/// @brief Bytes of one serialized group record (3 x u32 + 4 f32 + 1 f32).
inline constexpr std::uint64_t KGroupRecordBytes = 32u;

/// @brief Bytes of one serialized attribute-stream header (u8 + u8 + u16 + u32).
inline constexpr std::uint64_t KStreamHeaderBytes = 8u;

/// @brief Bytes of one serialized page-directory record (10 x u32 + 2 x u64).
inline constexpr std::uint64_t KPageRecordBytes = 56u;

/// @brief Bytes of the fixed payload header before the page directory / first bulk array (15 x u32).
inline constexpr std::uint64_t KPayloadHeaderBytes = 60u;

/// @brief `true` for every documented `ENanoAttributeType` ordinal (`Normal .. Custom0`).
[[nodiscard]] constexpr bool IsKnownAttributeType(ENanoAttributeType Type) noexcept
{
	switch (Type)
	{
	case ENanoAttributeType::Normal:
	case ENanoAttributeType::Tangent:
	case ENanoAttributeType::UV0:
	case ENanoAttributeType::UV1:
	case ENanoAttributeType::Color:
	case ENanoAttributeType::BoneIndices:
	case ENanoAttributeType::BoneWeights:
	case ENanoAttributeType::Custom0: return true;
	}
	return false;
}

/// @brief `true` for every documented `ENanoInterpolationType` ordinal.
[[nodiscard]] constexpr bool IsKnownInterpolationType(ENanoInterpolationType Interpolation) noexcept
{
	switch (Interpolation)
	{
	case ENanoInterpolationType::Linear:
	case ENanoInterpolationType::NormalizedVec3:
	case ENanoInterpolationType::TangentVec4:
	case ENanoInterpolationType::DiscreteDominant: return true;
	}
	return false;
}

/// @brief `true` when `Interpolation` can legally drive `ComponentCount` floats.
[[nodiscard]] constexpr bool IsInterpolationCompatible(ENanoInterpolationType Interpolation,
	std::uint32_t ComponentCount) noexcept
{
	if (ComponentCount < 1u || ComponentCount > KNanoMeshMaxAttributeComponents)
	{
		return false;
	}
	switch (Interpolation)
	{
	case ENanoInterpolationType::Linear:
	case ENanoInterpolationType::DiscreteDominant: return true;
	case ENanoInterpolationType::NormalizedVec3: return ComponentCount >= 3u;
	case ENanoInterpolationType::TangentVec4: return ComponentCount == 4u;
	}
	return false;
}

/// @brief Appends `Bytes` raw bytes (`Bytes == 0` is a no-op, even for a null pointer).
inline void AppendRaw(std::vector<std::byte>& Out, const void* Data, std::size_t Bytes)
{
	if (Bytes == 0u)
	{
		return;
	}
	const std::byte* First = static_cast<const std::byte*>(Data);
	Out.insert(Out.end(), First, First + Bytes);
}

/// @brief Appends one contiguous POD array as its raw memory image (the zero-parse bulk write).
template <typename TElement>
inline void AppendBulk(std::vector<std::byte>& Out, const std::vector<TElement>& Values)
{
	static_assert(std::is_trivially_copyable_v<TElement>,
		"A `.masset` bulk array is memcpy'd verbatim, so its element type must be trivially copyable");
	AppendRaw(Out, Values.data(), Values.size() * sizeof(TElement));
}

/// @brief Appends one bounding sphere as `center.xyz + radius`.
inline void AppendSphere(std::vector<std::byte>& Out, const FNanoBoundingSphere& Sphere)
{
	AssetContainerDetail::AppendF32(Out, Sphere.Center.X);
	AssetContainerDetail::AppendF32(Out, Sphere.Center.Y);
	AssetContainerDetail::AppendF32(Out, Sphere.Center.Z);
	AssetContainerDetail::AppendF32(Out, Sphere.Radius);
}

/// @brief Appends one normal cone as `axis.xyz + cutoff`.
inline void AppendCone(std::vector<std::byte>& Out, const FNanoNormalCone& Cone)
{
	AssetContainerDetail::AppendF32(Out, Cone.Axis.X);
	AssetContainerDetail::AppendF32(Out, Cone.Axis.Y);
	AssetContainerDetail::AppendF32(Out, Cone.Axis.Z);
	AssetContainerDetail::AppendF32(Out, Cone.Cutoff);
}

/// @brief Reads one bounding sphere written by `AppendSphere`.
[[nodiscard]] inline bool ReadSphere(AssetContainerDetail::FByteReader& Reader,
	FNanoBoundingSphere& Out) noexcept
{
	return Reader.ReadF32(Out.Center.X) && Reader.ReadF32(Out.Center.Y)
		&& Reader.ReadF32(Out.Center.Z) && Reader.ReadF32(Out.Radius);
}

/// @brief Reads one normal cone written by `AppendCone`.
[[nodiscard]] inline bool ReadCone(AssetContainerDetail::FByteReader& Reader,
	FNanoNormalCone& Out) noexcept
{
	return Reader.ReadF32(Out.Axis.X) && Reader.ReadF32(Out.Axis.Y) && Reader.ReadF32(Out.Axis.Z)
		&& Reader.ReadF32(Out.Cutoff);
}

/// @brief Appends one page-directory record (`10 x u32 + 2 x u64` == 56 B).
inline void AppendPage(std::vector<std::byte>& Out, const FNanoMeshPageDesc& Page)
{
	AssetContainerDetail::AppendU32(Out, Page.PageIndex);
	AssetContainerDetail::AppendU32(Out, Page.FirstCluster);
	AssetContainerDetail::AppendU32(Out, Page.ClusterCount);
	AssetContainerDetail::AppendU32(Out, Page.FirstIndex);
	AssetContainerDetail::AppendU32(Out, Page.IndexCount);
	AssetContainerDetail::AppendU32(Out, Page.FirstVertex);
	AssetContainerDetail::AppendU32(Out, Page.VertexCount);
	AssetContainerDetail::AppendU32(Out, Page.MinLodLevel);
	AssetContainerDetail::AppendU32(Out, Page.MaxLodLevel);
	AssetContainerDetail::AppendU32(Out, Page.bIsRootPage);
	AssetContainerDetail::AppendU64(Out, Page.FileOffset);
	AssetContainerDetail::AppendU64(Out, Page.ByteSize);
}

/// @brief Reads one page-directory record written by `AppendPage`.
[[nodiscard]] inline bool ReadPage(AssetContainerDetail::FByteReader& Reader,
	FNanoMeshPageDesc& Out) noexcept
{
	return Reader.ReadU32(Out.PageIndex) && Reader.ReadU32(Out.FirstCluster)
		&& Reader.ReadU32(Out.ClusterCount) && Reader.ReadU32(Out.FirstIndex)
		&& Reader.ReadU32(Out.IndexCount) && Reader.ReadU32(Out.FirstVertex)
		&& Reader.ReadU32(Out.VertexCount) && Reader.ReadU32(Out.MinLodLevel)
		&& Reader.ReadU32(Out.MaxLodLevel) && Reader.ReadU32(Out.bIsRootPage)
		&& Reader.ReadU64(Out.FileOffset) && Reader.ReadU64(Out.ByteSize);
}

/// @brief The deterministic single-Root-Page table of an asset that carries none (a hand-built asset).
///
/// A codec must be able to persist ANY legal asset, including one a tool assembled without running the
/// builder. Such an asset has no streaming pages by definition, so the synthesized table is exactly one
/// resident Root Page covering every cluster -- which is what "no streaming" means in this ABI.
[[nodiscard]] inline FNanoMeshPageDesc MakeWholeAssetRootPage(const FNanoMeshAsset& Asset) noexcept
{
	FNanoMeshPageDesc Page;
	Page.PageIndex    = 0;
	Page.FirstCluster = 0;
	Page.ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
	Page.bIsRootPage  = 1;
	std::uint32_t FirstIndex = 0xFFFFFFFFu;
	std::uint32_t LastIndex  = 0;
	std::uint32_t MinVertex  = 0xFFFFFFFFu;
	std::uint32_t MaxVertex  = 0;
	for (const FNanoCluster& Cluster : Asset.Clusters)
	{
		FirstIndex = (std::min)(FirstIndex, Cluster.FirstIndex);
		LastIndex  = (std::max)(LastIndex, Cluster.FirstIndex + Cluster.IndexCount);
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			const std::uint32_t Vertex = Asset.Indices[Cluster.FirstIndex + Corner];
			MinVertex = (std::min)(MinVertex, Vertex);
			MaxVertex = (std::max)(MaxVertex, Vertex);
		}
	}
	if (FirstIndex == 0xFFFFFFFFu || MinVertex == 0xFFFFFFFFu)
	{
		return Page;
	}
	Page.FirstIndex  = FirstIndex;
	Page.IndexCount  = LastIndex - FirstIndex;
	Page.FirstVertex = MinVertex;
	Page.VertexCount = (MaxVertex - MinVertex) + 1u;
	return Page;
}

} // namespace NanoMeshCodecDetail

/// @brief `TAssetCodec<FNanoMeshAsset>`: the native `.masset` payload of a cooked Cluster-LOD DAG.
///
/// The three `TAssetCodec` entry points a Hub consumer uses:
///   - `EncodePayload` -- what `IAssetService::ExportMassetAsync<FNanoMeshAsset>` writes (the raw payload);
///   - `Encode`        -- the complete `.masset` image, for `ExportAsync<FNanoMeshAsset>`;
///   - `Decode`        -- accepts a whole `.masset` image AND a bare payload (the container is unwrapped
///                        when the `MAST` magic is present).
template <>
struct TAssetCodec<FNanoMeshAsset>
{
	/// @brief The type key a `.masset` header carries (and the key the Hub registers the codec under).
	static constexpr std::string_view KTypeName = "FNanoMeshAsset";

	/// @brief The payload version this build writes -- and the only one it reads.
	///
	/// Version 2 adds the streaming page directory (`PageCount` / `RootPageCount` / `Pages[]`), which is what
	/// makes a single page a single `VFS::ReadFileRange` instead of a whole-file load. There is deliberately
	/// no version-1 reader: a v1 payload has no page directory, so its pages would have to be re-derived by
	/// re-running the builder -- i.e. it is not a streamable asset at all.
	static constexpr std::uint32_t KNanoMeshPayloadVersion = 2;

	/// @brief `true` when `Asset` can be serialized without losing or inventing a single field.
	///
	/// Stricter than `FNanoMeshAsset::IsValid()` on purpose: a persisted asset must have legal cluster
	/// ranges, in-bounds indices, component widths inside `[1, 4]`, unique attribute semantics and a
	/// legacy mirror that really is a mirror (a non-empty `Normals` without a 3-wide `Normal` stream
	/// could not be reconstructed, so it is refused instead of silently dropped).
	[[nodiscard]] static bool Validate(const FNanoMeshAsset& Asset) noexcept
	{
		const std::size_t VertexCount = Asset.Positions.size();
		const std::size_t IndexCount  = Asset.Indices.size();
		if (VertexCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || Asset.Clusters.empty())
		{
			return false;
		}
		if (VertexCount > 0xFFFFFFFFu || IndexCount > 0xFFFFFFFFu
			|| Asset.Clusters.size() > 0xFFFFFFFFu || Asset.Groups.size() > 0xFFFFFFFFu
			|| Asset.Attributes.size() > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams)
		{
			return false;
		}
		if (Asset.LodCount < 1u || Asset.LodCount > KNanoMeshMaxLodLevels)
		{
			return false;
		}

		// Every cluster must be a whole-triangle range inside the index array.
		for (const FNanoCluster& Cluster : Asset.Clusters)
		{
			if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u)
			{
				return false;
			}
			if (static_cast<std::uint64_t>(Cluster.FirstIndex) + Cluster.IndexCount
				> static_cast<std::uint64_t>(IndexCount))
			{
				return false;
			}
		}
		for (const std::uint32_t Index : Asset.Indices)
		{
			if (static_cast<std::size_t>(Index) >= VertexCount)
			{
				return false;
			}
		}
		for (const FNanoClusterGroup& Group : Asset.Groups)
		{
			if (static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount
				> static_cast<std::uint64_t>(Asset.Clusters.size()))
			{
				return false;
			}
		}

		// The OPTIONAL page table, when present, must partition BOTH the cluster and the index arrays:
		// contiguous, ascending, gap-free and covering everything exactly once. A table that left a hole
		// would make a streaming renderer draw an object with a piece missing -- silently.
		if (!Asset.Pages.empty())
		{
			if (Asset.RootPageCount == 0u || Asset.RootPageCount > Asset.Pages.size()
				|| Asset.Pages[0].bIsRootPage == 0u)
			{
				return false;
			}
			std::uint64_t ClusterCursor = 0;
			std::uint64_t IndexCursor   = 0;
			for (std::uint32_t Slot = 0; Slot < Asset.Pages.size(); ++Slot)
			{
				const FNanoMeshPageDesc& Page = Asset.Pages[Slot];
				if (Page.PageIndex != Slot || Page.ClusterCount == 0u || Page.IndexCount == 0u
					|| (Page.IndexCount % 3u) != 0u)
				{
					return false;
				}
				if (Page.FirstCluster != ClusterCursor || Page.FirstIndex != IndexCursor)
				{
					return false;
				}
				ClusterCursor += Page.ClusterCount;
				IndexCursor += Page.IndexCount;
			}
			if (ClusterCursor != Asset.Clusters.size() || IndexCursor != IndexCount)
			{
				return false;
			}
		}

		std::uint32_t SeenTypes         = 0;
		std::uint32_t NormalComponents  = 0;
		std::uint32_t Uv0Components     = 0;
		for (const FNanoAttributeStream& Stream : Asset.Attributes)
		{
			if (!NanoMeshCodecDetail::IsKnownAttributeType(Stream.AttributeType)
				|| !NanoMeshCodecDetail::IsInterpolationCompatible(Stream.InterpolationType,
					Stream.ComponentCount))
			{
				return false;
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Stream.AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return false; // the same semantic twice: a consumer would silently pick one
			}
			SeenTypes |= TypeBit;
			if (Stream.Data.size() != VertexCount * static_cast<std::size_t>(Stream.ComponentCount))
			{
				return false;
			}
			if (Stream.AttributeType == ENanoAttributeType::Normal)
			{
				NormalComponents = Stream.ComponentCount;
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0)
			{
				Uv0Components = Stream.ComponentCount;
			}
		}

		// A non-empty legacy mirror is only reproducible from a stream of the matching width.
		if (!Asset.Normals.empty()
			&& (NormalComponents != 3u || Asset.Normals.size() != VertexCount))
		{
			return false;
		}
		if (!Asset.UV0.empty() && (Uv0Components != 2u || Asset.UV0.size() != VertexCount))
		{
			return false;
		}
		return true;
	}

	/// @brief The NATIVE `.masset` payload (what `ExportMassetAsync<FNanoMeshAsset>` writes).
	///
	/// The legacy `Normals` / `UV0` mirrors are deliberately not written: `Decode` rebuilds them from the
	/// `Normal` / `UV0` streams, which is what keeps the payload canonical.
	/// @return `false` (with `Out` cleared) when `Validate` refuses the asset.
	static bool EncodePayload(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Validate(Asset))
		{
			return false;
		}

		const std::uint32_t VertexCount  = static_cast<std::uint32_t>(Asset.Positions.size());
		const std::uint32_t IndexCount   = static_cast<std::uint32_t>(Asset.Indices.size());
		const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
		const std::uint32_t GroupCount   = static_cast<std::uint32_t>(Asset.Groups.size());
		const std::uint32_t StreamCount  = static_cast<std::uint32_t>(Asset.Attributes.size());

		// The page table: an asset that carries one is written verbatim (its cluster / index runs are already
		// in page order); an asset that carries none is ONE resident Root Page -- "no streaming" in this ABI.
		const std::vector<FNanoMeshPageDesc> Pages = Asset.Pages.empty()
			? std::vector<FNanoMeshPageDesc>{ NanoMeshCodecDetail::MakeWholeAssetRootPage(Asset) }
			: Asset.Pages;
		const std::uint32_t PageCount = static_cast<std::uint32_t>(Pages.size());
		if (PageCount == 0u || PageCount > 0xFFFFFFFFu)
		{
			Out.clear();
			return false;
		}
		const std::uint64_t DirectoryBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytes;
		const std::uint64_t PositionsStart = NanoMeshCodecDetail::KPayloadHeaderBytes + DirectoryBytes;

		std::size_t EstimatedBytes = static_cast<std::size_t>(
			PositionsStart
			+ static_cast<std::uint64_t>(VertexCount) * sizeof(FVec3)
			+ static_cast<std::uint64_t>(IndexCount) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytes
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytes
			+ static_cast<std::uint64_t>(StreamCount) * NanoMeshCodecDetail::KStreamHeaderBytes);
		for (const FNanoAttributeStream& Stream : Asset.Attributes)
		{
			EstimatedBytes += Stream.Data.size() * sizeof(float);
		}
		Out.reserve(EstimatedBytes);

		// ── The fixed header ───────────────────────────────────────────────────────────────────
		AssetContainerDetail::AppendU32(Out, NanoMeshCodecDetail::KNanoMeshPayloadMagic);
		AssetContainerDetail::AppendU32(Out, KNanoMeshPayloadVersion);
		AssetContainerDetail::AppendU32(Out, Asset.LodCount);
		NanoMeshCodecDetail::AppendSphere(Out, Asset.TotalBounds);
		AssetContainerDetail::AppendU32(Out, VertexCount);
		AssetContainerDetail::AppendU32(Out, IndexCount);
		AssetContainerDetail::AppendU32(Out, ClusterCount);
		AssetContainerDetail::AppendU32(Out, GroupCount);
		AssetContainerDetail::AppendU32(Out, StreamCount);
		AssetContainerDetail::AppendU32(Out, PageCount);
		AssetContainerDetail::AppendU32(Out, (Asset.RootPageCount == 0u) ? 1u : Asset.RootPageCount);
		AssetContainerDetail::AppendU32(Out, 0u); // reserved: a version bump is what changes it

		// ── The page directory, with ABSOLUTE payload byte offsets ───────────────────────────
		for (const FNanoMeshPageDesc& Page : Pages)
		{
			FNanoMeshPageDesc Encoded = Page;
			Encoded.PageIndex = static_cast<std::uint32_t>(&Page - Pages.data());
			Encoded.FileOffset = PositionsStart + static_cast<std::uint64_t>(VertexCount) * sizeof(FVec3)
				+ static_cast<std::uint64_t>(Page.FirstIndex) * sizeof(std::uint32_t);
			Encoded.ByteSize = static_cast<std::uint64_t>(Page.IndexCount) * sizeof(std::uint32_t);
			NanoMeshCodecDetail::AppendPage(Out, Encoded);
		}

		// ── The two bulk arrays (one `memcpy` each, nothing to interpret) ──────────────────────
		NanoMeshCodecDetail::AppendBulk(Out, Asset.Positions);
		NanoMeshCodecDetail::AppendBulk(Out, Asset.Indices);

		// ── The DAG records, field by field (a compiler may pad the struct; the FILE never does) ─
		for (const FNanoCluster& Cluster : Asset.Clusters)
		{
			AssetContainerDetail::AppendU32(Out, Cluster.FirstIndex);
			AssetContainerDetail::AppendU32(Out, Cluster.IndexCount);
			AssetContainerDetail::AppendU32(Out, Cluster.VertexOffset);
			AssetContainerDetail::AppendU32(Out, Cluster.LodLevel);
			AssetContainerDetail::AppendU32(Out, Cluster.GroupId);
			AssetContainerDetail::AppendU32(Out, Cluster.GeneratingGroupId);
			NanoMeshCodecDetail::AppendSphere(Out, Cluster.Bounds);
			NanoMeshCodecDetail::AppendSphere(Out, Cluster.ParentBounds);
			AssetContainerDetail::AppendF32(Out, Cluster.SelfError);
			AssetContainerDetail::AppendF32(Out, Cluster.ParentError);
			NanoMeshCodecDetail::AppendCone(Out, Cluster.NormalCone);
		}
		for (const FNanoClusterGroup& Group : Asset.Groups)
		{
			AssetContainerDetail::AppendU32(Out, Group.FirstCluster);
			AssetContainerDetail::AppendU32(Out, Group.ClusterCount);
			AssetContainerDetail::AppendU32(Out, Group.LodLevel);
			NanoMeshCodecDetail::AppendSphere(Out, Group.Bounds);
			AssetContainerDetail::AppendF32(Out, Group.MaxParentError);
		}

		// ── The attribute streams in their ascending, deterministic order ──────────────────────
		for (const FNanoAttributeStream& Stream : Asset.Attributes)
		{
			// `u8 AttributeType | u8 InterpolationType << 8 | u16 Reserved << 16`, as one LE `u32`.
			AssetContainerDetail::AppendU32(Out,
				static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.AttributeType))
					| (static_cast<std::uint32_t>(
						   static_cast<std::uint8_t>(Stream.InterpolationType))
						<< 8));
			AssetContainerDetail::AppendU32(Out, Stream.ComponentCount);
			NanoMeshCodecDetail::AppendBulk(Out, Stream.Data);
		}
		return true;
	}

	/// @brief Wraps `EncodePayload` into a complete `.masset` image (`ExportAsync<FNanoMeshAsset>`).
	///
	/// The container's identity fields are left at their neutral values on purpose: the GUID and the
	/// dependency edges belong to the CALLER and are supplied by
	/// `IAssetService::ExportMassetAsync<TAsset>` (which is the writer every importer uses).
	static bool Encode(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		std::vector<std::byte> Payload;
		if (!EncodePayload(Asset, Payload))
		{
			Out.clear();
			return false;
		}

		FMassetHeader Header;
		Header.TypeName = std::string(KTypeName);
		return PackMasset(Header, Payload, Out);
	}

	/// @brief Decodes a `.masset` image OR a bare payload; leaves `Out` EMPTY on every failure.
	///
	/// Validation order is the security property: magic / version / counts are checked first, then the
	/// byte requirement of each declared array is compared against the bytes that are actually present --
	/// and only then is that one `resize` issued. A corrupt count can therefore never turn into an
	/// out-of-bounds read or an unbounded allocation.
	static bool Decode(std::span<const std::byte> Bytes, FNanoMeshAsset& Out)
	{
		Out = FNanoMeshAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		/// Clears the output and reports the failure: a partially decoded asset is never handed back.
		const auto Reject = [&Out]() -> bool
		{
			Out = FNanoMeshAsset{};
			return false;
		};

		AssetContainerDetail::FByteReader Reader(Payload);

		std::uint32_t Magic    = 0;
		std::uint32_t Version  = 0;
		std::uint32_t LodCount = 0;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshPayloadVersion
			|| !Reader.ReadU32(LodCount))
		{
			return Reject();
		}
		if (LodCount < 1u || LodCount > KNanoMeshMaxLodLevels)
		{
			return Reject();
		}

		FNanoBoundingSphere TotalBounds;
		if (!NanoMeshCodecDetail::ReadSphere(Reader, TotalBounds))
		{
			return Reject();
		}

		std::uint32_t VertexCount  = 0;
		std::uint32_t IndexCount   = 0;
		std::uint32_t ClusterCount = 0;
		std::uint32_t GroupCount   = 0;
		std::uint32_t StreamCount  = 0;
		std::uint32_t PageCount    = 0;
		std::uint32_t RootPageCount = 0;
		std::uint32_t Reserved     = 0;
		if (!Reader.ReadU32(VertexCount) || !Reader.ReadU32(IndexCount)
			|| !Reader.ReadU32(ClusterCount) || !Reader.ReadU32(GroupCount)
			|| !Reader.ReadU32(StreamCount) || !Reader.ReadU32(PageCount)
			|| !Reader.ReadU32(RootPageCount) || !Reader.ReadU32(Reserved))
		{
			return Reject();
		}

		// ── Structural preconditions the bulk bytes cannot fix (a cluster-less / index-less DAG is
		//    not an asset, and `IndexCount % 3` is what makes a cluster a triangle list at all). ──
		if (VertexCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || ClusterCount == 0u
			|| StreamCount == 0u || StreamCount > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams
			|| PageCount == 0u || PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount
			|| RootPageCount == 0u || RootPageCount > PageCount || Reserved != 0u)
		{
			return Reject();
		}

		// ── The page directory, BEFORE any bulk array is sized (it is the streaming contract) ──
		if (!Reader.Has(static_cast<std::size_t>(
				static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytes)))
		{
			return Reject();
		}
		std::vector<FNanoMeshPageDesc> Pages(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			if (!NanoMeshCodecDetail::ReadPage(Reader, Pages[Slot]))
			{
				return Reject();
			}
			Pages[Slot].PageIndex = Slot;
		}

		// ── THE OOM / OVERREAD GATE ────────────────────────────────────────────────────────────
		//
		// Every FIXED-size array is sized here, in 64-bit math, and the SUM is compared against the bytes
		// that really remain BEFORE the first `resize` -- a corrupt 4 G vertex count in a 200-byte file is
		// therefore a clean `false`, never a 48 GiB allocation. The attribute streams are checked one by
		// one, exactly, in the same way (their widths are only known once their headers are read, and the
		// cursor advances by exactly the bytes each one claims, so the TOTAL stays bounded by the file).
		const std::uint64_t PositionBytes = static_cast<std::uint64_t>(VertexCount) * sizeof(FVec3);
		const std::uint64_t IndexBytes    = static_cast<std::uint64_t>(IndexCount) * sizeof(std::uint32_t);
		const std::uint64_t ClusterBytes =
			static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytes;
		const std::uint64_t GroupBytes =
			static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytes;
		const std::uint64_t FixedBytes = PositionBytes + IndexBytes + ClusterBytes + GroupBytes;

		if (FixedBytes > static_cast<std::uint64_t>(Payload.size() - Reader.GetCursor()))
		{
			return Reject();
		}
		if (!Reader.Has(static_cast<std::size_t>(FixedBytes)))
		{
			return Reject();
		}

		/// Copies one raw bulk run out of the reader (bounds re-checked, cursor advanced).
		const auto CopyBulk = [&Reader](void* Destination, std::uint64_t ByteCount) -> bool
		{
			if (ByteCount == 0u)
			{
				return true;
			}
			if (!Reader.Has(static_cast<std::size_t>(ByteCount)))
			{
				return false;
			}
			std::memcpy(Destination, Reader.Rest().data(), static_cast<std::size_t>(ByteCount));
			return Reader.Skip(static_cast<std::size_t>(ByteCount));
		};

		// ── The two bulk arrays: exactly one `memcpy` each ────────────────────────────────────
		Out.Positions.resize(VertexCount);
		if (!CopyBulk(Out.Positions.data(), PositionBytes))
		{
			return Reject();
		}
		Out.Indices.resize(IndexCount);
		if (!CopyBulk(Out.Indices.data(), IndexBytes))
		{
			return Reject();
		}

		// ── The DAG records ───────────────────────────────────────────────────────────────────
		Out.Clusters.resize(ClusterCount);
		for (FNanoCluster& Cluster : Out.Clusters)
		{
			if (!Reader.ReadU32(Cluster.FirstIndex) || !Reader.ReadU32(Cluster.IndexCount)
				|| !Reader.ReadU32(Cluster.VertexOffset) || !Reader.ReadU32(Cluster.LodLevel)
				|| !Reader.ReadU32(Cluster.GroupId) || !Reader.ReadU32(Cluster.GeneratingGroupId)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.Bounds)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.ParentBounds)
				|| !Reader.ReadF32(Cluster.SelfError) || !Reader.ReadF32(Cluster.ParentError)
				|| !NanoMeshCodecDetail::ReadCone(Reader, Cluster.NormalCone))
			{
				return Reject();
			}
			// A range that leaves the index array would make every consumer read past it.
			if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
				|| static_cast<std::uint64_t>(Cluster.FirstIndex) + Cluster.IndexCount
					> static_cast<std::uint64_t>(IndexCount))
			{
				return Reject();
			}
		}

		Out.Groups.resize(GroupCount);
		for (FNanoClusterGroup& Group : Out.Groups)
		{
			if (!Reader.ReadU32(Group.FirstCluster) || !Reader.ReadU32(Group.ClusterCount)
				|| !Reader.ReadU32(Group.LodLevel)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Group.Bounds)
				|| !Reader.ReadF32(Group.MaxParentError))
			{
				return Reject();
			}
			if (static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount
				> static_cast<std::uint64_t>(ClusterCount))
			{
				return Reject();
			}
		}

		// ── The attribute streams: width / semantic / uniqueness are all re-verified here ──────
		std::uint32_t SeenTypes = 0;
		Out.Attributes.reserve(StreamCount);
		for (std::uint32_t StreamIndex = 0; StreamIndex < StreamCount; ++StreamIndex)
		{
			std::uint32_t StreamHeader = 0;
			std::uint32_t ComponentCount = 0;
			if (!Reader.ReadU32(StreamHeader) || !Reader.ReadU32(ComponentCount))
			{
				return Reject();
			}
			if ((StreamHeader >> 16) != 0u)
			{
				return Reject(); // the reserved `u16` must stay zero (a version bump changes it)
			}

			const auto AttributeType =
				static_cast<ENanoAttributeType>(static_cast<std::uint8_t>(StreamHeader & 0xFFu));
			const auto InterpolationType = static_cast<ENanoInterpolationType>(
				static_cast<std::uint8_t>((StreamHeader >> 8) & 0xFFu));
			if (!NanoMeshCodecDetail::IsKnownAttributeType(AttributeType)
				|| !NanoMeshCodecDetail::IsKnownInterpolationType(InterpolationType)
				|| !NanoMeshCodecDetail::IsInterpolationCompatible(InterpolationType, ComponentCount))
			{
				return Reject();
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return Reject();
			}
			SeenTypes |= TypeBit;

			const std::uint64_t DataBytes = static_cast<std::uint64_t>(VertexCount) * ComponentCount
				* sizeof(float);
			// BEFORE the resize, exactly: the widened `VertexCount * ComponentCount` run must already be
			// present in the payload, or a corrupt width would turn into an out-of-bounds read.
			if (DataBytes > static_cast<std::uint64_t>(Payload.size() - Reader.GetCursor()))
			{
				return Reject();
			}
			FNanoAttributeStream Stream;
			Stream.AttributeType     = AttributeType;
			Stream.InterpolationType = InterpolationType;
			Stream.ComponentCount    = ComponentCount;
			Stream.Data.resize(static_cast<std::size_t>(VertexCount) * ComponentCount);
			if (!CopyBulk(Stream.Data.data(), DataBytes))
			{
				return Reject();
			}
			Out.Attributes.push_back(std::move(Stream));
		}

		// ── Final cross-checks: every index addresses the shared vertex streams ───────────────
		for (const std::uint32_t Index : Out.Indices)
		{
			if (static_cast<std::size_t>(Index) >= Out.Positions.size())
			{
				return Reject();
			}
		}

		// ── The page table must be a real TILING of the two arrays it claims to partition ─────
		{
			std::uint64_t ClusterCursor = 0;
			std::uint64_t IndexCursor   = 0;
			for (const FNanoMeshPageDesc& Page : Pages)
			{
				if (Page.ClusterCount == 0u || Page.IndexCount == 0u || (Page.IndexCount % 3u) != 0u
					|| Page.FirstCluster != ClusterCursor || Page.FirstIndex != IndexCursor
					|| Page.ByteSize != static_cast<std::uint64_t>(Page.IndexCount) * sizeof(std::uint32_t))
				{
					return Reject();
				}
				if (static_cast<std::uint64_t>(Page.IndexCount) + Page.FirstIndex
					> static_cast<std::uint64_t>(IndexCount))
				{
					return Reject();
				}
				ClusterCursor += Page.ClusterCount;
				IndexCursor += Page.IndexCount;
			}
			if (ClusterCursor != ClusterCount || IndexCursor != IndexCount)
			{
				return Reject();
			}
			if (Pages[0].bIsRootPage == 0u)
			{
				return Reject(); // page 0 IS the Root Page: without it an object can leave a hole
			}
		}

		// ── Rebuild the two legacy mirrors from their canonical streams ───────────────────────
		for (const FNanoAttributeStream& Stream : Out.Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				Out.Normals.resize(VertexCount);
				std::memcpy(Out.Normals.data(), Stream.Data.data(),
					Stream.Data.size() * sizeof(float));
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0
				&& Stream.ComponentCount == 2u)
			{
				Out.UV0.resize(VertexCount);
				std::memcpy(Out.UV0.data(), Stream.Data.data(),
					Stream.Data.size() * sizeof(float));
			}
		}

		Out.LodCount      = LodCount;
		Out.TotalBounds   = TotalBounds;
		Out.Pages         = std::move(Pages);
		Out.RootPageCount = RootPageCount;
		return Out.IsValid();
	}

	/// @brief Reads ONLY the page directory (the streaming plan) out of a payload / `.masset` image.
	///
	/// This is the "plan residency without reading the geometry" entry point: the directory lives in the
	/// payload HEADER, so a loader can hand this function the first few hundred bytes a `VFS::ReadFileRange`
	/// returned instead of the whole 300 k-vertex file. `Page.FileOffset` is already an ABSOLUTE payload byte
	/// offset, so the very next call is
	/// `VFS::ReadFileRange(Path, Page.FileOffset, Page.ByteSize, PageBytes)`.
	///
	/// @param Bytes     A whole `.masset` image, a whole bare payload, or (for a bare payload) any PREFIX that
	///                  contains the fixed header plus `PageCount * 56` bytes.
	/// @param OutPages  Replaced with the directory; cleared on every failure.
	/// @return `false` for a bad magic / version / reserved word, a zero page count, or too few bytes.
	[[nodiscard]] static bool DecodePageDirectory(std::span<const std::byte> Bytes,
		std::vector<FNanoMeshPageDesc>& OutPages)
	{
		OutPages.clear();

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);

		std::uint32_t Magic     = 0;
		std::uint32_t Version   = 0;
		std::uint32_t LodCount  = 0;
		FNanoBoundingSphere TotalBounds;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshPayloadVersion
			|| !Reader.ReadU32(LodCount) || LodCount < 1u || LodCount > KNanoMeshMaxLodLevels
			|| !NanoMeshCodecDetail::ReadSphere(Reader, TotalBounds))
		{
			return false;
		}

		std::uint32_t Header[7] = {};
		for (std::uint32_t& Word : Header)
		{
			if (!Reader.ReadU32(Word))
			{
				return false;
			}
		}
		const std::uint32_t PageCount     = Header[5];
		const std::uint32_t RootPageCount = Header[6];
		std::uint32_t       Reserved      = 0;
		if (!Reader.ReadU32(Reserved) || Reserved != 0u || PageCount == 0u
			|| PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount || RootPageCount == 0u
			|| RootPageCount > PageCount)
		{
			return false;
		}

		if (!Reader.Has(static_cast<std::size_t>(
				static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytes)))
		{
			return false;
		}
		std::vector<FNanoMeshPageDesc> Pages(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			if (!NanoMeshCodecDetail::ReadPage(Reader, Pages[Slot]))
			{
				Pages.clear();
				return false;
			}
			Pages[Slot].PageIndex = Slot;
			if (Pages[Slot].ClusterCount == 0u || Pages[Slot].IndexCount == 0u
				|| Pages[Slot].ByteSize
					!= static_cast<std::uint64_t>(Pages[Slot].IndexCount) * sizeof(std::uint32_t))
			{
				Pages.clear();
				return false;
			}
		}
		OutPages = std::move(Pages);
		return true;
	}

	/// @brief Decodes ONE page's index bytes (exactly the `Page.ByteSize` bytes a range read returned).
	///
	/// The page payload is a bare little-endian `uint32` index list: that is the whole point of re-packing
	/// the asset in page order, and it is why a page upload is one `UploadBuffer` window with no parsing.
	///
	/// @param PageBytes The bytes `VFS::ReadFileRange(Path, Page.FileOffset, Page.ByteSize, ...)` produced.
	/// @param OutIndices Replaced with the page's indices; cleared on every failure.
	[[nodiscard]] static bool DecodeSinglePageIndices(std::span<const std::byte> PageBytes,
		std::vector<std::uint32_t>& OutIndices)
	{
		OutIndices.clear();
		if (PageBytes.empty() || (PageBytes.size() % sizeof(std::uint32_t)) != 0u)
		{
			return false;
		}
		// Bytes are read little-endian FIELD BY FIELD for the records, but this payload is a raw bulk array:
		// it is copied verbatim, exactly like `Decode`'s index array (both are `u32` memory images).
		OutIndices.resize(PageBytes.size() / sizeof(std::uint32_t));
		std::memcpy(OutIndices.data(), PageBytes.data(), PageBytes.size());
		return true;
	}
};

static_assert(sizeof(FVec3) == 3u * sizeof(float) && sizeof(FVec2) == 2u * sizeof(float),
	"The `.masset` bulk arrays copy `FVec3` / `FVec2` verbatim: they must have no padding");
static_assert(TAssetCodec<FNanoMeshAsset>::KNanoMeshPayloadVersion == 2u,
	"The NanoMesh payload version is the first field a decoder reads; a change needs a new number");
static_assert(NanoMeshCodecDetail::KPageRecordBytes == 10u * 4u + 2u * 8u,
	"a page record is 10 u32 fields plus the two 64-bit file offsets");

} // namespace Maho