/// @file
/// @brief `TAssetCodec<FNanoMeshAsset>`: the NATIVE `.masset` payload of a cooked Cluster-LOD DAG and the
///        matching decoders, so a NanoMesh asset survives a save / load cycle, an export, a content-root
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
/// # Two payload versions, and which one the default writer emits
///
/// `KNanoMeshPayloadVersion` is **3**: version 3 is the compressed, page-local-geometry payload this build
/// understands and writes through the explicit `EncodeV3` / `EncodePayloadV3` entry points.
///
/// `EncodePayload` -- the function the asset Hub's `ExportMassetAsync<FNanoMeshAsset>` path calls, and the
/// function every existing consumer's page math was written against -- still writes the **legacy version 2**
/// layout, byte for byte identical to what shipped:
///   - a v2 page payload is a bare `u32` index list, and `GPUDriven`'s streaming installer reads exactly
///     those bytes without including this header at all. Silently switching the Hub writer to v3 would change
///     what a `.masset` page MEANS for a consumer that this task must not modify;
///   - a v2 payload carries the FULL float position / normal / UV streams, so `Decode` reproduces the asset
///     bit for bit. A v3 payload is quantized and page-local by design, i.e. intentionally LOSSY at the float
///     level; making the default writer lossy would break every existing "build -> encode -> decode == build"
///     round-trip assertion.
///
/// `Decode` accepts BOTH: version 2 (legacy, exact) and version 3 (compressed). A caller that wants the small
/// payload asks for it explicitly; nothing silently changes meaning under an existing call site.
///
/// # Legacy version 2 payload layout (unchanged, little endian, field by field)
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
/// # Version 3 payload layout (compressed, page-local geometry; NM-03 / NM-06 / NM-11 / NM-15 / NM-17)
///
/// The three properties that make v3 worth a version bump:
///   1. **Every page is SELF-CONTAINED.** A page carries its own de-duplicated, quantized vertices plus its
///      own compressed indices, so installing a page is `memcpy` + a 16-bit reference lookup with **zero CPU
///      quantization at runtime** and **zero full-geometry residency** (NM-06). Nothing addresses a global
///      vertex array any more.
///   2. **Compressed indices.** Each cluster addresses at most 128 vertices, so its indices are
///      `CeilLogTwo(VertexCount) + 1` bits wide -- exactly 8 bits for a 128-vertex cluster, UE's
///      `NANITE_MAX_CLUSTER_VERTICES_BITS` -- zigzag-delta coded through `ShortestWrap`
///      (`NaniteEncode.cpp:1610-1734`).
///   3. **Quantized attributes.** Positions are 21-bit-per-axis integers against a per-page grid chosen by a
///      precision heuristic with an automatic downgrade loop (`NaniteEncode.cpp:1004-1147`), normals are
///      octahedral 12+12 bit, UVs are `EncodeUVFloat` 14-bit-mantissa values delta-coded inside the page
///      (`NaniteEncode.cpp:1150-1232`).
///
/// @code
/// u32 Magic = 0x48534D4E ("NMSH")
/// u32 Version = 3
/// u32 FormatTag = 0x334D534E ("NSM3")   -- a v2 body relabelled v3 fails HERE, not silently
/// u32 LodCount
/// f32 TotalBounds.Center.X, .Y, .Z, Radius                                    (16 B)
/// u32 ClusterCount, GroupCount, GroupPartCount, PageCount, RootPageCount,
///     StreamCount, PositionPrecision (i32), MaxGroupParts                     (32 B)
/// u32 VertexCount, IndexCount, Reserved0 (0), Reserved1 (0)                   (16 B) == 80 B total
/// Page[PageCount]           : 64 B each   (KPageRecordBytesV3)
/// Cluster[ClusterCount]     : 96 B each   (KClusterRecordBytesV3)
/// Group[GroupCount]         : 48 B each   (KGroupRecordBytesV3)
/// GroupPart[GroupPartCount] : 16 B each   -- the NM-03 indirection layer
/// StreamDesc[StreamCount]   :  8 B each   -- u32 = type | interp << 8 | components << 16, u32 Reserved
/// PageBlock[PageCount]      : the self-contained geometry of one page
/// @endcode
///
/// A page block is:
/// @code
/// u32 PageMagic = 0x47504D4E ("NMPG"), PageVersion = 3, PageIndex, ClusterCount,
///     VertexCount, IndexCount, PositionPrecision (i32), TotalClusterVertices      (32 B)
/// i32 QuantMinX, QuantMinY, QuantMinZ                                            (12 B)
/// u32 NumBitsX, NumBitsY, NumBitsZ                                               (12 B)
/// u32 UvBitsU, UvBitsV                                                           ( 8 B)
/// u32 VertexStrideBytes, AuxStreamCount, UvMinU, UvMinV, Reserved0..3            (32 B) == 96 B
/// u8[VertexCount * VertexStrideBytes]  bit-packed vertex runs (byte aligned per vertex):
///        posX(NumBitsX) posY(NumBitsY) posZ(NumBitsZ) normalU(12) normalV(12)
///        uvU(UvBitsU) uvV(UvBitsV)
/// u16[TotalClusterVertices]            per-cluster page-local vertex references (16-bit)
/// ClusterHeader[ClusterCount]          : 32 B each (KPageClusterHeaderBytesV3)
/// index bit stream                     : per cluster `TriangleCount * 3` values of `IndexBits`,
///                                        zigzag-delta + ShortestWrap, byte aligned per cluster
/// AuxStream[AuxStreamCount]            : f32 Min[Components], f32 Scale[Components],
///                                        u16 Data[VertexCount * Components]
/// @endcode
///
/// `ByteSize` keeps its legacy meaning (`IndexCount * 4`, the size of a v2 page's raw index run) so existing
/// consumers keep computing page sizes exactly as before; a v3 page reports its real footprint in `DiskBytes`
/// (compressed bytes on disk) and `GpuBytes` (installed vertex + reference bytes).
///
/// Hostile input: every count is bounded against the bytes that are ACTUALLY there BEFORE anything is
/// resized, so a 4 GiB vertex count in a 200-byte file is a clean `false` instead of a 48 GiB allocation.
/// Magic, version, counts, cluster ranges, index bounds, group ranges, attribute types, interpolation/width
/// pairing, duplicate semantics, the reserved words, every page block's magic / version / stride / declared
/// byte size and every decoded vertex reference are all verified.
#pragma once

#include <Asset/AssetContainer.h>
#include <NanoMesh/INanoMesh.h>
// W0.3: the PURE-MEMORY half of the v3 payload (the single-page decoder + its bit / dequantization
// helpers). It depends on `<NanoMesh/INanoMesh.h>` and the C++ standard library ONLY, so a streaming
// consumer (`GPUDriven`) includes it with zero `<Asset/...>` dependency, and this codec re-uses the SAME
// code through the `NanoMeshCodecDetail` using-directive below instead of keeping a second copy.
#include <NanoMesh/NanoMeshPageDecode.h>

#include <algorithm>
#include <cmath>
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

/// @brief The v3 page-block / bit-width / stream-descriptor half of the detail namespace.
///
/// W0.3: everything the SINGLE-PAGE decoder needs (the page magic, the record sizes, the bit widths, the
/// bit reader / writer, the octahedral-normal and `EncodeUVFloat` codecs and the attribute-type
/// predicates) now lives in `<NanoMesh/NanoMeshPageDecode.h>` and is pulled in HERE by a using-directive,
/// so `NanoMeshCodecDetail::X` keeps naming it and there is exactly ONE definition in the tree.
using namespace NanoMeshPageDecodeDetail;

/// @brief The 4-byte payload magic `"NMSH"`, read as a little-endian `u32` (`'N' | 'M' << 8 | ...`).
inline constexpr std::uint32_t KNanoMeshPayloadMagic = 0x48534D4Eu;

/// @brief The v3 format tag `"NSM3"`: the field that makes a v2 body relabelled as v3 a clean rejection.
inline constexpr std::uint32_t KNanoMeshPayloadFormatTagV3 = 0x334D534Eu;

/// @brief Hard bound on the serialized page count (a hostile `PageCount` cannot allocate unboundedly).
inline constexpr std::uint32_t KNanoMeshMaxPageCount = 1u << 20;

/// @brief Bytes of one serialized cluster record (6 x u32 + 4 f32 + 4 f32 + 2 f32 + 4 f32).
/// @note 外部格式/external byte format: one `.masset` v2 record ON DISK (appended field by field), not `sizeof`.
inline constexpr std::uint64_t KClusterRecordBytes = 80u;

/// @brief Bytes of one serialized group record (3 x u32 + 4 f32 + 1 f32).
/// @note 外部格式/external byte format: one `.masset` v2 group record ON DISK (field by field, as above).
inline constexpr std::uint64_t KGroupRecordBytes = 32u;

/// @brief Bytes of one serialized attribute-stream header (u8 + u8 + u16 + u32).
/// @note 外部格式/external byte format: one `.masset` v2 stream header ON DISK (u8 + u8 + u16 + u32).
inline constexpr std::uint64_t KStreamHeaderBytes = 8u;

/// @brief Bytes of one serialized page-directory record (10 x u32 + 2 x u64).
/// @note 外部格式/external byte format: one `.masset` v2 page record ON DISK (field by field).
inline constexpr std::uint64_t KPageRecordBytes = 56u;

/// @brief Bytes of the fixed payload header before the page directory / first bulk array (15 x u32).
/// @note 外部格式/external byte format: the `.masset` v2 PAYLOAD header ON DISK (15 x u32, written by field).
inline constexpr std::uint64_t KPayloadHeaderBytes = 60u;

// ── v3 record sizes (each one is a `static_assert`ed total, never a `sizeof(struct)`) ─────────────

/// @brief Bytes of the v3 payload header (4 + 4 + 4 + 4 + 16 + 32 + 16).
/// @note 外部格式/external byte format: the `.masset` v3 PAYLOAD header ON DISK (written field by field).
inline constexpr std::uint64_t KPayloadHeaderBytesV3 = 80u;

/// @brief Bytes of one v3 page-directory record (10 x u32 + 3 x u64).
/// @note 外部格式/external byte format: one `.masset` v3 page record ON DISK.
inline constexpr std::uint64_t KPageRecordBytesV3 = 64u;

/// @brief Bytes of one v3 cluster record (10 x u32 + 16 f32 + 4 x u32).
/// @note 外部格式/external byte format: one `.masset` v3 cluster record ON DISK.
inline constexpr std::uint64_t KClusterRecordBytesV3 = 96u;

/// @brief Bytes of one v3 group record (3 u32 + 4 f32 + 1 f32 + 4 u32).
/// @note 外部格式/external byte format: one `.masset` v3 group record ON DISK.
inline constexpr std::uint64_t KGroupRecordBytesV3 = 48u;

/// @brief Bytes of one v3 group-part record (`FNanoMeshGroupPart`).
/// @note 外部格式/external byte format: one `.masset` v3 group-part record ON DISK (4 x u32).
inline constexpr std::uint64_t KGroupPartBytesV3 = 16u;

