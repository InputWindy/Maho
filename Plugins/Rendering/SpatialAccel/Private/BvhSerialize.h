/// @file
/// @brief The versioned binary form of a `FSpatialBvh` (task SA-12 / SA-10): `SerializeBvh` +
///        `DeserializeBvh`, with a Magic, a Version, an OOM gate and a complete bounds check.
///
/// Why this is a private header and not a method of the value type: the tree is a plain value and the
/// format is a pure function of it, so the codec must be usable (and unit-testable) without a device, a
/// module or a service -- exactly like the builders.
///
/// The wire format is deliberately dumb and TOTAL: every field the tree owns is written, nothing is derived
/// on read, and the blob is a flat little-endian concatenation. That is what makes the round trip
/// byte-identical (`DeserializeBvh(SerializeBvh(x))` reproduces `x` field for field, and re-serializing it
/// reproduces the SAME BYTES) instead of "close enough". A derived field like `ParentNode` or `LeafBounds`
/// is written too, because a blob that could not reproduce them would silently depend on the reader's
/// reconstruction being byte-perfect -- which is the class of bug that makes a snapshot useless for a
/// deterministic replay.
///
/// Layout (all integers little-endian, all floats IEEE-754 little-endian):
///
///   offset  size  field
///   0       4     Magic        (`KSpatialBvhSerializedMagic`)
///   4       4     Version      (`KSpatialBvhSerializedVersion`, `1` = the Wave-2 layout)
///   8       4     NodeCount
///   12      4     PrimCount
///   16      4     ParentCount  (must equal NodeCount)
///   20      4     LeafBoundsCount (must equal NodeCount)
///   24      4     PrimBoundsCount
///   28      4     GlobalPayloadCount
///   32      4     MaxDepth
///   36      4     Flags        (bit 0 = `bStableSlotLayout`)
///   40      24    RootBounds   (Min.xyz then Max.xyz)
///   64      ...   Nodes[NodeCount]                     (64 B each)
///   ...     ...   PrimIndices[PrimCount]               (4 B each)
///   ...     ...   ParentNode[ParentCount]              (4 B each)
///   ...     ...   LeafBounds[LeafBoundsCount]          (24 B each)
///   ...     ...   PrimBounds[PrimBoundsCount]          (24 B each)
///   ...     ...   GlobalPayloads[GlobalPayloadCount]   (28 B each: min 12 + max 12 + id 4)
///
/// The reader NEVER trusts a count: every one of them is checked against `KSpatialMax*` BEFORE a single byte
/// is allocated, the total size is recomputed and compared with the blob's real size, every index is
/// bounds-checked, every bound must be finite, and the miss links are validated against the topology. Any
/// failure leaves the output tree EMPTY -- a partially decoded tree can never reach a query.
#pragma once

#include "BvhBuilder.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <span>
#include <vector>

namespace Maho::SpatialAccel::Detail
{

/// @brief The fixed header size of a serialized tree (`64` bytes, see the layout in the file comment).
inline constexpr std::uint64_t KSerializedHeaderBytes = 64ull;

/// @brief The per-entry byte sizes of the wire format.
inline constexpr std::uint64_t KSerializedNodeBytes    = 64ull;
inline constexpr std::uint64_t KSerializedIndexBytes   = 4ull;
inline constexpr std::uint64_t KSerializedAabbBytes    = 24ull;
inline constexpr std::uint64_t KSerializedPayloadBytes = 28ull;

/// @brief Appends raw bytes to a blob (the one writer; every field goes through it).
inline void WriteBytes(std::vector<std::byte>& Out, const void* Data, std::size_t Bytes)
{
	if (Bytes == 0)
	{
		return;
	}
	const std::byte* Source = static_cast<const std::byte*>(Data);
	Out.insert(Out.end(), Source, Source + Bytes);
}

/// @brief Appends one POD value (no padding is ever written: the caller writes field by field).
template <typename T>
inline void WritePod(std::vector<std::byte>& Out, const T& Value)
{
	static_assert(std::is_trivially_copyable_v<T>, "the wire format only accepts trivially copyable values");
	WriteBytes(Out, &Value, sizeof(T));
}

/// @brief Appends one 24-byte AABB as three floats for Min then three for Max.
inline void WriteBounds(std::vector<std::byte>& Out, const FSpatialAabb& Box)
{
	const float Values[6] = { Box.Min.X, Box.Min.Y, Box.Min.Z, Box.Max.X, Box.Max.Y, Box.Max.Z };
	WriteBytes(Out, Values, sizeof(Values));
}

/// @brief A bounded little-endian reader: every read is checked against the remaining bytes.
class FBlobReader
{
public:
	explicit FBlobReader(std::span<const std::byte> InBytes) noexcept
		: Bytes(InBytes)
	{
	}

