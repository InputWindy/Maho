/// @file
/// @brief THE repository-wide content hash: a self-contained FIPS 180-4 SHA-256 with 64 / 128 / 256-bit
///        truncations, plus the two value types a shader pipeline actually stores
///        (`FContentHash128`, `FContentHash256`).
///
/// ## Why this header exists (and why it is the ONLY SHA-256)
///
/// Before the F3-F7 split the engine had exactly one SHA-256, buried in
/// `Plugins/Rendering/Material/Public/Material/MaterialShaderABI.h`, where it hashed material permutations only.
/// The shader library (`MHSL`), the ShaderDDC (`.mspirv`), the program key, the toolchain digest and
/// the material key all need the SAME function, and two copies would be a correctness hazard rather
/// than a duplication: a cache "hit" between a writer that truncated at 128 bits and a reader that
/// truncated at 64 would silently return another program's SPIR-V.
///
/// `MaterialShaderABI.h` therefore aliases its historical names onto these types
/// (`using FMaterialHash128 = FContentHash128;`), which keeps every existing call site, method
/// signature and on-disk DDC key byte-identical.
///
/// ## Contract
///
///   - **Deterministic across hosts.** Every multi-byte append is an EXPLICIT little-endian byte
///     sequence (`AppendU32` / `AppendU64`) and every string is length-prefixed (`AppendText`), so a
///     struct's padding, a `std::string`'s capacity, a container's pointer or the machine's endianness
///     can never leak into a hash.
///   - **Non-destructive finalization.** `Finalize64` / `Finalize128` / `Finalize256` all read from a
///     COPY of the running state, so a caller may ask for two widths of the same message (the writer
///     that emits `HeaderHash64` next to a `FContentHash128` does exactly that) and they agree by
///     construction: `Finalize128().High == Finalize64()`, and
///     `Finalize256().Words[0..1]` is `Finalize128()`.
///   - **Zero third-party.** ~120 lines of integer arithmetic, no allocation, `noexcept` throughout.
///   - **Industrial provenance.** FIPS 180-4 §6.2 (the compression function, the K table and the
///     padding rule are the published constants; UE's `FSHA256` in
///     `Engine/Source/Runtime/Core/Public/Misc/SecureHash.h` implements the same standard).
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The value types
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A 128-bit content hash: the FIRST 16 bytes of a SHA-256 digest, big-endian order preserved
///        (`High` is bytes 0..7, `Low` is bytes 8..15).
///
/// This is the type the ShaderDDC file name, the `MHSL` catalog entry and the material DDC key are all
/// built from. It is deliberately a trivially-copyable 16-byte value: it is compared, sorted, written
/// into a fixed-width record and carried by `std::map` without a single allocation.
struct FContentHash128
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
	[[nodiscard]] constexpr bool operator==(const FContentHash128&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FContentHash128&) const noexcept = default;

	[[nodiscard]] constexpr bool operator<(const FContentHash128& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}

	/// @brief 32 lower-case hex characters -- the DDC FILE NAME (`<Hex>.mspirv`).
	[[nodiscard]] std::string ToHexString() const
	{
		static constexpr char KDigits[] = "0123456789abcdef";
		std::string Result(32u, '0');
		for (std::uint32_t Index = 0; Index < 16u; ++Index)
		{
			const std::uint64_t Half  = (Index < 8u) ? High : Low;
			const std::uint32_t Shift = (Index < 8u) ? ((7u - Index) * 8u) : ((15u - Index) * 8u);
			const std::uint8_t  Byte  = static_cast<std::uint8_t>((Half >> Shift) & 0xFFu);
			Result[Index * 2u]        = KDigits[Byte >> 4u];
			Result[Index * 2u + 1u]   = KDigits[Byte & 0x0Fu];
		}
		return Result;
	}

	/// @brief Parses the 32 lower-case hex characters `ToHexString()` writes.
	/// @return `false` for the wrong length or any non-hex character (`Out` is untouched then).
	[[nodiscard]] static bool FromHexString(std::string_view Hex, FContentHash128& Out) noexcept
	{
		if (Hex.size() != 32u)
		{
			return false;
		}
		std::uint64_t High = 0;
		std::uint64_t Low  = 0;
		for (std::uint32_t Index = 0; Index < 32u; ++Index)
		{
			const int Nibble = HexNibble(Hex[Index]);
			if (Nibble < 0)
			{
				return false;
			}
			if (Index < 16u)
			{
				High = (High << 4u) | static_cast<std::uint64_t>(Nibble);
			}
			else
			{
				Low = (Low << 4u) | static_cast<std::uint64_t>(Nibble);
			}
		}
		Out.High = High;
		Out.Low  = Low;
		return true;
	}

	/// @brief Hex value of one character, or `-1`.
	[[nodiscard]] static constexpr int HexNibble(char Character) noexcept
	{
		if (Character >= '0' && Character <= '9')
		{
			return Character - '0';
		}
		if (Character >= 'a' && Character <= 'f')
		{
			return Character - 'a' + 10;
		}
		if (Character >= 'A' && Character <= 'F')
		{
			return Character - 'A' + 10;
		}
		return -1;
	}
};

