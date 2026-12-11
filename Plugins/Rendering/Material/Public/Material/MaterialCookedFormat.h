/// @file
/// @brief `FMaterialCooked` -- the COOKED material asset (`.mcmat`, container magic `MHMC`, version 1) and
///        its field-by-field fixed-width codec.
///
/// ## Why this file exists (M3 / F6.3 + F7)
///
/// `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §4.1: a shipped build must never parse a
/// source `.mmat`, never emit GLSL and never own a compiler. What it loads instead is THIS record:
///
/// ```text
///   .mmat (source, authored)  --[MaterialCompiler, cook only]-->  .mcmat (MHMC v1)
///                                                                     │
///                         Material.dll (Runtime, no compiler) ────────┘
///                                 └─ RegisterCookedMaterialBytes(bytes)
///                                      ├─ header / ABI / SHA256_64 validation
///                                      ├─ the CURRENT platform's section must exist
///                                      └─ every non-empty FProgramKey must Acquire() from the loaded
///                                         ShaderLibrary.bin  ──  a miss is a LOAD-TIME rejection, never
///                                                                 a first-frame hole
/// ```
///
/// ## What it carries, and what it deliberately does NOT
///
/// It carries everything the run time needs and nothing it would have to compile: the render / shading /
/// domain classification, the outline descriptor, the one-bit analysis product, the FROZEN parameter
/// layout **with the authored defaults** (an instance seeds its values from those), and -- per platform --
/// the list of legal permutations, each naming the standard 128-bit `FProgramKey` of its
/// vertex / fragment / compute module plus the Set 0 binding counts its pipeline declares.
///
/// It carries **no source code** (`SurfaceCode` / `VertexOffsetCode` / `CustomLightingCode` are compile
/// inputs, not run-time data), **no second key type** (the contract §2.2 abolishes `MaterialKey`: the keys
/// are the standard `FProgramKey`s the cook computed from the very bytes it handed to `shaderc`), and
/// **no GLSL**.
///
/// ## The header, byte for byte (64 B, no `memcpy struct`)
///
/// ```text
///   offset  width  field
///        0      4  Magic            = 0x434D484D ('M','H','M','C' little-endian)
///        4      2  Version          = 1
///        6      2  HeaderBytes      = 64
///        8      4  MaterialAbiVersion
///       12      4  PlatformCount
///       16     16  ContentHash        (FContentHash128: High, then Low, little-endian each)
///       32      8  PayloadBytes
///       40      8  PayloadHash64      (SHA-256 truncated to 64 bits, over the payload ONLY)
///       48     16  Reserved[16]       (zero; a reader refuses a non-zero word it does not know? No --
///                                      it ignores them, and a FUTURE version may define them; the field
///                                      exists so the header can grow without moving `PayloadBytes`)
/// ```
///
/// `4 + 2 + 2 + 4 + 4 + 16 + 8 + 8 + 16 == 64`, asserted by `static_assert` below.
///
/// ## Payload encoding (deterministic, no padding, no pointer, no host byte order)
///
/// ```text
///   Name                        u32 length + UTF-8 bytes
///   AssetGuid                   u64 High, u64 Low
///   BlendMode / ShadingModel / Domain / bTwoSided / bCastShadow / bReceiveShadow
///                               u8 each
///   UsageFlags                  u32
///   AlphaClipValue              f32 (bit pattern)
///   Outline                     u8 bEnabled, f32 WidthMeters, 4 x f32 ColorLinear,
///                               f32 NearDistanceScale, f32 FarDistanceScale, f32 FarDistanceMeters,
///                               u8 bUseSmoothedNormal, u32 ScreenOutlineMaskId
///   Analysis                    u32 flag bits, u32 UsedTexCoordMask, u32 RequiredVertexAttrMask,
///                               u32 ParamVec4Count, u32 TextureParamCount, u32 BoolParamCount
///   Layout                      u64 LayoutHash, u32 ParamVec4Count, u32 TextureParamCount,
///                               u32 BoolParamCount, u32 SlotCount,
///                               SlotCount x { Name, u8 Type, u8 SpaceType, u32 Vec4Offset,
///                                             u32 ComponentOffset, u32 TextureSlotIndex,
///                                             u32 BoolBitIndex, 4 x f32 DefaultFloat4,
///                                             i32 DefaultInt, u8 DefaultBool }
///   PlatformTable               u32 platform count, then per platform:
///                                 u8 Platform, u32 PassCount,
///                                 PassCount x { u8 VertexFactoryType, u8 PassType, u8 bBindless,
///                                               FProgramKey Vertex, FProgramKey Fragment,
///                                               FProgramKey Compute,
///                                               u32 UniformBindings, u32 SampledBindings,
///                                               u32 StorageBindings }
/// ```
///
/// Platforms are written in ASCENDING `EShaderPlatformType` order and each platform's passes in ascending
/// `(PassType, VertexFactoryType)` order, so two cooks of one material produce BYTE-IDENTICAL files
/// (asserted by `Samples/Sandbox/Private/M3_MaterialSplitTests.h`). The reader refuses an out-of-order or
/// duplicated platform table (`PlatformTableUnsorted` / `DuplicatePlatform`) instead of silently
/// re-sorting: a file that claims an order and is not in it cannot be trusted for anything else either.
///
/// @note Every multi-byte field is little-endian on every host, spelled one byte at a time. There is no
///       `memcpy` of a struct anywhere in this file: a struct's padding is not an ABI, and a `.mcmat`
///       written by one MSVC version would otherwise be unreadable by the next.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <Shader/ContentHash.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen container constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `'M','H','M','C'` read as a little-endian `uint32` (the `.mcmat` magic).
inline constexpr std::uint32_t KMaterialCookedMagic = 0x434D484Du;

/// @brief The container version this header reads and writes.
inline constexpr std::uint16_t KMaterialCookedVersion = 1u;

/// @brief The header's fixed size (see the byte table in the file comment).
inline constexpr std::uint16_t KMaterialCookedHeaderBytes = 64u;

/// @brief The material-side ABI the payload was produced against (bumped with the layout / emitter ABI).
///
/// Distinct from `KMaterialCookedVersion`: the FILE layout may stay v1 while the frozen GPU layout moves
/// (a `.block` field inserted, the binding counts changed), and a reader must refuse a payload baked for
/// a different ABI even though it parses perfectly.
inline constexpr std::uint32_t KMaterialCookedAbiVersion = 1u;

/// @brief Bytes actually reserved at the end of the header (the field list sums to 48).
inline constexpr std::uint32_t KMaterialCookedHeaderReservedBytes = 16u;

/// @brief How many platform sections a file may carry (one per `EShaderPlatformType`).
inline constexpr std::uint32_t KMaterialCookedMaxPlatforms = KShaderPlatformTypeCount;

/// @brief The hard ceiling on one string in the payload (a hostile length must not allocate a terabyte).
inline constexpr std::uint32_t KMaterialCookedMaxStringBytes = 4096u;

/// @brief The hard ceiling on one platform's pass table (the permutation space is bounded by the ABI).
inline constexpr std::uint32_t KMaterialCookedMaxPasses = 256u;

/// @brief The hard ceiling on one material's frozen parameter schema (a hostile count must not allocate).
inline constexpr std::uint32_t KMaterialCookedMaxParams = 1024u;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Every rejection has a name
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Why a `.mcmat` image (or a load against the current process) was refused.
///
/// The Sandbox asserts each one individually and the load path prints `ToString(...)` next to the detail,
/// so an operator can tell "this file is from a newer build" from "this file was truncated in transfer".
enum class EMaterialCookedErrorType : std::uint8_t
{
	/// @brief The image is well formed and the current platform can use it.
	None = 0,

