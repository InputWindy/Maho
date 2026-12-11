/// @file
/// @brief ACCEPTANCE SUITE for Task W2C.3 -- the persistent `VkPipelineCache`, the dedicated
///        async-compute queue and the native BC1 / BC5 / BC7 block-compressed formats (audit item M89).
///
/// Contract of this header (identical to every Wave-1/2 suite in this directory, i.e. the reason it is
/// INCLUDED and not compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunWave2CRhiUpgradeTests()` once, near the end of `main()`.
///   2. The CPU blocks are pure header-only assertions: they run with NO plugin, NO device and NO
///      window, because the appended ABI and the BCn block arithmetic are exactly that.
///   3. The GPU block installs the real `.dll`s (`Platform`, `RHI`, `Render`, plus their dependency
///      chain), creates a REAL headless Vulkan device, acquires its GLSL through
///      `IShaderProgramLibrary` and then exercises the three new capabilities end to end. Nothing is
///      stubbed and nothing is linked: every plugin is resolved anonymously through `Maho::GetService<T>()`.
///   4. No `#pragma warning` and no helper that swallows a failure.
///
/// What is graded (each numbered block below):
///   A. the appended ABI: the four new `ERHIFormat` enumerators keep every pre-existing value, the
///      frozen Set 0 24-slot layout (Uniform 0..3 / Sampled 4..11 / SSBO 12..19 / StorageImage 20..23)
///      is unchanged, the 32-byte pipeline-cache container header has its documented offsets, the
///      container CRC-32 matches the IEEE 802.3 check value, and `FRHICapabilities` /
///      `FRHIPipelineCacheStats` gained their new fields WITH safe defaults;
///   B. the BCn addressing contract as an independent CPU reference: `ceil(W/4) * ceil(H/4) * blockBytes`
///      for BC1 (8 B) / BC5 (16 B) / BC7 (16 B), i.e. 9,248 B for a 136x136 BC1 and 18,496 B for a
///      136x136 BC5 -- the numbers the backend must accept EXACTLY and reject one byte short of;
///   C. the REAL device:
///        C1  a compute PSO is created THROUGH the device-owned cache, `SavePipelineCacheBytes` exports a
///            non-empty container whose header/CRC validate, `LoadPipelineCacheBytes` accepts it, and a
///            re-creation of the identical PSO is served from it (`CacheHitCount` advances);
///        C2  seven kinds of CORRUPT / FOREIGN container are each REJECTED without poisoning the live
///            cache (a good container still loads afterwards);
///        C3  one REAL compute dispatch is submitted on the async queue, its epoch completes, and the
///            SSBO it wrote matches the analytic expectation -- plus a frame command list is refused;
///        C4  BC1 / BC1_SRGB / BC5 / BC7 textures at 128x128 AND 136x136 are created and uploaded with
///            exactly the block-rounded byte count, one byte short is REJECTED, and a 136x136 BC1 and a
///            128x128 BC5 are SAMPLED IN A COMPUTE DISPATCH and compared against the CPU decode of the
///            very blocks that were uploaded (a wrong row stride cannot pass that);
///        C5  0 Vulkan Validation Error AND 0 Warning across the whole device lifetime.
#pragma once

#include <Core/MahoCore.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
// M1: the anonymous shader-program library -- `AcquireGlslStage` is the only shader-compilation surface a
// Runtime consumer names. It reads the platform off the device this suite creates, so the two W2C.3 kernels
// are acquired exactly the way a shipped pass acquires its programs. Header-only reach (`Render.Interfaces`
// re-exports `ShaderProgram.Interfaces`): `ShaderProgram.dll` is installed anonymously, never linked.
#include <Shader/IShaderProgramLibrary.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

// ── The generated GPU parameter blocks of the two W2C.3 kernels ────────────────────────────────────
//
// `Private/Shaders/Blocks/Sandbox{Data,Result,Params}.block` are the single source of the three
// parameter blocks those two `.glsl` files used to spell by hand; `maho_generate_ubo_layout(TARGET
// MahoSandbox ...)` generates their headers, and `Shaders/ShaderBlocks.h` owns those headers, the
// `//@MAHO_UBO_BLOCK@` splice and the per-kernel splice lists.
//
// INCLUDED HERE, AT GLOBAL SCOPE, and not next to the two `Shaders/KW2C*.glsl.h` includes further
// down: those sit inside `namespace MahoSandboxWave2C`, and a `namespace Maho::SandboxDetail { ... }`
// opened there would declare `MahoSandboxWave2C::Maho`, which then SHADOWS the engine's `::Maho`
// inside this header -- every later `Maho::IRHI` would stop resolving. A generated block header does
// not tolerate being nested in a sample namespace; this include must stay outside it.
#include "Shaders/ShaderBlocks.h"

