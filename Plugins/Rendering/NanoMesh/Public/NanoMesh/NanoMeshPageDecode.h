/// @file
/// @brief The PURE-MEMORY, PURE-CPU half of the NanoMesh **version 3** page payload: the self-contained
///        page-block decoder (`DecodeNanoMeshPageV3`), the decoded page value
///        (`FNanoMeshDecodedPageV3`) and every bit-unpacking / dequantization helper it needs.
///
/// # Why this header exists (W0.3 / NM-06)
///
/// `NanoMeshCodec.h` is the PERSISTENCE adapter: it specializes `TAssetCodec<FNanoMeshAsset>` and is the
/// only place in the plugin that names a `.masset` container, which is why it includes
/// `<Asset/AssetContainer.h>`. A STREAMING consumer (the `GPUDriven` page pool) must not pay that
/// include: its whole contract is "one page == one `VFS::ReadFileRange` == one self-contained geometry
/// block", and the block is SELF-DESCRIBING (its header carries the quantization grid, the bit widths and
/// its own auxiliary-stream descriptors), so decoding it needs neither the payload directory nor a
/// container.
///
/// This header is therefore the ZERO-ASSET-DEPENDENCY slice:
///   - **include red line**: `<NanoMesh/INanoMesh.h>` + the C++ standard library, and nothing else. No
///     `<Asset/...>`, no RHI, no Render, no platform, no third-party;
///   - **codec is the SAME code, never a copy**: `NanoMeshCodec.h` includes this header and re-uses
///     `NanoMeshPageDecodeDetail` through a namespace using-directive, so there is exactly ONE
///     implementation of `DecodeUVFloat`, of the bit reader and of the page decoder in the tree;
///   - **header-only**: `NanoMesh.Interfaces` is an include path, so a consumer that links nothing at all
///     (`GPUDriven` is exactly such a consumer) can install a v3 page.
///
/// # The page block, byte for byte (little endian)
/// @code
/// u32 PageMagic = 0x47504D4E ("NMPG"), PageVersion = 3, PageIndex, ClusterCount,
///     VertexCount, IndexCount, PositionPrecision (i32), TotalClusterVertices      (32 B)
/// i32 QuantMinX, QuantMinY, QuantMinZ                                            (12 B)
/// u32 NumBitsX, NumBitsY, NumBitsZ                                               (12 B)
/// u32 UvBitsU, UvBitsV                                                           ( 8 B)
/// u32 VertexStrideBytes, AuxStreamCount, UvMinU, UvMinV, Reserved0..3           (32 B) == 96 B
/// AuxStreamDesc[AuxStreamCount] : u32 packed (type | interp << 8 | components << 16), u32 Reserved
/// u8[VertexCount * VertexStrideBytes]  bit-packed vertex runs (byte aligned per vertex):
///        posX(NumBitsX) posY(NumBitsY) posZ(NumBitsZ) normalU(12) normalV(12)
///        uvU(UvBitsU) uvV(UvBitsV)
/// u16[TotalClusterVertices]            per-cluster page-local vertex references (16-bit)
/// ClusterHeader[ClusterCount]          : u32 { Index, FirstVertexTableEntry, VertexCount,
///                                             TriangleCount, FirstIndexByte, IndexBits,
///                                             FirstIndex, Reserved(0) }            (32 B each)
/// index bit stream                     : per cluster `TriangleCount * 3` values of `IndexBits`,
///                                        zigzag-delta + ShortestWrap, byte aligned per cluster
/// AuxStream[AuxStreamCount]            : f32 Min[Components], f32 Scale[Components],
///                                        u16 Data[VertexCount * Components]
/// @endcode
///
/// Hostile input: every count is bounded against the bytes that are ACTUALLY there before anything is
/// resized (a 4 GiB vertex count in a 200-byte block is a clean `false`, not a 48 GiB allocation), the
/// declared stride is re-derived from the bit widths and compared, the block's exact size is a pure
/// function of the header and is verified BEFORE the first slice, and every decoded vertex reference and
/// index is range-checked.
#pragma once