/// @brief The default position precision: `ceil(log2(1 / 0.5 mm))` == 11, i.e. a 0.488 mm grid step.
///
/// This is the Maho expression of UE's `Cluster.cpp:1016-1046` density heuristic. UE derives
/// `7 - round(avg(log2(extent)))` from its CENTIMETRE grid, which lands near a 1 mm step for centimetre-scale
/// clusters; Maho works in metres and its acceptance criterion is "a 2 km asset must reconstruct within
/// 1 mm", so the same intent is stated directly as a target reconstruction error and then clamped. A grid
/// step of 0.488 mm bounds the worst-case rounding error at 0.244 mm -- a quarter of the criterion, which
/// leaves headroom for the normal / UV terms.
///
/// A per-page grid is what makes this affordable: positions are relative to the PAGE's own integer minimum,
/// so a sub-millimetre step never has to span 2 km -- the 21-bit ceiling only has to cover the page's extent.
inline constexpr float KTargetPositionErrorMeters = 5.0e-4f;

/// @brief `NANITE_MIN_POSITION_PRECISION`.
inline constexpr std::int32_t KMinPositionPrecision = -20;

/// @brief `NANITE_MAX_POSITION_PRECISION`.
inline constexpr std::int32_t KMaxPositionPrecision = 43;

/// @brief The floor the auto-downgrade loop stops at before it gives up.
inline constexpr std::int32_t KAbsoluteMinPrecisionV3 = -20;

/// @brief The largest coordinate magnitude a quantized position may have (`NANITE_MAX_COORDINATE_VALUE`).
inline constexpr float KMaxCoordinateValue = 1.0e12f;

/// @brief Hard bound on the downgrade loop (`NaniteEncode.cpp:1078` uses `Iterations < 100`).
inline constexpr int KMaxQuantizationDowngrades = 100;

/// @brief One auxiliary stream as the v3 payload describes it (the private mirror of the payload's
///        `StreamDesc` record; no consumer ever names it).
/// @note W0.3: this is `NanoMeshPageDecodeDetail::FNanoMeshAuxStreamV3`, pulled in by the using-directive
///       above -- the alias below keeps the historical spelling for this header's own readers.
using NanoMeshPageDecodeDetail::FNanoMeshAuxStreamV3;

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

/// @brief Appends one little-endian `u16` (`AssetContainer.h` has no `AppendU16`).
inline void AppendU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	AssetContainerDetail::AppendByte(Out, static_cast<std::uint8_t>(Value & 0xFFu));
	AssetContainerDetail::AppendByte(Out, static_cast<std::uint8_t>((Value >> 8) & 0xFFu));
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
///   - `EncodePayload` -- what `IAssetService::ExportMassetAsync<FNanoMeshAsset>` writes (the legacy v2
///                        payload, byte for byte identical to what shipped);
///   - `Encode`        -- the complete `.masset` image, for `ExportAsync<FNanoMeshAsset>`;
///   - `Decode`        -- accepts a whole `.masset` image AND a bare payload (the container is unwrapped when
///                        the `MAST` magic is present), for BOTH payload versions.
///
/// The v3 entry points are explicit (`EncodeV3`, `EncodePayloadV3`, `DecodeV3`, `DecodeSinglePageV3`), so no
/// existing call site changes meaning.
template <>
struct TAssetCodec<FNanoMeshAsset>
{
	/// @brief The type key a `.masset` header carries (and the key the Hub registers the codec under).
	static constexpr std::string_view KTypeName = "FNanoMeshAsset";

	/// @brief The NEWEST payload version this build understands and writes (NM-03 / NM-06 / NM-11 / NM-17).
	static constexpr std::uint32_t KNanoMeshPayloadVersion = 3;

	/// @brief The legacy payload version `EncodePayload` still writes (see the file comment for why).
	static constexpr std::uint32_t KNanoMeshLegacyPayloadVersion = 2;

	/// @brief `true` when `Asset` can be serialized without losing or inventing a single field.
	///
	/// Stricter than `FNanoMeshAsset::IsValid()` on purpose: a persisted asset must have legal cluster
	/// ranges, in-bounds indices, component widths inside `[1, 4]`, unique attribute semantics, a legacy mirror
	/// that really is a mirror, and -- when it carries the group-part table -- parts that really do tile every
	/// group in ascending page order.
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

		// The OPTIONAL group-part table, when present, must be a real tiling of every group's child run.
		if (!Asset.GroupParts.empty())
		{
			for (const FNanoMeshGroupPart& Part : Asset.GroupParts)
			{
				if (Part.Reserved != 0u || Part.ClusterCount == 0u)
				{
					return false;
				}
			}
			for (const FNanoClusterGroup& Group : Asset.Groups)
			{
				if (Group.PartCount == 0u)
				{
					continue; // an unpopulated group: a consumer falls back to FirstCluster / ClusterCount
				}
				if (Group.FirstPart == KNanoMeshInvalidPart
					|| static_cast<std::uint64_t>(Group.FirstPart) + Group.PartCount
						> static_cast<std::uint64_t>(Asset.GroupParts.size())
					|| Group.PartCount > KNanoMeshMaxGroupParts)
				{
					return false;
				}
				std::uint64_t Covered = 0;
				for (std::uint32_t Part = 0; Part < Group.PartCount; ++Part)
				{
					Covered += Asset.GroupParts[Group.FirstPart + Part].ClusterCount;
				}
				if (Covered != Group.ClusterCount)
				{
					return false;
				}
			}
		}

		// The OPTIONAL page table, when present, must partition BOTH the cluster and the index arrays:
		// contiguous, ascending, gap-free and covering everything exactly once. A table that left a hole would
		// make a streaming renderer draw an object with a piece missing -- silently.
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

		std::uint32_t SeenTypes        = 0;
		std::uint32_t NormalComponents = 0;
		std::uint32_t Uv0Components    = 0;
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

		if (!Asset.Normals.empty() && (NormalComponents != 3u || Asset.Normals.size() != VertexCount))
		{
			return false;
		}
		if (!Asset.UV0.empty() && (Uv0Components != 2u || Asset.UV0.size() != VertexCount))
		{
			return false;
		}
		return true;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Legacy version 2: the writer every existing call site uses (byte-identical to what shipped).
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief The NATIVE `.masset` payload in the LEGACY v2 form.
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

		const std::vector<FNanoMeshPageDesc> Pages = Asset.Pages.empty()
			? std::vector<FNanoMeshPageDesc>{ NanoMeshCodecDetail::MakeWholeAssetRootPage(Asset) }
			: Asset.Pages;
		const std::uint32_t PageCount = static_cast<std::uint32_t>(Pages.size());
		if (PageCount == 0u)
		{
			Out.clear();
			return false;
		}
		const std::uint64_t DirectoryBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytes;
		const std::uint64_t PositionsStart = NanoMeshCodecDetail::KPayloadHeaderBytes + DirectoryBytes;

		std::size_t EstimatedBytes = static_cast<std::size_t>(
			PositionsStart + static_cast<std::uint64_t>(VertexCount) * sizeof(FVec3)
			+ static_cast<std::uint64_t>(IndexCount) * sizeof(std::uint32_t)
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytes
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytes
			+ static_cast<std::uint64_t>(StreamCount) * NanoMeshCodecDetail::KStreamHeaderBytes);
		for (const FNanoAttributeStream& Stream : Asset.Attributes)
		{
			EstimatedBytes += Stream.Data.size() * sizeof(float);
		}
		Out.reserve(EstimatedBytes);

		AssetContainerDetail::AppendU32(Out, NanoMeshCodecDetail::KNanoMeshPayloadMagic);
		AssetContainerDetail::AppendU32(Out, KNanoMeshLegacyPayloadVersion);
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

		for (const FNanoMeshPageDesc& Page : Pages)
		{
			FNanoMeshPageDesc Encoded = Page;
			Encoded.PageIndex = static_cast<std::uint32_t>(&Page - Pages.data());
			Encoded.FileOffset = PositionsStart + static_cast<std::uint64_t>(VertexCount) * sizeof(FVec3)
				+ static_cast<std::uint64_t>(Page.FirstIndex) * sizeof(std::uint32_t);
			Encoded.ByteSize = static_cast<std::uint64_t>(Page.IndexCount) * sizeof(std::uint32_t);
			NanoMeshCodecDetail::AppendPage(Out, Encoded);
		}

		NanoMeshCodecDetail::AppendBulk(Out, Asset.Positions);
		NanoMeshCodecDetail::AppendBulk(Out, Asset.Indices);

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
	/// The container's identity fields are left at their neutral values on purpose: the GUID and the dependency
	/// edges belong to the CALLER and are supplied by `IAssetService::ExportMassetAsync<TAsset>` (the writer
	/// every importer uses).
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