namespace MahoSandboxWave2C
{

// ════════════════════════════════════════════════════════════════════════════════════════════════
// Shared constants / tiny helpers
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The ring size the GPU half initializes the device with (two slots, two recording workers).
inline constexpr std::size_t KW2CFramesInFlight = 2;

/// @brief One 4x4 BCn block edge in TEXELS (the addressing unit of every block-compressed format).
inline constexpr std::uint32_t KW2CBlockEdge = 4;

/// @brief Bytes of one BC1 block.
/// @note 外部格式/external byte format: a block-compressed TEXTURE-format constant, not a struct layout.
inline constexpr std::uint32_t KW2CBc1BlockBytes = 8;

/// @brief Bytes of one BC5 / BC7 block.
/// @note 外部格式/external byte format: a block-compressed TEXTURE-format constant.
inline constexpr std::uint32_t KW2CBcNBlockBytes = 16;

/// @brief `true` when `Value` is within `Tolerance` of `Expected` (NaN is never close).
[[nodiscard]] inline bool W2C3Near(float Value, float Expected, float Tolerance) noexcept
{
	return std::isfinite(Value) && std::isfinite(Expected) && std::fabs(Value - Expected) <= Tolerance;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// A. The appended cross-DLL ABI (no device, no plugin)
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The frozen enumerator values PLUS the four appended one, nothing else.
inline void TestW2C3FormatAppend()
{
	using Maho::ERHIFormat;

	// The 14 pre-existing values are frozen: every serialized blob / pipeline-cache key / shader
	// permutation that carries one must keep its meaning, so this is the primary ABI assertion of the
	// whole task.
	Expect(static_cast<std::uint8_t>(ERHIFormat::Unknown) == 0u,
		"W2C.3: ERHIFormat::Unknown is still 0");
	Expect(static_cast<std::uint8_t>(ERHIFormat::R8G8B8A8_UNorm) == 1u
			&& static_cast<std::uint8_t>(ERHIFormat::B8G8R8A8_SRGB) == 4u
			&& static_cast<std::uint8_t>(ERHIFormat::D24_UNorm_S8_UInt) == 7u
			&& static_cast<std::uint8_t>(ERHIFormat::R8_UNorm) == 8u
			&& static_cast<std::uint8_t>(ERHIFormat::R16G16_SFloat) == 11u
			&& static_cast<std::uint8_t>(ERHIFormat::R32_UInt) == 12u
			&& static_cast<std::uint8_t>(ERHIFormat::R32G32_UInt) == 13u,
		"W2C.3: every pre-existing ERHIFormat enumerator keeps the value it always had");

	// The four new ones are APPENDED after `R32G32_UInt == 13`.
	Expect(static_cast<std::uint8_t>(ERHIFormat::BC1_UNorm) == 14u,
		"W2C.3: BC1_UNorm was APPENDED at 14 (no pre-existing enumerator moved)");
	Expect(static_cast<std::uint8_t>(ERHIFormat::BC1_SRGB) == 15u,
		"W2C.3: BC1_SRGB was APPENDED at 15");
	Expect(static_cast<std::uint8_t>(ERHIFormat::BC5_UNorm) == 16u,
		"W2C.3: BC5_UNorm was APPENDED at 16");
	Expect(static_cast<std::uint8_t>(ERHIFormat::BC7_UNorm) == 17u,
		"W2C.3: BC7_UNorm was APPENDED at 17 (the last enumerator)");
}

/// @brief The frozen Set 0 24-slot binding table -- the ABI the whole engine's shaders are written to.
inline void TestW2C3Set0Layout()
{
	Expect(Maho::KMaxUniformBindings == 4u,
		"W2C.3: Set 0 uniform slots 0..3 are unchanged");
	Expect(Maho::KMaxSampledTextureBindings == 8u,
		"W2C.3: Set 0 sampled-texture slots 4..11 are unchanged");
	Expect(Maho::KMaxStorageBufferBindings == 8u && Maho::KStorageBufferBindingBase == 12u,
		"W2C.3: Set 0 storage-buffer slots 12..19 are unchanged");
	Expect(Maho::KMaxStorageImageBindings == 4u && Maho::KStorageImageBindingBase == 20u,
		"W2C.3: Set 0 storage-image slots 20..23 are unchanged");
	Expect(Maho::KSet0BindingCount == 24u,
		"W2C.3: HARD: the Set 0 layout is still exactly 24 bindings (0..23)");
	Expect(Maho::KStorageBufferExtensionBindingBase == 16u,
		"W2C.3: the SSBO extension half still starts at 16");
}

/// @brief The pipeline-cache CONTAINER format: layout, magic and the CRC implementation.
inline void TestW2C3CacheContainer()
{
	Expect(Maho::KPipelineCacheMagic0 == 0x4D41484Fu && Maho::KPipelineCacheMagic1 == 0x43414348u,
		"W2C.3: the container magic spells 'MAHOCACH'");
	// The version is a single source of truth: asserting a literal here means every format addition breaks
	// this test instead of the test asserting that the WRITTEN header agrees with the constant (below).
	Expect(Maho::KPipelineCacheVersion >= 1u,
		"W2C.3: the container version is a positive number");
	Expect(Maho::KPipelineCacheHeaderBytes == 32u && sizeof(Maho::FRHIPipelineCacheHeader) == 32u,
		"W2C.3: the container header is exactly 32 bytes");

	// C++ guarantees the offsets of a standard-layout struct only in declaration order, so the file
	// format is asserted explicitly rather than assumed: a future field inserted out of order would
	// silently break every cache file written by an older build.
	Expect(offsetof(Maho::FRHIPipelineCacheHeader, Magic0) == 0u
			&& offsetof(Maho::FRHIPipelineCacheHeader, Magic1) == 4u
			&& offsetof(Maho::FRHIPipelineCacheHeader, Version) == 8u
			&& offsetof(Maho::FRHIPipelineCacheHeader, HeaderBytes) == 10u
			&& offsetof(Maho::FRHIPipelineCacheHeader, VendorId) == 12u
			&& offsetof(Maho::FRHIPipelineCacheHeader, DeviceId) == 16u
			&& offsetof(Maho::FRHIPipelineCacheHeader, ApiVersion) == 20u
			&& offsetof(Maho::FRHIPipelineCacheHeader, PayloadBytes) == 24u
			&& offsetof(Maho::FRHIPipelineCacheHeader, PayloadCrc32) == 28u,
		"W2C.3: every container-header field is at its documented byte offset");

	const Maho::FRHIPipelineCacheHeader DefaultHeader{};
	Expect(DefaultHeader.Magic0 == Maho::KPipelineCacheMagic0
			&& DefaultHeader.Magic1 == Maho::KPipelineCacheMagic1
			&& DefaultHeader.Version == Maho::KPipelineCacheVersion
			&& DefaultHeader.HeaderBytes == 32u,
		"W2C.3: a value-initialized header already carries the magic / version / size");

	// The published CRC is a FILE FORMAT, so its implementation must be the standard one -- verified
	// against the canonical CRC-32/ISO-HDLC check value of the ASCII string "123456789".
	{
		const std::string_view Check = "123456789";
		const std::span<const std::byte> Bytes = std::as_bytes(std::span<const char>(
			Check.data(), Check.size()));
		Expect(Maho::ComputePipelineCacheCrc32(Bytes) == 0xCBF43926u,
			"W2C.3: ComputePipelineCacheCrc32 is the standard CRC-32 (\"123456789\" -> 0xCBF43926)");
		Expect(Maho::ComputePipelineCacheCrc32(std::span<const std::byte>()) == 0u,
			"W2C.3: the CRC of an empty payload is 0 (a header-only container is valid)");
	}
}

/// @brief The two appended capability fields and the appended stats struct, with SAFE defaults.
inline void TestW2C3AppendedCapabilities()
{
	const Maho::FRHICapabilities Caps{};
	Expect(!Caps.bTextureCompressionBC,
		"W2C.3: bTextureCompressionBC defaults to false (an unresolved device never claims the feature)");
	Expect(!Caps.bHasDedicatedAsyncComputeQueue,
		"W2C.3: bHasDedicatedAsyncComputeQueue defaults to false");
	Expect(Caps.bDynamicRendering == false && Caps.bSynchronization2 == false,
		"W2C.3: the pre-existing capability fields keep their defaults (nothing was reordered)");

	const Maho::FRHIPipelineCacheStats Stats{};
	Expect(Stats.CacheBytes == 0u && Stats.FileBytes == 0u && Stats.CachedPipelineCount == 0u
			&& Stats.CacheHitCount == 0u,
		"W2C.3: FRHIPipelineCacheStats starts at zero on every counter");
	Expect(!Stats.bCacheValid && !Stats.bLoadedFromBytes,
		"W2C.3: a fresh stats snapshot reports no cache and no loaded container");

	// The value-semantic GPU handles must stay 8-byte PODs (no cross-DLL owning pointer was introduced).
	Expect(sizeof(Maho::FRHICommandListHandle) == 8u
			&& sizeof(Maho::FRHITextureHandle) == 8u
			&& sizeof(Maho::FRHIBufferHandle) == 8u
			&& sizeof(Maho::FRHIComputePipelineHandle) == 8u,
		"W2C.3: every GPU handle is still an 8-byte {Index, Generation} value");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B. The BCn block arithmetic as an independent CPU reference
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `true` when `Color565` decodes to an OPAQUE BC1 4-colour block (the mode the fixture uses).
[[nodiscard]] inline bool W2CIsBc1FourColorMode(std::uint16_t Color0, std::uint16_t Color1) noexcept
{
	return Color0 > Color1;
}

/// @brief Blocks along one axis: `ceil(Texels / 4)` -- the only rounding a BCn row ever does.
[[nodiscard]] inline std::uint64_t W2CBlockCount(std::uint32_t Texels) noexcept
{
	return (static_cast<std::uint64_t>(Texels) + KW2CBlockEdge - 1u) / KW2CBlockEdge;
}

/// @brief Bytes a tightly packed `Width x Height` BCn upload needs (an independent re-derivation).
[[nodiscard]] inline std::uint64_t W2CBlockUploadBytes(std::uint32_t Width, std::uint32_t Height,
	std::uint32_t BytesPerBlock) noexcept
{
	return W2CBlockCount(Width) * W2CBlockCount(Height)
		* static_cast<std::uint64_t>(BytesPerBlock);
}

/// @brief The four numbers the backend must accept exactly, plus the "one byte short" rejection sizes.
inline void TestW2C3BlockArithmetic()
{
	// BC1 = 8 bytes per 4x4 block; BC5 / BC7 = 16.
	Expect(W2CBlockUploadBytes(128u, 128u, KW2CBc1BlockBytes) == 8192u,
		"W2C.3: a 128x128 BC1 upload is 32*32*8 = 8,192 bytes (NOT 128*128*8 = 131,072)");
	Expect(W2CBlockUploadBytes(136u, 136u, KW2CBc1BlockBytes) == 9248u,
		"W2C.3: a 136x136 BC1 upload is 34*34*8 = 9,248 bytes (the ceil-to-block row stride)");
	Expect(W2CBlockUploadBytes(128u, 128u, KW2CBcNBlockBytes) == 16384u,
		"W2C.3: a 128x128 BC5 / BC7 upload is 32*32*16 = 16,384 bytes");
	Expect(W2CBlockUploadBytes(136u, 136u, KW2CBcNBlockBytes) == 18496u,
		"W2C.3: a 136x136 BC5 / BC7 upload is 34*34*16 = 18,496 bytes");

	// 136 is 4 * 34, so both axes are already block-aligned -- the interesting property is that a
	// texel-per-row product is wrong by a factor of 4 on BOTH axes, which is what the two numbers below
	// pin down: the RGBA8 footprint of the same texture is 8x the BC1 one.
	Expect(static_cast<std::uint64_t>(136u) * 136u * 4u == 73984u,
		"W2C.3: the uncompressed RGBA8 footprint of the same texture (136*136*4) is 73,984 bytes");
	Expect(W2CBlockUploadBytes(136u, 136u, KW2CBc1BlockBytes) * 8u == 73984u,
		"W2C.3: BC1 is exactly 8x smaller than RGBA8 for that texture (9,248 * 8 == 73,984)");
	Expect(static_cast<std::uint64_t>(136u) * 136u * KW2CBc1BlockBytes
			!= W2CBlockUploadBytes(136u, 136u, KW2CBc1BlockBytes),
		"W2C.3: HARD: `W * H * blockBytes` is NOT the BC1 size -- the block rounding is mandatory");

	// The BC1 fixture below relies on the 4-colour decode mode, so the predicate that decides it is
	// asserted here rather than trusted.
	Expect(W2CIsBc1FourColorMode(0xFFFFu, 0x0000u)
			&& !W2CIsBc1FourColorMode(0x0000u, 0xFFFFu),
		"W2C.3: `color0 > color1` selects the opaque BC1 4-colour mode the fixture encodes");

	// A non-multiple-of-4 extent rounds UP on both axes (there is no such thing as half a block).
	Expect(W2CBlockCount(1u) == 1u && W2CBlockCount(4u) == 1u && W2CBlockCount(5u) == 2u
			&& W2CBlockCount(137u) == 35u,
		"W2C.3: block counts round up (1 -> 1, 4 -> 1, 5 -> 2, 137 -> 35)");
	Expect(W2CBlockUploadBytes(5u, 5u, KW2CBc1BlockBytes) == 32u,
		"W2C.3: a 5x5 BC1 texture still needs 2*2*8 = 32 bytes");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// B2. Deterministic BCn block ENCODERS / CPU decoders for the GPU verification fixture
// ════════════════════════════════════════════════════════════════════════════════════════════════
//
// The fixture builds blocks whose 16 texels are ONE colour, so the hardware's decode is fully
// determined by the two endpoint words and a CPU reference can predict it exactly:
//   - BC1 4-colour mode: color0 > color1, all 16 index entries == 0 -> every texel == color0;
//   - BC5 (two BC4 halves): value0 > value1, all 16 3-bit entries == 0 -> every texel == value0.

inline void W2CPushU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	Out.push_back(static_cast<std::byte>(Value & 0xFFu));
	Out.push_back(static_cast<std::byte>((Value >> 8u) & 0xFFu));
}

/// @brief The RGB565 word of block `(Bx, By)` in the 136x136 BC1 fixture (never `0`, so `color0 > 0`).
[[nodiscard]] inline std::uint16_t W2CFixtureBc1Color(std::uint32_t Bx, std::uint32_t By) noexcept
{
	const std::uint32_t R5 = ((Bx * 5u) + 1u) & 0x1Fu;
	const std::uint32_t G6 = ((By * 7u) + 3u) & 0x3Fu;
	const std::uint32_t B5 = ((Bx + By) + 2u) & 0x1Fu;
	return static_cast<std::uint16_t>((R5 << 11u) | (G6 << 5u) | B5);
}

/// @brief The red / green channel pair of block `(Bx, By)` in the 128x128 BC5 fixture.
[[nodiscard]] inline std::uint8_t W2CFixtureBc5Red(std::uint32_t Bx, std::uint32_t By) noexcept
{
	return static_cast<std::uint8_t>(((Bx * 8u) + (By * 3u) + 1u) & 0xFFu);
}

[[nodiscard]] inline std::uint8_t W2CFixtureBc5Green(std::uint32_t Bx, std::uint32_t By) noexcept
{
	return static_cast<std::uint8_t>(255u - (((Bx * 11u) + (By * 5u) + 7u) & 0xFFu));
}

/// @brief Appends ONE solid-colour BC1 block (8 bytes) whose 16 texels all equal `Color0`.
/// @note The caller guarantees `Color0 > 0`, i.e. the opaque 4-colour mode (asserted once, in
///       `TestW2C3BlockArithmetic`, instead of 34*34 times per fixture).
inline void W2CAppendBc1SolidBlock(std::vector<std::byte>& Out, std::uint16_t Color0)
{
	W2CPushU16(Out, Color0);
	W2CPushU16(Out, 0u);
	// 16 x 2-bit indices, all 0 -> every texel is color0.
	for (std::uint32_t Byte = 0; Byte < 4u; ++Byte)
	{
		Out.push_back(static_cast<std::byte>(0u));
	}
}

/// @brief Appends ONE solid-value BC4 block (8 bytes) whose 16 texels all equal `Value`.
inline void W2CAppendBc4SolidBlock(std::vector<std::byte>& Out, std::uint8_t Value)
{
	Out.push_back(static_cast<std::byte>(Value));
	Out.push_back(static_cast<std::byte>(0u));
	// 16 x 3-bit indices, all 0 -> every texel is value0.
	for (std::uint32_t Byte = 0; Byte < 6u; ++Byte)
	{
		Out.push_back(static_cast<std::byte>(0u));
	}
}

/// @brief The CPU decode of a solid BC1 block: the exact float a `texture()` must return.
inline void W2CDecodeBc1Solid(std::uint16_t Color0, float& OutR, float& OutG, float& OutB) noexcept
{
	OutR = static_cast<float>((Color0 >> 11u) & 0x1Fu) / 31.0f;
	OutG = static_cast<float>((Color0 >> 5u) & 0x3Fu) / 63.0f;
	OutB = static_cast<float>(Color0 & 0x1Fu) / 31.0f;
}

/// @brief The CPU decode of a solid BC4 half: `value0 / 255` normalized.
[[nodiscard]] inline float W2CDecodeBc4Solid(std::uint8_t Value) noexcept
{
	return static_cast<float>(Value) / 255.0f;
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// C. The real headless Vulkan device
// ════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The GLSL of the BCn verification dispatch: four `texture()` taps into one SSBO.
///
/// It is deliberately the SIMPLEST shader that can prove the upload landed correctly: if the backend
/// had used a texel-per-row stride instead of a block-per-row one, `texture()` at a texel centre would
/// read a completely different block and every comparison below would fail.
#include "Shaders/KW2CBcSampleShaderGlsl.glsl.h"

/// @brief The GLSL of the async-compute dispatch: an analytic pattern no other pass can produce.
#include "Shaders/KW2CAsyncComputeShaderGlsl.glsl.h"

// ── The generated parameter blocks of the two kernels above ─────────────────────────────────────────
//
// The three declarations those `.glsl` files used to spell by hand are `.block`-sourced now
// (`Private/Shaders/Blocks/Sandbox{Data,Result,Params}.block`). `Shaders/ShaderBlocks.h` -- included at
// GLOBAL scope at the top of this file (see the note there) -- owns the generated texts and the
// `//@MAHO_UBO_BLOCK@` splice; the assertions below pin the marker counts and the three sizes the
// W2C.3 dispatch was built against (0 / 64 / 32).

/// The marker counts are a COMPILE-TIME property of the two kernels: a `.glsl` whose declaration was
/// deleted without leaving its marker (or whose marker was duplicated) fails THIS build, not the first
/// `W2C.3` frame that needs the shader.
static_assert(Maho::SandboxDetail::CountBlockMarkers(KW2CAsyncComputeShaderGlsl)
		== Maho::SandboxDetail::KAsyncComputeSplice.size(),
	"`KW2CAsyncComputeShaderGlsl` keeps exactly one '//@MAHO_UBO_BLOCK@' marker, where its "
	"`layout(set = 0, binding = 12) buffer Data { uint Values[]; } Out;` declaration used to sit");
static_assert(Maho::SandboxDetail::CountBlockMarkers(KW2CBcSampleShaderGlsl)
		== Maho::SandboxDetail::KBcSampleSplice.size(),
	"`KW2CBcSampleShaderGlsl` keeps exactly two '//@MAHO_UBO_BLOCK@' markers: the `Result` storage "
	"buffer and the `Params` push constant, in that file order");

// ── The two kernels as `FShaderProgramDesc`s (F2) ──────────────────────────────────────────────────
//
// The SAME construction the production entry point runs at RUN time (`SandboxDetail::SpliceBlocks` ->
// `SandboxDetail::BuildSplicedProgramParts` -> `AssembleShaderProgram`), executed at COMPILE time here: the
// part table becomes a build-time fact, `CheckShaderProgramDesc` proves it legal in every build of this
// executable, and `B8_SampleAssemblyTests.h` asserts the two paths agree BYTE FOR BYTE -- so the generic
// entry point and these two pins cannot drift into two opinions about the same kernel.
//
// `#version` IS NOT AT BYTE 0 of either `.glsl` (read, not assumed): both files open with an EMPTY first
// line and put the directive on line 2. `SandboxDetail::SplitProgramPreamble` lifts that line out as the
// `Preamble` part, because the contract requires the `Preamble`'s FIRST line to be the directive
// (`PreambleVersionNotFirstLine`); the whitespace in front of it is not program text and is dropped there.
// `bFirstSliceIsPreamble` is therefore NOT used for these two kernels -- the first slice of each literal is
// a line feed, not the directive, and pinning that mistake here is what makes the shape reviewable.

/// @brief The `Data` storage declaration of the async-compute kernel, as ONE `BlockDeclaration` part.
inline constexpr auto KAsyncComputeBlockParts =
	Maho::SandboxDetail::MakeSpliceBlockParts(Maho::SandboxDetail::KAsyncComputeSplice);

/// @brief The async-compute kernel's FIVE parts: `[Preamble][slice][DATA BLOCK][LF][tail]`.
inline constexpr auto KAsyncComputeProgramParts = Maho::SandboxDetail::MakeSplicedProgramParts(
	KW2CAsyncComputeShaderGlsl, KAsyncComputeBlockParts);

/// @brief THE description of the async-compute kernel (`SpliceBlocks` assembles exactly these bytes).
inline constexpr Maho::FShaderProgramDesc KAsyncComputeProgramDesc = {
	"MahoSandbox.W2C3.AsyncCompute",
	Maho::EShaderStageType::Compute,
	KAsyncComputeProgramParts,
};

/// @brief The `Result` + `Params` declarations of the BCn sampling kernel, in marker order.
inline constexpr auto KBcSampleBlockParts =
	Maho::SandboxDetail::MakeSpliceBlockParts(Maho::SandboxDetail::KBcSampleSplice);

/// @brief The BCn sampling kernel's EIGHT parts:
///        `[Preamble][slice][RESULT BLOCK][LF][slice][PARAMS BLOCK][LF][tail]`.
inline constexpr auto KBcSampleProgramParts = Maho::SandboxDetail::MakeSplicedProgramParts(
	KW2CBcSampleShaderGlsl, KBcSampleBlockParts);

/// @brief THE description of the BCn sampling kernel (`SpliceBlocks` assembles exactly these bytes).
inline constexpr Maho::FShaderProgramDesc KBcSampleProgramDesc = {
	"MahoSandbox.W2C3.BcSample",
	Maho::EShaderStageType::Compute,
	KBcSampleProgramParts,
};

// The part counts are ARITHMETIC (`3 * blocks + 2`: one `Preamble`, one slice and one line feed per
// declaration, one tail), so a dropped or duplicated slice fails THIS build instead of shifting a
// declaration one position.
static_assert(KAsyncComputeProgramParts.size()
		== 3u * Maho::SandboxDetail::KAsyncComputeSplice.size() + 2u,
	"the async-compute kernel must be [Preamble][slice][BLOCK][line feed][tail]");
static_assert(KBcSampleProgramParts.size() == 3u * Maho::SandboxDetail::KBcSampleSplice.size() + 2u,
	"the BCn sampling kernel must be [Preamble][slice][BLOCK][line feed][slice][BLOCK][line feed][tail]");

// The shape of each table, index by index: the directive owns part 0, every declaration carries the
// generated text of its `.block` with an EMPTY `Binding` (the generated text names its own slot), and the
// line feed the pre-F2 splice pushed is its OWN one-byte part from a distinct offset of the bank.
static_assert(KAsyncComputeProgramParts[0u].Type == Maho::EShaderProgramPartType::Preamble
		&& KAsyncComputeProgramParts[0u].Text.starts_with("#version 450"),
	"part 0 of the async-compute kernel IS the `Preamble`, and it starts with '#version 450'");
static_assert(KAsyncComputeProgramParts[2u].Type == Maho::EShaderProgramPartType::BlockDeclaration
		&& KAsyncComputeProgramParts[2u].Text == Maho::SandboxDetail::KW2CDataBlockGlsl
		&& KAsyncComputeProgramParts[2u].Binding.empty()
		&& KAsyncComputeProgramParts[2u].BindingMacro.empty(),
	"part 2 is the generated `Data` declaration, spliced at its marker's position, with no binding token");
static_assert(KAsyncComputeProgramParts[3u].Type == Maho::EShaderProgramPartType::SourceText
		&& KAsyncComputeProgramParts[3u].Text.size() == 1u,
	"part 3 is the ONE line feed the pre-F2 splice pushed after the declaration");
static_assert(KBcSampleProgramParts[0u].Type == Maho::EShaderProgramPartType::Preamble
		&& KBcSampleProgramParts[0u].Text.starts_with("#version 450"),
	"part 0 of the BCn sampling kernel IS the `Preamble`, and it starts with '#version 450'");
static_assert(KBcSampleProgramParts[2u].Type == Maho::EShaderProgramPartType::BlockDeclaration
		&& KBcSampleProgramParts[2u].Text == Maho::SandboxDetail::KW2CResultBlockGlsl
		&& KBcSampleProgramParts[5u].Type == Maho::EShaderProgramPartType::BlockDeclaration
		&& KBcSampleProgramParts[5u].Text == Maho::SandboxDetail::KW2CParamsBlockGlsl
		&& KBcSampleProgramParts[2u].Binding.empty() && KBcSampleProgramParts[5u].Binding.empty(),
	"parts 2 and 5 are the generated `Result` and `Params` declarations, in that file order, with no "
	"binding token (the `.block` files spell their slot themselves)");
static_assert(KBcSampleProgramParts[3u].Text.data() != KBcSampleProgramParts[6u].Text.data(),
	"the two pushed line feeds are DIFFERENT one-byte views of `SandboxDetail::KNewlineBank`: one shared "
	"`\"\\n\"` constant would be refused as `DuplicatedPart`");

static_assert(Maho::CheckShaderProgramDesc(KAsyncComputeProgramDesc).IsLegal(),
	"`KAsyncComputeProgramDesc` must satisfy the F2 assembly contract (Render/ShaderProgramDesc.h): exactly "
	"one `Preamble` carrying the ONE `#version` line, first, no duplicated part, no binding on a non-block");
static_assert(Maho::CheckShaderProgramDesc(KBcSampleProgramDesc).IsLegal(),
	"`KBcSampleProgramDesc` must satisfy the same contract; in particular its two `\\n` parts must not be "
	"the same view, or the identity rule would report the second declaration's line feed");

/// The harness pushes ONE flat `std::array<float, 8>` whose first four words are the generated `UvA`
/// row and last four are `UvB`. Pinning the array's size against the block's byte count is what makes
/// "eight floats" and "two `vec4` rows" the SAME range instead of a convention -- and the number the
/// push below passes is read from the block, never written out.
static_assert(sizeof(std::array<float, 8>) == Maho::SandboxDetail::KW2CParamsBlockBytes,
	"the W2C.3 uv payload is exactly the `Params` push range (32 B)");
static_assert(Maho::SandboxDetail::KW2CParamsOffset_UvB
		== 4u * sizeof(float),
	"`UvB` is the second row: it starts 16 B into the pushed flat array");
static_assert(Maho::SandboxDetail::KW2CResultBlockBytes == 4u * 4u * sizeof(float),
	"the `Result` storage block is four vec4 rows, i.e. the 64 B the result buffer allocates");
static_assert(Maho::SandboxDetail::KW2CDataBlockBytes == 0u,
	"the async-compute output is one runtime-sized array: the buffer `SizeBytes` IS the array");

/// @brief The analytic value the async dispatch must have written at `Index`.
[[nodiscard]] inline std::uint32_t W2CAsyncExpected(std::uint32_t Index) noexcept
{
	return (Index * 3u) + 7u;
}

/// @brief Acquires one GLSL stage through `IShaderProgramLibrary` (returns the diagnostics).
///
/// `AcquireGlslStage` is the ONE Runtime entry point that still accepts GLSL TEXT: it derives the platform
/// from the installed device and routes through the content key + memory LRU + `/Saved/ShaderDDC` path, so
/// the kernel graded here is the kernel the ShaderDDC holds. A missing service is reported in `OutError`
/// rather than crashing, exactly like a compile error.
[[nodiscard]] inline bool W2CAcquireGlslStage(const char* Source, Maho::EShaderStageType Stage,
	const char* DebugName, std::vector<std::uint32_t>& OutSpirv, std::string& OutError)
{
	OutSpirv.clear();
	OutError.clear();
	Maho::IShaderProgramLibrary* ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		OutError = "ShaderProgram service is not installed";
		return false;
	}
	return ShaderLib->AcquireGlslStage(Source, Stage, DebugName, OutSpirv, &OutError);
}

// ── C1 / C2: the persistent pipeline cache ───────────────────────────────────────────────────

/// @brief Creates one compute pipeline with a FIXED description (so two calls are the same PSO key).
[[nodiscard]] inline Maho::FRHIComputePipelineHandle W2CCreateCacheProbePipeline(Maho::IRHI& RHI,
	const std::vector<std::uint32_t>& Spirv)
{
	Maho::FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = std::span<const std::uint32_t>(Spirv.data(), Spirv.size());
	Desc.PushConstantBytes         = 0;
	Desc.UniformBindingCount       = 0;
	Desc.SampledTextureBindingCount = 0;
	Desc.StorageBufferBindingCount  = 1; // the shader declares `binding = 12`
	Desc.StorageImageBindingCount   = 0;
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = "W2C3.PipelineCacheProbe";
	return RHI.CreateComputePipeline(Desc);
}

/// @brief C1 + C2: export / reload / hit / reject, all against the REAL device cache.
inline void TestW2C3PipelineCache(Maho::IRHI& RHI, const std::vector<std::uint32_t>& CacheProbeSpirv)
{
	Maho::FRHIPipelineCacheStats Baseline;
	RHI.GetPipelineCacheStats(Baseline);
	Expect(Baseline.bCacheValid,
		"W2C.3: the device owns a REAL VkPipelineCache (bCacheValid) before any PSO is created");
	Expect(Baseline.VendorId != 0u || Baseline.DeviceId != 0u,
		"W2C.3: the cache reports the physical device identity it guards its container with");

	const std::uint32_t CacheBytesBefore = Baseline.CacheBytes;
	const std::uint32_t PipelinesBefore  = Baseline.CachedPipelineCount;

	// ── C1.1: a PSO created THROUGH the cache makes the payload grow ──────────────────────────
	const Maho::FRHIComputePipelineHandle ProbeA = W2CCreateCacheProbePipeline(RHI, CacheProbeSpirv);
	Expect(ProbeA.IsValid(), "W2C.3: the probe compute pipeline was created through the cache");
	if (!ProbeA.IsValid())
	{
		return;
	}

	Maho::FRHIPipelineCacheStats AfterA;
	RHI.GetPipelineCacheStats(AfterA);
	Expect(AfterA.CachedPipelineCount == PipelinesBefore + 1u,
		"W2C.3: CachedPipelineCount advanced by exactly one for one PSO");
	Expect(AfterA.CacheBytes > CacheBytesBefore,
		"W2C.3: HARD: creating a PSO GROWS the serialized VkPipelineCache payload (the cache is really wired "
		"into vkCreateComputePipelines, not passed VK_NULL_HANDLE)");

	// ── C1.2: export -> non-empty, validated container ───────────────────────────────────────
	std::vector<std::byte> Container;
	Expect(RHI.SavePipelineCacheBytes(Container),
		"W2C.3: SavePipelineCacheBytes produced a container");
	Expect(Container.size() > Maho::KPipelineCacheHeaderBytes,
		"W2C.3: HARD: the exported container carries a NON-EMPTY driver payload (header + payload)");
	Expect(Container.size() >= Maho::KPipelineCacheHeaderBytes + AfterA.CacheBytes,
		"W2C.3: the container is at least the header plus the reported payload size");

	if (Container.size() >= Maho::KPipelineCacheHeaderBytes)
	{
		Maho::FRHIPipelineCacheHeader Header{};
		std::memcpy(&Header, Container.data(), sizeof(Header));
		Expect(Header.Magic0 == Maho::KPipelineCacheMagic0 && Header.Magic1 == Maho::KPipelineCacheMagic1,
			"W2C.3: the exported container starts with the 'MAHOCACH' magic");
		Expect(Header.Version == Maho::KPipelineCacheVersion && Header.HeaderBytes == 32u,
			"W2C.3: the exported container declares version 1 / a 32-byte header");
		Expect(Header.VendorId == AfterA.VendorId && Header.DeviceId == AfterA.DeviceId,
			"W2C.3: the container records THIS device's vendor / device id");
		Expect(Header.PayloadBytes == AfterA.CacheBytes,
			"W2C.3: the payload length field matches the reported payload size");

		// The CRC covers EXACTLY the payload the header reports: a trailing section (the recorded PSO key
		// set) follows it, so spanning to the end of the container would fold unrelated bytes into the CRC.
		const std::span<const std::byte> Payload = std::span<const std::byte>(Container)
			.subspan(Maho::KPipelineCacheHeaderBytes, Header.PayloadBytes);
		Expect(Maho::ComputePipelineCacheCrc32(Payload) == Header.PayloadCrc32,
			"W2C.3: the exported container's CRC-32 validates against its own payload");
	}

	// ── C1.3: reload it, then re-create the identical PSO -> served from the persisted bytes ─
	Expect(RHI.LoadPipelineCacheBytes(std::span<const std::byte>(Container)),
		"W2C.3: LoadPipelineCacheBytes accepted the container this device just wrote");
	{
		Maho::FRHIPipelineCacheStats Loaded;
		RHI.GetPipelineCacheStats(Loaded);
		Expect(Loaded.bLoadedFromBytes,
			"W2C.3: the stats report that a persisted container was accepted");
		Expect(Loaded.LoadedPayloadBytes == AfterA.CacheBytes,
			"W2C.3: the accepted payload size is reported back");
	}

	const Maho::FRHIComputePipelineHandle ProbeB = W2CCreateCacheProbePipeline(RHI, CacheProbeSpirv);
	Expect(ProbeB.IsValid(),
		"W2C.3: the identical compute pipeline was created again after the reload");
	{
		Maho::FRHIPipelineCacheStats AfterReload;
		RHI.GetPipelineCacheStats(AfterReload);
		Expect(AfterReload.CachedPipelineCount == PipelinesBefore + 2u,
			"W2C.3: two PSOs have now been created through the cache");
		Expect(AfterReload.CacheHitCount >= 1u,
			"W2C.3: HARD: the reloaded cache SERVED a PSO (CacheHitCount advanced, i.e. an identical "
			"pipeline did not need a compilation)");
	}

	// A second export must contain at least everything the first one did: the persisted bytes are not
	// thrown away by the reload.
	std::vector<std::byte> Container2;
	Expect(RHI.SavePipelineCacheBytes(Container2) && Container2.size() >= Container.size(),
		"W2C.3: a re-export after the reload is non-empty and no smaller (the payload was merged, not "
		"replaced)");

	// ── C2: eight corrupt / foreign containers are REJECTED, and the cache survives each ──────
	{
		Maho::FRHIPipelineCacheStats BeforeRejects;
		RHI.GetPipelineCacheStats(BeforeRejects);

		Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>()),
			"W2C.3: an EMPTY span is rejected (no partial merge is attempted)");
		Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(Container.data(), 16u)),
			"W2C.3: a span shorter than the 32-byte header is rejected");

