/// @file
/// @brief The shader identity value types that travel between `ShaderProgram` (Runtime),
///        `ShaderProgramCompiler` (Compiler) and the shader library on disk:
///
///   - `FProgramKey`       -- the 128-bit CONTENT key of one compiled program (what the DDC is named
///                            after and what `MHSL` stores next to each blob);
///   - `FProgramId`        -- the stable identity of a program (`"GPUDriven.Cull"`);
///   - `FShaderDefineToken`-- a fixed 16-byte identity token for one shader-side name;
///   - `FShaderDefineItem` -- one `(Name, Value)` define, the unit of a variant;
///   - `ComputeProgramIdHash64` / `ComputeDefinesHash64` -- the two 64-bit table hashes the `MHSL`
///                            catalog is SORTED by.
///
/// ## The one thing this header deliberately does NOT do
///
/// It does not compute `FProgramKey` from GLSL text. Per
/// `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §2.2 the key is
/// `SHA256_128(domain ‖ schema ‖ Stage ‖ Platform ‖ CompilerAbi ‖ ToolchainDigest64 ‖ SHA256_128(
/// assembled GLSL bytes))`, and it is computed by `ShaderProgramCompiler` ONLY, from the very same
/// bytes that are handed to `shaderc`. Runtime code holds a key as a VALUE and looks it up; it never
/// recomputes one, which is what makes "the key and the compiled bytes cannot drift" a structural
/// property instead of a discipline. The formula itself lives in
/// `Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h` (`ComputeProgramKey`).
///
/// ## Why `FShaderDefineToken` is a fixed-width IDENTITY and not an inline string
///
/// 16 bytes cannot hold `"MAHO_MATERIAL_TWO_SIDED"` (24 characters). The token is therefore a
/// CONTENT-ADDRESSED identity -- the 128-bit hash of the text -- which is exactly what UE does for a
/// cooked `FName`/`FShaderType` (an index into a name table at cook time, a hash at run time) and what
/// keeps the type trivially copyable, allocation free and `constexpr`, so a variant table can be
/// declared `static constexpr` at namespace scope.
///
/// The mixer is two independent 64-bit FNV-1a lanes with distinct offset bases plus a final avalanche.
/// That is ample for ENGINE-AUTHORED identifiers (never adversarial input), and it is NOT what protects
/// a program's integrity: the authoritative integrity check is the SHA-256 of the assembled GLSL inside
/// `FProgramKey`, and the `MHSL` container's own SHA-256_64 header/section checks.
#pragma once

#include <Shader/ContentHash.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The program key
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The domain separation string of the program-key formula, and the schema version that must be
///        bumped whenever the formula's INPUT LAYOUT changes (a bump invalidates every `ShaderDDC` file
///        by construction, which is precisely the intent).
inline constexpr std::string_view KProgramKeyDomain        = "Maho.ShaderProgram/1";
inline constexpr std::uint32_t    KProgramKeySchemaVersion = 1u;

/// @brief The 128-bit content key of ONE compiled shader program (`High` = the first 8 digest bytes).
///
/// A pure value: 16 bytes, trivially copyable, ordered, printable. `High` and `Low` are compared in that
/// order so `std::map<FProgramKey, ...>` and the `MHSL`'s "strictly ascending `Key`" rule are the same
/// relation -- a writer and a reader can never disagree about ordering.
struct FProgramKey
{
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept { return High != 0 || Low != 0; }
	[[nodiscard]] constexpr bool operator==(const FProgramKey&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FProgramKey&) const noexcept = default;

	[[nodiscard]] constexpr bool operator<(const FProgramKey& Rhs) const noexcept
	{
		return (High != Rhs.High) ? (High < Rhs.High) : (Low < Rhs.Low);
	}

	/// @brief 32 lower-case hex characters -- the `ShaderDDC` FILE NAME (`<32-hex>.mspirv`).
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