	/// @brief Decodes a `.masset` image OR a bare payload of EITHER version; leaves `Out` EMPTY on failure.
	///
	/// Validation order is the security property: magic / version / counts are checked first, then the byte
	/// requirement of each declared array is compared against the bytes that are actually present -- and only
	/// then is that one `resize` issued. A corrupt count can therefore never turn into an out-of-bounds read
	/// or an unbounded allocation.
	static bool Decode(std::span<const std::byte> Bytes, FNanoMeshAsset& Out)
	{
		Out = FNanoMeshAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload) || Payload.size() < 12u)
		{
			return false;
		}
		AssetContainerDetail::FByteReader Probe(Payload);
		std::uint32_t Magic   = 0;
		std::uint32_t Version = 0;
		if (!Probe.ReadU32(Magic) || !Probe.ReadU32(Version)
			|| Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic)
		{
			return false;
		}
		if (Version == KNanoMeshLegacyPayloadVersion)
		{
			return DecodeLegacyV2(Payload, Out);
		}
		if (Version == KNanoMeshPayloadVersion)
		{
			return DecodeV3(Payload, Out);
		}
		Out = FNanoMeshAsset{};
		return false;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Version 3: the compressed, page-local-geometry payload.
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief Wraps `EncodePayloadV3` into a complete `.masset` image.
	static bool EncodeV3(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		std::vector<std::byte> Payload;
		if (!EncodePayloadV3(Asset, Payload))
		{
			Out.clear();
			return false;
		}
		FMassetHeader Header;
		Header.TypeName = std::string(KTypeName);
		return PackMasset(Header, Payload, Out);
	}

	/// @brief The NATIVE `.masset` payload in the compressed **v3** form.
	///
	/// A v3 payload is LOSSY at the float level (positions / normals / UVs are quantized) and its vertex
	/// addressing is PAGE LOCAL: it is the form a streaming runtime wants, while `EncodePayload` (v2) stays the
	/// exact, globally addressed form.
	/// @return `false` (with `Out` cleared) for an invalid asset or a page block that cannot be encoded (a page
	///         wider than the 21-bit grid even after the downgrade loop, or more than 65535 vertices).
	static bool EncodePayloadV3(const FNanoMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Validate(Asset))
		{
			return false;
		}

		const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
		const std::uint32_t GroupCount   = static_cast<std::uint32_t>(Asset.Groups.size());

		std::vector<FNanoMeshPageDesc> Pages = Asset.Pages.empty()
			? std::vector<FNanoMeshPageDesc>{ NanoMeshCodecDetail::MakeWholeAssetRootPage(Asset) }
			: Asset.Pages;
		const std::uint32_t PageCount     = static_cast<std::uint32_t>(Pages.size());
		const std::uint32_t RootPageCount = (Asset.RootPageCount == 0u) ? 1u : Asset.RootPageCount;
		if (PageCount == 0u || RootPageCount == 0u || RootPageCount > PageCount)
		{
			return false;
		}

		std::vector<FNanoMeshGroupPart> Parts;
		std::vector<std::uint32_t>      SynthesizedPartCounts; ///< per group, when `Parts` was synthesized
		if (!Asset.GroupParts.empty())
		{
			Parts = Asset.GroupParts;
		}
		else if (!BuildDefaultGroupParts(Asset, Pages, Parts, SynthesizedPartCounts))
		{
			return false;
		}

		std::vector<std::uint32_t> AuxStreamSlots;
		for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(Asset.Attributes.size()); ++Slot)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[Slot];
			if (!NanoMeshCodecDetail::IsBakedStreamV3(Stream.AttributeType, Stream.ComponentCount))
			{
				AuxStreamSlots.push_back(Slot);
			}
		}

		// The per-page geometry blocks are built FIRST: their sizes decide every offset in the payload.
		std::vector<std::vector<std::byte>> Blocks(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			if (!BuildPageBlockV3(Asset, Pages[Slot], AuxStreamSlots, Blocks[Slot]))
			{
				Out.clear();
				return false;
			}
		}

		const std::uint64_t DirectoryBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytesV3
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytesV3
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytesV3
			+ static_cast<std::uint64_t>(Parts.size()) * NanoMeshCodecDetail::KGroupPartBytesV3
			+ static_cast<std::uint64_t>(AuxStreamSlots.size())
				* NanoMeshCodecDetail::KStreamDescBytesV3;
		const std::uint64_t ContainerBytes = NanoMeshCodecDetail::KPayloadHeaderBytesV3 + DirectoryBytes;

		std::size_t EstimatedBytes = static_cast<std::size_t>(ContainerBytes);
		for (const std::vector<std::byte>& Block : Blocks)
		{
			EstimatedBytes += Block.size();
		}
		Out.reserve(EstimatedBytes);

		// The payload-level precision is the FIRST page's precision (informational: every page carries its own).
		std::uint32_t GlobalPrecision = 0u;
		if (!NanoMeshCodecDetail::ReadU32At(Blocks[0], 24u, GlobalPrecision))
		{
			return false;
		}
		// The v3 payload's vertex count is the sum of the PAGE-LOCAL vertex counts (a shared vertex is stored
		// once per page, which is the whole point of page-local addressing), NOT the flat asset's slot count.
		std::uint64_t TotalPageVertices = 0u;
		for (const std::vector<std::byte>& Block : Blocks)
		{
			std::uint32_t PageVertices = 0u;
			if (!NanoMeshCodecDetail::ReadU32At(Block, 16u, PageVertices))
			{
				return false;
			}
			TotalPageVertices += PageVertices;
		}
		if (TotalPageVertices == 0u || TotalPageVertices > 0xFFFFFFFFu)
		{
			return false;
		}

		AssetContainerDetail::AppendU32(Out, NanoMeshCodecDetail::KNanoMeshPayloadMagic);
		AssetContainerDetail::AppendU32(Out, KNanoMeshPayloadVersion);
		AssetContainerDetail::AppendU32(Out, NanoMeshCodecDetail::KNanoMeshPayloadFormatTagV3);
		AssetContainerDetail::AppendU32(Out, Asset.LodCount);
		NanoMeshCodecDetail::AppendSphere(Out, Asset.TotalBounds);
		AssetContainerDetail::AppendU32(Out, ClusterCount);
		AssetContainerDetail::AppendU32(Out, GroupCount);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Parts.size()));
		AssetContainerDetail::AppendU32(Out, PageCount);
		AssetContainerDetail::AppendU32(Out, RootPageCount);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(AuxStreamSlots.size()));
		AssetContainerDetail::AppendU32(Out, GlobalPrecision);
		AssetContainerDetail::AppendU32(Out, KNanoMeshMaxGroupParts);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(TotalPageVertices));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Indices.size()));
		AssetContainerDetail::AppendU32(Out, 0u);
		AssetContainerDetail::AppendU32(Out, 0u);

		// The page directory, with ABSOLUTE payload byte offsets into the block region.
		std::uint64_t BlockCursor = ContainerBytes;
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			const FNanoMeshPageDesc& Page  = Pages[Slot];
			const std::uint64_t      Bytes = static_cast<std::uint64_t>(Blocks[Slot].size());
			// The v3 record describes the v3 PAGE, so `VertexCount` is the page's own de-duplicated vertex
			// count (the block header is the authority), not the legacy global min..max span.
			std::uint32_t PageVertices = 0u;
			if (!NanoMeshCodecDetail::ReadU32At(Blocks[Slot], 16u, PageVertices))
			{
				return false;
			}
			AssetContainerDetail::AppendU32(Out, Slot);
			AssetContainerDetail::AppendU32(Out, Page.FirstCluster);
			AssetContainerDetail::AppendU32(Out, Page.ClusterCount);
			AssetContainerDetail::AppendU32(Out, Page.IndexCount);
			AssetContainerDetail::AppendU32(Out, PageVertices);
			AssetContainerDetail::AppendU32(Out, Page.MinLodLevel);
			AssetContainerDetail::AppendU32(Out, Page.MaxLodLevel);
			AssetContainerDetail::AppendU32(Out, Page.bIsRootPage);
			AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Bytes));
			AssetContainerDetail::AppendU32(Out, 0u);
			AssetContainerDetail::AppendU64(Out, BlockCursor);
			AssetContainerDetail::AppendU64(Out, Bytes);
			AssetContainerDetail::AppendU64(Out, EstimateGpuBytesV3(Blocks[Slot]));
			BlockCursor += Bytes;
		}

		// The cluster records (the two page-local fields are informational: a decoded asset is globally
		// addressed, so they are written as 0 and the page block is the authority).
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
			AssetContainerDetail::AppendU32(Out, Cluster.PageIndex);
			AssetContainerDetail::AppendU32(Out, 0u);
			AssetContainerDetail::AppendU32(Out, 0u);
			AssetContainerDetail::AppendU32(Out, Cluster.PackedNormalCone);
		}

		// ── the group records and their parts ─────────────────────────────────────────────────
		std::uint32_t SynthesizedRunning = 0u;
		for (std::size_t GroupIndex = 0; GroupIndex < Asset.Groups.size(); ++GroupIndex)
		{
			const FNanoClusterGroup& Group = Asset.Groups[GroupIndex];
			// An asset that carried no part table gets the synthesized one published into its records, so the
			// payload is internally consistent either way.
			std::uint32_t FirstPart = Group.FirstPart;
			std::uint32_t PartCount = Group.PartCount;
			if (!SynthesizedPartCounts.empty())
			{
				FirstPart = SynthesizedRunning;
				PartCount = (GroupIndex < SynthesizedPartCounts.size()) ? SynthesizedPartCounts[GroupIndex] : 0u;
				SynthesizedRunning += PartCount;
			}
			AssetContainerDetail::AppendU32(Out, Group.FirstCluster);
			AssetContainerDetail::AppendU32(Out, Group.ClusterCount);
			AssetContainerDetail::AppendU32(Out, Group.LodLevel);
			NanoMeshCodecDetail::AppendSphere(Out, Group.Bounds);
			AssetContainerDetail::AppendF32(Out, Group.MaxParentError);
			AssetContainerDetail::AppendU32(Out, FirstPart);
			AssetContainerDetail::AppendU32(Out, PartCount);
			AssetContainerDetail::AppendU32(Out, 0u);
			AssetContainerDetail::AppendU32(Out, 0u);
		}
		for (const FNanoMeshGroupPart& Part : Parts)
		{
			AssetContainerDetail::AppendU32(Out, Part.PageIndex);
			AssetContainerDetail::AppendU32(Out, Part.FirstClusterInPage);
			AssetContainerDetail::AppendU32(Out, Part.ClusterCount);
			AssetContainerDetail::AppendU32(Out, 0u);
		}

		for (const std::uint32_t Slot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[Slot];
			AssetContainerDetail::AppendU32(Out,
				static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.AttributeType))
					| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.InterpolationType)) << 8)
					| (Stream.ComponentCount << 16));
			AssetContainerDetail::AppendU32(Out, 0u);
		}

		for (const std::vector<std::byte>& Block : Blocks)
		{
			NanoMeshCodecDetail::AppendRaw(Out, Block.data(), Block.size());
		}
		return true;
	}

	/// @brief Decodes a v3 payload (or a v3 `.masset` image) into a FULLY MATERIALIZED flat asset.
	///
	/// The reconstruction is exact w.r.t. what the payload says: positions are the dequantized grid values,
	/// indices are the expanded page-local ones rebased into ONE global vertex array laid out in page order, and
	/// the two legacy mirrors are rebuilt from the streams. That makes a decoded v3 asset a perfectly ordinary
	/// `FNanoMeshAsset` -- globally addressed, `VertexOffset == 0` -- so every existing consumer keeps working,
	/// while a STREAMING consumer can ignore `Positions` entirely and use `DecodeSinglePageV3`.
	static bool DecodeV3(std::span<const std::byte> Bytes, FNanoMeshAsset& Out)
	{
		Out = FNanoMeshAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}
		AssetContainerDetail::FByteReader Reader(Payload);

		const auto Reject = [&Out]() -> bool
		{
			Out = FNanoMeshAsset{};
			return false;
		};

		std::uint32_t Magic     = 0;
		std::uint32_t Version   = 0;
		std::uint32_t FormatTag = 0;
		std::uint32_t LodCount  = 0;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshPayloadVersion
			|| !Reader.ReadU32(FormatTag) || FormatTag != NanoMeshCodecDetail::KNanoMeshPayloadFormatTagV3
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

		std::uint32_t ClusterCount   = 0;
		std::uint32_t GroupCount     = 0;
		std::uint32_t GroupPartCount = 0;
		std::uint32_t PageCount      = 0;
		std::uint32_t RootPageCount  = 0;
		std::uint32_t StreamCount    = 0;
		std::uint32_t Precision      = 0;
		std::uint32_t MaxGroupParts  = 0;
		std::uint32_t VertexCount    = 0;
		std::uint32_t IndexCount     = 0;
		std::uint32_t Reserved0      = 0;
		std::uint32_t Reserved1      = 0;
		if (!Reader.ReadU32(ClusterCount) || !Reader.ReadU32(GroupCount)
			|| !Reader.ReadU32(GroupPartCount) || !Reader.ReadU32(PageCount)
			|| !Reader.ReadU32(RootPageCount) || !Reader.ReadU32(StreamCount)
			|| !Reader.ReadU32(Precision) || !Reader.ReadU32(MaxGroupParts)
			|| !Reader.ReadU32(VertexCount) || !Reader.ReadU32(IndexCount)
			|| !Reader.ReadU32(Reserved0) || !Reader.ReadU32(Reserved1))
		{
			return Reject();
		}
		(void)Precision;
		if (ClusterCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || VertexCount == 0u
			|| PageCount == 0u || PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount
			|| RootPageCount == 0u || RootPageCount > PageCount
			|| StreamCount > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams || MaxGroupParts == 0u
			|| MaxGroupParts > KNanoMeshMaxGroupParts || Reserved0 != 0u || Reserved1 != 0u)
		{
			return Reject();
		}

		const std::uint64_t TableBytes =
			static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytesV3
			+ static_cast<std::uint64_t>(ClusterCount) * NanoMeshCodecDetail::KClusterRecordBytesV3
			+ static_cast<std::uint64_t>(GroupCount) * NanoMeshCodecDetail::KGroupRecordBytesV3
			+ static_cast<std::uint64_t>(GroupPartCount) * NanoMeshCodecDetail::KGroupPartBytesV3
			+ static_cast<std::uint64_t>(StreamCount) * NanoMeshCodecDetail::KStreamDescBytesV3;
		if (!Reader.Has(static_cast<std::size_t>(TableBytes)))
		{
			return Reject();
		}

		std::vector<FNanoMeshPageDesc> Pages(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			std::uint32_t PageIndex    = 0;
			std::uint32_t FirstCluster = 0;
			std::uint32_t PageClusters = 0;
			std::uint32_t PageIndices  = 0;
			std::uint32_t PageVertices = 0;
			std::uint32_t MinLod       = 0;
			std::uint32_t MaxLod       = 0;
			std::uint32_t bRoot        = 0;
			std::uint32_t DataBytes    = 0;
			std::uint32_t Reserved     = 0;
			std::uint64_t DataOffset   = 0;
			std::uint64_t DiskBytes    = 0;
			std::uint64_t GpuBytes     = 0;
			if (!Reader.ReadU32(PageIndex) || !Reader.ReadU32(FirstCluster) || !Reader.ReadU32(PageClusters)
				|| !Reader.ReadU32(PageIndices) || !Reader.ReadU32(PageVertices) || !Reader.ReadU32(MinLod)
				|| !Reader.ReadU32(MaxLod) || !Reader.ReadU32(bRoot) || !Reader.ReadU32(DataBytes)
				|| !Reader.ReadU32(Reserved) || !Reader.ReadU64(DataOffset) || !Reader.ReadU64(DiskBytes)
				|| !Reader.ReadU64(GpuBytes))
			{
				return Reject();
			}
			if (PageIndex != Slot || Reserved != 0u || PageClusters == 0u || PageIndices == 0u
				|| (PageIndices % 3u) != 0u || DiskBytes != DataBytes || DiskBytes == 0u || bRoot > 1u
				|| DataOffset + DiskBytes > static_cast<std::uint64_t>(Payload.size())
				|| (Slot < RootPageCount) != (bRoot != 0u))
			{
				return Reject();
			}
			FNanoMeshPageDesc& Page = Pages[Slot];
			Page.PageIndex    = Slot;
			Page.FirstCluster = FirstCluster;
			Page.ClusterCount = PageClusters;
			Page.IndexCount   = PageIndices;
			Page.VertexCount  = PageVertices;
			Page.MinLodLevel  = MinLod;
			Page.MaxLodLevel  = MaxLod;
			Page.bIsRootPage  = bRoot;
			Page.FileOffset   = DataOffset;
			Page.DiskBytes    = DiskBytes;
			Page.GpuBytes     = GpuBytes;
			Page.ByteSize     = static_cast<std::uint64_t>(PageIndices) * sizeof(std::uint32_t);
			// W0.3: this descriptor's bytes are a v3 SELF-CONTAINED block, so a streaming consumer reads
			// `DiskBytes` at `FileOffset` and hands them to `DecodeNanoMeshPageV3` -- never the historical
			// `ByteSize` u32 index run.
			Page.PayloadVersion = KNanoMeshPayloadVersion;
		}

		std::vector<FNanoCluster> Clusters(ClusterCount);
		for (FNanoCluster& Cluster : Clusters)
		{
			std::uint32_t PageLocalFirstVertex = 0;
			std::uint32_t PageLocalVertexCount = 0;
			if (!Reader.ReadU32(Cluster.FirstIndex) || !Reader.ReadU32(Cluster.IndexCount)
				|| !Reader.ReadU32(Cluster.VertexOffset) || !Reader.ReadU32(Cluster.LodLevel)
				|| !Reader.ReadU32(Cluster.GroupId) || !Reader.ReadU32(Cluster.GeneratingGroupId)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.Bounds)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Cluster.ParentBounds)
				|| !Reader.ReadF32(Cluster.SelfError) || !Reader.ReadF32(Cluster.ParentError)
				|| !NanoMeshCodecDetail::ReadCone(Reader, Cluster.NormalCone)
				|| !Reader.ReadU32(Cluster.PageIndex) || !Reader.ReadU32(PageLocalFirstVertex)
				|| !Reader.ReadU32(PageLocalVertexCount) || !Reader.ReadU32(Cluster.PackedNormalCone))
			{
				return Reject();
			}
			if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
				|| static_cast<std::uint64_t>(Cluster.FirstIndex) + Cluster.IndexCount
					> static_cast<std::uint64_t>(IndexCount)
				|| Cluster.PageIndex >= PageCount)
			{
				return Reject();
			}
		}

		std::vector<FNanoClusterGroup> Groups(GroupCount);
		for (FNanoClusterGroup& Group : Groups)
		{
			std::uint32_t ReservedA = 0;
			std::uint32_t ReservedB = 0;
			if (!Reader.ReadU32(Group.FirstCluster) || !Reader.ReadU32(Group.ClusterCount)
				|| !Reader.ReadU32(Group.LodLevel)
				|| !NanoMeshCodecDetail::ReadSphere(Reader, Group.Bounds)
				|| !Reader.ReadF32(Group.MaxParentError) || !Reader.ReadU32(Group.FirstPart)
				|| !Reader.ReadU32(Group.PartCount) || !Reader.ReadU32(ReservedA)
				|| !Reader.ReadU32(ReservedB))
			{
				return Reject();
			}
			if (ReservedA != 0u || ReservedB != 0u || Group.PartCount > MaxGroupParts
				|| static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount
					> static_cast<std::uint64_t>(ClusterCount)
				|| (Group.PartCount > 0u
					&& (Group.FirstPart == KNanoMeshInvalidPart
						|| static_cast<std::uint64_t>(Group.FirstPart) + Group.PartCount
							> static_cast<std::uint64_t>(GroupPartCount))))
			{
				return Reject();
			}
		}

		std::vector<FNanoMeshGroupPart> Parts(GroupPartCount);
		for (FNanoMeshGroupPart& Part : Parts)
		{
			std::uint32_t Reserved = 0;
			if (!Reader.ReadU32(Part.PageIndex) || !Reader.ReadU32(Part.FirstClusterInPage)
				|| !Reader.ReadU32(Part.ClusterCount) || !Reader.ReadU32(Reserved))
			{
				return Reject();
			}
			if (Reserved != 0u || Part.ClusterCount == 0u || Part.PageIndex >= PageCount)
			{
				return Reject();
			}
		}

		std::vector<NanoMeshCodecDetail::FNanoMeshAuxStreamV3> AuxDescriptors(StreamCount);
		std::uint32_t                                          SeenTypes = 0;
		for (NanoMeshCodecDetail::FNanoMeshAuxStreamV3& Descriptor : AuxDescriptors)
		{
			std::uint32_t Header   = 0;
			std::uint32_t Reserved = 0;
			if (!Reader.ReadU32(Header) || !Reader.ReadU32(Reserved) || Reserved != 0u)
			{
				return Reject();
			}
			Descriptor.AttributeType = static_cast<ENanoAttributeType>(static_cast<std::uint8_t>(Header & 0xFFu));
			Descriptor.InterpolationType =
				static_cast<ENanoInterpolationType>(static_cast<std::uint8_t>((Header >> 8) & 0xFFu));
			Descriptor.ComponentCount = (Header >> 16) & 0xFFu;
			if (!NanoMeshCodecDetail::IsKnownAttributeType(Descriptor.AttributeType)
				|| !NanoMeshCodecDetail::IsKnownInterpolationType(Descriptor.InterpolationType)
				|| !NanoMeshCodecDetail::IsInterpolationCompatible(Descriptor.InterpolationType,
					Descriptor.ComponentCount)
				|| NanoMeshCodecDetail::IsBakedStreamV3(Descriptor.AttributeType, Descriptor.ComponentCount))
			{
				return Reject();
			}
			const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Descriptor.AttributeType);
			if ((SeenTypes & TypeBit) != 0u)
			{
				return Reject();
			}
			SeenTypes |= TypeBit;
		}

		FNanoAttributeStream NormalStream;
		NormalStream.AttributeType     = ENanoAttributeType::Normal;
		NormalStream.InterpolationType = ENanoInterpolationType::NormalizedVec3;
		NormalStream.ComponentCount    = 3u;
		NormalStream.Data.reserve(static_cast<std::size_t>(VertexCount) * 3u);

		FNanoAttributeStream UvStream;
		UvStream.AttributeType     = ENanoAttributeType::UV0;
		UvStream.InterpolationType = ENanoInterpolationType::Linear;
		UvStream.ComponentCount    = 2u;
		UvStream.Data.reserve(static_cast<std::size_t>(VertexCount) * 2u);

		std::vector<FNanoAttributeStream> AuxStreams(AuxDescriptors.size());
		for (std::size_t Index = 0; Index < AuxDescriptors.size(); ++Index)
		{
			AuxStreams[Index].AttributeType     = AuxDescriptors[Index].AttributeType;
			AuxStreams[Index].InterpolationType = AuxDescriptors[Index].InterpolationType;
			AuxStreams[Index].ComponentCount    = AuxDescriptors[Index].ComponentCount;
			AuxStreams[Index].Data.reserve(static_cast<std::size_t>(VertexCount)
				* AuxDescriptors[Index].ComponentCount);
		}

		Out.Positions.reserve(VertexCount);
		Out.Indices.reserve(IndexCount);

		std::uint64_t ClusterCursor = 0;
		std::uint64_t IndexCursor   = 0;
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			const FNanoMeshPageDesc& Page = Pages[Slot];
			if (Page.FirstCluster != ClusterCursor || IndexCursor + Page.IndexCount > IndexCount)
			{
				return Reject();
			}
			const std::span<const std::byte> Block(
				Payload.data() + static_cast<std::ptrdiff_t>(Page.FileOffset),
				static_cast<std::size_t>(Page.DiskBytes));

			FNanoMeshPageData PageData;
			if (!DecodePageBlockV3(Block, PageData))
			{
				return Reject();
			}
			if (PageData.PageIndex != Slot || PageData.ClusterCount != Page.ClusterCount
				|| PageData.IndexCount != Page.IndexCount || PageData.VertexCount != Page.VertexCount
				|| PageData.Attributes.size() != AuxStreams.size())
			{
				return Reject();
			}
			// The page's own descriptor list must agree with the payload's stream table, or the flat-asset
			// reconstruction would append the wrong stream's data.
			for (std::size_t AuxIndex = 0; AuxIndex < AuxStreams.size(); ++AuxIndex)
			{
				const FNanoAttributeStream& PageStream = PageData.Attributes[AuxIndex];
				if (PageStream.AttributeType != AuxStreams[AuxIndex].AttributeType
					|| PageStream.InterpolationType != AuxStreams[AuxIndex].InterpolationType
					|| PageStream.ComponentCount != AuxStreams[AuxIndex].ComponentCount)
				{
					return Reject();
				}
			}

			const std::uint32_t VertexBase = static_cast<std::uint32_t>(Out.Positions.size());
			Out.Positions.insert(Out.Positions.end(), PageData.Positions.begin(), PageData.Positions.end());
			for (const FVec3& Normal : PageData.Normals)
			{
				NormalStream.Data.push_back(Normal.X);
				NormalStream.Data.push_back(Normal.Y);
				NormalStream.Data.push_back(Normal.Z);
			}
			for (const FVec2& Uv : PageData.UV0)
			{
				UvStream.Data.push_back(Uv.X);
				UvStream.Data.push_back(Uv.Y);
			}

			for (std::size_t AuxIndex = 0; AuxIndex < AuxStreams.size(); ++AuxIndex)
			{
				if (AuxIndex >= PageData.Attributes.size())
				{
					return Reject();
				}
				const FNanoAttributeStream& Source = PageData.Attributes[AuxIndex];
				if (Source.ComponentCount != AuxStreams[AuxIndex].ComponentCount)
				{
					return Reject();
				}
				AuxStreams[AuxIndex].Data.insert(AuxStreams[AuxIndex].Data.end(), Source.Data.begin(),
					Source.Data.end());
			}

			for (std::size_t ClusterSlot = 0; ClusterSlot < PageData.Clusters.size(); ++ClusterSlot)
			{
				const FNanoMeshPageCluster& PageCluster = PageData.Clusters[ClusterSlot];
				FNanoCluster&               Cluster     = Clusters[ClusterCursor + ClusterSlot];
				if (Cluster.IndexCount != PageCluster.IndexCount)
				{
					return Reject();
				}
				Cluster.FirstIndex   = static_cast<std::uint32_t>(IndexCursor);
				Cluster.VertexOffset = 0; // the decoded asset is GLOBALLY addressed
				Cluster.PageIndex    = Slot;
				if (Cluster.PackedNormalCone == 0u)
				{
					Cluster.PackedNormalCone = NanoPackNormalCone(Cluster.NormalCone);
				}
			}

			for (const std::uint32_t LocalIndex : PageData.Indices)
			{
				if (LocalIndex >= PageData.Positions.size())
				{
					return Reject();
				}
				Out.Indices.push_back(VertexBase + LocalIndex);
			}
			IndexCursor += PageData.IndexCount;
			ClusterCursor += Page.ClusterCount;
			Out.Pages.push_back(Page);
		}

		if (ClusterCursor != ClusterCount || IndexCursor != IndexCount
			|| Out.Positions.size() != VertexCount)
		{
			return Reject();
		}
		Out.Clusters   = std::move(Clusters);
		Out.Groups     = std::move(Groups);
		Out.GroupParts = std::move(Parts);

		for (const std::uint32_t Index : Out.Indices)
		{
			if (static_cast<std::size_t>(Index) >= Out.Positions.size())
			{
				return Reject();
			}
		}

		Out.Attributes.push_back(std::move(NormalStream));
		Out.Attributes.push_back(std::move(UvStream));
		for (FNanoAttributeStream& Stream : AuxStreams)
		{
			if (Stream.Data.size() != Out.Positions.size() * static_cast<std::size_t>(Stream.ComponentCount))
			{
				return Reject();
			}
			Out.Attributes.push_back(std::move(Stream));
		}
		std::sort(Out.Attributes.begin(), Out.Attributes.end(),
			[](const FNanoAttributeStream& Left, const FNanoAttributeStream& Right)
			{
				return static_cast<std::uint8_t>(Left.AttributeType)
					< static_cast<std::uint8_t>(Right.AttributeType);
			});

		Out.Normals.resize(Out.Positions.size());
		Out.UV0.resize(Out.Positions.size());
		for (const FNanoAttributeStream& Stream : Out.Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				std::memcpy(Out.Normals.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount == 2u)
			{
				std::memcpy(Out.UV0.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
		}

		Out.LodCount      = LodCount;
		Out.TotalBounds   = TotalBounds;
		Out.RootPageCount = RootPageCount;
		return Out.IsValid();
	}

	/// @brief Decodes ONE v3 page block into its self-contained, page-local geometry (NM-06).
	///
	/// This is the "install a page with zero CPU geometry" entry point: `PageBytes` are exactly the
	/// `Page.DiskBytes` bytes a `VFS::ReadFileRange(Path, Page.FileOffset, Page.DiskBytes, ...)` returned, and
	/// the result is the dequantized vertex block + expanded page-local indices + the per-cluster reference
	/// tables -- i.e. what a page pool uploads, with no global vertex array involved.
	///
	/// @param PageBytes The page block bytes (the `"NMPG"` block, not the whole payload).
	/// @param Out       Replaced with the decoded page; cleared on every failure.
	[[nodiscard]] static bool DecodeSinglePageV3(std::span<const std::byte> PageBytes, FNanoMeshPageData& Out)
	{
		return DecodePageBlockV3(PageBytes, Out);
	}

	/// @brief Reads ONLY the page directory out of a payload / `.masset` image of either version.
	///
	/// This is the "plan residency without reading the geometry" entry point: the directory lives in the
	/// payload HEADER, so a loader can hand this function the first few hundred bytes a `VFS::ReadFileRange`
	/// returned instead of the whole 300 k-vertex file. `Page.FileOffset` is already an ABSOLUTE payload byte
	/// offset (and, for v3, `Page.DiskBytes` is the exact number of bytes to read for that page).
	///
	/// @param Bytes    A whole `.masset` image, a whole bare payload, or (for a bare payload) any PREFIX that
	///                 contains the fixed header plus `PageCount * recordBytes`.
	/// @param OutPages Replaced with the directory; cleared on every failure.
	/// @return `false` for a bad magic / version / reserved word, a zero page count, or too few bytes.
	[[nodiscard]] static bool DecodePageDirectory(std::span<const std::byte> Bytes,
		std::vector<FNanoMeshPageDesc>& OutPages)
	{
		OutPages.clear();

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload) || Payload.size() < 12u)
		{
			return false;
		}
		AssetContainerDetail::FByteReader Probe(Payload);
		std::uint32_t Magic   = 0;
		std::uint32_t Version = 0;
		if (!Probe.ReadU32(Magic) || !Probe.ReadU32(Version)
			|| Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic)
		{
			return false;
		}
		if (Version == KNanoMeshLegacyPayloadVersion)
		{
			return DecodePageDirectoryV2(Payload, OutPages);
		}
		if (Version == KNanoMeshPayloadVersion)
		{
			return DecodePageDirectoryV3(Payload, OutPages);
		}
		return false;
	}

	/// @brief Decodes ONE page's index bytes for a LEGACY (v2) payload.
	///
	/// The v2 page payload is a bare little-endian `uint32` index list: that is the whole point of re-packing
	/// the asset in page order, and it is why a v2 page upload is one `UploadBuffer` window with no parsing. A
	/// v3 page is self-contained and decoded by `DecodeSinglePageV3` instead.
	///
	/// @param PageBytes  The bytes `VFS::ReadFileRange(Path, Page.FileOffset, Page.ByteSize, ...)` produced.
	/// @param OutIndices Replaced with the page's indices; cleared on every failure.
	[[nodiscard]] static bool DecodeSinglePageIndices(std::span<const std::byte> PageBytes,
		std::vector<std::uint32_t>& OutIndices)
	{
		OutIndices.clear();
		if (PageBytes.empty() || (PageBytes.size() % sizeof(std::uint32_t)) != 0u)
		{
			return false;
		}
		OutIndices.resize(PageBytes.size() / sizeof(std::uint32_t));
		std::memcpy(OutIndices.data(), PageBytes.data(), PageBytes.size());
		return true;
	}