	/// @brief Zero bytes: there is not even a header.
	EmptyImage = 1,
	/// @brief Fewer than `HeaderBytes` bytes.
	TruncatedHeader = 2,
	/// @brief `Magic != 'MHMC'`.
	BadMagic = 3,
	/// @brief `Version` is not `KMaterialCookedVersion`.
	UnsupportedVersion = 4,
	/// @brief `HeaderBytes != KMaterialCookedHeaderBytes`.
	BadHeaderBytes = 5,
	/// @brief `MaterialAbiVersion` differs from this build's `KMaterialCookedAbiVersion`.
	AbiMismatch = 6,
	/// @brief `PlatformCount` is zero, larger than `KMaterialCookedMaxPlatforms`, or not what the body says.
	PlatformCountOutOfRange = 7,
	/// @brief `PayloadBytes` disagrees with the image size.
	PayloadBytesMismatch = 8,
	/// @brief `PayloadHash64` disagrees with the payload's SHA-256-64 (a tampered or corrupted body).
	PayloadHashMismatch = 9,
	/// @brief The body ends before a declared field does.
	TruncatedPayload = 10,
	/// @brief An enumerated field holds a value this build does not define.
	BadEnumValue = 11,
	/// @brief A string length is above `KMaterialCookedMaxStringBytes` (or runs past the body).
	BadStringLength = 12,
	/// @brief A platform table is not in ascending order.
	PlatformTableUnsorted = 13,
	/// @brief Two platform entries name the same `EShaderPlatformType`.
	DuplicatePlatform = 14,
	/// @brief A pass table is not in ascending `(PassType, VertexFactoryType)` order.
	PassTableUnsorted = 15,
	/// @brief `Layout.Slots` and the per-slot defaults disagree in count.
	LayoutMismatch = 16,
	/// @brief A pass names no stage, or a `MaterialShading` pass without a compute key (or a raster pass
	///        without its vertex + fragment keys).
	PassMissingStages = 17,
	/// @brief The payload's pass count is above `KMaterialCookedMaxPasses`.
	PassCountOutOfRange = 18,
	/// @brief The material's `Name` is empty (it must be addressable in a log and in the instance table).
	EmptyName = 19,

	/// @brief The load refused because the CURRENT platform has no section in this file.
	PlatformNotPresent = 20,
	/// @brief The load refused because a `FProgramKey` is not present in the loaded `ShaderLibrary.bin`.
	ProgramKeyMissing = 21,
	/// @brief The load refused because a pass would need a stage this build cannot bind.
	StageNotAvailable = 22,
};

