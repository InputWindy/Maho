/// @file
/// @brief UE-style `.masset` unified engine-native asset container: a 128-bit `FAssetGuid`, the
///        deterministic GUID generator, the binary header (`MAST` magic) with its pack / unpack
///        helpers and the generic byte readers a codec needs.
///
/// @note This header is PURE MECHANISM (Core + the C++ standard library only). The concrete content
///       types that travel inside a container -- `FTexture2DAsset`, `FStaticMeshAsset`,
///       `FMaterialAsset`, `FPrefabAsset` -- and their `TAssetCodec` specializations live in the
///       project-side `<StandardAssets/StandardAssets.h>`.
///
/// Why a container instead of "one file per DCC format":
///   - **Identity is a GUID, not a path.** `FAssetGuid` is derived deterministically from a stable
///     seed ("the virtual path + the sub-asset name"), so re-importing an FBX into the same folder
///     produces the SAME guids -- an existing scene / prefab reference therefore survives a
///     re-export instead of breaking.
///   - **A registry scan reads a header, never a payload.** `ScanContentRoot` only reads the first
///     few hundred bytes of every `*.masset` file (`UnpackMassetHeader`), so indexing a content
///     root costs one `open/read/close` per asset, not one decode.
///   - **Zero-parse load.** The payload of a standard asset is its memory image (RGBA8 texels, the
///     32-byte vertex array, the index array), so `ImportByGuidAsync<T>` is a `memcpy` on the
///     `AssetIO` thread -- no PNG inflate, no `.obj` text parse.
///
/// Binary layout (little endian, every field written in this exact order):
/// @code
/// Magic[4]          = "MAST"
/// Version (u32)     = 1
/// Guid.High (u64), Guid.Low (u64)
/// TypeNameLen (u32) + TypeName UTF-8 bytes
/// DepCount (u32)    + DepCount x (u64 High, u64 Low)
/// PayloadBytes (u64) + Payload raw bytes
/// @endcode
///
/// @note This header is pure CPU and third-party-free on purpose: `Asset.dll` must stay free of any
///       `<assimp/...>` / `<stb_image.h>` / `Windows.h` include so its PE import table is
///       `MahoCore.dll + CRT + KERNEL32.dll` only. It declares the `TAssetCodec` extension point
///       (base template lives in `<Asset/IAsset.h>`) instead of including that header, which is what
///       lets `<Asset/IAsset.h>` include THIS one for `FAssetGuid` without a cycle.
#pragma once

#include <Core/Base/TypeToken.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief The codec extension point (defined in `<Asset/IAsset.h>`).
///
/// Redeclared here -- a declaration, never a definition -- so this header can be included on its own
/// by `<Asset/IAsset.h>` (which needs `FAssetGuid` / `FMassetHeader` for its registry virtuals).
template <typename TAsset>
struct TAssetCodec;

/// @brief 128-bit asset identity: two 64-bit halves, value semantics, totally ordered.
///
/// `{ 0, 0 }` is the invalid / "unset" guid: a project-side content type uses it for "no map" / "a
/// pure transform node", and every codec treats it as unset rather than as a lookup key.
struct FAssetGuid
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
	[[nodiscard]] constexpr bool operator==(const FAssetGuid&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FAssetGuid&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FAssetGuid& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}
};

/// @brief `std::unordered_map` / `std::unordered_set` hasher for `FAssetGuid`.
struct FAssetGuidHasher
{
	[[nodiscard]] std::size_t operator()(const FAssetGuid& Guid) const noexcept
	{
		// Two independent halves, mixed: a plain `High ^ Low` would collide for the many guids whose
		// halves are generated from the same seed family.
		const std::uint64_t Mixed = Guid.High * 0x9E3779B97F4A7C15ull
			^ (Guid.Low + 0x7F4A7C159E3779B9ull + (Guid.High << 6) + (Guid.High >> 2));
		return static_cast<std::size_t>(Mixed ^ (Mixed >> 32));
	}
};