static_assert(sizeof(FContentHash128) == 16, "a 128-bit content hash is two 64-bit halves");
static_assert(std::is_trivially_copyable_v<FContentHash128>,
	"a content hash travels across a DLL boundary as a bare value");

/// @brief A 256-bit content hash: the WHOLE SHA-256 digest, four big-endian 64-bit words
///        (`Words[0]` = digest bytes 0..7, i.e. the same value as `FContentHash128::High`).
///
/// Used where a 128-bit truncation is not enough -- the `MHSL` section digests, an adversarial
/// `ShaderCatalog` key check, and any place a full standard digest has to be printed for an auditor.
struct FContentHash256
{
	std::array<std::uint64_t, 4> Words{ { 0, 0, 0, 0 } };

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Words[0] != 0 || Words[1] != 0 || Words[2] != 0 || Words[3] != 0;
	}
	[[nodiscard]] constexpr bool operator==(const FContentHash256&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FContentHash256&) const noexcept = default;

	[[nodiscard]] constexpr bool operator<(const FContentHash256& Rhs) const noexcept
	{
		for (std::size_t Index = 0; Index < Words.size(); ++Index)
		{
			if (Words[Index] != Rhs.Words[Index])
			{
				return Words[Index] < Rhs.Words[Index];
			}
		}
		return false;
	}

	/// @brief 64 lower-case hex characters.
	[[nodiscard]] std::string ToHexString() const
	{
		static constexpr char KDigits[] = "0123456789abcdef";
		std::string Result(64u, '0');
		for (std::uint32_t Word = 0; Word < 4u; ++Word)
		{
			for (std::uint32_t ByteIndex = 0; ByteIndex < 8u; ++ByteIndex)
			{
				const std::uint32_t Shift = (7u - ByteIndex) * 8u;
				const std::uint8_t  Byte =
					static_cast<std::uint8_t>((Words[Word] >> Shift) & 0xFFu);
				const std::size_t Position = static_cast<std::size_t>(Word) * 16u + ByteIndex * 2u;
				Result[Position]           = KDigits[Byte >> 4u];
				Result[Position + 1u]      = KDigits[Byte & 0x0Fu];
			}
		}
		return Result;
	}

	/// @brief Parses the 64 hex characters `ToHexString()` writes.
	[[nodiscard]] static bool FromHexString(std::string_view Hex, FContentHash256& Out) noexcept
	{
		if (Hex.size() != 64u)
		{
			return false;
		}
		FContentHash256 Result{};
		for (std::uint32_t Index = 0; Index < 64u; ++Index)
		{
			const int Nibble = FContentHash128::HexNibble(Hex[Index]);
			if (Nibble < 0)
			{
				return false;
			}
			const std::uint32_t Word = Index / 16u;
			Result.Words[Word] = (Result.Words[Word] << 4u) | static_cast<std::uint64_t>(Nibble);
		}
		Out = Result;
		return true;
	}

	/// @brief The first 128 bits, as the same value `FContentHash128` carries.
	[[nodiscard]] constexpr FContentHash128 ToHash128() const noexcept
	{
		return FContentHash128{ Words[0], Words[1] };
	}

	/// @brief The first 64 bits (`== ComputeSha256_64` of the same message).
	[[nodiscard]] constexpr std::uint64_t ToHash64() const noexcept { return Words[0]; }
};