/// @brief Human-readable error name (the label a test asserts and a log line prints).
[[nodiscard]] constexpr const char* ToString(EMaterialCookedErrorType Error) noexcept
{
	switch (Error)
	{
	case EMaterialCookedErrorType::None:                  return "None";
	case EMaterialCookedErrorType::EmptyImage:            return "EmptyImage";
	case EMaterialCookedErrorType::TruncatedHeader:       return "TruncatedHeader";
	case EMaterialCookedErrorType::BadMagic:              return "BadMagic";
	case EMaterialCookedErrorType::UnsupportedVersion:    return "UnsupportedVersion";
	case EMaterialCookedErrorType::BadHeaderBytes:        return "BadHeaderBytes";
	case EMaterialCookedErrorType::AbiMismatch:           return "AbiMismatch";
	case EMaterialCookedErrorType::PlatformCountOutOfRange: return "PlatformCountOutOfRange";
	case EMaterialCookedErrorType::PayloadBytesMismatch:  return "PayloadBytesMismatch";
	case EMaterialCookedErrorType::PayloadHashMismatch:   return "PayloadHashMismatch";
	case EMaterialCookedErrorType::TruncatedPayload:      return "TruncatedPayload";
	case EMaterialCookedErrorType::BadEnumValue:          return "BadEnumValue";
	case EMaterialCookedErrorType::BadStringLength:       return "BadStringLength";
	case EMaterialCookedErrorType::PlatformTableUnsorted: return "PlatformTableUnsorted";
	case EMaterialCookedErrorType::DuplicatePlatform:     return "DuplicatePlatform";
	case EMaterialCookedErrorType::PassTableUnsorted:     return "PassTableUnsorted";
	case EMaterialCookedErrorType::LayoutMismatch:        return "LayoutMismatch";
	case EMaterialCookedErrorType::PassMissingStages:     return "PassMissingStages";
	case EMaterialCookedErrorType::PassCountOutOfRange:   return "PassCountOutOfRange";
	case EMaterialCookedErrorType::EmptyName:             return "EmptyName";
	case EMaterialCookedErrorType::PlatformNotPresent:    return "PlatformNotPresent";
	case EMaterialCookedErrorType::ProgramKeyMissing:     return "ProgramKeyMissing";
	case EMaterialCookedErrorType::StageNotAvailable:     return "StageNotAvailable";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The value types
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief ONE cooked permutation: which pass it is, and where its bytecode already lives.
///
/// The three `FProgramKey`s are the STANDARD content keys (`Shader/ShaderProgramKey.h`) the cook derived
/// from the assembled GLSL, i.e. the `MHSL` catalog's own identity. There is deliberately no
/// `MaterialKey`: the contract §2.2 abolishes the second key type, so a shipped `Material.dll` resolves a
/// material pass with the SAME `IShaderProgramLibrary::Acquire(Key, Platform, Words)` a built-in program
/// uses -- no directory, no re-derivation, nothing to drift.
struct FMaterialCookedPassProgram
{
	EVertexFactoryType VertexFactoryType = EVertexFactoryType::LocalMesh;
	EMaterialPassType  PassType          = EMaterialPassType::MaterialShading;

	/// @brief `true` when the pipeline binds the Set 1 bindless table (HighEnd / `Vulkan12`).
	///
	/// COOKED, not re-derived: the device's capability at run time picks the platform section, and the
	/// section says which table shape its SPIR-V was compiled against. A run-time `bBindless` computed
	/// separately could silently present a bindless module with a Set 0 descriptor set.
	bool bBindless = false;

	/// @brief The vertex stage's key (`IsValid() == false` for the compute-only passes).
	FProgramKey VertexKey{};
	/// @brief The fragment stage's key (`IsValid() == false` for the compute-only passes).
	FProgramKey FragmentKey{};
	/// @brief The compute stage's key (`IsValid() == false` for every raster pass).
	FProgramKey ComputeKey{};

	/// @brief The Set 0 binding counts this permutation's pipeline declares.
	std::uint32_t UniformBindings = 1u;
	std::uint32_t SampledBindings = 0u;
	std::uint32_t StorageBindings = 1u;

	/// @brief `true` when every stage this pass needs has a key (see `PassMissingStages`).
	[[nodiscard]] constexpr bool HasRequiredKeys() const noexcept
	{
		if (PassType == EMaterialPassType::MaterialShading)
		{
			return ComputeKey.IsValid();
		}
		return VertexKey.IsValid() && FragmentKey.IsValid();
	}

	[[nodiscard]] constexpr bool operator==(const FMaterialCookedPassProgram&) const noexcept = default;
};

/// @brief One platform's section: the permutations that platform was baked for.
struct FMaterialCookedPlatformEntry
{
	EShaderPlatformType Platform = EShaderPlatformType::Vulkan11;

	/// @brief Ascending `(PassType, VertexFactoryType)` order (the writer sorts, the reader verifies).
	std::vector<FMaterialCookedPassProgram> Passes;

	[[nodiscard]] const FMaterialCookedPassProgram* FindPass(EVertexFactoryType VFType,
		EMaterialPassType PassType) const noexcept
	{
		for (const FMaterialCookedPassProgram& Pass : Passes)
		{
			if (Pass.VertexFactoryType == VFType && Pass.PassType == PassType)
			{
				return &Pass;
			}
		}
		return nullptr;
	}
};

/// @brief The AUTHORED DEFAULT of one frozen parameter slot (what an instance starts from).
///
/// Lives next to the slot in the file (one record per slot, see the payload table) because a cooked
/// material has no `Params` array of its own: the defaults ARE the schema's values, and an instance built
/// from a cooked material must seed exactly the values the author wrote.
struct FMaterialParamDefault
{
	FVec4        DefaultFloat4 = FVec4{ 0.0f, 0.0f, 0.0f, 1.0f };
	std::int32_t DefaultInt    = 0;
	bool         DefaultBool   = false;
};

/// @brief ONE cooked material: everything a shipped build needs, and nothing it would compile.
struct FMaterialCooked
{
	// ── Identity ────────────────────────────────────────────────────────────────────────────
	std::string     Name;
	FAssetGuid      AssetGuid{};

	/// @brief The canonical IR content hash the cook hashed (what `.mmat` hot-reload matching compares).
	FContentHash128 ContentHash{};

	// ── Pipeline state / classification ─────────────────────────────────────────────────────
	EMaterialDomainType    Domain       = EMaterialDomainType::Surface;
	EMaterialBlendModeType BlendMode    = EMaterialBlendModeType::Opaque;
	EShadingModelType      ShadingModel = EShadingModelType::DefaultLit;
	EMaterialUsageFlags    UsageFlags   = EMaterialUsageFlags::DefaultAllStatic;

	bool  bTwoSided        = false;
	bool  bCastShadow      = true;
	bool  bReceiveShadow   = true;
	float AlphaClipValue   = 0.5f;

	FMaterialOutlineDesc Outline{};

	// ── The one-bit analysis product (an input to the pass rules, hashed into the key) ──────
	FMaterialStaticAnalysisResult Analysis{};

	// ── The FROZEN parameter layout + the authored defaults, index-aligned ─────────────────
	FMaterialParamLayout               Layout{};
	std::vector<FMaterialParamDefault> Defaults;

	// ── The permutations, per platform (ascending) ──────────────────────────────────────────
	std::vector<FMaterialCookedPlatformEntry> Platforms;

	/// @brief The section for `Platform`, or `nullptr` (the load refuses with `PlatformNotPresent`).
	[[nodiscard]] const FMaterialCookedPlatformEntry* FindPlatform(EShaderPlatformType Platform) const noexcept
	{
		for (const FMaterialCookedPlatformEntry& Entry : Platforms)
		{
			if (Entry.Platform == Platform)
			{
				return &Entry;
			}
		}
		return nullptr;
	}
};

/// @brief ONE compiled SPIR-V module of a cooked material -- what a cook hands to `MHSL` writing.
///
/// Separate from `FMaterialCookedPassProgram` on purpose: the RECORD stores keys (identity), the cook's
/// OUTPUT also carries the words (payload). A `.mcmat` never embeds SPIR-V -- the library is the one
/// place bytecode lives, so a material and a built-in program share the same de-duplication.
struct FMaterialCompiledBlob
{
	EShaderPlatformType Platform = EShaderPlatformType::Vulkan11;
	EShaderStageType    Stage    = EShaderStageType::Vertex;
	FProgramKey         Key{};
	std::vector<std::uint32_t> Words;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The header value type + its 64-byte codec
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `.mcmat` header as a value (the file's first 64 bytes).
struct FMaterialCookedHeader
{
	std::uint32_t    Magic               = KMaterialCookedMagic;
	std::uint16_t    Version             = KMaterialCookedVersion;
	std::uint16_t    HeaderBytes         = KMaterialCookedHeaderBytes;
	std::uint32_t    MaterialAbiVersion  = KMaterialCookedAbiVersion;
	std::uint32_t    PlatformCount       = 0;
	FContentHash128  ContentHash{};
	std::uint64_t    PayloadBytes        = 0;
	std::uint64_t    PayloadHash64       = 0;
	std::array<std::uint8_t, KMaterialCookedHeaderReservedBytes> Reserved{};
};

static_assert(sizeof(FMaterialCookedHeader) <= 128u,
	"FMaterialCookedHeader is a VALUE; its codec writes 64 bytes field by field regardless of padding");
static_assert(4u + 2u + 2u + 4u + 4u + 16u + 8u + 8u + KMaterialCookedHeaderReservedBytes
		== KMaterialCookedHeaderBytes,
	"the header's field widths must sum to EXACTLY 64 bytes: a payload offset computed from a different "
	"sum is how a reader and a writer start disagreeing about where the body begins");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The byte-level codec primitives (little-endian, no `memcpy struct`, no padding)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace MaterialCookedDetail
{

/// @brief One little-endian byte at `Offset` (0 outside the span -- the caller checks `bOk`).
[[nodiscard]] inline std::uint8_t ReadU8(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return (Offset < Bytes.size()) ? static_cast<std::uint8_t>(Bytes[Offset]) : 0u;
}

/// @brief One little-endian `uint16` at `Offset`.
[[nodiscard]] inline std::uint16_t ReadU16(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint16_t>(ReadU8(Bytes, Offset))
		| static_cast<std::uint16_t>(static_cast<std::uint16_t>(ReadU8(Bytes, Offset + 1u)) << 8u);
}

/// @brief One little-endian `uint32` at `Offset`.
[[nodiscard]] inline std::uint32_t ReadU32(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint32_t>(ReadU16(Bytes, Offset))
		| (static_cast<std::uint32_t>(ReadU16(Bytes, Offset + 2u)) << 16u);
}

/// @brief One little-endian `uint64` at `Offset`.
[[nodiscard]] inline std::uint64_t ReadU64(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint64_t>(ReadU32(Bytes, Offset))
		| (static_cast<std::uint64_t>(ReadU32(Bytes, Offset + 4u)) << 32u);
}

/// @brief Writes one byte at `Offset` (the span must already be large enough).
inline void WriteU8(std::span<std::byte> Bytes, std::size_t Offset, std::uint8_t Value) noexcept
{
	if (Offset < Bytes.size())
	{
		Bytes[Offset] = static_cast<std::byte>(Value);
	}
}

/// @brief Writes one little-endian `uint16` at `Offset`.
inline void WriteU16(std::span<std::byte> Bytes, std::size_t Offset, std::uint16_t Value) noexcept
{
	WriteU8(Bytes, Offset, static_cast<std::uint8_t>(Value & 0xFFu));
	WriteU8(Bytes, Offset + 1u, static_cast<std::uint8_t>((Value >> 8u) & 0xFFu));
}

/// @brief Writes one little-endian `uint32` at `Offset`.
inline void WriteU32(std::span<std::byte> Bytes, std::size_t Offset, std::uint32_t Value) noexcept
{
	WriteU16(Bytes, Offset, static_cast<std::uint16_t>(Value & 0xFFFFu));
	WriteU16(Bytes, Offset + 2u, static_cast<std::uint16_t>((Value >> 16u) & 0xFFFFu));
}

/// @brief Writes one little-endian `uint64` at `Offset`.
inline void WriteU64(std::span<std::byte> Bytes, std::size_t Offset, std::uint64_t Value) noexcept
{
	WriteU32(Bytes, Offset, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
	WriteU32(Bytes, Offset + 4u, static_cast<std::uint32_t>((Value >> 32u) & 0xFFFFFFFFull));
}

/// @brief Serializes `Header` into EXACTLY 64 bytes (`Bytes` must be at least that long).
inline void SerializeCookedHeader(const FMaterialCookedHeader& Header, std::span<std::byte> Bytes) noexcept
{
	WriteU32(Bytes, 0u, Header.Magic);
	WriteU16(Bytes, 4u, Header.Version);
	WriteU16(Bytes, 6u, Header.HeaderBytes);
	WriteU32(Bytes, 8u, Header.MaterialAbiVersion);
	WriteU32(Bytes, 12u, Header.PlatformCount);
	WriteU64(Bytes, 16u, Header.ContentHash.High);
	WriteU64(Bytes, 24u, Header.ContentHash.Low);
	WriteU64(Bytes, 32u, Header.PayloadBytes);
	WriteU64(Bytes, 40u, Header.PayloadHash64);
	for (std::size_t Index = 0; Index < Header.Reserved.size(); ++Index)
	{
		WriteU8(Bytes, 48u + Index, Header.Reserved[Index]);
	}
}

/// @brief Reads the 64 header bytes into `OutHeader` (NO validation -- `DeserializeMaterialCooked` vets).
inline void DeserializeCookedHeader(std::span<const std::byte> Bytes, FMaterialCookedHeader& OutHeader) noexcept
{
	OutHeader.Magic              = ReadU32(Bytes, 0u);
	OutHeader.Version            = ReadU16(Bytes, 4u);
	OutHeader.HeaderBytes        = ReadU16(Bytes, 6u);
	OutHeader.MaterialAbiVersion = ReadU32(Bytes, 8u);
	OutHeader.PlatformCount      = ReadU32(Bytes, 12u);
	OutHeader.ContentHash.High   = ReadU64(Bytes, 16u);
	OutHeader.ContentHash.Low    = ReadU64(Bytes, 24u);
	OutHeader.PayloadBytes       = ReadU64(Bytes, 32u);
	OutHeader.PayloadHash64      = ReadU64(Bytes, 40u);
	for (std::size_t Index = 0; Index < OutHeader.Reserved.size(); ++Index)
	{
		OutHeader.Reserved[Index] = ReadU8(Bytes, 48u + Index);
	}
}

/// @brief The append-only payload sink: every write is fixed width, so no padding can ever appear.
struct FPayloadWriter
{
	std::vector<std::byte>& Out;

	void U8(std::uint8_t Value)
	{
		Out.push_back(static_cast<std::byte>(Value));
	}

	void U32(std::uint32_t Value)
	{
		std::byte Bytes[4] = {};
		WriteU32(std::span<std::byte>(Bytes, 4u), 0u, Value);
		Out.insert(Out.end(), Bytes, Bytes + 4);
	}

	void U64(std::uint64_t Value)
	{
		std::byte Bytes[8] = {};
		WriteU64(std::span<std::byte>(Bytes, 8u), 0u, Value);
		Out.insert(Out.end(), Bytes, Bytes + 8);
	}

	/// @brief Writes a float BIT-EXACTLY, folding `-0.0f` onto `+0.0f` first.
	///
	/// The fold is what makes the encoding truly deterministic: `-0.0f` and `+0.0f` compare equal but are
	/// different bytes, so a value that traveled through a transform could otherwise produce a different
	/// file for the same material (and a different `PayloadHash64`).
	void F32(float Value)
	{
		const float Normalized = (Value == 0.0f) ? 0.0f : Value;
		U32(std::bit_cast<std::uint32_t>(Normalized));
	}

	void I32(std::int32_t Value)
	{
		U32(std::bit_cast<std::uint32_t>(Value));
	}

	void Bool(bool Value)
	{
		U8(Value ? 1u : 0u);
	}

	/// @brief Length-prefixed UTF-8 (`u32` byte count, then the bytes; no terminator).
	void Text(std::string_view Text)
	{
		U32(static_cast<std::uint32_t>(Text.size()));
		for (const char Character : Text)
		{
			Out.push_back(static_cast<std::byte>(static_cast<unsigned char>(Character)));
		}
	}

	void Key(const FProgramKey& Value)
	{
		U64(Value.High);
		U64(Value.Low);
	}
};

/// @brief The bounded payload reader: every read either succeeds or latches `bOk = false` FOREVER.
///
/// Once a read runs past the payload the reader stays failed, so a truncated body cannot be papered over
/// by a later field that happens to fall inside the buffer again.
struct FPayloadReader
{
	std::span<const std::byte> In;
	std::size_t Cursor = 0;
	bool        bOk    = true;

	[[nodiscard]] bool Remaining(std::size_t Count) noexcept
	{
		if (!bOk || Count > In.size() - ((Cursor < In.size()) ? Cursor : In.size()))
		{
			bOk = false;
			return false;
		}
		return true;
	}

	std::uint8_t U8()
	{
		if (!Remaining(1u))
		{
			return 0u;
		}
		return ReadU8(In, Cursor++);
	}

	std::uint32_t U32()
	{
		if (!Remaining(4u))
		{
			return 0u;
		}
		const std::uint32_t Value = ReadU32(In, Cursor);
		Cursor += 4u;
		return Value;
	}

	std::uint64_t U64()
	{
		if (!Remaining(8u))
		{
			return 0u;
		}
		const std::uint64_t Value = ReadU64(In, Cursor);
		Cursor += 8u;
		return Value;
	}

	float F32()
	{
		const std::uint32_t Bits = U32();
		float Value = std::bit_cast<float>(Bits);
		// `-0.0f` never reaches a reader: the writer folds it, and a payload that carries it is refused by
		// the `PayloadHash64` check only if it differs from what the writer produced -- so normalising here
		// keeps the in-memory record equal to the one that was written.
		if (Value == 0.0f)
		{
			Value = 0.0f;
		}
		return Value;
	}

	std::int32_t I32()
	{
		return std::bit_cast<std::int32_t>(U32());
	}

	bool Bool()
	{
		return U8() != 0u;
	}

	/// @brief Reads a length-prefixed string; a length above `KMaterialCookedMaxStringBytes` latches fail.
	std::string Text()
	{
		const std::uint32_t Length = U32();
		if (!bOk || Length > KMaterialCookedMaxStringBytes || !Remaining(Length))
		{
			bOk = false;
			return {};
		}
		std::string Result(Length, '\0');
		for (std::uint32_t Index = 0; Index < Length; ++Index)
		{
			Result[Index] = static_cast<char>(ReadU8(In, Cursor + Index));
		}
		Cursor += Length;
		return Result;
	}

	FProgramKey Key()
	{
		FProgramKey Value;
		Value.High = U64();
		Value.Low  = U64();
		return Value;
	}
};

/// @brief The pass ORDER the writer emits and the reader verifies: `(PassType, VertexFactoryType)`.
[[nodiscard]] constexpr bool CookedPassLess(const FMaterialCookedPassProgram& Lhs,
	const FMaterialCookedPassProgram& Rhs) noexcept
{
	if (Lhs.PassType != Rhs.PassType)
	{
		return static_cast<std::uint32_t>(Lhs.PassType) < static_cast<std::uint32_t>(Rhs.PassType);
	}
	return static_cast<std::uint32_t>(Lhs.VertexFactoryType)
		< static_cast<std::uint32_t>(Rhs.VertexFactoryType);
}

/// @brief The 13 analysis flags, packed into ONE `uint32` (bit assignments frozen).
enum class EMaterialAnalysisFlagType : std::uint32_t
{
	None                    = 0,
	UsesWPO                 = 1u << 0,
	UsesPixelDepthOffset    = 1u << 1,
	ReadsSceneColor         = 1u << 2,
	ReadsSceneDepth         = 1u << 3,
	UsesAnisotropy          = 1u << 4,
	UsesClearCoat           = 1u << 5,
	UsesFuzz                = 1u << 6,
	UsesRvtTerrainBlend     = 1u << 7,
	UsesCustomData          = 1u << 8,
	NeedsDerivatives        = 1u << 9,
	UsesVirtualTexture      = 1u << 10,
	IsMasked                = 1u << 11,
	WritesEveryPixel        = 1u << 12,
};

/// @brief Packs the analysis product's booleans into the one word the payload carries.
[[nodiscard]] inline std::uint32_t PackMaterialAnalysisFlags(
	const FMaterialStaticAnalysisResult& Analysis) noexcept
{
	std::uint32_t Bits = 0;
	const auto Set = [&Bits](EMaterialAnalysisFlagType Flag, bool bValue) noexcept
	{
		if (bValue)
		{
			Bits |= static_cast<std::uint32_t>(Flag);
		}
	};
	Set(EMaterialAnalysisFlagType::UsesWPO, Analysis.bUsesWPO);
	Set(EMaterialAnalysisFlagType::UsesPixelDepthOffset, Analysis.bUsesPixelDepthOffset);
	Set(EMaterialAnalysisFlagType::ReadsSceneColor, Analysis.bReadsSceneColor);
	Set(EMaterialAnalysisFlagType::ReadsSceneDepth, Analysis.bReadsSceneDepth);
	Set(EMaterialAnalysisFlagType::UsesAnisotropy, Analysis.bUsesAnisotropy);
	Set(EMaterialAnalysisFlagType::UsesClearCoat, Analysis.bUsesClearCoat);
	Set(EMaterialAnalysisFlagType::UsesFuzz, Analysis.bUsesFuzz);
	Set(EMaterialAnalysisFlagType::UsesRvtTerrainBlend, Analysis.bUsesRvtTerrainBlend);
	Set(EMaterialAnalysisFlagType::UsesCustomData, Analysis.bUsesCustomData);
	Set(EMaterialAnalysisFlagType::NeedsDerivatives, Analysis.bNeedsDerivatives);
	Set(EMaterialAnalysisFlagType::UsesVirtualTexture, Analysis.bUsesVirtualTexture);
	Set(EMaterialAnalysisFlagType::IsMasked, Analysis.bIsMasked);
	Set(EMaterialAnalysisFlagType::WritesEveryPixel, Analysis.bWritesEveryPixel);
	return Bits;
}

/// @brief Unpacks the one word back into the analysis product.
[[nodiscard]] inline FMaterialStaticAnalysisResult UnpackMaterialAnalysisFlags(
	std::uint32_t Bits) noexcept
{
	FMaterialStaticAnalysisResult Analysis;
	const auto Has = [Bits](EMaterialAnalysisFlagType Flag) noexcept
	{
		return (Bits & static_cast<std::uint32_t>(Flag)) != 0u;
	};
	Analysis.bUsesWPO              = Has(EMaterialAnalysisFlagType::UsesWPO);
	Analysis.bUsesPixelDepthOffset = Has(EMaterialAnalysisFlagType::UsesPixelDepthOffset);
	Analysis.bReadsSceneColor      = Has(EMaterialAnalysisFlagType::ReadsSceneColor);
	Analysis.bReadsSceneDepth      = Has(EMaterialAnalysisFlagType::ReadsSceneDepth);
	Analysis.bUsesAnisotropy       = Has(EMaterialAnalysisFlagType::UsesAnisotropy);
	Analysis.bUsesClearCoat        = Has(EMaterialAnalysisFlagType::UsesClearCoat);
	Analysis.bUsesFuzz             = Has(EMaterialAnalysisFlagType::UsesFuzz);
	Analysis.bUsesRvtTerrainBlend  = Has(EMaterialAnalysisFlagType::UsesRvtTerrainBlend);
	Analysis.bUsesCustomData       = Has(EMaterialAnalysisFlagType::UsesCustomData);
	Analysis.bNeedsDerivatives     = Has(EMaterialAnalysisFlagType::NeedsDerivatives);
	Analysis.bUsesVirtualTexture   = Has(EMaterialAnalysisFlagType::UsesVirtualTexture);
	Analysis.bIsMasked             = Has(EMaterialAnalysisFlagType::IsMasked);
	Analysis.bWritesEveryPixel     = Has(EMaterialAnalysisFlagType::WritesEveryPixel);
	return Analysis;
}

/// @brief The payload hash: SHA-256 truncated to 64 bits, over the payload bytes ONLY.
///
/// The engine's ONE SHA-256 (`Shader/ContentHash.h`), the same primitive the `MHSL` container's header and
/// section checks use -- so a `.mcmat` and a `ShaderLibrary.bin` are graded by the same function, and an
/// adversarial `.mcmat` (a machine-authored cook artefact) cannot be forged with a 32-bit FNV.
[[nodiscard]] inline std::uint64_t ComputeMaterialCookedPayloadHash64(
	std::span<const std::byte> Payload) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Payload.data(), Payload.size());
	return Hasher.Finalize64();
}

/// @brief Writes the WHOLE payload (every field of section 3) into `Out`.
///
/// @param bSortPlatforms The production writer passes `true` (the file is a deterministic function of the
///        record). The Sandbox passes `false` ONCE, to produce a deliberately out-of-order table and prove
///        the reader refuses it -- that is the only reason the flag is part of the signature.
[[nodiscard]] inline bool WriteMaterialCookedPayload(const FMaterialCooked& Cooked,
	std::vector<std::byte>& Out, bool bSortPlatforms, EMaterialCookedErrorType* OutError);

} // namespace MaterialCookedDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The payload body: one canonical writer, one canonical reader
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace MaterialCookedDetail
{

/// @brief Writes one parameter slot AND its authored default (one record, see the payload table).
inline void WriteParamRecord(FPayloadWriter& Writer, const FMaterialParamSlot& Slot,
	const FMaterialParamDefault& Default)
{
	Writer.Text(Slot.Name);
	Writer.U8(static_cast<std::uint8_t>(Slot.Type));
	Writer.U8(static_cast<std::uint8_t>(Slot.SpaceType));
	Writer.U32(Slot.Vec4Offset);
	Writer.U32(Slot.ComponentOffset);
	Writer.U32(Slot.TextureSlotIndex);
	Writer.U32(Slot.BoolBitIndex);
	Writer.F32(Default.DefaultFloat4.X);
	Writer.F32(Default.DefaultFloat4.Y);
	Writer.F32(Default.DefaultFloat4.Z);
	Writer.F32(Default.DefaultFloat4.W);
	Writer.I32(Default.DefaultInt);
	Writer.Bool(Default.DefaultBool);
}

/// @brief Writes the whole analysis product (the packed flag word + the two masks + the three counts).
inline void WriteAnalysis(FPayloadWriter& Writer, const FMaterialStaticAnalysisResult& Analysis)
{
	Writer.U32(PackMaterialAnalysisFlags(Analysis));
	Writer.U32(Analysis.UsedTexCoordMask);
	Writer.U32(Analysis.RequiredVertexAttrMask);
	Writer.U32(Analysis.ParamVec4Count);
	Writer.U32(Analysis.TextureParamCount);
	Writer.U32(Analysis.BoolParamCount);
}

/// @brief Writes one outline descriptor, field by field (no padding, no `memcpy`).
inline void WriteOutline(FPayloadWriter& Writer, const FMaterialOutlineDesc& Outline)
{
	Writer.Bool(Outline.bEnabled);
	Writer.F32(Outline.WidthMeters);
	Writer.F32(Outline.ColorLinear.X);
	Writer.F32(Outline.ColorLinear.Y);
	Writer.F32(Outline.ColorLinear.Z);
	Writer.F32(Outline.ColorLinear.W);
	Writer.F32(Outline.NearDistanceScale);
	Writer.F32(Outline.FarDistanceScale);
	Writer.F32(Outline.FarDistanceMeters);
	Writer.Bool(Outline.bUseSmoothedNormal);
	Writer.U32(Outline.ScreenOutlineMaskId);
}

/// @brief Writes one pass record.
inline void WritePass(FPayloadWriter& Writer, const FMaterialCookedPassProgram& Pass)
{
	Writer.U8(static_cast<std::uint8_t>(Pass.VertexFactoryType));
	Writer.U8(static_cast<std::uint8_t>(Pass.PassType));
	Writer.Bool(Pass.bBindless);
	Writer.Key(Pass.VertexKey);
	Writer.Key(Pass.FragmentKey);
	Writer.Key(Pass.ComputeKey);
	Writer.U32(Pass.UniformBindings);
	Writer.U32(Pass.SampledBindings);
	Writer.U32(Pass.StorageBindings);
}

inline bool WriteMaterialCookedPayload(const FMaterialCooked& Cooked, std::vector<std::byte>& Out,
	bool bSortPlatforms, EMaterialCookedErrorType* OutError)
{
	Out.clear();
	if (OutError != nullptr)
	{
		*OutError = EMaterialCookedErrorType::None;
	}
	if (Cooked.Name.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::EmptyName;
		}
		return false;
	}
	if (Cooked.Defaults.size() != Cooked.Layout.Slots.size())
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::LayoutMismatch;
		}
		return false;
	}
	if (Cooked.Platforms.empty() || Cooked.Platforms.size() > KMaterialCookedMaxPlatforms)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PlatformCountOutOfRange;
		}
		return false;
	}

	FPayloadWriter Writer{ Out };

	// ── Identity ─────────────────────────────────────────────────────────────────────────────
	Writer.Text(Cooked.Name);
	Writer.U64(Cooked.AssetGuid.High);
	Writer.U64(Cooked.AssetGuid.Low);

	// ── Pipeline state / classification ──────────────────────────────────────────────────────
	Writer.U8(static_cast<std::uint8_t>(Cooked.BlendMode));
	Writer.U8(static_cast<std::uint8_t>(Cooked.ShadingModel));
	Writer.U8(static_cast<std::uint8_t>(Cooked.Domain));
	Writer.Bool(Cooked.bTwoSided);
	Writer.Bool(Cooked.bCastShadow);
	Writer.Bool(Cooked.bReceiveShadow);
	Writer.U32(static_cast<std::uint32_t>(Cooked.UsageFlags));
	Writer.F32(Cooked.AlphaClipValue);
	WriteOutline(Writer, Cooked.Outline);

	// ── The analysis product ────────────────────────────────────────────────────────────────
	WriteAnalysis(Writer, Cooked.Analysis);

	// ── The frozen layout + defaults, one record per slot ───────────────────────────────────
	Writer.U64(Cooked.Layout.LayoutHash);
	Writer.U32(Cooked.Layout.ParamVec4Count);
	Writer.U32(Cooked.Layout.TextureParamCount);
	Writer.U32(Cooked.Layout.BoolParamCount);
	Writer.U32(static_cast<std::uint32_t>(Cooked.Layout.Slots.size()));
	for (std::size_t Index = 0; Index < Cooked.Layout.Slots.size(); ++Index)
	{
		WriteParamRecord(Writer, Cooked.Layout.Slots[Index], Cooked.Defaults[Index]);
	}

	// ── The platform table ──────────────────────────────────────────────────────────────────
	std::vector<FMaterialCookedPlatformEntry> Sorted;
	Sorted.reserve(Cooked.Platforms.size());
	for (const FMaterialCookedPlatformEntry& Entry : Cooked.Platforms)
	{
		Sorted.push_back(Entry);
	}
	if (bSortPlatforms)
	{
		std::sort(Sorted.begin(), Sorted.end(),
			[](const FMaterialCookedPlatformEntry& Lhs, const FMaterialCookedPlatformEntry& Rhs) noexcept
			{
				return static_cast<std::uint8_t>(Lhs.Platform) < static_cast<std::uint8_t>(Rhs.Platform);
			});
	}

	// The platform table must be one a READER accepts: ascending (sorting guarantees it) and without a
	// duplicate. A duplicate would make "the section for this device" ambiguous, and the reader refuses
	// such a file -- so the writer refuses it FIRST, with the same code, instead of emitting bytes it would
	// itself reject.
	for (std::size_t Index = 1; Index < Sorted.size(); ++Index)
	{
		if (Sorted[Index].Platform == Sorted[Index - 1u].Platform)
		{
			if (OutError != nullptr)
			{
				*OutError = EMaterialCookedErrorType::DuplicatePlatform;
			}
			return false;
		}
	}

	Writer.U32(static_cast<std::uint32_t>(Sorted.size()));
	for (FMaterialCookedPlatformEntry& Entry : Sorted)
	{
		if (Entry.Passes.size() > KMaterialCookedMaxPasses)
		{
			if (OutError != nullptr)
			{
				*OutError = EMaterialCookedErrorType::PassCountOutOfRange;
			}
			return false;
		}
		std::sort(Entry.Passes.begin(), Entry.Passes.end(), CookedPassLess);

		Writer.U8(static_cast<std::uint8_t>(Entry.Platform));
		Writer.U32(static_cast<std::uint32_t>(Entry.Passes.size()));
		for (std::size_t PassIndex = 0; PassIndex < Entry.Passes.size(); ++PassIndex)
		{
			const FMaterialCookedPassProgram& Pass = Entry.Passes[PassIndex];
			if (PassIndex > 0u && !CookedPassLess(Entry.Passes[PassIndex - 1u], Pass))
			{
				// Two passes with the same `(PassType, VertexFactoryType)` would make "the pass this draw
				// needs" ambiguous, and the READER refuses such a table -- so the writer refuses it FIRST,
				// with the same code, instead of emitting a file it would itself reject.
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::PassTableUnsorted;
				}
				return false;
			}
			if (!Pass.HasRequiredKeys())
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::PassMissingStages;
				}
				return false;
			}
			WritePass(Writer, Pass);
		}
	}
	return true;
}