namespace AssetContainerDetail
{

/// @brief FNV-1a 64-bit over raw bytes (`Basis` lets a caller derive an independent second hash).
[[nodiscard]] constexpr std::uint64_t Fnv1a64(std::string_view Text,
	std::uint64_t Basis = 14695981039346656037ull) noexcept
{
	std::uint64_t Hash = Basis;
	for (const char Character : Text)
	{
		Hash ^= static_cast<std::uint64_t>(static_cast<unsigned char>(Character));
		Hash *= 1099511628211ull;
	}
	return Hash;
}

/// @brief SplitMix64 finalizer: the avalanche half of the deterministic guid.
[[nodiscard]] constexpr std::uint64_t SplitMix64(std::uint64_t Value) noexcept
{
	Value += 0x9E3779B97F4A7C15ull;
	Value = (Value ^ (Value >> 30)) * 0xBF58476D1CE4E5B9ull;
	Value = (Value ^ (Value >> 27)) * 0x94D049BB133111EBull;
	return Value ^ (Value >> 31);
}

/// @brief Appends one byte (the writers below all emit little-endian field values).
inline void AppendByte(std::vector<std::byte>& Out, std::uint8_t Value)
{
	Out.push_back(static_cast<std::byte>(Value));
}

/// @brief Appends a 32-bit little-endian value.
inline void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	for (int Shift = 0; Shift < 32; Shift += 8)
	{
		AppendByte(Out, static_cast<std::uint8_t>((Value >> Shift) & 0xFFu));
	}
}

/// @brief Appends a 64-bit little-endian value.
inline void AppendU64(std::vector<std::byte>& Out, std::uint64_t Value)
{
	for (int Shift = 0; Shift < 64; Shift += 8)
	{
		AppendByte(Out, static_cast<std::uint8_t>((Value >> Shift) & 0xFFu));
	}
}

/// @brief Appends one 32-bit float (its IEEE-754 bit pattern, little endian).
inline void AppendF32(std::vector<std::byte>& Out, float Value)
{
	std::uint32_t Bits = 0;
	std::memcpy(&Bits, &Value, sizeof(Bits));
	AppendU32(Out, Bits);
}

/// @brief Appends a length-prefixed UTF-8 string (`u32` length + bytes).
inline void AppendString(std::vector<std::byte>& Out, std::string_view Text)
{
	AppendU32(Out, static_cast<std::uint32_t>(Text.size()));
	const std::byte* Bytes = reinterpret_cast<const std::byte*>(Text.data());
	Out.insert(Out.end(), Bytes, Bytes + Text.size());
}

/// @brief Appends one guid (`u64 High`, `u64 Low`).
inline void AppendGuid(std::vector<std::byte>& Out, const FAssetGuid& Guid)
{
	AppendU64(Out, Guid.High);
	AppendU64(Out, Guid.Low);
}

/// @brief Bounds-checked little-endian reader over an immutable byte view.
class FByteReader
{
public:
	explicit FByteReader(std::span<const std::byte> InBytes) noexcept : Bytes(InBytes) {}

	[[nodiscard]] bool ReadU32(std::uint32_t& Out) noexcept
	{
		if (!Has(4))
		{
			return false;
		}
		Out = 0;
		for (int Shift = 0; Shift < 32; Shift += 8)
		{
			Out |= static_cast<std::uint32_t>(ByteAt(Cursor++)) << Shift;
		}
		return true;
	}

	[[nodiscard]] bool ReadU64(std::uint64_t& Out) noexcept
	{
		if (!Has(8))
		{
			return false;
		}
		Out = 0;
		for (int Shift = 0; Shift < 64; Shift += 8)
		{
			Out |= static_cast<std::uint64_t>(ByteAt(Cursor++)) << Shift;
		}
		return true;
	}