		{
			std::vector<std::byte> BadMagic = Container;
			BadMagic[0] = static_cast<std::byte>(0x00u);
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(BadMagic)),
				"W2C.3: a container with a broken MAGIC is rejected");
		}
		{
			std::vector<std::byte> BadVersion = Container;
			const std::uint16_t    WrongVersion = static_cast<std::uint16_t>(
				Maho::KPipelineCacheVersion + 1u);
			std::memcpy(&BadVersion[offsetof(Maho::FRHIPipelineCacheHeader, Version)], &WrongVersion,
				sizeof(WrongVersion));
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(BadVersion)),
				"W2C.3: a container from an incompatible CONTAINER VERSION is rejected");
		}
		{
			// The cross-driver guard: the payload of another GPU must never reach the driver.
			std::vector<std::byte> ForeignGpu = Container;
			const std::uint32_t    ForeignVendor = BeforeRejects.VendorId ^ 0x0000ABCDu;
			std::memcpy(&ForeignGpu[offsetof(Maho::FRHIPipelineCacheHeader, VendorId)],
				&ForeignVendor, sizeof(ForeignVendor));
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(ForeignGpu)),
				"W2C.3: HARD: a container recorded on a DIFFERENT GPU (VendorId) is rejected");
		}
		{
			std::vector<std::byte> ForeignDevice = Container;
			const std::uint32_t    ForeignId     = BeforeRejects.DeviceId ^ 0x0000BEEFu;
			std::memcpy(&ForeignDevice[offsetof(Maho::FRHIPipelineCacheHeader, DeviceId)],
				&ForeignId, sizeof(ForeignId));
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(ForeignDevice)),
				"W2C.3: a container recorded on a different DEVICE ID is rejected");
		}
		{
			std::vector<std::byte> Torn = Container;
			Torn.pop_back(); // a process killed mid-write: the length field no longer agrees
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(Torn)),
				"W2C.3: a TORN container (payload one byte short) is rejected");
		}
		{
			std::vector<std::byte> Corrupt = Container;
			Corrupt.back() = static_cast<std::byte>(
				static_cast<std::uint8_t>(Corrupt.back()) ^ 0xFFu);
			Expect(!RHI.LoadPipelineCacheBytes(std::span<const std::byte>(Corrupt)),
				"W2C.3: a CRC-32 mismatching (corrupted payload) container is rejected");
		}

		Maho::FRHIPipelineCacheStats AfterRejects;
		RHI.GetPipelineCacheStats(AfterRejects);
		Expect(AfterRejects.RejectedLoadCount == BeforeRejects.RejectedLoadCount + 8u,
			"W2C.3: HARD: exactly the eight corrupt / foreign containers were refused "
			"(RejectedLoadCount), so none of them was silently merged");
		Expect(AfterRejects.bLoadedFromBytes,
			"W2C.3: the rejected loads did not clear the previously accepted state");

		// A rejection must not poison the cache: the good container still loads and a PSO still works.
		Expect(RHI.LoadPipelineCacheBytes(std::span<const std::byte>(Container)),
			"W2C.3: the SAME cache is still usable after eight rejections (no partial merge happened)");
	}

	RHI.DestroyComputePipeline(ProbeB);
	RHI.DestroyComputePipeline(ProbeA);
}