static_assert(sizeof(FContentHash256) == 32, "a 256-bit content hash is four 64-bit words");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The streaming hasher
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Streaming FIPS 180-4 SHA-256 with explicit-width appends and non-destructive finalization.
///
/// The narrow, FIXED-WIDTH append API is the whole point: there is no `Append(const T&)`, so a caller
/// physically cannot hash a struct's padding or a container's capacity.
class FContentHasher
{
public:
	FContentHasher() noexcept
	{
		Reset();
	}

	/// @brief Returns the hasher to the SHA-256 initial state (the 8 published IV constants).
	void Reset() noexcept
	{
		H[0] = 0x6a09e667u; H[1] = 0xbb67ae85u; H[2] = 0x3c6ef372u; H[3] = 0xa54ff53au;
		H[4] = 0x510e527fu; H[5] = 0x9b05688cu; H[6] = 0x1f83d9abu; H[7] = 0x5be0cd19u;
		TotalBytes  = 0;
		BufferBytes = 0;
		Buffer.fill(0);
	}

	/// @brief Appends raw bytes (the caller owns the determinism of what it hands over).
	void AppendBytes(const void* Data, std::size_t Size) noexcept
	{
		if (Data == nullptr || Size == 0u)
		{
			return;
		}
		const auto* Input = static_cast<const std::uint8_t*>(Data);
		TotalBytes += Size;
		while (Size > 0u)
		{
			const std::size_t Space = 64u - BufferBytes;
			const std::size_t Take  = (Size < Space) ? Size : Space;
			for (std::size_t Index = 0; Index < Take; ++Index)
			{
				Buffer[BufferBytes + Index] = Input[Index];
			}
			BufferBytes += static_cast<std::uint32_t>(Take);
			Input       += Take;
			Size        -= Take;
			if (BufferBytes == 64u)
			{
				TransformBlock(H, Buffer.data());
				BufferBytes = 0;
			}
		}
	}

	/// @brief Convenience overload for byte spans.
	void AppendBytes(std::span<const std::byte> Bytes) noexcept
	{
		AppendBytes(Bytes.data(), Bytes.size());
	}

	/// @brief Appends one `uint32` in LITTLE-ENDIAN order (identical on every host).
	void AppendU32(std::uint32_t Value) noexcept
	{
		const std::uint8_t Bytes[4] = {
			static_cast<std::uint8_t>(Value & 0xFFu),
			static_cast<std::uint8_t>((Value >> 8u) & 0xFFu),
			static_cast<std::uint8_t>((Value >> 16u) & 0xFFu),
			static_cast<std::uint8_t>((Value >> 24u) & 0xFFu) };
		AppendBytes(Bytes, sizeof(Bytes));
	}