#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace Maho
{

namespace NanoMeshPageDecodeDetail
{

/// @brief The v3 page-block magic `"NMPG"`, read as a little-endian `u32`.
inline constexpr std::uint32_t KNanoMeshPageBlockMagic = 0x47504D4Eu;

/// @brief The page-block format version this header decodes (`TAssetCodec<FNanoMeshAsset>::KNanoMeshPayloadVersion`).
inline constexpr std::uint32_t KNanoMeshPageVersionV3 = 3u;

/// @brief Hard bound on the serialized auxiliary-stream count (one slot per `ENanoAttributeType` value).
inline constexpr std::uint32_t KNanoMeshMaxSerializedStreams = 8u;

/// @brief Bytes of the v3 page-block header (24 x u32).
/// @note 外部格式/external byte format: the `.masset` v3 PAGE-BLOCK header ON DISK, not a C++ struct.
inline constexpr std::uint64_t KPageBlockHeaderBytesV3 = 96u;

/// @brief Bytes of one v3 page-local cluster header (8 x u32).
/// @note 外部格式/external byte format: one on-disk page-local cluster header (written field by field).
inline constexpr std::uint64_t KPageClusterHeaderBytesV3 = 32u;

/// @brief Bytes of one v3 auxiliary-stream descriptor (u32 packed header + u32 reserved).
/// @note 外部格式/external byte format: one on-disk stream descriptor (u32 + u32).
inline constexpr std::uint64_t KStreamDescBytesV3 = 8u;

/// @brief Bits of one octahedral normal channel in a v3 vertex run (2 x 12 == 24 bits per normal).
inline constexpr std::uint32_t KNormalBitsV3 = 12u;

/// @brief Mantissa bits of `EncodeUVFloat` in a v3 vertex run (`NANITE_UV_FLOAT_MAX_MANTISSA_BITS`).
inline constexpr std::uint32_t KUvMantissaBitsV3 = 14u;

/// @brief How many bits one `EncodeUVFloat` value occupies: 1 sign + 5 exponent + mantissa.
inline constexpr std::uint32_t KUvBitsV3 = 1u + 5u + KUvMantissaBitsV3;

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

/// @brief `true` when this stream is baked into the v3 per-page vertex run (a 3-wide normal, a 2-wide UV0).
///
/// Every other semantic -- including a `Normal` / `UV0` stream whose width is not the canonical 3 / 2 --
/// travels through the per-page auxiliary block, so an unusual width degrades to "16-bit quantized" instead of
/// silently losing the stream.
[[nodiscard]] constexpr bool IsBakedStreamV3(ENanoAttributeType Type, std::uint32_t ComponentCount) noexcept
{
	return (Type == ENanoAttributeType::Normal && ComponentCount == 3u)
		|| (Type == ENanoAttributeType::UV0 && ComponentCount == 2u);
}

/// @brief One auxiliary stream as the v3 payload describes it (the private mirror of the payload's
///        `StreamDesc` record; no consumer ever names it).
struct FNanoMeshAuxStreamV3
{
	ENanoAttributeType     AttributeType     = ENanoAttributeType::Custom0;
	ENanoInterpolationType InterpolationType = ENanoInterpolationType::Linear;
	std::uint32_t          ComponentCount    = 0;
};

// ── bit-level helpers (shared by the v3 writer and reader, so both live here) ───────────────────────

/// @brief The smallest `n` with `2^n >= Value` (UE's `FMath::CeilLogTwo`).
[[nodiscard]] inline std::uint32_t CeilLogTwo(std::uint32_t Value) noexcept
{
	if (Value <= 1u)
	{
		return 0u;
	}
	--Value;
	std::uint32_t Result = 0u;
	while (Value != 0u)
	{
		Value >>= 1;
		++Result;
	}
	return Result;
}

/// @brief `NaniteEncode.cpp:1610-1625`: folds `Value` into `[-2^(Bits-1), 2^(Bits-1))` (arithmetic wrap).
[[nodiscard]] inline std::int32_t ShortestWrap(std::int32_t Value, std::uint32_t NumBits) noexcept
{
	if (NumBits == 0u || NumBits >= 32u)
	{
		return Value;
	}
	const std::int32_t Shift = static_cast<std::int32_t>(32u - NumBits);
	return (Value << Shift) >> Shift;
}

/// @brief `EncodeZigZag(X) = (X << 1) ^ (X >> 31)`: signed deltas become small unsigned values.
[[nodiscard]] inline std::uint32_t EncodeZigZag(std::int32_t Value) noexcept
{
	return (static_cast<std::uint32_t>(Value) << 1) ^ static_cast<std::uint32_t>(Value >> 31);
}

/// @brief The inverse of `EncodeZigZag`.
[[nodiscard]] inline std::int32_t DecodeZigZag(std::uint32_t Value) noexcept
{
	const std::uint32_t Sign = ~(Value & 1u) + 1u;
	return static_cast<std::int32_t>((Value >> 1) ^ Sign);
}

/// @brief `NaniteEncode.cpp:1186-1229` `EncodeUVFloat`: a custom float whose `[0,1]` range is DENORMAL.
///
/// The encoded value preserves the original float's ORDER when read as an unsigned integer (positive values
/// set the sign bit, negative values clear it and invert exponent+mantissa), which is exactly what makes the
/// per-page `min + delta` coding valid: a monotone encoder means a delta in encoded space is a delta in value
/// space.
[[nodiscard]] inline std::uint32_t EncodeUVFloat(float Value, std::uint32_t NumMantissaBits) noexcept
{
	if (!std::isfinite(Value))
	{
		return 0u;
	}
	const std::uint32_t SignBitPosition = 5u + NumMantissaBits;
	std::uint32_t       FloatBits      = 0u;
	std::memcpy(&FloatBits, &Value, sizeof(FloatBits));
	const std::uint32_t AbsFloatBits = FloatBits & 0x7FFFFFFFu;

	std::uint32_t Result = 0u;
	if (AbsFloatBits < 0x3F800000u)
	{
		// Denormal encoding: the whole mantissa is fraction bits, so `[0,1)` gets UNIFORM precision.
		float AbsFloat = 0.0f;
		std::memcpy(&AbsFloat, &AbsFloatBits, sizeof(AbsFloat));
		Result = static_cast<std::uint32_t>(static_cast<double>(AbsFloat)
			* static_cast<double>(1u << NumMantissaBits) + 0.5);
	}
	else
	{
		const std::uint32_t Shift = 23u - NumMantissaBits;
		const std::uint32_t Tmp   = (AbsFloatBits - 0x3F000000u) + (1u << (Shift - 1u));
		Result = (std::min)(Tmp >> Shift, (1u << SignBitPosition) - 1u);
	}

	const std::uint32_t SignMask = (1u << SignBitPosition) - (FloatBits >> 31u);
	Result ^= SignMask;
	return Result;
}

/// @brief `NaniteEncode.cpp:1150-1161` `DecodeUVFloat`: the exact inverse of `EncodeUVFloat`.
[[nodiscard]] inline float DecodeUVFloat(std::uint32_t EncodedValue, std::uint32_t NumMantissaBits) noexcept
{
	const std::uint32_t Mask             = (1u << (5u + NumMantissaBits)) - 1u;
	const bool          bNegative        = (EncodedValue <= Mask);
	const std::uint32_t ExponentMantissa = (bNegative ? ~EncodedValue : EncodedValue) & Mask;

	const std::uint32_t FloatBits = 0x3F000000u + (ExponentMantissa << (23u - NumMantissaBits));
	float               Result    = 0.0f;
	std::memcpy(&Result, &FloatBits, sizeof(Result));
	Result = (std::min)(Result * 2.0f - 1.0f, Result); // stretch the denormals from [0.5,1] to [0,1]
	return bNegative ? -Result : Result;
}

/// @brief An append-only bit writer. Every logical run is byte aligned by an explicit `Align()`.
class FBitWriter
{
public:
	void Reset() noexcept
	{
		Bytes.clear();
		Accumulator = 0u;
		BitCount    = 0u;
	}

	/// @brief Appends the low `Bits` bits of `Value` (`1 <= Bits <= 32`; `0` is a no-op).
	void Write(std::uint32_t Value, std::uint32_t Bits)
	{
		if (Bits == 0u)
		{
			return;
		}
		const std::uint32_t Masked = (Bits >= 32u) ? Value : (Value & ((1u << Bits) - 1u));
		Accumulator |= static_cast<std::uint64_t>(Masked) << BitCount;
		BitCount += Bits;
		while (BitCount >= 8u)
		{
			Bytes.push_back(static_cast<std::byte>(Accumulator & 0xFFu));
			Accumulator >>= 8u;
			BitCount -= 8u;
		}
	}

	/// @brief Flushes the partial byte (zero padded) so the NEXT run starts byte aligned.
	void Align()
	{
		if (BitCount > 0u)
		{
			Bytes.push_back(static_cast<std::byte>(Accumulator & 0xFFu));
			Accumulator = 0u;
			BitCount    = 0u;
		}
	}

	[[nodiscard]] std::vector<std::byte>& Data() noexcept { return Bytes; }

private:
	std::vector<std::byte> Bytes;
	std::uint64_t          Accumulator = 0u;
	std::uint32_t          BitCount    = 0u;
};

/// @brief The matching reader: any read past the end fails (`false`) instead of wrapping.
class FBitReader
{
public:
	FBitReader(std::span<const std::byte> InBytes, std::size_t InBegin)
		: Bytes(InBytes)
		, Cursor(InBegin)
		, Accumulator(0u)
		, BitCount(0u)
	{
	}

	[[nodiscard]] bool Read(std::uint32_t Bits, std::uint32_t& OutValue)
	{
		if (Bits == 0u)
		{
			OutValue = 0u;
			return true;
		}
		if (Bits > 32u)
		{
			return false;
		}
		while (BitCount < Bits)
		{
			if (Cursor >= Bytes.size())
			{
				return false;
			}
			Accumulator |= static_cast<std::uint64_t>(Bytes[Cursor]) << BitCount;
			++Cursor;
			BitCount += 8u;
		}
		const std::uint32_t Mask = (Bits >= 32u) ? 0xFFFFFFFFu : ((1u << Bits) - 1u);
		OutValue                 = static_cast<std::uint32_t>(Accumulator) & Mask;
		Accumulator >>= Bits;
		BitCount -= Bits;
		return true;
	}

	/// @brief Discards the partial byte so the NEXT run starts byte aligned.
	void Align() noexcept
	{
		Accumulator = 0u;
		BitCount    = 0u;
	}

private:
	std::span<const std::byte> Bytes;
	std::size_t                Cursor;
	std::uint64_t              Accumulator;
	std::uint32_t              BitCount;
};

/// @brief Reads one little-endian `u16` out of a raw byte range.
[[nodiscard]] inline bool ReadU16At(std::span<const std::byte> Bytes, std::size_t Offset,
	std::uint16_t& OutValue) noexcept
{
	if (Offset + 2u > Bytes.size())
	{
		return false;
	}
	OutValue = static_cast<std::uint16_t>(static_cast<std::uint16_t>(Bytes[Offset])
		| static_cast<std::uint16_t>(static_cast<std::uint16_t>(Bytes[Offset + 1u]) << 8));
	return true;
}

/// @brief Reads one little-endian `u32` out of a raw byte range.
[[nodiscard]] inline bool ReadU32At(std::span<const std::byte> Bytes, std::size_t Offset,
	std::uint32_t& OutValue) noexcept
{
	if (Offset + 4u > Bytes.size())
	{
		return false;
	}
	OutValue = static_cast<std::uint32_t>(Bytes[Offset])
		| (static_cast<std::uint32_t>(Bytes[Offset + 1u]) << 8)
		| (static_cast<std::uint32_t>(Bytes[Offset + 2u]) << 16)
		| (static_cast<std::uint32_t>(Bytes[Offset + 3u]) << 24);
	return true;
}

} // namespace NanoMeshPageDecodeDetail

/// @brief One cluster of a DECODED v3 page, in the page's OWN address space (NM-06).
///
/// The indices of the cluster are page-local (`< FNanoMeshPageData::VertexCount`), so a streaming consumer
/// uploads the page's vertex block and the page's index block into one pool window and never touches a global
/// vertex array.
struct FNanoMeshPageCluster
{
	std::uint32_t FirstIndex  = 0; ///< Offset into `FNanoMeshPageData::Indices` (page-local).
	std::uint32_t IndexCount  = 0; ///< Triangles * 3.
	std::uint32_t FirstVertex = 0; ///< First entry of this cluster's 16-bit reference table.
	std::uint32_t VertexCount = 0; ///< Number of distinct vertices this cluster addresses.
};

/// @brief The decoded, self-contained geometry of ONE v3 page (what a runtime installer consumes).
///
/// `Positions` / `Normals` / `UV0` are the DEQUANTIZED page-local vertices in page order, and `Indices` are the
/// fully expanded page-local indices -- exactly the arrays a GPU page pool needs, with no global vertex array
/// and no quantization work at install time.
struct FNanoMeshPageData
{
	std::uint32_t PageIndex    = 0;
	std::uint32_t ClusterCount = 0;
	std::uint32_t VertexCount  = 0;
	std::uint32_t IndexCount   = 0;

	/// @brief The per-page quantization precision the positions were snapped to (`2^Precision` per unit).
	std::int32_t QuantizationPrecision = 0;

	std::vector<FVec3>         Positions;
	std::vector<FVec3>         Normals;
	std::vector<FVec2>         UV0;
	std::vector<std::uint32_t> Indices;

	std::vector<FNanoMeshPageCluster> Clusters;

	/// @brief Per-cluster 16-bit page-local vertex reference tables, concatenated in cluster order.
	std::vector<std::uint16_t> VertexReferences;

	/// @brief Decoded auxiliary streams (every semantic that is not the baked normal / UV0 pair).
	std::vector<FNanoAttributeStream> Attributes;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return !Positions.empty() && !Indices.empty() && !Clusters.empty()
			&& Normals.size() == Positions.size() && UV0.size() == Positions.size();
	}
};