// ── C3: the async-compute queue ─────────────────────────────────────────────────────────────

/// @brief C3: one REAL dispatch on the async queue, its epoch waited, and its output verified.
inline void TestW2C3AsyncCompute(Maho::IRHI& RHI, const std::vector<std::uint32_t>& AsyncSpirv)
{
	const Maho::FRHICapabilities& Caps = RHI.GetCapabilities();
	std::printf("[W2C.3] async compute: dedicated compute queue = %s\n",
		Caps.bHasDedicatedAsyncComputeQueue ? "YES" : "no (main-family fallback)");
	std::fflush(stdout);

	// A `GpuToCpu` (host-visible) SSBO: the dispatch writes it, the host reads it back after the epoch
	// completes -- no staging transfer, so the assertion is about the DISPATCH, not about a copy.
	constexpr std::uint32_t KValueCount = 64u;
	Maho::FRHIBufferDesc    OutputDesc{};
	OutputDesc.SizeBytes = static_cast<std::uint64_t>(KValueCount) * sizeof(std::uint32_t);
	OutputDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	OutputDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	OutputDesc.DebugName = "W2C3.AsyncComputeOutput";
	const Maho::FRHIBufferHandle Output = RHI.CreateBuffer(OutputDesc);
	Expect(Output.IsValid(), "W2C.3: the async-compute output SSBO was created");
	if (!Output.IsValid())
	{
		return;
	}

	std::vector<std::uint32_t> Zeroed(KValueCount, 0u);
	Expect(RHI.UploadBuffer(Output,
			   std::as_bytes(std::span<const std::uint32_t>(Zeroed.data(), Zeroed.size()))),
		"W2C.3: the SSBO was zero-filled before the dispatch (a stale pattern could fake a pass)");

	Maho::FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = std::span<const std::uint32_t>(AsyncSpirv.data(),
		AsyncSpirv.size());
	Desc.PushConstantBytes          = 0;
	Desc.UniformBindingCount        = 0;
	Desc.SampledTextureBindingCount = 0;
	Desc.StorageBufferBindingCount  = 1;
	Desc.StorageImageBindingCount   = 0;
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = "W2C3.AsyncCompute";
	const Maho::FRHIComputePipelineHandle Pipeline = RHI.CreateComputePipeline(Desc);
	Expect(Pipeline.IsValid(), "W2C.3: the async compute pipeline was created");
	if (!Pipeline.IsValid())
	{
		RHI.DestroyBuffer(Output);
		return;
	}

	// ── C3.1: the async command list comes from the DEDICATED pool (a frame list is refused) ──
	{
		// `BeginFrameSlot` is what makes slot 0's command-list generation valid, so the handle below is a
		// genuinely RESOLVABLE frame handle -- otherwise the refusal would only prove "stale handle".
		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* FrameList = RHI.AcquireCommandList(0, 0);
		Expect(FrameList != nullptr, "W2C.3: a normal frame command list was acquired");
		if (FrameList != nullptr)
		{
			FrameList->Begin();
			FrameList->BindComputePipeline(Pipeline);
			FrameList->BindStorageBuffer(0, Output);
			FrameList->Dispatch(1u, 1u, 1u);
			FrameList->End();
			std::uint64_t RefusedEpoch = 0u;
			Expect(!RHI.SubmitAsyncCompute(FrameList->GetHandle(), RefusedEpoch),
				"W2C.3: HARD: a FRAME command list is REFUSED by SubmitAsyncCompute (its pool belongs to the "
				"graphics family) instead of producing a cross-family validation error");
			Expect(RefusedEpoch == 0u,
				"W2C.3: a refused submission publishes epoch 0 (never a number that could be polled)");
		}
	}

	Maho::IRHICommandList* AsyncList = RHI.AcquireAsyncComputeCommandList(0);
	Expect(AsyncList != nullptr,
		"W2C.3: AcquireAsyncComputeCommandList handed out a list from the async (compute-family) pool");
	if (AsyncList == nullptr)
	{
		RHI.DestroyComputePipeline(Pipeline);
		RHI.DestroyBuffer(Output);
		return;
	}

	AsyncList->Begin();
	AsyncList->BindComputePipeline(Pipeline);
	AsyncList->BindStorageBuffer(0, Output);
	AsyncList->Dispatch(1u, 1u, 1u); // 1 workgroup of 64 threads == KValueCount
	AsyncList->End();

	std::uint64_t AsyncEpoch = 0u;
	Expect(RHI.SubmitAsyncCompute(AsyncList->GetHandle(), AsyncEpoch),
		"W2C.3: HARD: the real compute dispatch was SUBMITTED on the async queue");
	Expect(AsyncEpoch >= 1u,
		"W2C.3: the async submission owns a monotonic epoch >= 1");
	Expect(!RHI.IsAsyncComputeComplete(AsyncEpoch + 1000u),
		"W2C.3: an epoch that was never submitted is reported NOT complete (no false positive)");
	Expect(RHI.IsAsyncComputeComplete(0u),
		"W2C.3: epoch 0 is trivially complete (\"nothing was submitted\")");

	bool bCompleted = false;
	for (std::uint32_t Poll = 0; Poll < 4000u && !bCompleted; ++Poll)
	{
		bCompleted = RHI.IsAsyncComputeComplete(AsyncEpoch);
		if (!bCompleted)
		{
			std::this_thread::sleep_for(std::chrono::microseconds(250));
		}
	}
	Expect(bCompleted, "W2C.3: HARD: the async epoch completed (its fence was signalled and observed)");

	std::vector<std::uint32_t> Values(KValueCount, 0u);
	Expect(RHI.ReadbackBuffer(Output,
			   std::as_writable_bytes(std::span<std::uint32_t>(Values.data(), Values.size()))),
		"W2C.3: the async dispatch's output SSBO came back to the CPU");

	bool bPatternOk = bCompleted;
	for (std::uint32_t Index = 0; Index < KValueCount; ++Index)
	{
		if (Values[Index] != W2CAsyncExpected(Index))
		{
			bPatternOk = false;
			std::printf("[W2C.3] async mismatch at index %u: got %u, expected %u\n", Index,
				Values[Index], W2CAsyncExpected(Index));
			std::fflush(stdout);
			break;
		}
	}
	Expect(bPatternOk,
		"W2C.3: HARD: every one of the 64 values is `index * 3 + 7` -- the dispatch really RAN on the async "
		"queue, and its result is readable after the epoch completed");

	// ── C3.2: the pool is recyclable once idle (a second round must work) ────────────────────
	{
		Maho::IRHICommandList* Second = RHI.AcquireAsyncComputeCommandList(0);
		Expect(Second != nullptr,
			"W2C.3: the async pool is handed out again after the first epoch completed (recycled, not "
			"destroyed)");
		if (Second != nullptr)
		{
			std::vector<std::uint32_t> ZeroedAgain(KValueCount, 0u);
			Expect(RHI.UploadBuffer(Output,
					   std::as_bytes(std::span<const std::uint32_t>(ZeroedAgain.data(),
						   ZeroedAgain.size()))),
				"W2C.3: the SSBO was cleared again for the second async round");

			Second->Begin();
			Second->BindComputePipeline(Pipeline);
			Second->BindStorageBuffer(0, Output);
			Second->Dispatch(1u, 1u, 1u);
			Second->End();

			std::uint64_t SecondEpoch = 0u;
			Expect(RHI.SubmitAsyncCompute(Second->GetHandle(), SecondEpoch)
					&& SecondEpoch > AsyncEpoch,
				"W2C.3: the second async submission owns a HIGHER epoch than the first");
			RHI.WaitIdle();
			Expect(RHI.IsAsyncComputeComplete(SecondEpoch),
				"W2C.3: WaitIdle publishes every async epoch as complete");
		}
	}

	RHI.DestroyComputePipeline(Pipeline);
	RHI.DestroyBuffer(Output);
}