	/// @brief Parses the 32 hex characters `ToHexString()` writes (`Out` untouched on failure).
	[[nodiscard]] static bool FromHexString(std::string_view Hex, FProgramKey& Out) noexcept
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

static_assert(sizeof(FProgramKey) == 16, "a program key is 16 bytes (the MHSL key field is fixed-width)");
static_assert(std::is_trivially_copyable_v<FProgramKey>,
	"a program key crosses the Runtime <-> Compiler DLL boundary as a bare value");

/// @brief `std::unordered_map<FProgramKey, ...>` support (the in-memory LRU index of the ShaderDDC).
///
/// Both halves are mixed, so keys that differ only in `Low` spread across buckets.
struct FProgramKeyHash
{
	[[nodiscard]] std::size_t operator()(const FProgramKey& Key) const noexcept
	{
		std::uint64_t Mixed = Key.High;
		Mixed ^= Key.Low + 0x9E3779B97F4A7C15ull + (Mixed << 6u) + (Mixed >> 2u);
		Mixed ^= Mixed >> 33u;
		Mixed *= 0xFF51AFD7ED558CCDull;
		Mixed ^= Mixed >> 33u;
		return static_cast<std::size_t>(Mixed);
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The fixed-width identity token
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A 16-byte CONTENT-ADDRESSED identity token for one shader-side name (see the file comment).
struct FShaderDefineToken
{
	static constexpr std::size_t KBytes = 16u;

	/// @brief The token's 16 bytes, most significant byte first.
	std::array<std::uint8_t, KBytes> Bytes{};

	[[nodiscard]] constexpr bool IsEmpty() const noexcept
	{
		for (const std::uint8_t Byte : Bytes)
		{
			if (Byte != 0u)
			{
				return false;
			}
		}
		return true;
	}

	[[nodiscard]] constexpr std::uint64_t High() const noexcept
	{
		std::uint64_t Value = 0;
		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			Value = (Value << 8u) | static_cast<std::uint64_t>(Bytes[Index]);
		}
		return Value;
	}

	[[nodiscard]] constexpr std::uint64_t Low() const noexcept
	{
		std::uint64_t Value = 0;
		for (std::size_t Index = 8u; Index < 16u; ++Index)
		{
			Value = (Value << 8u) | static_cast<std::uint64_t>(Bytes[Index]);
		}
		return Value;
	}

	[[nodiscard]] constexpr bool operator==(const FShaderDefineToken&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FShaderDefineToken&) const noexcept = default;

	[[nodiscard]] constexpr bool operator<(const FShaderDefineToken& Rhs) const noexcept
	{
		for (std::size_t Index = 0; Index < KBytes; ++Index)
		{
			if (Bytes[Index] != Rhs.Bytes[Index])
			{
				return Bytes[Index] < Rhs.Bytes[Index];
			}
		}
		return false;
	}

	/// @brief 32 lower-case hex characters.
	[[nodiscard]] std::string ToHexString() const
	{
		static constexpr char KDigits[] = "0123456789abcdef";
		std::string Result(32u, '0');
		for (std::size_t Index = 0; Index < KBytes; ++Index)
		{
			const std::uint8_t Byte = Bytes[Index];
			Result[Index * 2u]      = KDigits[Byte >> 4u];
			Result[Index * 2u + 1u] = KDigits[Byte & 0x0Fu];
		}
		return Result;
	}

	/// @brief The token of `Text`: 128 bits of identity, `constexpr` so a table can be a build-time fact.
	///
	/// Two lanes of FNV-1a over the bytes (distinct offset bases and primes), finished with a splitmix64
	/// avalanche per lane, so a single character change flips roughly half of all 128 bits.
	[[nodiscard]] static constexpr FShaderDefineToken FromText(std::string_view Text) noexcept
	{
		std::uint64_t LaneA = 0xCBF29CE484222325ull;
		std::uint64_t LaneB = 0x9E3779B97F4A7C15ull;
		for (std::size_t Index = 0; Index < Text.size(); ++Index)
		{
			const std::uint64_t Byte = static_cast<std::uint8_t>(Text[Index]);
			LaneA = (LaneA ^ Byte) * 0x100000001B3ull;
			LaneB = (LaneB + Byte + 1ull) * 0xC2B2AE3D27D4EB4Full;
			LaneB ^= LaneB >> 27u;
		}
		// Seed the two lanes with the LENGTH as well, so `""` and a hypothetical all-zero octet differ.
		LaneA ^= static_cast<std::uint64_t>(Text.size()) * 0x9E3779B97F4A7C15ull;
		LaneB += static_cast<std::uint64_t>(Text.size()) * 0x100000001B3ull;

		LaneA = Avalanche(LaneA);
		LaneB = Avalanche(LaneB);
		if (LaneA == 0u && LaneB == 0u)
		{
			// An empty token means "unset"; no TEXT may ever hash onto it.
			LaneA = 0x0000000000000001ull;
		}

		FShaderDefineToken Token{};
		for (std::size_t Index = 0; Index < 8u; ++Index)
		{
			Token.Bytes[Index]      = static_cast<std::uint8_t>((LaneA >> ((7u - Index) * 8u)) & 0xFFu);
			Token.Bytes[8u + Index] = static_cast<std::uint8_t>((LaneB >> ((7u - Index) * 8u)) & 0xFFu);
		}
		return Token;
	}

	/// @brief The token of a LITERAL, usable in a `constexpr` initializer.
	[[nodiscard]] static constexpr FShaderDefineToken FromLiteral(const char* Text) noexcept
	{
		std::size_t Length = 0;
		if (Text != nullptr)
		{
			while (Text[Length] != '\0')
			{
				++Length;
			}
		}
		return FromText(std::string_view(Text == nullptr ? "" : Text, Length));
	}

private:
	/// @brief splitmix64's finalizer -- a full-avalanche 64-bit mixer.
	[[nodiscard]] static constexpr std::uint64_t Avalanche(std::uint64_t Value) noexcept
	{
		Value += 0x9E3779B97F4A7C15ull;
		Value = (Value ^ (Value >> 30u)) * 0xBF58476D1CE4E5B9ull;
		Value = (Value ^ (Value >> 27u)) * 0x94D049BB133111EBull;
		return Value ^ (Value >> 31u);
	}
};

static_assert(sizeof(FShaderDefineToken) == 16, "a define token is exactly 16 bytes, inline, no heap");
static_assert(std::is_trivially_copyable_v<FShaderDefineToken>, "a define token is copied by value");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The program id and the define item
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The stable identity of a program (`"GPUDriven.Cull"`), as a fixed-width token.
///
/// A rename changes the id and therefore the catalog's `IdHash`, which is correct: the id is the
/// AUTHOR's handle on the program, and a rename is a new program as far as the catalog is concerned.
struct FProgramId
{
	FShaderDefineToken Token{};