private:
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Legacy version 2 decoder (unchanged behaviour).
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	static bool DecodeLegacyV2(std::span<const std::byte> Payload, FNanoMeshAsset& Out)
	{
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
			|| !Reader.ReadU32(Version) || Version != KNanoMeshLegacyPayloadVersion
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

		std::uint32_t VertexCount   = 0;
		std::uint32_t IndexCount    = 0;
		std::uint32_t ClusterCount  = 0;
		std::uint32_t GroupCount    = 0;
		std::uint32_t StreamCount   = 0;
		std::uint32_t PageCount     = 0;
		std::uint32_t RootPageCount = 0;
		std::uint32_t Reserved      = 0;
		if (!Reader.ReadU32(VertexCount) || !Reader.ReadU32(IndexCount)
			|| !Reader.ReadU32(ClusterCount) || !Reader.ReadU32(GroupCount)
			|| !Reader.ReadU32(StreamCount) || !Reader.ReadU32(PageCount)
			|| !Reader.ReadU32(RootPageCount) || !Reader.ReadU32(Reserved))
		{
			return Reject();
		}

		if (VertexCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u || ClusterCount == 0u
			|| StreamCount == 0u || StreamCount > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams
			|| PageCount == 0u || PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount
			|| RootPageCount == 0u || RootPageCount > PageCount || Reserved != 0u)
		{
			return Reject();
		}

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
			if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
				|| static_cast<std::uint64_t>(Cluster.FirstIndex) + Cluster.IndexCount
					> static_cast<std::uint64_t>(IndexCount))
			{
				return Reject();
			}
			// The 4-byte packed cone is DERIVED: a v2 record does not carry it, so it is rebuilt here.
			Cluster.PackedNormalCone = NanoPackNormalCone(Cluster.NormalCone);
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

		std::uint32_t SeenTypes = 0;
		Out.Attributes.reserve(StreamCount);
		for (std::uint32_t StreamIndex = 0; StreamIndex < StreamCount; ++StreamIndex)
		{
			std::uint32_t StreamHeader   = 0;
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

		for (const std::uint32_t Index : Out.Indices)
		{
			if (static_cast<std::size_t>(Index) >= Out.Positions.size())
			{
				return Reject();
			}
		}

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
				return Reject(); // page 0 IS the first Root Page: without it an object can leave a hole
			}
		}

		for (const FNanoAttributeStream& Stream : Out.Attributes)
		{
			if (Stream.AttributeType == ENanoAttributeType::Normal && Stream.ComponentCount == 3u)
			{
				Out.Normals.resize(VertexCount);
				std::memcpy(Out.Normals.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
			else if (Stream.AttributeType == ENanoAttributeType::UV0 && Stream.ComponentCount == 2u)
			{
				Out.UV0.resize(VertexCount);
				std::memcpy(Out.UV0.data(), Stream.Data.data(), Stream.Data.size() * sizeof(float));
			}
		}

		Out.LodCount      = LodCount;
		Out.TotalBounds   = TotalBounds;
		Out.Pages         = std::move(Pages);
		Out.RootPageCount = RootPageCount;
		return Out.IsValid();
	}

	/// @brief Reads only the LEGACY (v2) page directory out of a payload / prefix.
	[[nodiscard]] static bool DecodePageDirectoryV2(std::span<const std::byte> Payload,
		std::vector<FNanoMeshPageDesc>& OutPages)
	{
		AssetContainerDetail::FByteReader Reader(Payload);

		std::uint32_t       Magic     = 0;
		std::uint32_t       Version   = 0;
		std::uint32_t       LodCount  = 0;
		FNanoBoundingSphere TotalBounds;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshLegacyPayloadVersion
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

	/// @brief Reads only the v3 page directory out of a payload / prefix.
	[[nodiscard]] static bool DecodePageDirectoryV3(std::span<const std::byte> Payload,
		std::vector<FNanoMeshPageDesc>& OutPages)
	{
		AssetContainerDetail::FByteReader Reader(Payload);

		std::uint32_t       Magic     = 0;
		std::uint32_t       Version   = 0;
		std::uint32_t       FormatTag = 0;
		std::uint32_t       LodCount  = 0;
		FNanoBoundingSphere TotalBounds;
		if (!Reader.ReadU32(Magic) || Magic != NanoMeshCodecDetail::KNanoMeshPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KNanoMeshPayloadVersion
			|| !Reader.ReadU32(FormatTag) || FormatTag != NanoMeshCodecDetail::KNanoMeshPayloadFormatTagV3
			|| !Reader.ReadU32(LodCount) || LodCount < 1u || LodCount > KNanoMeshMaxLodLevels
			|| !NanoMeshCodecDetail::ReadSphere(Reader, TotalBounds))
		{
			return false;
		}

		std::uint32_t Header[12] = {};
		for (std::uint32_t& Word : Header)
		{
			if (!Reader.ReadU32(Word))
			{
				return false;
			}
		}
		const std::uint32_t PageCount     = Header[3];
		const std::uint32_t RootPageCount = Header[4];
		const std::uint32_t StreamCount   = Header[5];
		const std::uint32_t MaxGroupParts = Header[7];
		const std::uint32_t Reserved0     = Header[10];
		const std::uint32_t Reserved1     = Header[11];
		if (PageCount == 0u || PageCount > NanoMeshCodecDetail::KNanoMeshMaxPageCount
			|| RootPageCount == 0u || RootPageCount > PageCount || Reserved0 != 0u || Reserved1 != 0u
			|| StreamCount > NanoMeshCodecDetail::KNanoMeshMaxSerializedStreams || MaxGroupParts == 0u
			|| MaxGroupParts > KNanoMeshMaxGroupParts)
		{
			return false;
		}

		if (!Reader.Has(static_cast<std::size_t>(
				static_cast<std::uint64_t>(PageCount) * NanoMeshCodecDetail::KPageRecordBytesV3)))
		{
			return false;
		}
		std::vector<FNanoMeshPageDesc> Pages(PageCount);
		for (std::uint32_t Slot = 0; Slot < PageCount; ++Slot)
		{
			std::uint32_t PageIndex    = 0;
			std::uint32_t FirstCluster = 0;
			std::uint32_t PageClusters = 0;
			std::uint32_t PageIndices  = 0;
			std::uint32_t PageVertices = 0;
			std::uint32_t MinLod       = 0;
			std::uint32_t MaxLod       = 0;
			std::uint32_t bRoot        = 0;
			std::uint32_t DataBytes    = 0;
			std::uint32_t Reserved     = 0;
			std::uint64_t DataOffset   = 0;
			std::uint64_t DiskBytes    = 0;
			std::uint64_t GpuBytes     = 0;
			if (!Reader.ReadU32(PageIndex) || !Reader.ReadU32(FirstCluster) || !Reader.ReadU32(PageClusters)
				|| !Reader.ReadU32(PageIndices) || !Reader.ReadU32(PageVertices) || !Reader.ReadU32(MinLod)
				|| !Reader.ReadU32(MaxLod) || !Reader.ReadU32(bRoot) || !Reader.ReadU32(DataBytes)
				|| !Reader.ReadU32(Reserved) || !Reader.ReadU64(DataOffset) || !Reader.ReadU64(DiskBytes)
				|| !Reader.ReadU64(GpuBytes))
			{
				Pages.clear();
				return false;
			}
			if (PageIndex != Slot || Reserved != 0u || PageClusters == 0u || PageIndices == 0u
				|| (PageIndices % 3u) != 0u || DiskBytes != DataBytes || DiskBytes == 0u || bRoot > 1u)
			{
				Pages.clear();
				return false;
			}
			FNanoMeshPageDesc& Page = Pages[Slot];
			Page.PageIndex    = Slot;
			Page.FirstCluster = FirstCluster;
			Page.ClusterCount = PageClusters;
			Page.IndexCount   = PageIndices;
			Page.VertexCount  = PageVertices;
			Page.MinLodLevel  = MinLod;
			Page.MaxLodLevel  = MaxLod;
			Page.bIsRootPage  = bRoot;
			Page.FileOffset   = DataOffset;
			Page.DiskBytes    = DiskBytes;
			Page.GpuBytes     = GpuBytes;
			Page.ByteSize     = static_cast<std::uint64_t>(PageIndices) * sizeof(std::uint32_t);
			// W0.3: this descriptor's bytes are a v3 SELF-CONTAINED block, so a streaming consumer reads
			// `DiskBytes` at `FileOffset` and hands them to `DecodeNanoMeshPageV3` -- never the historical
			// `ByteSize` u32 index run.
			Page.PayloadVersion = KNanoMeshPayloadVersion;
		}
		OutPages = std::move(Pages);
		return true;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// v3 page-block writer / reader + the quantization kernel.
	// ══════════════════════════════════════════════════════════════════════════════════════════════

	/// @brief The result of planning one page's quantization grid (`NaniteEncode.cpp:1004-1147`).
	struct FPageQuantization
	{
		std::int32_t  Precision = 0;    ///< `2^Precision` grid steps per object-space unit.
		float         Scale     = 1.0f; ///< `2^Precision`.
		float         RcpScale  = 1.0f; ///< `2^-Precision`.
		std::int64_t  Min[3]    = { 0, 0, 0 };
		std::uint32_t Bits[3]   = { 1u, 1u, 1u };
	};

	/// @brief Quantizes one axis to the page grid. THE single quantizer: the planner, the writer and the
	///        reader must all agree bit for bit, so there is exactly one of these.
	[[nodiscard]] static std::int64_t QuantizeAxis(float Value, float Scale) noexcept
	{
		return static_cast<std::int64_t>(std::llround(
			static_cast<double>(Value) * static_cast<double>(Scale)));
	}

	/// @brief Plans one page's quantization grid, with UE's automatic downgrade loop.
	///
	/// `NaniteEncode.cpp:1052-1080`: if the page's quantized extent does not fit the 21-bit ceiling, the scale
	/// is halved and the precision decremented, up to 100 times. The Maho difference is that the INITIAL
	/// precision comes from the caller's target reconstruction error (`KTargetPositionErrorMeters`) rather than
	/// UE's centimetre-grid heuristic -- see that constant's comment.
	[[nodiscard]] static bool PlanPageQuantization(const std::vector<FVec3>& Positions,
		FPageQuantization& Out) noexcept
	{
		if (Positions.empty())
		{
			return false;
		}
		std::int32_t Precision = static_cast<std::int32_t>(
			std::ceil(std::log2(1.0 / static_cast<double>(NanoMeshCodecDetail::KTargetPositionErrorMeters))));
		Precision = (std::max)(Precision, 4);
		Precision = (std::min)(Precision, NanoMeshCodecDetail::KMaxPositionPrecision);

		const std::int64_t MaxQuantizedValue =
			static_cast<std::int64_t>((1u << KNanoMeshMaxPositionQuantizationBits) - 1u);

		for (int Iteration = 0; Iteration < NanoMeshCodecDetail::KMaxQuantizationDowngrades; ++Iteration)
		{
			const float Scale = std::exp2(static_cast<float>(Precision));
			if (!(Scale > 0.0f) || !std::isfinite(Scale))
			{
				return false;
			}
			std::int64_t IntMin[3] = { 0, 0, 0 };
			std::int64_t IntMax[3] = { 0, 0, 0 };
			bool         bFits     = true;
			bool         bFirst    = true;
			for (const FVec3& Position : Positions)
			{
				const float Coordinates[3] = { Position.X, Position.Y, Position.Z };
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					if (!std::isfinite(Coordinates[Axis])
						|| std::fabs(Coordinates[Axis]) > NanoMeshCodecDetail::KMaxCoordinateValue)
					{
						return false;
					}
					const std::int64_t Quantized = QuantizeAxis(Coordinates[Axis], Scale);
					if (Quantized < -2147483648LL || Quantized > 2147483647LL)
					{
						bFits = false;
						break;
					}
					IntMin[Axis] = bFirst ? Quantized : (std::min)(IntMin[Axis], Quantized);
					IntMax[Axis] = bFirst ? Quantized : (std::max)(IntMax[Axis], Quantized);
				}
				if (!bFits)
				{
					break;
				}
				bFirst = false;
			}
			if (bFits)
			{
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					const std::int64_t Extent = IntMax[Axis] - IntMin[Axis];
					if (Extent < 0 || Extent > MaxQuantizedValue)
					{
						bFits = false;
						break;
					}
				}
			}
			if (bFits)
			{
				Out.Precision = Precision;
				Out.Scale     = Scale;
				Out.RcpScale  = 1.0f / Scale;
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					Out.Min[Axis]  = IntMin[Axis];
					const std::uint32_t Count = static_cast<std::uint32_t>(IntMax[Axis] - IntMin[Axis] + 1);
					Out.Bits[Axis] = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo(Count));
				}
				return true;
			}
			--Precision;
			if (Precision < NanoMeshCodecDetail::KAbsoluteMinPrecisionV3)
			{
				return false;
			}
		}
		return false;
	}

	/// @brief The bytes one page's vertex run occupies (`ceil(bits / 8)` per vertex, byte aligned).
	[[nodiscard]] static std::uint32_t VertexStrideBytesV3(const FPageQuantization& Quantization,
		std::uint32_t UvBitsU, std::uint32_t UvBitsV) noexcept
	{
		const std::uint32_t Bits = Quantization.Bits[0] + Quantization.Bits[1] + Quantization.Bits[2]
			+ 2u * NanoMeshCodecDetail::KNormalBitsV3 + UvBitsU + UvBitsV;
		return (Bits + 7u) / 8u;
	}

	/// @brief The `EncodeUVFloat` encoding of `0.0f` (the value an absent UV decodes to).
	[[nodiscard]] static std::uint32_t ZeroUvEncodedV3() noexcept
	{
		return NanoMeshCodecDetail::EncodeUVFloat(0.0f, NanoMeshCodecDetail::KUvMantissaBitsV3);
	}

	/// @brief Builds one page's self-contained geometry block (v3).
	[[nodiscard]] static bool BuildPageBlockV3(const FNanoMeshAsset& Asset, const FNanoMeshPageDesc& Page,
		const std::vector<std::uint32_t>& AuxStreamSlots, std::vector<std::byte>& OutBlock)
	{
		OutBlock.clear();
		if (Page.ClusterCount == 0u || Page.IndexCount == 0u)
		{
			return false;
		}
		const std::uint64_t PageEnd = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
		if (PageEnd > Asset.Clusters.size())
		{
			return false;
		}

		// ── 1) the page's PAGE-LOCAL vertex set: ascending unique GLOBAL ids (a total order) ────
		std::vector<std::uint32_t> Globals;
		Globals.reserve(static_cast<std::size_t>(Page.IndexCount));
		for (std::uint32_t Slot = Page.FirstCluster; Slot < PageEnd; ++Slot)
		{
			const FNanoCluster& Cluster = Asset.Clusters[Slot];
			for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
			{
				Globals.push_back(Asset.Indices[Cluster.FirstIndex + Corner]);
			}
		}
		std::sort(Globals.begin(), Globals.end());
		Globals.erase(std::unique(Globals.begin(), Globals.end()), Globals.end());
		if (Globals.empty() || Globals.size() > KNanoMeshMaxPageVertices)
		{
			// A page may not exceed the 16-bit reference ceiling. The builder keeps pages far below it; a
			// hand-built asset that does not is refused instead of producing an undecodable payload.
			return false;
		}
		const auto LocalOf = [&Globals](std::uint32_t Global) -> std::uint32_t
		{
			return static_cast<std::uint32_t>(
				std::lower_bound(Globals.begin(), Globals.end(), Global) - Globals.begin());
		};

		std::vector<FVec3> Positions;
		Positions.reserve(Globals.size());
		for (const std::uint32_t Global : Globals)
		{
			Positions.push_back(Asset.Positions[Global]);
		}

		// ── 2) the quantization grid ───────────────────────────────────────────────────────────
		FPageQuantization Quantization;
		if (!PlanPageQuantization(Positions, Quantization))
		{
			return false;
		}

		// ── 3) normals and UVs, per page-local vertex ─────────────────────────────────────────
		const FNanoAttributeStream* NormalStream = Asset.FindAttribute(ENanoAttributeType::Normal);
		const FNanoAttributeStream* UvStream     = Asset.FindAttribute(ENanoAttributeType::UV0);
		const bool bHasNormal = (NormalStream != nullptr && NormalStream->ComponentCount == 3u);
		const bool bHasUv     = (UvStream != nullptr && UvStream->ComponentCount == 2u);

		std::vector<std::uint32_t> EncodedU(Globals.size(), 0u);
		std::vector<std::uint32_t> EncodedV(Globals.size(), 0u);
		std::uint32_t              UvMinU  = ZeroUvEncodedV3();
		std::uint32_t              UvMinV  = UvMinU;
		std::uint32_t              UvBitsU = 1u;
		std::uint32_t              UvBitsV = 1u;
		if (bHasUv)
		{
			std::uint32_t MaxU = 0u;
			std::uint32_t MaxV = 0u;
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				const std::size_t Base = static_cast<std::size_t>(Globals[Local]) * 2u;
				EncodedU[Local] = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 0u],
					NanoMeshCodecDetail::KUvMantissaBitsV3);
				EncodedV[Local] = NanoMeshCodecDetail::EncodeUVFloat(UvStream->Data[Base + 1u],
					NanoMeshCodecDetail::KUvMantissaBitsV3);
				UvMinU          = (Local == 0u) ? EncodedU[Local] : (std::min)(UvMinU, EncodedU[Local]);
				UvMinV          = (Local == 0u) ? EncodedV[Local] : (std::min)(UvMinV, EncodedV[Local]);
				MaxU            = (std::max)(MaxU, EncodedU[Local]);
				MaxV            = (std::max)(MaxV, EncodedV[Local]);
			}
			UvBitsU = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxU - UvMinU) + 1u));
			UvBitsV = (std::max)(1u, NanoMeshCodecDetail::CeilLogTwo((MaxV - UvMinV) + 1u));
			UvBitsU = (std::min)(UvBitsU, NanoMeshCodecDetail::KUvBitsV3);
			UvBitsV = (std::min)(UvBitsV, NanoMeshCodecDetail::KUvBitsV3);
		}

		const std::uint32_t Stride = VertexStrideBytesV3(Quantization, UvBitsU, UvBitsV);

		// ── 4) the per-cluster vertex tables and their compressed index runs ──────────────────
		struct FClusterPlan
		{
			std::uint32_t             FirstVertexTableEntry = 0;
			std::uint32_t             VertexCount           = 0;
			std::uint32_t             TriangleCount         = 0;
			std::uint32_t             FirstIndex            = 0;
			std::uint32_t             IndexBits             = 0;
			std::uint32_t             FirstIndexByte        = 0;
			std::vector<std::uint16_t> Table;   ///< cluster-local -> page-local
			std::vector<std::byte>     Indices; ///< the zigzag-delta bit stream
		};
		std::vector<FClusterPlan> Plans(Page.ClusterCount);

		std::uint32_t TotalClusterVertices = 0;
		std::uint32_t TotalClusterIndices  = 0;
		for (std::uint32_t Slot = 0; Slot < Page.ClusterCount; ++Slot)
		{
			const FNanoCluster& Cluster = Asset.Clusters[Page.FirstCluster + Slot];
			FClusterPlan&       Plan    = Plans[Slot];
			Plan.FirstVertexTableEntry  = TotalClusterVertices;
			Plan.FirstIndex             = TotalClusterIndices;
			Plan.TriangleCount          = Cluster.IndexCount / 3u;

			// First-use order inside the cluster: deterministic, and it keeps nearby indices close so the
			// zigzag deltas stay small.
			std::vector<std::uint32_t> ClusterLocalOfPage(Globals.size(), 0xFFFFFFFFu);
			std::vector<std::uint32_t> ClusterLocalIndices;
			ClusterLocalIndices.reserve(static_cast<std::size_t>(Cluster.IndexCount));
			for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
			{
				const std::uint32_t Global = Asset.Indices[Cluster.FirstIndex + Corner];
				const std::uint32_t PageLocal = LocalOf(Global);
				if (PageLocal >= Globals.size() || Globals[PageLocal] != Global)
				{
					return false; // an index that did not come from this page's own scan: a broken asset
				}
				if (ClusterLocalOfPage[PageLocal] == 0xFFFFFFFFu)
				{
					ClusterLocalOfPage[PageLocal] = static_cast<std::uint32_t>(Plan.Table.size());
					Plan.Table.push_back(static_cast<std::uint16_t>(PageLocal));
				}
				ClusterLocalIndices.push_back(ClusterLocalOfPage[PageLocal]);
			}
			Plan.VertexCount = static_cast<std::uint32_t>(Plan.Table.size());
			if (Plan.VertexCount == 0u || Plan.VertexCount > 0xFFFFu)
			{
				return false;
			}
			// UE uses 8 bits for a 128-vertex cluster; the general rule is `ceilLogTwo(V) + 1`, which gives
			// exactly 8 for 128 and leaves the delta room `ShortestWrap` needs: `[-2^(b-1), 2^(b-1))` has to
			// cover `[-(V-1), V-1]`.
			Plan.IndexBits = (std::min)(NanoMeshCodecDetail::CeilLogTwo(Plan.VertexCount) + 1u, 21u);

			NanoMeshCodecDetail::FBitWriter Writer;
			std::int32_t                   Previous = 0;
			for (const std::uint32_t ClusterLocal : ClusterLocalIndices)
			{
				const std::int32_t Current = static_cast<std::int32_t>(ClusterLocal);
				const std::int32_t Delta =
					NanoMeshCodecDetail::ShortestWrap(Current - Previous, Plan.IndexBits);
				Writer.Write(NanoMeshCodecDetail::EncodeZigZag(Delta), Plan.IndexBits);
				Previous = Current;
			}
			Writer.Align();
			Plan.Indices = Writer.Data();

			TotalClusterVertices += Plan.VertexCount;
			TotalClusterIndices += Cluster.IndexCount;
		}
		if (TotalClusterIndices != Page.IndexCount)
		{
			return false;
		}

		// ── 5) the header and the vertex / reference / cluster tables ─────────────────────────
		const std::uint64_t HeaderBytes  = NanoMeshCodecDetail::KPageBlockHeaderBytesV3;
		const std::uint64_t VertexBytes  = static_cast<std::uint64_t>(Globals.size()) * Stride;
		const std::uint64_t TableBytes   = static_cast<std::uint64_t>(TotalClusterVertices) * 2u;
		const std::uint64_t ClusterBytes = static_cast<std::uint64_t>(Page.ClusterCount)
			* NanoMeshCodecDetail::KPageClusterHeaderBytesV3;

		std::uint64_t IndexBytes = 0u;
		for (FClusterPlan& Plan : Plans)
		{
			Plan.FirstIndexByte = static_cast<std::uint32_t>(IndexBytes);
			IndexBytes += Plan.Indices.size();
		}

		OutBlock.reserve(static_cast<std::size_t>(
			HeaderBytes + VertexBytes + TableBytes + ClusterBytes + IndexBytes + 256u));

		AssetContainerDetail::AppendU32(OutBlock, NanoMeshCodecDetail::KNanoMeshPageBlockMagic);
		AssetContainerDetail::AppendU32(OutBlock, KNanoMeshPayloadVersion);
		AssetContainerDetail::AppendU32(OutBlock, Page.PageIndex);
		AssetContainerDetail::AppendU32(OutBlock, Page.ClusterCount);
		AssetContainerDetail::AppendU32(OutBlock, static_cast<std::uint32_t>(Globals.size()));
		AssetContainerDetail::AppendU32(OutBlock, Page.IndexCount);
		AssetContainerDetail::AppendU32(OutBlock, static_cast<std::uint32_t>(Quantization.Precision));
		AssetContainerDetail::AppendU32(OutBlock, TotalClusterVertices);
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			AssetContainerDetail::AppendU32(OutBlock, static_cast<std::uint32_t>(Quantization.Min[Axis]));
		}
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			AssetContainerDetail::AppendU32(OutBlock, Quantization.Bits[Axis]);
		}
		AssetContainerDetail::AppendU32(OutBlock, UvBitsU);
		AssetContainerDetail::AppendU32(OutBlock, UvBitsV);
		AssetContainerDetail::AppendU32(OutBlock, Stride);
		AssetContainerDetail::AppendU32(OutBlock, static_cast<std::uint32_t>(AuxStreamSlots.size()));
		AssetContainerDetail::AppendU32(OutBlock, UvMinU);
		AssetContainerDetail::AppendU32(OutBlock, UvMinV);
		for (int Reserved = 0; Reserved < 4; ++Reserved)
		{
			AssetContainerDetail::AppendU32(OutBlock, 0u);
		}

		// The page's OWN auxiliary stream descriptors: this is what makes a page block SELF-CONTAINED, i.e.
		// installable from the range bytes alone with no payload-level table in hand (`DecodeSinglePageV3`).
		for (const std::uint32_t StreamSlot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[StreamSlot];
			AssetContainerDetail::AppendU32(OutBlock,
				static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.AttributeType))
					| (static_cast<std::uint32_t>(static_cast<std::uint8_t>(Stream.InterpolationType)) << 8)
					| (Stream.ComponentCount << 16));
			AssetContainerDetail::AppendU32(OutBlock, 0u);
		}

		// ── 6) the bit-packed vertex runs ─────────────────────────────────────────────────────
		{
			NanoMeshCodecDetail::FBitWriter Writer;
			Writer.Data().reserve(static_cast<std::size_t>(VertexBytes));
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				const std::uint32_t Global     = Globals[Local];
				const FVec3&        Position   = Asset.Positions[Global];
				const float         Coordinates[3] = { Position.X, Position.Y, Position.Z };
				for (int Axis = 0; Axis < 3; ++Axis)
				{
					const std::int64_t Quantized = QuantizeAxis(Coordinates[Axis], Quantization.Scale);
					const std::int64_t Delta     = Quantized - Quantization.Min[Axis];
					if (Delta < 0 || (Quantization.Bits[Axis] < 32u
										 && Delta >= (1LL << Quantization.Bits[Axis])))
					{
						return false; // the grid plan and the quantizer disagree: a bug, never a silent wrap
					}
					Writer.Write(static_cast<std::uint32_t>(Delta), Quantization.Bits[Axis]);
				}

				FVec3 Normal{ 0.0f, 0.0f, 1.0f };
				if (bHasNormal)
				{
					const std::size_t Base = static_cast<std::size_t>(Global) * 3u;
					Normal = FVec3{ NormalStream->Data[Base + 0u], NormalStream->Data[Base + 1u],
						NormalStream->Data[Base + 2u] };
				}
				const std::uint32_t NormalBits = NanoOctahedralEncode12(Normal);
				Writer.Write(NormalBits & 0xFFFu, NanoMeshCodecDetail::KNormalBitsV3);
				Writer.Write((NormalBits >> 12) & 0xFFFu, NanoMeshCodecDetail::KNormalBitsV3);

				Writer.Write(EncodedU[Local] - UvMinU, UvBitsU);
				Writer.Write(EncodedV[Local] - UvMinV, UvBitsV);
				Writer.Align();
			}
			Writer.Align();
			if (Writer.Data().size() != VertexBytes)
			{
				return false;
			}
			NanoMeshCodecDetail::AppendRaw(OutBlock, Writer.Data().data(), Writer.Data().size());
		}

		// ── 7) the per-cluster 16-bit page-local vertex reference tables ──────────────────────
		for (const FClusterPlan& Plan : Plans)
		{
			for (const std::uint16_t Reference : Plan.Table)
			{
				NanoMeshCodecDetail::AppendU16(OutBlock, Reference);
			}
		}

		// ── 8) the per-cluster headers ────────────────────────────────────────────────────────
		for (std::uint32_t Slot = 0; Slot < Page.ClusterCount; ++Slot)
		{
			const FClusterPlan& Plan = Plans[Slot];
			AssetContainerDetail::AppendU32(OutBlock, Slot);
			AssetContainerDetail::AppendU32(OutBlock, Plan.FirstVertexTableEntry);
			AssetContainerDetail::AppendU32(OutBlock, Plan.VertexCount);
			AssetContainerDetail::AppendU32(OutBlock, Plan.TriangleCount);
			AssetContainerDetail::AppendU32(OutBlock, Plan.FirstIndexByte);
			AssetContainerDetail::AppendU32(OutBlock, Plan.IndexBits);
			AssetContainerDetail::AppendU32(OutBlock, Plan.FirstIndex);
			AssetContainerDetail::AppendU32(OutBlock, 0u);
		}

		// ── 9) the per-cluster index bit streams ──────────────────────────────────────────────
		for (const FClusterPlan& Plan : Plans)
		{
			NanoMeshCodecDetail::AppendRaw(OutBlock, Plan.Indices.data(), Plan.Indices.size());
		}

		// ── 10) the auxiliary stream blocks (16-bit quantized, per page) ──────────────────────
		for (const std::uint32_t StreamSlot : AuxStreamSlots)
		{
			const FNanoAttributeStream& Stream = Asset.Attributes[StreamSlot];
			const std::uint32_t         Count  = Stream.ComponentCount;
			if (Count == 0u || Count > KNanoMeshMaxAttributeComponents)
			{
				return false;
			}
			float Min[KNanoMeshMaxAttributeComponents]   = { 0.0f, 0.0f, 0.0f, 0.0f };
			float Scale[KNanoMeshMaxAttributeComponents] = { 0.0f, 0.0f, 0.0f, 0.0f };
			for (std::uint32_t Component = 0; Component < Count; ++Component)
			{
				float Low    = 0.0f;
				float High   = 0.0f;
				bool  bFirst = true;
				for (std::size_t Local = 0; Local < Globals.size(); ++Local)
				{
					const float Value =
						Stream.Data[static_cast<std::size_t>(Globals[Local]) * Count + Component];
					if (!std::isfinite(Value))
					{
						return false;
					}
					Low    = bFirst ? Value : (std::min)(Low, Value);
					High   = bFirst ? Value : (std::max)(High, Value);
					bFirst = false;
				}
				const float Range = High - Low;
				if (!(Range > 0.0f))
				{
					Min[Component]   = Low;
					Scale[Component] = 0.0f;
				}
				else if (Stream.InterpolationType == ENanoInterpolationType::DiscreteDominant
					&& Range <= 65535.0f)
				{
					// A discrete id must round-trip EXACTLY: an integer range is stored as `value - min`.
					Min[Component]   = std::floor(Low);
					Scale[Component] = 1.0f;
				}
				else
				{
					Min[Component]   = Low;
					Scale[Component] = Range / 65535.0f;
				}
			}
			for (std::uint32_t Component = 0; Component < Count; ++Component)
			{
				AssetContainerDetail::AppendF32(OutBlock, Min[Component]);
				AssetContainerDetail::AppendF32(OutBlock, Scale[Component]);
			}
			for (std::size_t Local = 0; Local < Globals.size(); ++Local)
			{
				for (std::uint32_t Component = 0; Component < Count; ++Component)
				{
					const float Value =
						Stream.Data[static_cast<std::size_t>(Globals[Local]) * Count + Component];
					std::uint32_t Quantized = 0u;
					if (Scale[Component] > 0.0f)
					{
						const double Scaled = (static_cast<double>(Value)
												  - static_cast<double>(Min[Component]))
							/ static_cast<double>(Scale[Component]);
						const double Clamped = (Scaled < 0.0) ? 0.0 : ((Scaled > 65535.0) ? 65535.0 : Scaled);
						Quantized            = static_cast<std::uint32_t>(Clamped + 0.5);
					}
					NanoMeshCodecDetail::AppendU16(OutBlock, static_cast<std::uint16_t>(Quantized));
				}
			}
		}
		return true;
	}

	/// @brief The exact number of bytes one decoded page needs on the GPU (its vertex block + references).
	[[nodiscard]] static std::uint64_t EstimateGpuBytesV3(std::span<const std::byte> Block) noexcept
	{
		if (Block.size() < NanoMeshCodecDetail::KPageBlockHeaderBytesV3)
		{
			return 0u;
		}
		std::uint32_t VertexCount          = 0u;
		std::uint32_t TotalClusterVertices = 0u;
		if (!NanoMeshCodecDetail::ReadU32At(Block, 16u, VertexCount)
			|| !NanoMeshCodecDetail::ReadU32At(Block, 28u, TotalClusterVertices))
		{
			return 0u;
		}
		// The installed layout is the GPUDriven streaming vertex format (8 B position + 4 B octahedral
		// normal + 4 B UV == 16 B per vertex) plus the 16-bit reference tables.
		return static_cast<std::uint64_t>(VertexCount) * 16u
			+ static_cast<std::uint64_t>(TotalClusterVertices) * 2u;
	}

	/// @brief Decodes one v3 page block (shared by `DecodeV3` and `DecodeSinglePageV3`).
	///
	/// W0.3: the body lives in `<NanoMesh/NanoMeshPageDecode.h>` (`Maho::DecodeNanoMeshPageV3`), so a
	/// streaming consumer with NO `<Asset/...>` dependency installs a page with the very SAME code this
	/// codec decodes. There is exactly one implementation; this is a forwarding call, never a copy.
	[[nodiscard]] static bool DecodePageBlockV3(std::span<const std::byte> Block, FNanoMeshPageData& Out)
	{
		return DecodeNanoMeshPageV3(Block, Out);
	}

	/// @brief Fills `OutParts` with one part per group when the asset carries no part table.
	///
	/// The single-part form is the group-aligned page layout (a group's children then live entirely on one
	/// page), which is what a default build produces. A group that straddles pages gets REAL multi-part records
	/// only when the builder emitted them, so this synthesis can never silently "fix" a broken layout.
	///
	/// `OutPartCounts` receives the synthesized part count PER GROUP (aligned with `Asset.Groups`), which is
	/// what lets the encoder publish a consistent `FNanoClusterGroup::FirstPart` / `PartCount` even for an asset
	/// that never had a part table.
	[[nodiscard]] static bool BuildDefaultGroupParts(const FNanoMeshAsset& Asset,
		const std::vector<FNanoMeshPageDesc>& Pages, std::vector<FNanoMeshGroupPart>& OutParts,
		std::vector<std::uint32_t>& OutPartCounts)
	{
		OutParts.clear();
		OutPartCounts.clear();
		OutParts.reserve(Asset.Groups.size());
		OutPartCounts.reserve(Asset.Groups.size());
		for (const FNanoClusterGroup& Group : Asset.Groups)
		{
			std::uint32_t Parts = 0;
			for (const FNanoMeshPageDesc& Page : Pages)
			{
				const std::uint64_t PageBegin  = Page.FirstCluster;
				const std::uint64_t PageEnd    = static_cast<std::uint64_t>(Page.FirstCluster) + Page.ClusterCount;
				const std::uint64_t GroupBegin = Group.FirstCluster;
				const std::uint64_t GroupEnd   = static_cast<std::uint64_t>(Group.FirstCluster) + Group.ClusterCount;
				const std::uint64_t OverlapBegin = (std::max)(PageBegin, GroupBegin);
				const std::uint64_t OverlapEnd   = (std::min)(PageEnd, GroupEnd);
				if (OverlapEnd <= OverlapBegin)
				{
					continue;
				}
				FNanoMeshGroupPart Part;
				Part.PageIndex          = Page.PageIndex;
				Part.FirstClusterInPage = static_cast<std::uint32_t>(OverlapBegin - PageBegin);
				Part.ClusterCount       = static_cast<std::uint32_t>(OverlapEnd - OverlapBegin);
				OutParts.push_back(Part);
				++Parts;
				if (Parts > KNanoMeshMaxGroupParts)
				{
					return false;
				}
			}
			if (Parts == 0u)
			{
				return false; // a group that lives on no page is a broken layout: refuse instead of guessing
			}
			OutPartCounts.push_back(Parts);
		}
		return !OutParts.empty();
	}
};