// ── C4: the native BCn formats ─────────────────────────────────────────────────────────────

/// @brief Creates one BCn texture with the sampling usage the verification dispatch needs.
[[nodiscard]] inline Maho::FRHITextureHandle W2CCreateBcTexture(Maho::IRHI& RHI,
	Maho::ERHIFormat Format, std::uint32_t Width, std::uint32_t Height, const char* DebugName)
{
	Maho::FRHITextureDesc Desc{};
	Desc.Width      = Width;
	Desc.Height     = Height;
	Desc.MipLevels  = 1;
	Desc.Format     = Format;
	Desc.Usage      = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
	Desc.DebugName  = DebugName;
	Desc.Dimension  = Maho::ERHITextureDimension::Texture2D;
	return RHI.CreateTexture(Desc);
}

/// @brief Builds the 136x136 BC1 fixture (34 x 34 solid-colour 4x4 blocks).
[[nodiscard]] inline std::vector<std::byte> W2CBuildBc1Fixture(std::uint32_t Width,
	std::uint32_t Height)
{
	const std::uint32_t BlocksX = static_cast<std::uint32_t>(W2CBlockCount(Width));
	const std::uint32_t BlocksY = static_cast<std::uint32_t>(W2CBlockCount(Height));
	std::vector<std::byte> Bytes;
	Bytes.reserve(static_cast<std::size_t>(
		W2CBlockUploadBytes(Width, Height, KW2CBc1BlockBytes)));
	for (std::uint32_t By = 0; By < BlocksY; ++By)
	{
		for (std::uint32_t Bx = 0; Bx < BlocksX; ++Bx)
		{
			W2CAppendBc1SolidBlock(Bytes, W2CFixtureBc1Color(Bx, By));
		}
	}
	return Bytes;
}