	[[nodiscard]] constexpr bool IsValid() const noexcept { return !Token.IsEmpty(); }
	[[nodiscard]] constexpr bool operator==(const FProgramId&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FProgramId&) const noexcept = default;
	[[nodiscard]] constexpr bool operator<(const FProgramId& Rhs) const noexcept
	{
		return Token < Rhs.Token;
	}

	/// @brief The id of `Name` (`FProgramId::FromName("GPUDriven.Cull")`).
	[[nodiscard]] static constexpr FProgramId FromName(std::string_view Name) noexcept
	{
		return FProgramId{ FShaderDefineToken::FromText(Name) };
	}

	/// @brief The id of a string literal (usable in a `constexpr` initializer).
	[[nodiscard]] static constexpr FProgramId FromLiteral(const char* Name) noexcept
	{
		return FProgramId{ FShaderDefineToken::FromLiteral(Name) };
	}

	[[nodiscard]] std::string ToHexString() const { return Token.ToHexString(); }
};

static_assert(sizeof(FProgramId) == 16, "a program id is 16 bytes");

/// @brief One `(Name, Value)` shader define -- the unit of the variant model and of the catalog's
///        `DefinesHash`.
///
/// `Value` may be EMPTY, which means a bare `#define Name` (an on/off switch), exactly the shape
/// `FShaderDefine` in `Render/ShaderProgramDesc.h` carries for the assembler.
struct FShaderDefineItem
{
	FShaderDefineToken Name{};
	FShaderDefineToken Value{};

	[[nodiscard]] constexpr bool operator==(const FShaderDefineItem&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FShaderDefineItem&) const noexcept = default;

	/// @brief Lexicographic `(Name, Value)` order -- the canonical order a define SET is hashed in.
	[[nodiscard]] constexpr bool operator<(const FShaderDefineItem& Rhs) const noexcept
	{
		if (!(Name == Rhs.Name))
		{
			return Name < Rhs.Name;
		}
		return Value < Rhs.Value;
	}

	/// @brief The item of `(Name, Value)`.
	[[nodiscard]] static constexpr FShaderDefineItem Make(std::string_view Name,
		std::string_view Value = {}) noexcept
	{
		return FShaderDefineItem{ FShaderDefineToken::FromText(Name),
			FShaderDefineToken::FromText(Value) };
	}
};

static_assert(sizeof(FShaderDefineItem) == 32, "a define item is two 16-byte tokens");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The two catalog hashes
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// These are the ONLY two 64-bit values the `MHSL` catalog is sorted and searched by, so their
// definitions are frozen here (`ContentHash.h` supplies the SHA-256 they are built from). Both are
// DOMAIN SEPARATED by a length-prefixed text, so an id and a define set can never collide with each
// other even in principle.

/// @brief `SHA256_64("MahoProgramId" ‖ Id)`.
[[nodiscard]] inline std::uint64_t ComputeProgramIdHash64(const FProgramId& Id) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendText("MahoProgramId");
	Hasher.AppendBytes(Id.Token.Bytes.data(), Id.Token.Bytes.size());
	return Hasher.Finalize64();
}

/// @brief `SHA256_64("MahoDefines" ‖ count ‖ sorted (Name, Value))` -- ORDER-INDEPENDENT.
///
/// The items are SORTED first, so `{A, B}` and `{B, A}` produce the same hash: a permutation author
/// who lists defines in a different order still resolves to the same catalog entry. Duplicates are not
/// removed -- `{A, A}` is genuinely a different (and refused) authoring mistake, and silently folding it
/// would hide it.
[[nodiscard]] inline std::uint64_t ComputeDefinesHash64(std::span<const FShaderDefineItem> Defines)
{
	std::vector<FShaderDefineItem> Sorted(Defines.begin(), Defines.end());
	std::sort(Sorted.begin(), Sorted.end());

	FContentHasher Hasher;
	Hasher.AppendText("MahoDefines");
	Hasher.AppendU32(static_cast<std::uint32_t>(Sorted.size()));
	for (const FShaderDefineItem& Item : Sorted)
	{
		Hasher.AppendBytes(Item.Name.Bytes.data(), Item.Name.Bytes.size());
		Hasher.AppendBytes(Item.Value.Bytes.data(), Item.Value.Bytes.size());
	}
	return Hasher.Finalize64();
}

} // namespace Maho