/// @brief Reads one parameter record (the slot and its default, written as one).
inline void ReadParamRecord(FPayloadReader& Reader, FMaterialParamSlot& OutSlot,
	FMaterialParamDefault& OutDefault)
{
	OutSlot.Name            = Reader.Text();
	OutSlot.Type            = static_cast<EMaterialParamType>(Reader.U8());
	OutSlot.SpaceType       = static_cast<EMaterialParamSpaceType>(Reader.U8());
	OutSlot.Vec4Offset      = Reader.U32();
	OutSlot.ComponentOffset = Reader.U32();
	OutSlot.TextureSlotIndex = Reader.U32();
	OutSlot.BoolBitIndex    = Reader.U32();
	OutDefault.DefaultFloat4 = FVec4{ Reader.F32(), Reader.F32(), Reader.F32(), Reader.F32() };
	OutDefault.DefaultInt    = Reader.I32();
	OutDefault.DefaultBool   = Reader.Bool();
}

/// @brief Reads one pass record.
inline FMaterialCookedPassProgram ReadPass(FPayloadReader& Reader)
{
	FMaterialCookedPassProgram Pass;
	Pass.VertexFactoryType = static_cast<EVertexFactoryType>(Reader.U8());
	Pass.PassType          = static_cast<EMaterialPassType>(Reader.U8());
	Pass.bBindless         = Reader.Bool();
	Pass.VertexKey         = Reader.Key();
	Pass.FragmentKey       = Reader.Key();
	Pass.ComputeKey        = Reader.Key();
	Pass.UniformBindings   = Reader.U32();
	Pass.SampledBindings   = Reader.U32();
	Pass.StorageBindings   = Reader.U32();
	return Pass;
}