	[[nodiscard]] bool ReadF32(float& Out) noexcept
	{
		std::uint32_t Bits = 0;
		if (!ReadU32(Bits))
		{
			return false;
		}
		std::memcpy(&Out, &Bits, sizeof(Out));
		return true;
	}

	[[nodiscard]] bool ReadString(std::string& Out)
	{
		std::uint32_t Length = 0;
		if (!ReadU32(Length) || !Has(Length))
		{
			return false;
		}
		const char* Characters = reinterpret_cast<const char*>(Bytes.data() + Cursor);
		Out.assign(Characters, Characters + Length);
		Cursor += Length;
		return true;
	}

	[[nodiscard]] bool ReadGuid(FAssetGuid& Out) noexcept
	{
		return ReadU64(Out.High) && ReadU64(Out.Low);
	}

	[[nodiscard]] bool Skip(std::size_t Count) noexcept
	{
		if (!Has(Count))
		{
			return false;
		}
		Cursor += Count;
		return true;
	}

	[[nodiscard]] std::size_t GetCursor() const noexcept { return Cursor; }
	[[nodiscard]] bool        Has(std::size_t Count) const noexcept
	{
		return Cursor <= Bytes.size() && Count <= Bytes.size() - Cursor;
	}

	/// @brief The remaining bytes, as a view (no copy).
	[[nodiscard]] std::span<const std::byte> Rest() const noexcept
	{
		return Bytes.subspan((Cursor < Bytes.size()) ? Cursor : Bytes.size());
	}

private:
	[[nodiscard]] std::uint8_t ByteAt(std::size_t Index) const noexcept
	{
		return static_cast<std::uint8_t>(Bytes[Index]);
	}

	std::span<const std::byte> Bytes;
	std::size_t                Cursor = 0;
};

} // namespace AssetContainerDetail

/// @brief Deterministically derives an `FAssetGuid` from a stable seed (a virtual path + sub-asset name).
///
/// Determinism is the whole contract: the same seed ALWAYS yields the same guid on every platform and
/// every run, so a re-import never invalidates a reference stored in a prefab or a scene. Two
/// independent FNV-1a hashes (different offset bases) are each avalanched by SplitMix64, which gives
/// 128 decorrelated bits.
/// @param Seed Any non-empty identity string (`"MyModel/glTF/T_0"` reads best).
/// @return A valid guid; an empty seed still yields one (it is never `{ 0, 0 }`).
[[nodiscard]] inline FAssetGuid MakeDeterministicGuid(std::string_view Seed) noexcept
{
	const std::uint64_t Base  = AssetContainerDetail::Fnv1a64(Seed);
	const std::uint64_t Other = AssetContainerDetail::Fnv1a64(Seed, 14695981039346656037ull ^ 0x9E3779B97F4A7C15ull);

	FAssetGuid Guid;
	Guid.High = AssetContainerDetail::SplitMix64(Base ^ 0xA5A5A5A5A5A5A5A5ull);
	Guid.Low  = AssetContainerDetail::SplitMix64(Other ^ 0x5A5A5A5A5A5A5A5Aull);
	if (!Guid.IsValid())
	{
		Guid.Low = 1; // the all-zero guid means "unset", so an (astronomically unlikely) collision is nudged
	}
	return Guid;
}

/// @brief Formats a guid as 32 lowercase hex characters (`"0123456789abcdef..."`), no separators.
[[nodiscard]] inline std::string GuidToString(const FAssetGuid& Guid)
{
	static constexpr char KDigits[] = "0123456789abcdef";

	std::string Text;
	Text.reserve(32);
	for (const std::uint64_t Half : { Guid.High, Guid.Low })
	{
		for (int Shift = 60; Shift >= 0; Shift -= 4)
		{
			Text.push_back(KDigits[(Half >> Shift) & 0x0Fu]);
		}
	}
	return Text;
}