static_assert(sizeof(FVec3) == 3u * sizeof(float) && sizeof(FVec2) == 2u * sizeof(float),
	"The `.masset` v2 bulk arrays copy `FVec3` / `FVec2` verbatim: they must have no padding");
static_assert(TAssetCodec<FNanoMeshAsset>::KNanoMeshPayloadVersion == 3u,
	"The NanoMesh payload version is the first field a decoder reads; a change needs a new number");
static_assert(TAssetCodec<FNanoMeshAsset>::KNanoMeshLegacyPayloadVersion == 2u,
	"`EncodePayload` still writes the byte-stable legacy v2 layout every existing consumer reads");
// W0.3: the PAGE-BLOCK decoder lives in `<NanoMesh/NanoMeshPageDecode.h>` and carries its own version
// constant so it needs no codec at all. The two numbers describe the same payload generation, so they are
// pinned together here: a version bump that touched only one of them would make a v3 page block decode as a
// v2 payload (or vice versa) instead of failing loudly.
static_assert(NanoMeshCodecDetail::KNanoMeshPageVersionV3 == TAssetCodec<FNanoMeshAsset>::KNanoMeshPayloadVersion,
	"the page-block version and the payload version are the same payload generation: bump them together");
static_assert(NanoMeshCodecDetail::KPageRecordBytes == 10u * 4u + 2u * 8u,
	"a v2 page record is 10 u32 fields plus the two 64-bit file offsets");