/// @brief Reads the whole payload into `OutCooked` (every structural rule of §1..§3 is enforced).
[[nodiscard]] inline bool ReadMaterialCookedPayload(std::span<const std::byte> Payload,
	FMaterialCooked& OutCooked, EMaterialCookedErrorType* OutError)
{
	OutCooked = FMaterialCooked{};
	if (OutError != nullptr)
	{
		*OutError = EMaterialCookedErrorType::None;
	}

	FPayloadReader Reader{ Payload, 0u, true };

	OutCooked.Name         = Reader.Text();
	OutCooked.AssetGuid.High = Reader.U64();
	OutCooked.AssetGuid.Low  = Reader.U64();

	OutCooked.BlendMode    = static_cast<EMaterialBlendModeType>(Reader.U8());
	OutCooked.ShadingModel = static_cast<EShadingModelType>(Reader.U8());
	OutCooked.Domain       = static_cast<EMaterialDomainType>(Reader.U8());
	OutCooked.bTwoSided      = Reader.Bool();
	OutCooked.bCastShadow    = Reader.Bool();
	OutCooked.bReceiveShadow = Reader.Bool();
	OutCooked.UsageFlags   = static_cast<EMaterialUsageFlags>(Reader.U32());
	OutCooked.AlphaClipValue = Reader.F32();

	OutCooked.Outline.bEnabled           = Reader.Bool();
	OutCooked.Outline.WidthMeters        = Reader.F32();
	OutCooked.Outline.ColorLinear        = FVec4{ Reader.F32(), Reader.F32(), Reader.F32(), Reader.F32() };
	OutCooked.Outline.NearDistanceScale  = Reader.F32();
	OutCooked.Outline.FarDistanceScale   = Reader.F32();
	OutCooked.Outline.FarDistanceMeters  = Reader.F32();
	OutCooked.Outline.bUseSmoothedNormal = Reader.Bool();
	OutCooked.Outline.ScreenOutlineMaskId = Reader.U32();

	const std::uint32_t AnalysisBits = Reader.U32();
	OutCooked.Analysis = UnpackMaterialAnalysisFlags(AnalysisBits);
	OutCooked.Analysis.UsedTexCoordMask       = Reader.U32();
	OutCooked.Analysis.RequiredVertexAttrMask = Reader.U32();
	OutCooked.Analysis.ParamVec4Count         = Reader.U32();
	OutCooked.Analysis.TextureParamCount      = Reader.U32();
	OutCooked.Analysis.BoolParamCount         = Reader.U32();

	OutCooked.Layout.LayoutHash        = Reader.U64();
	OutCooked.Layout.ParamVec4Count    = Reader.U32();
	OutCooked.Layout.TextureParamCount = Reader.U32();
	OutCooked.Layout.BoolParamCount    = Reader.U32();
	const std::uint32_t SlotCount      = Reader.U32();
	if (!Reader.bOk || SlotCount > KMaterialCookedMaxParams)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::TruncatedPayload;
		}
		return false;
	}
	OutCooked.Layout.Slots.resize(SlotCount);
	OutCooked.Defaults.resize(SlotCount);
	for (std::uint32_t Index = 0; Index < SlotCount; ++Index)
	{
		ReadParamRecord(Reader, OutCooked.Layout.Slots[Index], OutCooked.Defaults[Index]);
	}

	const std::uint32_t PlatformCount = Reader.U32();
	if (!Reader.bOk)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::TruncatedPayload;
		}
		return false;
	}
	if (PlatformCount == 0u || PlatformCount > KMaterialCookedMaxPlatforms)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PlatformCountOutOfRange;
		}
		return false;
	}

	OutCooked.Platforms.resize(PlatformCount);
	for (std::uint32_t PlatformIndex = 0; PlatformIndex < PlatformCount; ++PlatformIndex)
	{
		FMaterialCookedPlatformEntry& Entry = OutCooked.Platforms[PlatformIndex];
		const std::uint8_t PlatformValue = Reader.U8();
		if (!IsValidShaderPlatformType(PlatformValue))
		{
			if (OutError != nullptr)
			{
				*OutError = EMaterialCookedErrorType::BadEnumValue;
			}
			return false;
		}
		Entry.Platform = static_cast<EShaderPlatformType>(PlatformValue);

		const std::uint32_t PassCount = Reader.U32();
		if (!Reader.bOk)
		{
			if (OutError != nullptr)
			{
				*OutError = EMaterialCookedErrorType::TruncatedPayload;
			}
			return false;
		}
		if (PassCount == 0u || PassCount > KMaterialCookedMaxPasses)
		{
			if (OutError != nullptr)
			{
				*OutError = EMaterialCookedErrorType::PassCountOutOfRange;
			}
			return false;
		}
		Entry.Passes.resize(PassCount);
		for (std::uint32_t PassIndex = 0; PassIndex < PassCount; ++PassIndex)
		{
			Entry.Passes[PassIndex] = ReadPass(Reader);
			if (!Reader.bOk)
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::TruncatedPayload;
				}
				return false;
			}
		}
	}

	if (!Reader.bOk)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::TruncatedPayload;
		}
		return false;
	}
	if (Reader.Cursor != Payload.size())
	{
		// Trailing bytes mean the writer and the reader disagree about the record's shape.
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PayloadBytesMismatch;
		}
		return false;
	}

	// ── Semantic validation ─────────────────────────────────────────────────────────────────
	if (OutCooked.Name.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::EmptyName;
		}
		return false;
	}
	if (OutCooked.Defaults.size() != OutCooked.Layout.Slots.size())
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::LayoutMismatch;
		}
		return false;
	}
	if (static_cast<std::uint32_t>(OutCooked.BlendMode) > static_cast<std::uint32_t>(
			EMaterialBlendModeType::PremultipliedAlpha)
		|| static_cast<std::uint32_t>(OutCooked.ShadingModel)
			>= static_cast<std::uint32_t>(EShadingModelType::Count)
		|| static_cast<std::uint32_t>(OutCooked.Domain)
			> static_cast<std::uint32_t>(EMaterialDomainType::UserInterface))
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::BadEnumValue;
		}
		return false;
	}

	for (std::size_t PlatformIndex = 0; PlatformIndex < OutCooked.Platforms.size(); ++PlatformIndex)
	{
		const FMaterialCookedPlatformEntry& Entry = OutCooked.Platforms[PlatformIndex];
		if (PlatformIndex > 0u)
		{
			const EShaderPlatformType Previous = OutCooked.Platforms[PlatformIndex - 1u].Platform;
			if (Entry.Platform == Previous)
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::DuplicatePlatform;
				}
				return false;
			}
			if (static_cast<std::uint8_t>(Entry.Platform) < static_cast<std::uint8_t>(Previous))
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::PlatformTableUnsorted;
				}
				return false;
			}
		}
		for (std::size_t PassIndex = 0; PassIndex < Entry.Passes.size(); ++PassIndex)
		{
			const FMaterialCookedPassProgram& Pass = Entry.Passes[PassIndex];
			if (PassIndex > 0u && !CookedPassLess(Entry.Passes[PassIndex - 1u], Pass))
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::PassTableUnsorted;
				}
				return false;
			}
			if (static_cast<std::uint32_t>(Pass.VertexFactoryType)
					>= static_cast<std::uint32_t>(EVertexFactoryType::Count)
				|| static_cast<std::uint32_t>(Pass.PassType)
					>= static_cast<std::uint32_t>(EMaterialPassType::Count))
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::BadEnumValue;
				}
				return false;
			}
			if (!Pass.HasRequiredKeys())
			{
				if (OutError != nullptr)
				{
					*OutError = EMaterialCookedErrorType::PassMissingStages;
				}
				return false;
			}
		}
	}
	return true;
}

} // namespace MaterialCookedDetail

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The two entry points
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Serializes `Cooked` into a complete `.mcmat` image (header + payload).
///
/// The image is a pure function of the record: platforms and passes are sorted, floats are written
/// bit-exactly with `-0.0f` folded, and there is no timestamp, path or unordered-container iteration
/// anywhere -- so two cooks of one material produce byte-identical files (and an identical SHA-256).
/// @param OutError Optional: the precise reason a refusal happened.
[[nodiscard]] inline bool SerializeMaterialCooked(const FMaterialCooked& Cooked,
	std::vector<std::byte>& OutBytes, EMaterialCookedErrorType* OutError = nullptr)
{
	OutBytes.clear();
	if (OutError != nullptr)
	{
		*OutError = EMaterialCookedErrorType::None;
	}

	std::vector<std::byte> Payload;
	EMaterialCookedErrorType PayloadError = EMaterialCookedErrorType::None;
	if (!MaterialCookedDetail::WriteMaterialCookedPayload(Cooked, Payload, /*bSortPlatforms=*/true,
			&PayloadError))
	{
		if (OutError != nullptr)
		{
			*OutError = PayloadError;
		}
		return false;
	}

	FMaterialCookedHeader Header;
	Header.PlatformCount      = static_cast<std::uint32_t>(Cooked.Platforms.size());
	Header.ContentHash        = Cooked.ContentHash;
	Header.PayloadBytes       = static_cast<std::uint64_t>(Payload.size());
	Header.PayloadHash64      = MaterialCookedDetail::ComputeMaterialCookedPayloadHash64(Payload);

	OutBytes.assign(static_cast<std::size_t>(KMaterialCookedHeaderBytes) + Payload.size(), std::byte{ 0 });
	MaterialCookedDetail::SerializeCookedHeader(Header, std::span<std::byte>(OutBytes.data(),
		KMaterialCookedHeaderBytes));
	for (std::size_t Index = 0; Index < Payload.size(); ++Index)
	{
		OutBytes[KMaterialCookedHeaderBytes + Index] = Payload[Index];
	}
	return true;
}