/// @brief Parses `GuidToString`'s output; `'-'` separators (UUID spelling) are accepted and skipped.
/// @return `false` (with `Out` untouched) unless exactly 32 hex digits were present.
[[nodiscard]] inline bool ParseGuid(std::string_view Text, FAssetGuid& Out) noexcept
{
	std::uint64_t Halves[2] = { 0, 0 };
	std::size_t   Digits    = 0;

	for (const char Character : Text)
	{
		if (Character == '-')
		{
			continue;
		}

		std::uint64_t Nibble = 0;
		if (Character >= '0' && Character <= '9')
		{
			Nibble = static_cast<std::uint64_t>(Character - '0');
		}
		else if (Character >= 'a' && Character <= 'f')
		{
			Nibble = static_cast<std::uint64_t>(Character - 'a') + 10u;
		}
		else if (Character >= 'A' && Character <= 'F')
		{
			Nibble = static_cast<std::uint64_t>(Character - 'A') + 10u;
		}
		else
		{
			return false;
		}

		if (Digits >= 32)
		{
			return false;
		}
		Halves[Digits / 16] = (Halves[Digits / 16] << 4) | Nibble;
		++Digits;
	}

	if (Digits != 32)
	{
		return false;
	}
	Out.High = Halves[0];
	Out.Low  = Halves[1];
	return true;
}

/// @brief The `.masset` container version this build writes and the only one it reads.
inline constexpr std::uint32_t KMassetVersion = 1;

/// @brief The 4-byte `"MAST"` magic at offset 0 of every `.masset` file.
inline constexpr std::array<std::byte, 4> KMassetMagic = { std::byte{ 'M' }, std::byte{ 'A' },
	std::byte{ 'S' }, std::byte{ 'T' } };

/// @brief The container header: identity, asset type and the dependency edges of ONE asset.
///
/// The payload is not part of it on purpose -- `ScanContentRoot` fills this struct from a few hundred
/// bytes and never touches the payload, while `ImportAsync<T>` hands the payload to the codec.
struct FMassetHeader
{
	FAssetGuid              Guid{};
	std::string             TypeName;      ///< `TAssetCodec<TAsset>::KTypeName`
	std::vector<FAssetGuid> Dependencies;  ///< mesh -> material, prefab -> meshes + materials, ...
};

/// @brief `true` when the bytes start with the `.masset` magic (no size assumption beyond 4 bytes).
[[nodiscard]] inline bool IsMassetBytes(std::span<const std::byte> Bytes) noexcept
{
	return Bytes.size() >= KMassetMagic.size()
		&& std::equal(KMassetMagic.begin(), KMassetMagic.end(), Bytes.begin());
}

/// @brief Serializes `Header` + `Payload` into one `.masset` byte image.
/// @return `false` when a field is too large for its `u32` / `u64` length (never for a normal asset).
[[nodiscard]] inline bool PackMasset(const FMassetHeader& Header, std::span<const std::byte> Payload,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	if (Header.TypeName.size() > 0xFFFFFFFFu)
	{
		return false;
	}

	OutBytes.reserve(KMassetMagic.size() + 8u + 16u + 4u + Header.TypeName.size() + 4u
		+ Header.Dependencies.size() * 16u + 8u + Payload.size());

	OutBytes.insert(OutBytes.end(), KMassetMagic.begin(), KMassetMagic.end());
	AssetContainerDetail::AppendU32(OutBytes, KMassetVersion);
	AssetContainerDetail::AppendGuid(OutBytes, Header.Guid);
	AssetContainerDetail::AppendString(OutBytes, Header.TypeName);
	AssetContainerDetail::AppendU32(OutBytes, static_cast<std::uint32_t>(Header.Dependencies.size()));
	for (const FAssetGuid& Dependency : Header.Dependencies)
	{
		AssetContainerDetail::AppendGuid(OutBytes, Dependency);
	}
	AssetContainerDetail::AppendU64(OutBytes, static_cast<std::uint64_t>(Payload.size()));
	OutBytes.insert(OutBytes.end(), Payload.begin(), Payload.end());
	return true;
}