	[[nodiscard]] bool ReadPod(void* Out, std::size_t Count) noexcept
	{
		if (Count > Remaining())
		{
			bFailed = true;
			return false;
		}
		if (Count != 0)
		{
			std::memcpy(Out, Bytes.data() + Offset, Count);
		}
		Offset += Count;
		return true;
	}

	template <typename T>
	[[nodiscard]] bool ReadValue(T& Out) noexcept
	{
		return ReadPod(&Out, sizeof(T));
	}

	[[nodiscard]] bool ReadBounds(FSpatialAabb& Out) noexcept
	{
		float Values[6] = { 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f };
		if (!ReadPod(Values, sizeof(Values)))
		{
			return false;
		}
		Out.Min = FVec3{ Values[0], Values[1], Values[2] };
		Out.Max = FVec3{ Values[3], Values[4], Values[5] };
		return true;
	}

	[[nodiscard]] std::size_t Remaining() const noexcept { return Bytes.size() - Offset; }
	[[nodiscard]] bool        HasFailed() const noexcept { return bFailed; }

private:
	std::span<const std::byte> Bytes;
	std::size_t                Offset = 0;
	bool                       bFailed = false;
};

/// @brief The byte size a blob with these counts occupies (`false` on an overflow of the arithmetic).
[[nodiscard]] inline bool ComputeSerializedBytes(std::uint32_t NodeCount, std::uint32_t PrimCount,
	std::uint32_t ParentCount, std::uint32_t LeafBoundsCount, std::uint32_t PrimBoundsCount,
	std::uint32_t GlobalCount, std::uint64_t& OutBytes) noexcept
{
	OutBytes = KSerializedHeaderBytes;
	const auto Add = [&OutBytes](std::uint64_t Count, std::uint64_t Width) -> bool
	{
		if (Count > (std::numeric_limits<std::uint64_t>::max)() / (Width == 0 ? 1 : Width))
		{
			return false; // Count * Width would overflow
		}
		const std::uint64_t Bytes = Count * Width;
		if (OutBytes > (std::numeric_limits<std::uint64_t>::max)() - Bytes)
		{
			return false;
		}
		OutBytes += Bytes;
		return true;
	};
	return Add(NodeCount, KSerializedNodeBytes) && Add(PrimCount, KSerializedIndexBytes)
		&& Add(ParentCount, KSerializedIndexBytes) && Add(LeafBoundsCount, KSerializedAabbBytes)
		&& Add(PrimBoundsCount, KSerializedAabbBytes) && Add(GlobalCount, KSerializedPayloadBytes);
}

/// @brief Serializes `Bvh` into `OutBytes` (replaced, capacity reused). `false` for an oversized tree.
[[nodiscard]] inline bool SerializeBvh(const FSpatialBvh& Bvh, std::vector<std::byte>& OutBytes)
{
	const std::uint32_t NodeCount        = static_cast<std::uint32_t>(Bvh.Nodes.size());
	const std::uint32_t PrimCount        = static_cast<std::uint32_t>(Bvh.PrimIndices.size());
	const std::uint32_t ParentCount      = static_cast<std::uint32_t>(Bvh.ParentNode.size());
	const std::uint32_t LeafBoundsCount  = static_cast<std::uint32_t>(Bvh.LeafBounds.size());
	const std::uint32_t PrimBoundsCount  = static_cast<std::uint32_t>(Bvh.PrimBounds.size());
	const std::uint32_t GlobalCount      = static_cast<std::uint32_t>(Bvh.GlobalPayloads.size());
	if (NodeCount > KSpatialMaxSerializedNodes || PrimCount > KSpatialMaxSerializedPrims
		|| ParentCount > KSpatialMaxSerializedNodes || LeafBoundsCount > KSpatialMaxSerializedNodes
		|| PrimBoundsCount > KSpatialMaxSerializedPrims || GlobalCount > KSpatialMaxSerializedGlobals)
	{
		return false; // the writer refuses what the reader would refuse: one gate, both directions
	}
	std::uint64_t TotalBytes = 0;
	if (!ComputeSerializedBytes(NodeCount, PrimCount, ParentCount, LeafBoundsCount, PrimBoundsCount,
			GlobalCount, TotalBytes))
	{
		return false;
	}

	OutBytes.clear();
	OutBytes.reserve(static_cast<std::size_t>(TotalBytes));

	WritePod(OutBytes, KSpatialBvhSerializedMagic);
	WritePod(OutBytes, KSpatialBvhSerializedVersion);
	WritePod(OutBytes, NodeCount);
	WritePod(OutBytes, PrimCount);
	WritePod(OutBytes, ParentCount);
	WritePod(OutBytes, LeafBoundsCount);
	WritePod(OutBytes, PrimBoundsCount);
	WritePod(OutBytes, GlobalCount);
	WritePod(OutBytes, Bvh.MaxDepth);
	const std::uint32_t Flags = Bvh.bStableSlotLayout ? 1u : 0u;
	WritePod(OutBytes, Flags);
	WriteBounds(OutBytes, Bvh.RootBounds);
	static_assert(KSerializedHeaderBytes == 64ull, "the header must stay 64 bytes (see the layout comment)");

	for (const FSpatialBvhNode& Node : Bvh.Nodes)
	{
		WritePod(OutBytes, Node);
	}
	for (const std::uint32_t Primitive : Bvh.PrimIndices)
	{
		WritePod(OutBytes, Primitive);
	}
	for (const std::uint32_t Parent : Bvh.ParentNode)
	{
		WritePod(OutBytes, Parent);
	}
	for (const FSpatialAabb& Box : Bvh.LeafBounds)
	{
		WriteBounds(OutBytes, Box);
	}
	for (const FSpatialAabb& Box : Bvh.PrimBounds)
	{
		WriteBounds(OutBytes, Box);
	}
	for (const FSpatialGlobalPayload& Payload : Bvh.GlobalPayloads)
	{
		WriteBounds(OutBytes, Payload.Bounds);
		WritePod(OutBytes, Payload.PayloadId);
	}
	return OutBytes.size() == TotalBytes;
}

/// @brief Reads a blob `SerializeBvh` produced; on ANY failure `OutBvh` is empty and the answer is `false`.
[[nodiscard]] inline bool DeserializeBvh(std::span<const std::byte> Bytes, FSpatialBvh& OutBvh)
{
	OutBvh.Clear();
	if (Bytes.size() < KSerializedHeaderBytes)
	{
		return false;
	}
	FBlobReader Reader(Bytes);

	std::uint32_t Magic   = 0;
	std::uint32_t Version = 0;
	if (!Reader.ReadValue(Magic) || Magic != KSpatialBvhSerializedMagic)
	{
		return false; // not one of our blobs (or a byte-swapped one): refuse, never reinterpret
	}
	if (!Reader.ReadValue(Version) || Version != KSpatialBvhSerializedVersion)
	{
		return false; // an unknown version is refused instead of being decoded as the current one
	}

	std::uint32_t NodeCount       = 0;
	std::uint32_t PrimCount       = 0;
	std::uint32_t ParentCount     = 0;
	std::uint32_t LeafBoundsCount = 0;
	std::uint32_t PrimBoundsCount = 0;
	std::uint32_t GlobalCount     = 0;
	std::uint32_t MaxDepth        = 0;
	std::uint32_t Flags           = 0;
	FSpatialAabb  RootBounds{};
	if (!Reader.ReadValue(NodeCount) || !Reader.ReadValue(PrimCount) || !Reader.ReadValue(ParentCount)
		|| !Reader.ReadValue(LeafBoundsCount) || !Reader.ReadValue(PrimBoundsCount)
		|| !Reader.ReadValue(GlobalCount) || !Reader.ReadValue(MaxDepth) || !Reader.ReadValue(Flags)
		|| !Reader.ReadBounds(RootBounds))
	{
		return false;
	}

	// The OOM / sanity gate, BEFORE anything is allocated.
	if (NodeCount > KSpatialMaxSerializedNodes || PrimCount > KSpatialMaxSerializedPrims
		|| ParentCount > KSpatialMaxSerializedNodes || LeafBoundsCount > KSpatialMaxSerializedNodes
		|| PrimBoundsCount > KSpatialMaxSerializedPrims || GlobalCount > KSpatialMaxSerializedGlobals)
	{
		return false;
	}
	if (ParentCount != NodeCount || LeafBoundsCount != NodeCount)
	{
		return false; // the three per-node arrays must agree, or every index below is meaningless
	}
	if (NodeCount != 0 && (PrimCount == 0 || PrimBoundsCount == 0))
	{
		return false; // a hierarchy with no primitive is a corrupt blob
	}
	std::uint64_t ExpectedBytes = 0;
	if (!ComputeSerializedBytes(NodeCount, PrimCount, ParentCount, LeafBoundsCount, PrimBoundsCount,
			GlobalCount, ExpectedBytes)
		|| ExpectedBytes != Bytes.size())
	{
		return false; // trailing garbage or a truncated blob: both are refused, never "partially" used
	}

	std::vector<FSpatialBvhNode> Nodes(NodeCount);
	std::vector<std::uint32_t>   PrimIndices(PrimCount);
	std::vector<std::uint32_t>   ParentNode(ParentCount);
	std::vector<FSpatialAabb>    LeafBounds(LeafBoundsCount);
	std::vector<FSpatialAabb>    PrimBounds(PrimBoundsCount);
	std::vector<FSpatialGlobalPayload> GlobalPayloads(GlobalCount);

	if (NodeCount != 0)
	{
		if (!Reader.ReadPod(Nodes.data(), static_cast<std::size_t>(NodeCount) * sizeof(FSpatialBvhNode)))
		{
			return false;
		}
	}
	if (PrimCount != 0 && !Reader.ReadPod(PrimIndices.data(), static_cast<std::size_t>(PrimCount) * 4u))
	{
		return false;
	}
	if (ParentCount != 0
		&& !Reader.ReadPod(ParentNode.data(), static_cast<std::size_t>(ParentCount) * 4u))
	{
		return false;
	}
	for (std::uint32_t Index = 0; Index < LeafBoundsCount; ++Index)
	{
		if (!Reader.ReadBounds(LeafBounds[Index]))
		{
			return false;
		}
	}
	for (std::uint32_t Index = 0; Index < PrimBoundsCount; ++Index)
	{
		if (!Reader.ReadBounds(PrimBounds[Index]))
		{
			return false;
		}
	}
	for (std::uint32_t Index = 0; Index < GlobalCount; ++Index)
	{
		if (!Reader.ReadBounds(GlobalPayloads[Index].Bounds)
			|| !Reader.ReadValue(GlobalPayloads[Index].PayloadId))
		{
			return false;
		}
	}
	if (Reader.Remaining() != 0 || Reader.HasFailed())
	{
		return false;
	}

	// Index / bound validation. A blob is an untrusted input: every child index must address this tree.
	for (std::uint32_t Index = 0; Index < NodeCount; ++Index)
	{
		const FSpatialBvhNode& Node = Nodes[Index];
		const std::uint32_t    LeftCount  = Node.LeafCounts & 0xFFFFu;
		const std::uint32_t    RightCount = Node.LeafCounts >> 16u;
		if (!IsFiniteAabb(FSpatialAabb{ Node.LeftMin, Node.LeftMax })
			|| !IsFiniteAabb(FSpatialAabb{ Node.RightMin, Node.RightMax }))
		{
			return false;
		}
		if (LeftCount == 0u)
		{
			if (Node.LeftChild != KSpatialInvalidIndex && Node.LeftChild >= NodeCount)
			{
				return false;
			}
		}
		else if (Node.LeftChild >= PrimCount || LeftCount > PrimCount - Node.LeftChild)
		{
			return false;
		}
		if (RightCount == 0u)
		{
			if (Node.RightChild != KSpatialInvalidIndex && Node.RightChild >= NodeCount)
			{
				return false;
			}
		}
		else if (Node.RightChild >= PrimCount || RightCount > PrimCount - Node.RightChild)
		{
			return false;
		}
		if (Node.MissLink != KSpatialInvalidIndex && Node.MissLink >= NodeCount)
		{
			return false;
		}
		if (ParentNode[Index] != KSpatialInvalidIndex && ParentNode[Index] >= NodeCount)
		{
			return false;
		}
	}
	for (const std::uint32_t Primitive : PrimIndices)
	{
		if (Primitive >= PrimBoundsCount)
		{
			return false; // a leaf band that points outside the exact-bound array
		}
	}
	for (const FSpatialAabb& Box : PrimBounds)
	{
		if (!IsFiniteAabb(Box))
		{
			return false;
		}
	}
	for (const FSpatialGlobalPayload& Payload : GlobalPayloads)
	{
		if (!IsFiniteAabb(Payload.Bounds))
		{
			return false;
		}
	}
	if (!IsFiniteAabb(RootBounds) && !IsEmptyAabb(RootBounds))
	{
		return false;
	}

	OutBvh.Nodes           = std::move(Nodes);
	OutBvh.PrimIndices     = std::move(PrimIndices);
	OutBvh.ParentNode      = std::move(ParentNode);
	OutBvh.LeafBounds      = std::move(LeafBounds);
	OutBvh.PrimBounds      = std::move(PrimBounds);
	OutBvh.GlobalPayloads  = std::move(GlobalPayloads);
	OutBvh.RootBounds      = RootBounds;
	OutBvh.MaxDepth        = MaxDepth;
	OutBvh.bStableSlotLayout = (Flags & 1u) != 0u;

	// The last check is the one that makes the blob trustworthy: the links must be a real DFS chain.
	std::uint32_t FirstBadNode = KSpatialInvalidIndex;
	if (!ValidateMissLinks(OutBvh, &FirstBadNode))
	{
		OutBvh.Clear();
		return false;
	}
	return true;
}

} // namespace Maho::SpatialAccel::Detail