/// @brief Parses and validates a complete `.mcmat` image into `OutCooked`.
///
/// Every rejection names its cause (see `EMaterialCookedErrorType`): a bad magic, an unknown version or
/// ABI, a truncated header or payload, a length that disagrees with the image size, a payload whose
/// SHA-256-64 does not match, an out-of-order or duplicated platform table, a pass that names no stage.
/// @param OutError Optional: the precise rejection reason (`None` on success).
[[nodiscard]] inline bool DeserializeMaterialCooked(std::span<const std::byte> Bytes,
	FMaterialCooked& OutCooked, EMaterialCookedErrorType* OutError = nullptr)
{
	OutCooked = FMaterialCooked{};
	if (OutError != nullptr)
	{
		*OutError = EMaterialCookedErrorType::None;
	}

	if (Bytes.empty())
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::EmptyImage;
		}
		return false;
	}
	if (Bytes.size() < KMaterialCookedHeaderBytes)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::TruncatedHeader;
		}
		return false;
	}

	FMaterialCookedHeader Header;
	MaterialCookedDetail::DeserializeCookedHeader(
		Bytes.first(KMaterialCookedHeaderBytes), Header);

	if (Header.Magic != KMaterialCookedMagic)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::BadMagic;
		}
		return false;
	}
	if (Header.Version != KMaterialCookedVersion)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::UnsupportedVersion;
		}
		return false;
	}
	if (Header.HeaderBytes != KMaterialCookedHeaderBytes)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::BadHeaderBytes;
		}
		return false;
	}
	if (Header.MaterialAbiVersion != KMaterialCookedAbiVersion)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::AbiMismatch;
		}
		return false;
	}
	if (Header.PlatformCount == 0u || Header.PlatformCount > KMaterialCookedMaxPlatforms)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PlatformCountOutOfRange;
		}
		return false;
	}
	if (Header.PayloadBytes != static_cast<std::uint64_t>(Bytes.size() - KMaterialCookedHeaderBytes))
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PayloadBytesMismatch;
		}
		return false;
	}

	const std::span<const std::byte> Payload = Bytes.subspan(KMaterialCookedHeaderBytes);
	if (MaterialCookedDetail::ComputeMaterialCookedPayloadHash64(Payload) != Header.PayloadHash64)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PayloadHashMismatch;
		}
		return false;
	}

	EMaterialCookedErrorType PayloadError = EMaterialCookedErrorType::None;
	if (!MaterialCookedDetail::ReadMaterialCookedPayload(Payload, OutCooked, &PayloadError))
	{
		if (OutError != nullptr)
		{
			*OutError = PayloadError;
		}
		return false;
	}
	if (static_cast<std::uint32_t>(OutCooked.Platforms.size()) != Header.PlatformCount)
	{
		if (OutError != nullptr)
		{
			*OutError = EMaterialCookedErrorType::PlatformCountOutOfRange;
		}
		return false;
	}

	OutCooked.ContentHash = Header.ContentHash;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The two adapters a Runtime needs (no compiler, no emitter, no GLSL)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Rebuilds the flattened parameter SCHEMA (with the authored defaults) of a cooked material.