/// @brief Builds the 128x128 BC5 fixture (two BC4 halves per block, 32 x 32 blocks).
[[nodiscard]] inline std::vector<std::byte> W2CBuildBc5Fixture(std::uint32_t Width,
	std::uint32_t Height)
{
	const std::uint32_t BlocksX = static_cast<std::uint32_t>(W2CBlockCount(Width));
	const std::uint32_t BlocksY = static_cast<std::uint32_t>(W2CBlockCount(Height));
	std::vector<std::byte> Bytes;
	Bytes.reserve(static_cast<std::size_t>(
		W2CBlockUploadBytes(Width, Height, KW2CBcNBlockBytes)));
	for (std::uint32_t By = 0; By < BlocksY; ++By)
	{
		for (std::uint32_t Bx = 0; Bx < BlocksX; ++Bx)
		{
			W2CAppendBc4SolidBlock(Bytes, W2CFixtureBc5Red(Bx, By));
			W2CAppendBc4SolidBlock(Bytes, W2CFixtureBc5Green(Bx, By));
		}
	}
	return Bytes;
}

/// @brief C4.1: create + upload BC1 / BC1_SRGB / BC5 / BC7 at 128x128 and 136x136.
inline void TestW2C3BcUploads(Maho::IRHI& RHI)
{
	const struct FW2CFormatProbe
	{
		Maho::ERHIFormat Format;
		std::uint32_t    BytesPerBlock;
		const char*      Name;
	} Formats[4] = {
		{ Maho::ERHIFormat::BC1_UNorm, KW2CBc1BlockBytes, "BC1_UNorm" },
		{ Maho::ERHIFormat::BC1_SRGB, KW2CBc1BlockBytes, "BC1_SRGB" },
		{ Maho::ERHIFormat::BC5_UNorm, KW2CBcNBlockBytes, "BC5_UNorm" },
		{ Maho::ERHIFormat::BC7_UNorm, KW2CBcNBlockBytes, "BC7_UNorm" },
	};
	const std::uint32_t Extents[2] = { 128u, 136u };

	for (const auto& Entry : Formats)
	{
		for (const std::uint32_t Extent : Extents)
		{
			const std::uint64_t Needed = W2CBlockUploadBytes(Extent, Extent, Entry.BytesPerBlock);
			const Maho::FRHITextureHandle Texture = W2CCreateBcTexture(RHI, Entry.Format, Extent,
				Extent, "W2C3.BcUpload");
			if (!Texture.IsValid())
			{
				std::printf("[W2C.3] SKIP: %s %ux%u could not be created on this device\n", Entry.Name,
					Extent, Extent);
				std::fflush(stdout);
				Expect(false, "W2C.3: a BCn texture the capability bit promised could NOT be created");
				continue;
			}

			// The payload is all-zero blocks: validity of the ENCODING is not what this block grades (the
			// sampled fixture below is), only that the backend accepts exactly the block-rounded size.
			std::vector<std::byte> Payload(static_cast<std::size_t>(Needed),
				static_cast<std::byte>(0u));

			// One byte SHORT must be rejected: that is the observable that proves the block arithmetic runs
			// rather than `W * H * blockBytes` (which would need 8x / 4x more bytes and accept this).
			const bool bShortAccepted = RHI.UploadTexture(Texture,
				std::span<const std::byte>(Payload.data(), Payload.size() - 1u));
			Expect(!bShortAccepted,
				"W2C.3: an upload ONE BYTE SHORT of the block-rounded size is rejected");

			Expect(RHI.UploadTexture(Texture, std::span<const std::byte>(Payload)),
				"W2C.3: the exact block-rounded byte count is accepted");
			RHI.DestroyTexture(Texture);
		}
	}

	// ── the alignment / stride contract, on the recordable (non-blocking) upload path too ──
	{
		const Maho::FRHITextureHandle Texture = W2CCreateBcTexture(RHI, Maho::ERHIFormat::BC1_UNorm,
			136u, 136u, "W2C3.BcCopyPath");
		Expect(Texture.IsValid(), "W2C.3: the 136x136 BC1 texture for the copy path was created");
		if (Texture.IsValid())
		{
			Maho::FRHIBufferDesc BufferDesc{};
			BufferDesc.SizeBytes = 9248u; // 34 * 34 * 8
			BufferDesc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
			BufferDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			BufferDesc.DebugName = "W2C3.BcCopySource";
			const Maho::FRHIBufferHandle Source = RHI.CreateBuffer(BufferDesc);
			Expect(Source.IsValid(), "W2C.3: the BC1 copy-path source buffer was created");
			if (Source.IsValid())
			{
				std::vector<std::byte> Payload(9248u, static_cast<std::byte>(0u));
				Expect(RHI.UploadBuffer(Source, std::span<const std::byte>(Payload)),
					"W2C.3: the BC1 block payload was uploaded into the source buffer");

				RHI.BeginFrameSlot(0);
				Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
				Expect(List != nullptr, "W2C.3: a frame command list was acquired for the copy path");
				if (List != nullptr)
				{
					List->Begin();
					List->TransitionTexture(Texture, Maho::ERHITextureState::Undefined,
						Maho::ERHITextureState::TransferDst);
					Maho::FRHITextureCopyRegion Region{};
					// A source offset that is NOT a multiple of the 8-byte BC1 block must be refused before
					// anything is recorded (a `% bytesPerPixel` check would divide by zero here). The API is
					// `void`, so the refusal is observable as "no validation error + the legal copy below
					// still works", not as a return value.
					List->CopyBufferToTexture(Source, Texture, Region, 4u);
					List->CopyBufferToTexture(Source, Texture, Region, 8u);
					List->TransitionTexture(Texture, Maho::ERHITextureState::TransferDst,
						Maho::ERHITextureState::ShaderRead);
					List->End();

					const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
					Expect(RHI.SubmitFrameAndPresent(0,
							   std::span<const Maho::FRHICommandListHandle>(Handles, 1),
							   Maho::FRHITextureHandle{}),
						"W2C.3: the BC1 copy path frame was submitted");
					RHI.WaitIdle();
				}
				RHI.DestroyBuffer(Source);
			}
			RHI.DestroyTexture(Texture);
		}
	}
}