/// @brief The W0.3 name of `FNanoMeshPageData`: one v3 page's decoded, page-local geometry.
///
/// Kept as an ALIAS rather than a second type so a runtime installer and the codec can never disagree about
/// what "a decoded page" is (there is exactly one definition, in this header).
using FNanoMeshDecodedPageV3 = FNanoMeshPageData;

/// @brief Decodes ONE v3 page block into its self-contained, page-local geometry (NM-06).
///
/// This is the "install a page with zero CPU geometry" entry point: `PageBytes` are exactly the
/// `FNanoMeshPageDesc::DiskBytes` bytes a `VFS::ReadFileRange(Path, Page.FileOffset, Page.DiskBytes, ...)`
/// returned, and the result is the dequantized vertex block + expanded page-local indices + the per-cluster
/// reference tables -- i.e. what a page pool uploads, with no global vertex array involved.
///
/// The block is SELF-DESCRIBING: its header carries the quantization grid, the bit widths and its own
/// auxiliary-stream descriptors, so nothing outside these bytes is needed to install the page.
///
/// @param PageBytes The page block bytes (the `"NMPG"` block, not the whole payload).
/// @param Out       Replaced with the decoded page; cleared on every failure.
[[nodiscard]] inline bool DecodeNanoMeshPageV3(std::span<const std::byte> PageBytes,
	FNanoMeshPageData& Out)
{
	using namespace NanoMeshPageDecodeDetail;

	Out = FNanoMeshPageData{};
	const std::size_t HeaderBytes = static_cast<std::size_t>(KPageBlockHeaderBytesV3);
	if (PageBytes.size() < HeaderBytes)
	{
		return false;
	}
	std::uint32_t Words[24] = {};
	for (std::size_t Index = 0; Index < 24u; ++Index)
	{
		if (!ReadU32At(PageBytes, Index * 4u, Words[Index]))
		{
			return false;
		}
	}
	if (Words[0] != KNanoMeshPageBlockMagic || Words[1] != KNanoMeshPageVersionV3
		|| Words[20] != 0u || Words[21] != 0u || Words[22] != 0u || Words[23] != 0u)
	{
		return false;
	}
	const std::uint32_t PageIndex            = Words[2];
	const std::uint32_t ClusterCount         = Words[3];
	const std::uint32_t VertexCount          = Words[4];
	const std::uint32_t IndexCount           = Words[5];
	// The precision is a SIGNED exponent (`2^Precision`): a large asset may legitimately need a negative
	// precision after the downgrade loop, so the field is reinterpreted, never treated as a magnitude.
	const std::int32_t  Precision            = static_cast<std::int32_t>(Words[6]);
	const std::uint32_t TotalClusterVertices = Words[7];
	const std::int32_t  QuantMin[3] = { static_cast<std::int32_t>(Words[8]),
		static_cast<std::int32_t>(Words[9]), static_cast<std::int32_t>(Words[10]) };
	const std::uint32_t Bits[3]  = { Words[11], Words[12], Words[13] };
	const std::uint32_t UvBitsU  = Words[14];
	const std::uint32_t UvBitsV  = Words[15];
	const std::uint32_t Stride   = Words[16];
	const std::uint32_t AuxCount = Words[17];
	const std::uint32_t UvMinU   = Words[18];
	const std::uint32_t UvMinV   = Words[19];

	if (ClusterCount == 0u || VertexCount == 0u || IndexCount == 0u || (IndexCount % 3u) != 0u
		|| TotalClusterVertices == 0u || Bits[0] == 0u || Bits[0] > KNanoMeshMaxPositionQuantizationBits
		|| Bits[1] == 0u || Bits[1] > KNanoMeshMaxPositionQuantizationBits || Bits[2] == 0u
		|| Bits[2] > KNanoMeshMaxPositionQuantizationBits || UvBitsU == 0u
		|| UvBitsU > KUvBitsV3 || UvBitsV == 0u
		|| UvBitsV > KUvBitsV3 || Stride == 0u
		|| AuxCount > KNanoMeshMaxSerializedStreams)
	{
		return false;
	}
	const std::uint32_t ExpectedStride = (Bits[0] + Bits[1] + Bits[2]
											 + 2u * KNormalBitsV3 + UvBitsU + UvBitsV + 7u)
		/ 8u;
	if (Stride != ExpectedStride)
	{
		return false;
	}

	// ── the page's own auxiliary descriptors ─────────────────────────────────────────────
	const std::size_t AuxDescBegin = HeaderBytes;
	const std::size_t AuxDescBytes = static_cast<std::size_t>(AuxCount)
		* static_cast<std::size_t>(KStreamDescBytesV3);
	if (PageBytes.size() < AuxDescBegin + AuxDescBytes)
	{
		return false;
	}
	std::vector<FNanoMeshAuxStreamV3> AuxDescriptors(AuxCount);
	std::uint32_t                     SeenTypes = 0u;
	for (std::uint32_t Slot = 0; Slot < AuxCount; ++Slot)
	{
		std::uint32_t Header   = 0u;
		std::uint32_t Reserved = 0u;
		if (!ReadU32At(PageBytes, AuxDescBegin + static_cast<std::size_t>(Slot) * 8u, Header)
			|| !ReadU32At(PageBytes, AuxDescBegin + static_cast<std::size_t>(Slot) * 8u + 4u, Reserved)
			|| Reserved != 0u)
		{
			return false;
		}
		FNanoMeshAuxStreamV3& Descriptor = AuxDescriptors[Slot];
		Descriptor.AttributeType = static_cast<ENanoAttributeType>(static_cast<std::uint8_t>(Header & 0xFFu));
		Descriptor.InterpolationType =
			static_cast<ENanoInterpolationType>(static_cast<std::uint8_t>((Header >> 8) & 0xFFu));
		Descriptor.ComponentCount = (Header >> 16) & 0xFFu;
		if (!IsKnownAttributeType(Descriptor.AttributeType)
			|| !IsKnownInterpolationType(Descriptor.InterpolationType)
			|| !IsInterpolationCompatible(Descriptor.InterpolationType, Descriptor.ComponentCount)
			|| IsBakedStreamV3(Descriptor.AttributeType, Descriptor.ComponentCount))
		{
			return false;
		}
		const std::uint32_t TypeBit = 1u << static_cast<unsigned>(Descriptor.AttributeType);
		if ((SeenTypes & TypeBit) != 0u)
		{
			return false;
		}
		SeenTypes |= TypeBit;
	}

	// ── the exact block size is fully determined by the header: verify it BEFORE slicing ──
	const std::size_t   VertexBegin = AuxDescBegin + AuxDescBytes;
	const std::uint64_t VertexBytes = static_cast<std::uint64_t>(VertexCount) * Stride;
	const std::uint64_t TableBytes  = static_cast<std::uint64_t>(TotalClusterVertices) * 2u;
	const std::uint64_t ClusterBytes =
		static_cast<std::uint64_t>(ClusterCount) * KPageClusterHeaderBytesV3;
	if (PageBytes.size() < VertexBegin + static_cast<std::size_t>(VertexBytes + TableBytes + ClusterBytes))
	{
		return false;
	}

	// The index stream length is the sum of the per-cluster bit-run lengths, which needs the headers.
	const std::size_t TableBegin   = VertexBegin + static_cast<std::size_t>(VertexBytes);
	const std::size_t ClusterBegin = TableBegin + static_cast<std::size_t>(TableBytes);
	const std::size_t IndexBegin   = ClusterBegin + static_cast<std::size_t>(ClusterBytes);

	struct FClusterHeader
	{
		std::uint32_t FirstVertexTableEntry = 0;
		std::uint32_t VertexCount           = 0;
		std::uint32_t TriangleCount         = 0;
		std::uint32_t FirstIndexByte        = 0;
		std::uint32_t IndexBits             = 0;
		std::uint32_t FirstIndex            = 0;
	};
	std::vector<FClusterHeader> Headers(ClusterCount);
	for (std::uint32_t Slot = 0; Slot < ClusterCount; ++Slot)
	{
		std::uint32_t Words2[8] = {};
		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			if (!ReadU32At(PageBytes,
					ClusterBegin + static_cast<std::size_t>(Slot) * 32u + Index * 4u, Words2[Index]))
			{
				return false;
			}
		}
		if (Words2[0] != Slot || Words2[7] != 0u)
		{
			return false;
		}
		FClusterHeader& Header       = Headers[Slot];
		Header.FirstVertexTableEntry = Words2[1];
		Header.VertexCount           = Words2[2];
		Header.TriangleCount         = Words2[3];
		Header.FirstIndexByte        = Words2[4];
		Header.IndexBits             = Words2[5];
		Header.FirstIndex            = Words2[6];
		if (Header.VertexCount == 0u || Header.VertexCount > 0xFFFFu || Header.TriangleCount == 0u
			|| Header.IndexBits == 0u || Header.IndexBits > 21u
			|| static_cast<std::uint64_t>(Header.FirstVertexTableEntry) + Header.VertexCount
				> TotalClusterVertices)
		{
			return false;
		}
	}

	std::uint64_t IndexBytes = 0u;
	for (const FClusterHeader& Header : Headers)
	{
		const std::uint64_t BitsNeeded = static_cast<std::uint64_t>(Header.TriangleCount) * 3u
			* Header.IndexBits;
		const std::uint64_t BytesNeeded = (BitsNeeded + 7u) / 8u;
		if (IndexBegin + static_cast<std::size_t>(IndexBytes + BytesNeeded) > PageBytes.size())
		{
			return false;
		}
		IndexBytes += BytesNeeded;
	}
	const std::size_t AuxBegin = IndexBegin + static_cast<std::size_t>(IndexBytes);

	// The auxiliary blocks have an exact, self-describing size as well.
	std::uint64_t AuxBytes = 0u;
	for (const FNanoMeshAuxStreamV3& Descriptor : AuxDescriptors)
	{
		AuxBytes += static_cast<std::uint64_t>(Descriptor.ComponentCount) * 8u;
		AuxBytes += static_cast<std::uint64_t>(VertexCount) * Descriptor.ComponentCount * 2u;
	}
	if (static_cast<std::uint64_t>(AuxBegin) + AuxBytes != PageBytes.size())
	{
		return false;
	}

	// ── the vertex runs ───────────────────────────────────────────────────────────────────
	Out.PageIndex             = PageIndex;
	Out.ClusterCount          = ClusterCount;
	Out.VertexCount           = VertexCount;
	Out.IndexCount            = IndexCount;
	Out.QuantizationPrecision = Precision;
	Out.Positions.resize(VertexCount);
	Out.Normals.resize(VertexCount);
	Out.UV0.resize(VertexCount);
	{
		const float Scale = std::exp2(static_cast<float>(Precision));
		if (!(Scale > 0.0f) || !std::isfinite(Scale))
		{
			return false;
		}
		const float RcpScale = 1.0f / Scale;
		FBitReader  Reader(PageBytes, VertexBegin);
		for (std::uint32_t Vertex = 0; Vertex < VertexCount; ++Vertex)
		{
			std::int64_t Quantized[3] = { 0, 0, 0 };
			for (int Axis = 0; Axis < 3; ++Axis)
			{
				std::uint32_t Raw = 0u;
				if (!Reader.Read(Bits[Axis], Raw))
				{
					return false;
				}
				Quantized[Axis] = static_cast<std::int64_t>(QuantMin[Axis])
					+ static_cast<std::int64_t>(Raw);
			}
			Out.Positions[Vertex] = FVec3{ static_cast<float>(static_cast<double>(Quantized[0])
											  * static_cast<double>(RcpScale)),
				static_cast<float>(static_cast<double>(Quantized[1])
					* static_cast<double>(RcpScale)),
				static_cast<float>(static_cast<double>(Quantized[2])
					* static_cast<double>(RcpScale)) };

			std::uint32_t NormalU = 0u;
			std::uint32_t NormalV = 0u;
			if (!Reader.Read(KNormalBitsV3, NormalU) || !Reader.Read(KNormalBitsV3, NormalV))
			{
				return false;
			}
			Out.Normals[Vertex] = NanoOctahedralDecode12((NormalU & 0xFFFu) | ((NormalV & 0xFFFu) << 12));

			std::uint32_t UvU = 0u;
			std::uint32_t UvV = 0u;
			if (!Reader.Read(UvBitsU, UvU) || !Reader.Read(UvBitsV, UvV))
			{
				return false;
			}
			Out.UV0[Vertex] = FVec2{ DecodeUVFloat(UvMinU + UvU, KUvMantissaBitsV3),
				DecodeUVFloat(UvMinV + UvV, KUvMantissaBitsV3) };
			Reader.Align();
		}
	}

	// ── the per-cluster 16-bit reference tables ───────────────────────────────────────────
	Out.VertexReferences.resize(TotalClusterVertices);
	for (std::uint32_t Index = 0; Index < TotalClusterVertices; ++Index)
	{
		std::uint16_t Reference = 0u;
		if (!ReadU16At(PageBytes, TableBegin + static_cast<std::size_t>(Index) * 2u, Reference)
			|| Reference >= VertexCount)
		{
			return false;
		}
		Out.VertexReferences[Index] = Reference;
	}

	// ── the clusters and their expanded page-local indices ───────────────────────────────
	Out.Clusters.resize(ClusterCount);
	Out.Indices.reserve(IndexCount);
	for (std::uint32_t Slot = 0; Slot < ClusterCount; ++Slot)
	{
		const FClusterHeader& Header  = Headers[Slot];
		FNanoMeshPageCluster& Cluster = Out.Clusters[Slot];
		Cluster.FirstIndex  = static_cast<std::uint32_t>(Out.Indices.size());
		Cluster.IndexCount  = Header.TriangleCount * 3u;
		Cluster.FirstVertex = Header.FirstVertexTableEntry;
		Cluster.VertexCount = Header.VertexCount;

		FBitReader   Reader(PageBytes, IndexBegin + static_cast<std::size_t>(Header.FirstIndexByte));
		std::int32_t Previous = 0;
		for (std::uint32_t Corner = 0; Corner < Cluster.IndexCount; ++Corner)
		{
			std::uint32_t Raw = 0u;
			if (!Reader.Read(Header.IndexBits, Raw))
			{
				return false;
			}
			const std::int32_t Delta = DecodeZigZag(Raw);
			const std::int32_t Local = Previous + Delta;
			if (Local < 0 || static_cast<std::uint32_t>(Local) >= Header.VertexCount)
			{
				return false;
			}
			Previous = Local;
			Out.Indices.push_back(
				Out.VertexReferences[Header.FirstVertexTableEntry + static_cast<std::uint32_t>(Local)]);
		}
	}
	if (Out.Indices.size() != IndexCount)
	{
		return false;
	}

	// ── the auxiliary streams ────────────────────────────────────────────────────────────
	Out.Attributes.resize(AuxDescriptors.size());
	std::size_t AuxCursor = AuxBegin;
	for (std::size_t StreamIndex = 0; StreamIndex < AuxDescriptors.size(); ++StreamIndex)
	{
		const FNanoMeshAuxStreamV3& Descriptor = AuxDescriptors[StreamIndex];
		FNanoAttributeStream&       Stream     = Out.Attributes[StreamIndex];
		Stream.AttributeType     = Descriptor.AttributeType;
		Stream.InterpolationType = Descriptor.InterpolationType;
		Stream.ComponentCount    = Descriptor.ComponentCount;
		Stream.Data.resize(static_cast<std::size_t>(VertexCount) * Descriptor.ComponentCount);

		float Min[KNanoMeshMaxAttributeComponents]   = { 0.0f, 0.0f, 0.0f, 0.0f };
		float Scale[KNanoMeshMaxAttributeComponents] = { 0.0f, 0.0f, 0.0f, 0.0f };
		for (std::uint32_t Component = 0; Component < Descriptor.ComponentCount; ++Component)
		{
			std::uint32_t RawMin   = 0u;
			std::uint32_t RawScale = 0u;
			if (!ReadU32At(PageBytes, AuxCursor, RawMin)
				|| !ReadU32At(PageBytes, AuxCursor + 4u, RawScale))
			{
				return false;
			}
			std::memcpy(&Min[Component], &RawMin, sizeof(float));
			std::memcpy(&Scale[Component], &RawScale, sizeof(float));
			if (!std::isfinite(Min[Component]) || !std::isfinite(Scale[Component])
				|| Scale[Component] < 0.0f)
			{
				return false;
			}
			AuxCursor += 8u;
		}
		for (std::uint32_t Vertex = 0; Vertex < VertexCount; ++Vertex)
		{
			for (std::uint32_t Component = 0; Component < Descriptor.ComponentCount; ++Component)
			{
				std::uint16_t Raw = 0u;
				if (!ReadU16At(PageBytes, AuxCursor, Raw))
				{
					return false;
				}
				AuxCursor += 2u;
				Stream.Data[static_cast<std::size_t>(Vertex) * Descriptor.ComponentCount + Component] =
					Min[Component] + Scale[Component] * static_cast<float>(Raw);
			}
		}
	}
	if (AuxCursor != PageBytes.size())
	{
		return false;
	}
	return Out.IsValid();
}

} // namespace Maho