///
/// `RegisterCookedMaterial` stores this in the record's `FMaterialAsset::Params` so the instance writer
/// seeds exactly the values the author set: the cooked layout's slot names ARE the flattened names
/// (a layer's parameters are already prefixed `"<Layer>.<Param>"` at cook time), so one lookup by name
/// resolves every default -- the same path a source-registered material takes.
[[nodiscard]] inline std::vector<FMaterialParamDesc> MakeMaterialParamDescsFromCooked(
	const FMaterialCooked& Cooked)
{
	std::vector<FMaterialParamDesc> Params;
	Params.reserve(Cooked.Layout.Slots.size());
	for (std::size_t Index = 0; Index < Cooked.Layout.Slots.size(); ++Index)
	{
		const FMaterialParamSlot& Slot = Cooked.Layout.Slots[Index];
		const FMaterialParamDefault& Default = Cooked.Defaults[Index];

		FMaterialParamDesc Param;
		Param.Name          = Slot.Name;
		Param.Type          = Slot.Type;
		Param.SpaceType     = Slot.SpaceType;
		Param.DefaultFloat4 = Default.DefaultFloat4;
		Param.DefaultInt    = Default.DefaultInt;
		Param.DefaultBool   = Default.DefaultBool;
		Param.bDeprecated   = false;
		Params.push_back(std::move(Param));
	}
	return Params;
}