/// @brief C4.2: samples the uploaded blocks in a compute dispatch and compares with the CPU decode.
inline void TestW2C3BcSampling(Maho::IRHI& RHI, const std::vector<std::uint32_t>& SampleSpirv)
{
	// ── the BC1 fixture: 136x136, four blocks probed at their texel centres ────────────────────
	const std::uint32_t Bc1Extent = 136u;
	const std::vector<std::byte> Bc1Payload = W2CBuildBc1Fixture(Bc1Extent, Bc1Extent);
	const std::array<std::uint32_t, 4> Bc1BlocksX = { 0u, 1u, 0u, 33u };
	const std::array<std::uint32_t, 4> Bc1BlocksY = { 0u, 0u, 1u, 33u };

	// ── the BC5 fixture: 128x128, four blocks probed at their texel centres ─────────────────────
	const std::uint32_t Bc5Extent = 128u;
	const std::vector<std::byte> Bc5Payload = W2CBuildBc5Fixture(Bc5Extent, Bc5Extent);
	const std::array<std::uint32_t, 4> Bc5BlocksX = { 0u, 1u, 0u, 31u };
	const std::array<std::uint32_t, 4> Bc5BlocksY = { 0u, 0u, 1u, 31u };

	Expect(Bc1Payload.size() == 9248u,
		"W2C.3: the BC1 fixture is exactly the 9,248 bytes a 136x136 block upload needs");
	Expect(Bc5Payload.size() == 16384u,
		"W2C.3: the BC5 fixture is exactly the 16,384 bytes a 128x128 block upload needs");

	Maho::FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = std::span<const std::uint32_t>(SampleSpirv.data(),
		SampleSpirv.size());
	Desc.PushConstantBytes          = Maho::SandboxDetail::KW2CParamsBlockBytes; // two vec4
	Desc.UniformBindingCount        = 0;
	Desc.SampledTextureBindingCount = 1;   // slot 0 -> binding 4
	Desc.StorageBufferBindingCount  = 1;   // slot 0 -> binding 12
	Desc.StorageImageBindingCount   = 0;
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = "W2C3.BcSample";
	const Maho::FRHIComputePipelineHandle Pipeline = RHI.CreateComputePipeline(Desc);
	Expect(Pipeline.IsValid(), "W2C.3: the BCn sampling pipeline was created (the GLSL compiled)");
	if (!Pipeline.IsValid())
	{
		return;
	}

	Maho::FRHIBufferDesc ResultDesc{};
	ResultDesc.SizeBytes = Maho::SandboxDetail::KW2CResultBlockBytes; // 4 x vec4
	ResultDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	ResultDesc.Memory    = Maho::ERHIMemoryUsage::GpuToCpu;
	ResultDesc.DebugName = "W2C3.BcSampleResult";
	const Maho::FRHIBufferHandle Result = RHI.CreateBuffer(ResultDesc);
	Expect(Result.IsValid(), "W2C.3: the BCn sampling result SSBO was created");
	if (!Result.IsValid())
	{
		RHI.DestroyComputePipeline(Pipeline);
		return;
	}

	const auto RunOneSamplePass = [&](Maho::ERHIFormat Format, std::uint32_t Extent,
		const std::vector<std::byte>& Payload, const std::array<std::uint32_t, 4>& BlocksX,
		const std::array<std::uint32_t, 4>& BlocksY, std::array<float, 16>& OutValues) -> bool
	{
		const Maho::FRHITextureHandle Texture = W2CCreateBcTexture(RHI, Format, Extent, Extent,
			"W2C3.BcSampleSource");
		if (!Texture.IsValid())
		{
			return false;
		}
		const bool bUploaded = RHI.UploadTexture(Texture, std::span<const std::byte>(Payload));
		if (!bUploaded)
		{
			RHI.DestroyTexture(Texture);
			return false;
		}

		// UV at the CENTRE of one texel inside each probed block: with a NEAREST sampler that is exactly
		// that texel, so the comparison is about the block layout and nothing else.
		std::array<float, 8> Uvs{};
		for (std::uint32_t Slot = 0; Slot < 4u; ++Slot)
		{
			const float X = (static_cast<float>(BlocksX[Slot] * KW2CBlockEdge) + 1.5f)
				/ static_cast<float>(Extent);
			const float Y = (static_cast<float>(BlocksY[Slot] * KW2CBlockEdge) + 1.5f)
				/ static_cast<float>(Extent);
			Uvs[Slot * 2u]      = X;
			Uvs[Slot * 2u + 1u] = Y;
		}

		RHI.BeginFrameSlot(0);
		Maho::IRHICommandList* List = RHI.AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			RHI.DestroyTexture(Texture);
			return false;
		}

		List->Begin();
		List->BindComputePipeline(Pipeline);
		List->BindSampledTexture(0, Texture, Maho::ERHISamplerType::NearestClamp);
		List->BindStorageBuffer(0, Result);
		List->PushComputeConstants(Pipeline, 0, Maho::SandboxDetail::KW2CParamsBlockBytes, Uvs.data());
		List->Dispatch(1u, 1u, 1u);
		List->End();

		const Maho::FRHICommandListHandle Handles[1] = { List->GetHandle() };
		const bool bSubmitted = RHI.SubmitFrameAndPresent(0,
			std::span<const Maho::FRHICommandListHandle>(Handles, 1), Maho::FRHITextureHandle{});
		RHI.WaitIdle();
		if (!bSubmitted)
		{
			RHI.DestroyTexture(Texture);
			return false;
		}

		const bool bReadBack = RHI.ReadbackBuffer(Result, std::as_writable_bytes(
			std::span<float>(OutValues.data(), OutValues.size())));
		RHI.DestroyTexture(Texture);
		return bReadBack;
	};

	std::array<float, 16> Bc1Values{};
	std::array<float, 16> Bc5Values{};

	Expect(RunOneSamplePass(Maho::ERHIFormat::BC1_UNorm, Bc1Extent, Bc1Payload, Bc1BlocksX,
			   Bc1BlocksY, Bc1Values),
		"W2C.3: the 136x136 BC1 texture was sampled by a compute dispatch");
	Expect(RunOneSamplePass(Maho::ERHIFormat::BC5_UNorm, Bc5Extent, Bc5Payload, Bc5BlocksX,
			   Bc5BlocksY, Bc5Values),
		"W2C.3: the 128x128 BC5 texture was sampled by a compute dispatch");

	// ── the BC1 comparison: every probed texel must equal its block's color0 ───────────────────
	{
		bool bAllMatch = true;
		for (std::uint32_t Slot = 0; Slot < 4u; ++Slot)
		{
			const std::uint16_t Color0 = W2CFixtureBc1Color(Bc1BlocksX[Slot], Bc1BlocksY[Slot]);
			float               R = 0.0f;
			float               G = 0.0f;
			float               B = 0.0f;
			W2CDecodeBc1Solid(Color0, R, G, B);

			const std::array<float, 4> Got = { Bc1Values[Slot * 4u], Bc1Values[Slot * 4u + 1u],
				Bc1Values[Slot * 4u + 2u], Bc1Values[Slot * 4u + 3u] };
			// 2/255 of tolerance: a 5/6/5 decode is exact up to the sampler's internal 8-bit rounding,
			// while a wrong row stride reads a DIFFERENT block and misses by tens of a percent.
			const bool bSlotOk = W2C3Near(Got[0], R, 2.0f / 255.0f)
				&& W2C3Near(Got[1], G, 2.0f / 255.0f) && W2C3Near(Got[2], B, 2.0f / 255.0f)
				&& W2C3Near(Got[3], 1.0f, 0.001f);
			if (!bSlotOk)
			{
				std::printf("[W2C.3] BC1 block (%u,%u) sampled (%.4f, %.4f, %.4f, %.4f), expected "
							"(%.4f, %.4f, %.4f, 1.0)\n",
					Bc1BlocksX[Slot], Bc1BlocksY[Slot], Got[0], Got[1], Got[2], Got[3], R, G, B);
				std::fflush(stdout);
			}
			bAllMatch = bAllMatch && bSlotOk;
		}
		Expect(bAllMatch,
			"W2C.3: HARD: the four probed BC1 blocks decode to their own color0 -- the 34-block row "
			"stride is correct (a texel-per-row layout would read a different block)");
	}

	// ── the BC5 comparison: (r, g) must equal each block's own two values ───────────────────────
	{
		bool bAllMatch = true;
		for (std::uint32_t Slot = 0; Slot < 4u; ++Slot)
		{
			const float R = W2CDecodeBc4Solid(W2CFixtureBc5Red(Bc5BlocksX[Slot], Bc5BlocksY[Slot]));
			const float G = W2CDecodeBc4Solid(W2CFixtureBc5Green(Bc5BlocksX[Slot], Bc5BlocksY[Slot]));

			const std::array<float, 4> Got = { Bc5Values[Slot * 4u], Bc5Values[Slot * 4u + 1u],
				Bc5Values[Slot * 4u + 2u], Bc5Values[Slot * 4u + 3u] };
			const bool bSlotOk = W2C3Near(Got[0], R, 2.0f / 255.0f)
				&& W2C3Near(Got[1], G, 2.0f / 255.0f) && W2C3Near(Got[2], 0.0f, 0.001f)
				&& W2C3Near(Got[3], 1.0f, 0.001f);
			if (!bSlotOk)
			{
				std::printf("[W2C.3] BC5 block (%u,%u) sampled (%.4f, %.4f, %.4f, %.4f), expected "
							"(%.4f, %.4f, 0.0, 1.0)\n",
					Bc5BlocksX[Slot], Bc5BlocksY[Slot], Got[0], Got[1], Got[2], Got[3], R, G);
				std::fflush(stdout);
			}
			bAllMatch = bAllMatch && bSlotOk;
		}
		Expect(bAllMatch,
			"W2C.3: HARD: the four probed BC5 blocks decode to their own two channels -- the 32-block row "
			"stride and the two-BC4-halves layout are correct");
	}

	RHI.DestroyBuffer(Result);
	RHI.DestroyComputePipeline(Pipeline);
}