/// @brief Parses the header region of a `.masset` image and reports where the payload starts.
///
/// A caller that only indexes content (the registry) may pass a PREFIX of the file: the header is
/// complete before the payload is, and the declared payload length is returned as-is. Use
/// `UnpackMassetPayload` when the payload itself must be present.
/// @param OutPayloadOffset Byte offset of the first payload byte.
/// @return `false` when the magic / version / header fields are malformed.
[[nodiscard]] inline bool UnpackMassetHeader(std::span<const std::byte> Bytes, FMassetHeader& OutHeader,
	std::size_t& OutPayloadOffset)
{
	OutHeader = FMassetHeader{};
	OutPayloadOffset = 0;
	if (!IsMassetBytes(Bytes))
	{
		return false;
	}

	AssetContainerDetail::FByteReader Reader(Bytes.subspan(KMassetMagic.size()));

	std::uint32_t Version = 0;
	if (!Reader.ReadU32(Version) || Version != KMassetVersion)
	{
		return false;
	}
	if (!Reader.ReadGuid(OutHeader.Guid) || !Reader.ReadString(OutHeader.TypeName))
	{
		return false;
	}

	std::uint32_t DependencyCount = 0;
	if (!Reader.ReadU32(DependencyCount) || DependencyCount > 4096u)
	{
		return false;
	}
	OutHeader.Dependencies.resize(DependencyCount);
	for (FAssetGuid& Dependency : OutHeader.Dependencies)
	{
		if (!Reader.ReadGuid(Dependency))
		{
			return false;
		}
	}

	std::uint64_t PayloadBytes = 0;
	if (!Reader.ReadU64(PayloadBytes))
	{
		return false;
	}
	(void)PayloadBytes;

	OutPayloadOffset = KMassetMagic.size() + Reader.GetCursor();
	return OutPayloadOffset <= Bytes.size();
}

/// @brief Parses a COMPLETE `.masset` image and hands the payload out as a view into `Bytes`.
/// @return `false` when the header is malformed or the payload is truncated.
[[nodiscard]] inline bool UnpackMassetPayload(std::span<const std::byte> Bytes, FMassetHeader& OutHeader,
	std::span<const std::byte>& OutPayload)
{
	OutPayload = {};
	std::size_t Offset = 0;
	if (!UnpackMassetHeader(Bytes, OutHeader, Offset))
	{
		return false;
	}

	// Re-read the declared payload length (the header parser stopped right after it).
	AssetContainerDetail::FByteReader Reader(Bytes.subspan(KMassetMagic.size()));
	std::uint32_t              Version = 0;
	if (!Reader.ReadU32(Version) || !Reader.ReadGuid(OutHeader.Guid)
		|| !Reader.ReadString(OutHeader.TypeName))
	{
		return false;
	}
	std::uint32_t DependencyCount = 0;
	if (!Reader.ReadU32(DependencyCount))
	{
		return false;
	}
	if (!Reader.Skip(static_cast<std::size_t>(DependencyCount) * 16u))
	{
		return false;
	}
	std::uint64_t PayloadBytes = 0;
	if (!Reader.ReadU64(PayloadBytes))
	{
		return false;
	}

	const std::size_t Available = (Offset <= Bytes.size()) ? (Bytes.size() - Offset) : 0u;
	if (PayloadBytes > Available)
	{
		return false;
	}
	OutPayload = Bytes.subspan(Offset, static_cast<std::size_t>(PayloadBytes));
	return true;
}

/// @brief Unwraps a codec input: a `.masset` image yields its payload, a legacy raw file yields itself.
[[nodiscard]] inline bool UnwrapMassetPayload(std::span<const std::byte> Bytes,
	std::span<const std::byte>& OutPayload)
{
	if (!IsMassetBytes(Bytes))
	{
		OutPayload = Bytes;
		return true;
	}
	FMassetHeader Header;
	return UnpackMassetPayload(Bytes, Header, OutPayload);
}

} // namespace Maho