/// @brief Rebuilds the `FMaterialAsset` a cooked record stands for (identity + classification + schema).
///
/// The three author CODE blocks are deliberately empty: they are compile inputs that a cooked record does
/// not carry, and anything that would re-emit them has to go through the source `.mmat` (i.e. through
/// `MaterialCompiler`), which a shipped process does not have.
[[nodiscard]] inline FMaterialAsset MakeMaterialAssetFromCooked(const FMaterialCooked& Cooked)
{
	FMaterialAsset Asset;
	Asset.Name           = Cooked.Name;
	Asset.Guid           = Cooked.AssetGuid;
	Asset.Version        = KMaterialAssetVersion;
	Asset.Domain         = Cooked.Domain;
	Asset.BlendMode      = Cooked.BlendMode;
	Asset.ShadingModel   = Cooked.ShadingModel;
	Asset.CullMode       = Cooked.bTwoSided ? 0u : 1u;
	Asset.bTwoSided      = Cooked.bTwoSided;
	Asset.bDepthTest     = true;
	Asset.bDepthWrite    = true;
	Asset.AlphaClipValue = Cooked.AlphaClipValue;
	Asset.bCastShadow    = Cooked.bCastShadow;
	Asset.bReceiveShadow = Cooked.bReceiveShadow;
	Asset.UsageFlags     = Cooked.UsageFlags;
	Asset.Outline        = Cooked.Outline;
	Asset.Params         = MakeMaterialParamDescsFromCooked(Cooked);
	return Asset;
}

} // namespace Maho