	/// @brief Appends one `uint64` in LITTLE-ENDIAN order.
	void AppendU64(std::uint64_t Value) noexcept
	{
		AppendU32(static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
		AppendU32(static_cast<std::uint32_t>((Value >> 32u) & 0xFFFFFFFFull));
	}

	/// @brief Appends one `uint8` (used by fixed-width binary headers).
	void AppendU8(std::uint8_t Value) noexcept
	{
		AppendBytes(&Value, 1u);
	}

	/// @brief Appends a float bit-exactly, folding `-0.0f` onto `+0.0f` first.
	///
	/// The fold is UE's `IsContentValid` discipline (`Engine/Source/Runtime/Core/.../SecureHash.h` and
	/// `MaterialShared.cpp`): a material authored on one machine must not produce a different cache key
	/// because a value happened to be a negative zero.
	void AppendFloat(float Value) noexcept
	{
		const float         Folded = (Value == 0.0f) ? 0.0f : Value;
		const std::uint32_t Bits   = std::bit_cast<std::uint32_t>(Folded);
		AppendU32(Bits);
	}

	/// @brief Appends a length-prefixed UTF-8 string (the length makes `"ab"+"c"` differ from `"a"+"bc"`).
	void AppendText(std::string_view Text) noexcept
	{
		AppendU32(static_cast<std::uint32_t>(Text.size()));
		AppendBytes(Text.data(), Text.size());
	}

	/// @brief Appends a `bool` as one byte (never as a platform-sized `int`).
	void AppendBool(bool Value) noexcept
	{
		const std::uint8_t Byte = Value ? 1u : 0u;
		AppendBytes(&Byte, 1u);
	}

	/// @brief The first 64 bits of the digest (`== Finalize128().High`).
	[[nodiscard]] std::uint64_t Finalize64() const noexcept
	{
		std::uint32_t Digest[8] = {};
		ComputeDigest(Digest);
		return (static_cast<std::uint64_t>(Digest[0]) << 32u) | static_cast<std::uint64_t>(Digest[1]);
	}

	/// @brief The first 128 bits of the digest (`== Finalize256().ToHash128()`).
	[[nodiscard]] FContentHash128 Finalize128() const noexcept
	{
		std::uint32_t Digest[8] = {};
		ComputeDigest(Digest);
		return FContentHash128{
			(static_cast<std::uint64_t>(Digest[0]) << 32u) | static_cast<std::uint64_t>(Digest[1]),
			(static_cast<std::uint64_t>(Digest[2]) << 32u) | static_cast<std::uint64_t>(Digest[3]) };
	}

	/// @brief The WHOLE digest (four big-endian 64-bit words).
	[[nodiscard]] FContentHash256 Finalize256() const noexcept
	{
		std::uint32_t Digest[8] = {};
		ComputeDigest(Digest);
		FContentHash256 Result{};
		for (std::size_t Word = 0; Word < Result.Words.size(); ++Word)
		{
			Result.Words[Word] = (static_cast<std::uint64_t>(Digest[Word * 2u]) << 32u)
				| static_cast<std::uint64_t>(Digest[Word * 2u + 1u]);
		}
		return Result;
	}

private:
	/// @brief The 64 FIPS 180-4 round constants (`K`), first 32 bits of the fractional parts of the
	///        cube roots of the first 64 primes.
	static constexpr std::uint32_t KRounds[64] = {
		0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u,
		0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu,
		0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu,
		0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau, 0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
		0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu,
		0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
		0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u, 0x19a4c116u,
		0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
		0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u,
		0xc67178f2u };

	[[nodiscard]] static constexpr std::uint32_t Rotr(std::uint32_t Value, std::uint32_t Bits) noexcept
	{
		return (Value >> Bits) | (Value << (32u - Bits));
	}

	/// @brief One 512-bit block through the compression function (`H` is read and updated).
	static constexpr void TransformBlock(std::uint32_t (&State)[8], const std::uint8_t Block[64]) noexcept
	{
		std::uint32_t W[64] = {};
		for (std::uint32_t Index = 0; Index < 16u; ++Index)
		{
			W[Index] = (static_cast<std::uint32_t>(Block[Index * 4u]) << 24u)
				| (static_cast<std::uint32_t>(Block[Index * 4u + 1u]) << 16u)
				| (static_cast<std::uint32_t>(Block[Index * 4u + 2u]) << 8u)
				| static_cast<std::uint32_t>(Block[Index * 4u + 3u]);
		}
		for (std::uint32_t Index = 16u; Index < 64u; ++Index)
		{
			const std::uint32_t S0 = Rotr(W[Index - 15u], 7u) ^ Rotr(W[Index - 15u], 18u)
				^ (W[Index - 15u] >> 3u);
			const std::uint32_t S1 = Rotr(W[Index - 2u], 17u) ^ Rotr(W[Index - 2u], 19u)
				^ (W[Index - 2u] >> 10u);
			W[Index] = W[Index - 16u] + S0 + W[Index - 7u] + S1;
		}

		std::uint32_t A = State[0]; std::uint32_t B = State[1];
		std::uint32_t C = State[2]; std::uint32_t D = State[3];
		std::uint32_t E = State[4]; std::uint32_t F = State[5];
		std::uint32_t G = State[6]; std::uint32_t Hh = State[7];
		for (std::uint32_t Index = 0; Index < 64u; ++Index)
		{
			const std::uint32_t S1 = Rotr(E, 6u) ^ Rotr(E, 11u) ^ Rotr(E, 25u);
			const std::uint32_t Ch = (E & F) ^ (~E & G);
			const std::uint32_t T1 = Hh + S1 + Ch + KRounds[Index] + W[Index];
			const std::uint32_t S0 = Rotr(A, 2u) ^ Rotr(A, 13u) ^ Rotr(A, 22u);
			const std::uint32_t Maj = (A & B) ^ (A & C) ^ (B & C);
			const std::uint32_t T2 = S0 + Maj;
			Hh = G; G = F; F = E; E = D + T1; D = C; C = B; B = A; A = T1 + T2;
		}
		State[0] += A; State[1] += B; State[2] += C; State[3] += D;
		State[4] += E; State[5] += F; State[6] += G; State[7] += Hh;
	}

	/// @brief Pads and compresses a COPY of the running state, then writes the 8 digest words.
	///
	/// The copy is what makes `Finalize64` / `Finalize128` / `Finalize256` agree with each other and
	/// leaves the hasher reusable, without changing the value any single call returns.
	void ComputeDigest(std::uint32_t (&OutDigest)[8]) const noexcept
	{
		std::uint32_t State[8] = {};
		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			State[Index] = H[Index];
		}

		std::uint8_t Block[64] = {};
		for (std::uint32_t Index = 0; Index < BufferBytes; ++Index)
		{
			Block[Index] = Buffer[Index];
		}
		std::uint32_t Used = BufferBytes;

		// SHA-256 padding: 0x80, then zeros up to 56 mod 64, then the bit length as a big-endian u64.
		const std::uint64_t BitLength = TotalBytes * 8ull;
		Block[Used++] = static_cast<std::uint8_t>(0x80u);
		if (Used > 56u)
		{
			for (std::uint32_t Index = Used; Index < 64u; ++Index)
			{
				Block[Index] = 0;
			}
			TransformBlock(State, Block);
			Used = 0;
			for (std::uint32_t Index = 0; Index < 64u; ++Index)
			{
				Block[Index] = 0;
			}
		}
		for (std::uint32_t Index = Used; Index < 56u; ++Index)
		{
			Block[Index] = 0;
		}
		for (std::uint32_t Index = 0; Index < 8u; ++Index)
		{
			Block[56u + Index] =
				static_cast<std::uint8_t>((BitLength >> ((7u - Index) * 8u)) & 0xFFull);
		}
		TransformBlock(State, Block);

		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			OutDigest[Index] = State[Index];
		}
	}

	std::uint32_t H[8] = {};
	std::uint64_t TotalBytes = 0;
	std::uint32_t BufferBytes = 0;
	std::array<std::uint8_t, 64> Buffer{};
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) One-shot helpers (the shapes the library / cache writers actually call)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief SHA-256 of `Bytes`, truncated to 128 bits.
[[nodiscard]] inline FContentHash128 ComputeSha256_128(std::span<const std::byte> Bytes) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Bytes.data(), Bytes.size());
	return Hasher.Finalize128();
}

/// @brief SHA-256 of `Text`, truncated to 128 bits.
[[nodiscard]] inline FContentHash128 ComputeSha256_128(std::string_view Text) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize128();
}

/// @brief SHA-256 of `Bytes`, truncated to 64 bits (the `Hash64` of every Maho binary header).
[[nodiscard]] inline std::uint64_t ComputeSha256_64(std::span<const std::byte> Bytes) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Bytes.data(), Bytes.size());
	return Hasher.Finalize64();
}

/// @brief SHA-256 of `Bytes`, the WHOLE digest.
[[nodiscard]] inline FContentHash256 ComputeSha256(std::span<const std::byte> Bytes) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Bytes.data(), Bytes.size());
	return Hasher.Finalize256();
}

} // namespace Maho