static_assert(NanoMeshCodecDetail::KPayloadHeaderBytes == 15u * 4u,
	"a v2 payload header is 15 u32 fields");
static_assert(NanoMeshCodecDetail::KPayloadHeaderBytesV3 == 4u * 4u + 4u * 4u + 8u * 4u + 4u * 4u,
	"a v3 payload header is 4 + 4 + 8 + 4 u32 fields == 80 bytes");
static_assert(NanoMeshCodecDetail::KPageRecordBytesV3 == 10u * 4u + 3u * 8u,
	"a v3 page record is 10 u32 fields plus three 64-bit offsets/sizes");
static_assert(NanoMeshCodecDetail::KClusterRecordBytesV3 == 6u * 4u + 14u * 4u + 4u * 4u,
	"a v3 cluster record is 6 u32 + 14 f32 + 4 u32 == 96 bytes");
static_assert(NanoMeshCodecDetail::KGroupRecordBytesV3 == 12u * 4u,
	"a v3 group record is 12 u32 fields == 48 bytes");
static_assert(NanoMeshCodecDetail::KPageBlockHeaderBytesV3 == 24u * 4u,
	"a v3 page-block header is 24 u32 fields == 96 bytes");
static_assert(NanoMeshCodecDetail::KPageClusterHeaderBytesV3 == 8u * 4u,
	"a v3 page-local cluster header is 8 u32 fields == 32 bytes");
static_assert(NanoMeshCodecDetail::KUvBitsV3 == 20u,
	"`EncodeUVFloat` needs 1 sign + 5 exponent + 14 mantissa bits per UV component");

} // namespace Maho