/// @brief The headless-device end-to-end block. Skips (with a printed notice) when no device exists.
inline void TestW2C3Gpu()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	// `Render` declares `RHI` / `Platform` / `Log`, and `RHI` declares `Config` (which resolves through
	// `Paths`), so the batch names the whole chain: `InstallBatch` refuses a module whose dependency is
	// absent instead of installing it half-wired.
	const std::array<std::string_view, 8> Batch{ "Render", "RHI", "Platform", "Log", "Config", "Paths",
		"ShaderProgram", "ShaderProgramCompiler" };
	const bool bInstalled = Modules.InstallBatch(Batch) && Modules.IsInstalled("RHI")
		&& Modules.IsInstalled("Render") && Modules.IsInstalled("Platform");
	Maho::IRHI* const           RHI      = Maho::GetRHI();
	Maho::IRenderService* const Render   = Maho::GetRenderService();
	Maho::IPlatform* const      Platform = Maho::GetPlatform();

	if (!bInstalled || RHI == nullptr || Render == nullptr || Platform == nullptr)
	{
		// The plan allows this branch explicitly: a machine with no Vulkan loader has no compute device,
		// and the GPU half is then skipped LOUDLY instead of pretending to pass.
		std::printf("[W2C.3] SKIP: no headless Vulkan device on this machine (RHI=%p Render=%p Platform=%p)\n",
			static_cast<const void*>(RHI), static_cast<const void*>(Render),
			static_cast<const void*>(Platform));
		std::fflush(stdout);
		Modules.UninstallAll();
		return;
	}

	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title     = "Maho W2C.3 RHI upgrade headless probe";
	WindowDesc.Width     = 256u;
	WindowDesc.Height    = 256u;
	WindowDesc.bHeadless = true;
	Expect(Platform->CreateWindow(WindowDesc) && Platform->IsHeadless(),
		"W2C.3: a headless Platform window was created (no OS window, no pump thread)");

	Maho::FWorkerPool Pool(2);
	Expect(RHI->InitializeForPlatform(KW2CFramesInFlight, Pool.GetParallelSlotCount()),
		"W2C.3: IRHI::InitializeForPlatform created a REAL headless Vulkan device");
	if (!RHI->IsInitialized())
	{
		std::printf("[W2C.3] SKIP: the Vulkan device could not be initialized on this machine\n");
		std::fflush(stdout);
		Platform->DestroyWindow();
		Modules.UninstallAll();
		return;
	}
	Expect(RHI->IsHeadless(), "W2C.3: the device reports HEADLESS");

	const Maho::FRHINativeVulkanHandles Native = RHI->GetNativeVulkanHandles();
	Expect(Native.Instance != nullptr && Native.PhysicalDevice != nullptr && Native.Device != nullptr,
		"W2C.3: the device published its native Vulkan handles (this is not a stub)");

	const Maho::FRHICapabilities& Caps = RHI->GetCapabilities();
	std::printf("[W2C.3] device: textureCompressionBC=%s dedicatedAsyncCompute=%s\n",
		Caps.bTextureCompressionBC ? "YES" : "no",
		Caps.bHasDedicatedAsyncComputeQueue ? "YES" : "no (main-family fallback)");
	std::fflush(stdout);

	const std::uint64_t ValidationErrorsBefore   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarningsBefore = RHI->GetValidationWarningCount();

	Expect(Render->Initialize(Pool, KW2CFramesInFlight),
		"W2C.3: IRenderService initialized (it owns the headless device the platform is read off)");

	// ── the two shaders, acquired ONCE through `IShaderProgramLibrary` ────────────────────────
	std::vector<std::uint32_t> AsyncSpirv;
	std::vector<std::uint32_t> SampleSpirv;
	{
		std::string Error;
		// The generated block texts replace the markers each `.glsl` keeps where its hand-written
		// declarations used to sit, IN FILE ORDER -- the invariant `static_assert` above pins.
		const std::string AsyncSource = Maho::SandboxDetail::SpliceBlocks(KW2CAsyncComputeShaderGlsl,
			Maho::SandboxDetail::KAsyncComputeSplice);
		const bool  bAsyncOk = W2CAcquireGlslStage(AsyncSource.c_str(),
			Maho::EShaderStageType::Compute, "Wave2CAsyncCompute", AsyncSpirv, Error);
		Expect(bAsyncOk, "W2C.3: the async-compute GLSL compiled to SPIR-V");
		if (!bAsyncOk)
		{
			std::printf("[W2C.3] async shader compile failed: %s\n", Error.c_str());
			std::fflush(stderr);
		}

		Error.clear();
		const std::string SampleSource = Maho::SandboxDetail::SpliceBlocks(KW2CBcSampleShaderGlsl,
			Maho::SandboxDetail::KBcSampleSplice);
		const bool bSampleOk = W2CAcquireGlslStage(SampleSource.c_str(),
			Maho::EShaderStageType::Compute, "Wave2CBCSample", SampleSpirv, Error);
		Expect(bSampleOk, "W2C.3: the BCn sampling GLSL compiled to SPIR-V");
		if (!bSampleOk)
		{
			std::printf("[W2C.3] bc sample shader compile failed: %s\n", Error.c_str());
			std::fflush(stderr);
		}

		if (bAsyncOk && bSampleOk)
		{
			// C1 + C2: the persistent pipeline cache (export / reload / hit / seven rejections).
			TestW2C3PipelineCache(*RHI, AsyncSpirv);

			// C3: one REAL async compute dispatch, its epoch and its output.
			TestW2C3AsyncCompute(*RHI, AsyncSpirv);

			// C4: the native BCn formats (create + upload + the two sampled fixtures).
			if (Caps.bTextureCompressionBC)
			{
				TestW2C3BcUploads(*RHI);
				TestW2C3BcSampling(*RHI, SampleSpirv);
			}
			else
			{
				// The capability bit is a HARDWARE probe, so "false" must be an honest skip on a device
				// that really cannot do it -- but the rejection itself is graded: creating a BC texture
				// must FAIL rather than produce an invalid image.
				std::printf("[W2C.3] SKIP: this device does not enable textureCompressionBC\n");
				std::fflush(stdout);
				const Maho::FRHITextureHandle Refused = W2CCreateBcTexture(*RHI,
					Maho::ERHIFormat::BC1_UNorm, 128u, 128u, "W2C3.BcRefused");
				Expect(!Refused.IsValid(),
					"W2C.3: without textureCompressionBC a BC1 texture is REFUSED (never half-created)");
			}
		}
	}

	// A final container round trip after every PSO the suite created: it must still validate.
	{
		std::vector<std::byte> FinalContainer;
		Expect(RHI->SavePipelineCacheBytes(FinalContainer)
				&& FinalContainer.size() > Maho::KPipelineCacheHeaderBytes,
			"W2C.3: a final export after the whole suite still produces a non-empty validated container");
		Expect(RHI->LoadPipelineCacheBytes(std::span<const std::byte>(FinalContainer)),
			"W2C.3: and it loads back into the same device");
	}

	Render->Shutdown();
	RHI->WaitIdle();

	// ── C5: zero validation errors / warnings for the whole device lifetime ─────────────────────
	const std::uint64_t Errors   = RHI->GetValidationErrorCount() - ValidationErrorsBefore;
	const std::uint64_t Warnings = RHI->GetValidationWarningCount() - ValidationWarningsBefore;
	std::printf("[W2C.3] Vulkan validation: %llu errors, %llu warnings over the whole RHI upgrade suite\n",
		static_cast<unsigned long long>(Errors), static_cast<unsigned long long>(Warnings));
	std::fflush(stdout);
	Expect(Errors == 0u,
		"W2C.3: HARD: 0 Vulkan Validation ERRORS across the pipeline cache, the async queue and the BCn "
		"uploads / samples");
	Expect(Warnings == 0u,
		"W2C.3: HARD: 0 Vulkan Validation WARNINGS across the same three features");

	RHI->ShutdownDevice();
	Platform->DestroyWindow();
	Modules.UninstallAll();
	Expect(Maho::GetRHI() == nullptr && Maho::GetRenderService() == nullptr,
		"W2C.3: every service was withdrawn on uninstall (no dangling pointer across the next suite)");
}

// ════════════════════════════════════════════════════════════════════════════════════════════════
// The suite entry point the host calls once.
// ════════════════════════════════════════════════════════════════════════════════════════════════

inline void RunWave2CRhiUpgradeTests()
{
	std::printf("[W2C.3] RHI upgrade suite starting (previous checks=%d failures=%d)\n", GChecks,
		GFailures);
	std::fflush(stdout);

	// ── Part 1: the appended contract, with NO device at all ───────────────────────────────────
	TestW2C3FormatAppend();
	TestW2C3Set0Layout();
	TestW2C3CacheContainer();
	TestW2C3AppendedCapabilities();
	TestW2C3BlockArithmetic();

	// ── Part 2: the real headless Vulkan device ────────────────────────────────────────────────
	TestW2C3Gpu();

	std::printf("[W2C.3] RHI upgrade suite done (checks=%d failures=%d)\n", GChecks, GFailures);
	std::fflush(stdout);
}

} // namespace MahoSandboxWave2C
