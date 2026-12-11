/// @file
/// @brief ACCEPTANCE SUITE for F3-F7 / M0 -- the shader-program SPLIT:
///        `Plugins/Rendering/ShaderProgram` (`TYPE Runtime`) + `Plugins/Rendering/ShaderProgramCompiler` (`TYPE Compiler`).
///
/// Contract of this header (identical to every other `*Tests.h`, i.e. the reason it is INCLUDED and not
/// compiled on its own):
///   1. `Main.cpp` includes it AFTER the `Expect(bool, const char*)` primitive is declared, and calls
///      `RunM0ShaderProgramTests()` once, near the end of `main()`.
///   2. It links NOTHING: every plugin it names is installed ANONYMOUSLY through `Maho::FModuleManager`
///      and resolved with `GetService<T>()`. `ShaderProgramCacheCore.h` is reached by a RELATIVE path
///      (`../../../Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h`) precisely because a
///      `TYPE Runtime` target must not name `ShaderProgramCompiler.Interfaces` -- the configure-time gate
///      in `maho_finalize_module_manifest()` would fail the build.
///   3. The ORACLE is independent wherever an oracle exists: the SHA-256 vectors are the published FIPS
///      180-4 / NIST ones, the LRU eviction count is arithmetic (capacity / payload), and the
///      determinism gates compare TWO INDEPENDENT WRITES byte for byte.
///   4. No `#pragma warning`, no helper that swallows a failure.
///
/// ## What is graded (each numbered block below)
///
///   A. `ContentHash` -- FIPS 180-4 vectors (empty / `"abc"` / the 56-byte and 112-byte NIST messages /
///      one million `'a'`), the three truncation widths agreeing with each other, a NON-DESTRUCTIVE
///      finalize, hex round trips, and `FMaterialHash128` being the SAME implementation (the alias).
///   B. `ShaderProgramKey` -- the content key is a function of the EXACT assembled bytes, and changes when
///      one byte, the stage, the platform, the toolchain digest or the compiler ABI changes; defines are
///      order-INdependent in the catalog hash; `FProgramKey` hex round trips.
///   C. `ShaderVariantDomain` -- the consteval axis / usage tables compile, a malformed table is rejected
///      by the same predicate the `consteval` factory uses, the mixed-radix order is fixed, and the G5b
///      single-axis sensitivity gate really catches a family that DECLARES an axis it does not read.
///   D. `MHSL` v1 -- single- and multi-platform round trips, the 40-byte catalog keeping the same id at two
///      stages apart, automatic blob de-duplication, two writes being byte-identical, the reader rejecting
///      SEVEN distinct kinds of corruption with SEVEN distinct error codes, and the service-level
///      load / resolve / acquire path.
///   E. `ShaderProgramCacheCore` -- memory hit, exact LRU eviction count, a `/Saved/ShaderDDC` miss turned
///      into a hit after `ClearMemory()`, a tampered `.mspirv` self-healing, a FAILED compile never being
///      cached, and eight threads requesting one key producing exactly ONE compile.
///   F. The anonymous DLL integration -- `ShaderProgram.dll` + `ShaderProgramCompiler.dll` installed by
///      name, the reverse registration visible through `HasFallbackCompiler()`, a REAL GLSL 450 compute
///      shader compiled to SPIR-V with the `0x07230203` magic, the second identical request answered from
///      the cache, the callback withdrawn again on uninstall, and -- since M1-Core -- the
///      `IShaderProgramRegistry` the CMake aggregation fills:
///        F5  an id NO catalog registered is refused with a diagnostic;
///        F5b a REGISTERED id (`Render.GpuSkinCompute`, and both VoxelSDF kernels) is assembled from its
///            `FShaderProgramDesc`, compiled end to end and then answered from the SAME ShaderDDC the
///            direct call sites use; a define set the program does not implement is refused;
///        F5c the library's forwarded ShaderDDC control (`GetFallbackCacheStats` /
///            `ClearFallbackCacheMemory` / `SetFallbackCacheDirectory`, the last one with a REAL VFS write
///            into a custom directory and the empty-string restore of `/Saved/ShaderDDC`).
#pragma once

// The `TYPE Compiler` plugin's headers, by RELATIVE path. `ShaderProgramCompiler` is a Compiler-type
// module, and a `TYPE Runtime` target must never name its `.Interfaces` (the configure-time gate in
// `maho_finalize_module_manifest()` enforces that). A `Samples/` translation unit may include the files
// directly instead, which is zero link and zero include-path dependency -- exactly the same trick the
// `VirtualShadowMap` / `GPUDriven` suites use for their `Private/` twins.
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h"
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Public/ShaderCompiler/IShaderProgramCompiler.h"
#include "../../../Plugins/Rendering/ShaderProgramCompiler/Public/ShaderCompiler/IShaderProgramRegistry.h"

#include <Core/Module/Module.h>
#include <Material/MaterialShaderABI.h>
#include <Shader/ContentHash.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderLibraryFormat.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>
#include <Shader/ShaderVariantDomain.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <vector>

namespace MahoSandboxM0
{

using Maho::ComputeDefinesHash64;
using Maho::ComputeProgramIdHash64;
using Maho::EShaderLibraryLoadErrorType;
using Maho::EShaderPlatformType;
using Maho::EShaderProgramEntryType;
using Maho::EShaderStageType;
using Maho::FContentHash128;
using Maho::FContentHash256;
using Maho::FContentHasher;
using Maho::FProgramId;
using Maho::FProgramKey;
using Maho::FShaderDefineItem;
using Maho::FShaderCompilerCacheStats;
using Maho::FShaderLibraryCatalogEntry;
using Maho::FShaderLibraryReader;
using Maho::FShaderLibraryStats;
using Maho::FShaderLibraryWriter;
using Maho::FRegisteredShaderProgram;
using Maho::IShaderProgramCompiler;
using Maho::IShaderProgramLibrary;
using Maho::IShaderProgramRegistry;

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Shared helpers
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief `SHA256` of `Text` as 64 lower-case hex characters.
[[nodiscard]] inline std::string Sha256Hex(std::string_view Text)
{
	FContentHasher Hasher;
	Hasher.AppendBytes(Text.data(), Text.size());
	return Hasher.Finalize256().ToHexString();
}

/// @brief The two SPIR-V payloads the library tests use (real headers, distinguishable bodies).
[[nodiscard]] inline std::vector<std::uint32_t> MakeComputeBlob(std::uint32_t Seed)
{
	std::vector<std::uint32_t> Words;
	Words.push_back(0x07230203u);          // SPIR-V magic
	Words.push_back(0x00010500u);          // SPIR-V 1.5 header
	Words.push_back(0x00080001u);          // generator
	Words.push_back(0x0000002Bu);          // bound
	Words.push_back(Seed);                 // a body word that differs per fixture
	for (std::uint32_t Index = 0; Index < 27u; ++Index)
	{
		Words.push_back(0x00000000u + Index + Seed);
	}
	return Words;
}

/// @brief One key of the fixture source text.
[[nodiscard]] inline FProgramKey MakeKey(std::string_view Source, EShaderStageType Stage,
	EShaderPlatformType Platform, std::uint32_t Abi, std::uint64_t Toolchain)
{
	return Maho::ShaderCompiler::ComputeProgramKey(Stage, Platform, Abi, Toolchain, Source);
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// A. ContentHash -- FIPS 180-4
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

inline void RunM0ContentHashTests()
{
	// 鈹€鈹€ A1: the published NIST SP 800-232 / FIPS 180-4 vectors 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Sha256Hex("") ==
		"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
		"M0.A1: SHA-256(\"\") is the published empty-message digest");

	Expect(Sha256Hex("abc") ==
		"ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
		"M0.A1: SHA-256(\"abc\") is the published digest");

	const std::string_view FiftySix =
		"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
	Expect(FiftySix.size() == 56u, "M0.A1: the second NIST vector is 56 bytes (the padding edge)");
	Expect(Sha256Hex(FiftySix) ==
		"248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1",
		"M0.A1: SHA-256(56-byte NIST vector) is exact -- the 0x80 / length padding boundary");

	const std::string_view OneHundredTwelve =
		"abcdefghbcdefghicdefghijdefghijkefghijklfghijklmghijklmnhijklmno"
		"ijklmnopjklmnopqklmnopqrlmnopqrsmnopqrstnopqrstu";
	Expect(OneHundredTwelve.size() == 112u, "M0.A1: the third NIST vector is 112 bytes (two blocks)");
	Expect(Sha256Hex(OneHundredTwelve) ==
		"cf5b16a778af8380036ce59e7b0492370b249b11e8f07a51afac45037afee9d1",
		"M0.A1: SHA-256(112-byte NIST vector) is exact -- multi-block chaining");

	// One million 'a' (the NIST "long message" vector). Streamed in 1000-byte chunks, which is also the
	// only way the streaming API is exercised over more than one internal buffer refill.
	{
		std::string Long(1000u, 'a');
		FContentHasher Hasher;
		for (std::uint32_t Chunk = 0; Chunk < 1000u; ++Chunk)
		{
			Hasher.AppendBytes(Long.data(), Long.size());
		}
		Expect(Hasher.Finalize256().ToHexString() ==
			"cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0",
			"M0.A1: SHA-256(1,000,000 x 'a') streamed in 1000 chunks is the published digest");
	}

	// 鈹€鈹€ A2: the three widths AGREE with each other and the finalize is non-destructive 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FContentHasher Hasher;
		Hasher.AppendText("MahoShaderProgram/M0");
		Hasher.AppendU32(0xDEADBEEFu);
		Hasher.AppendU64(0x0123456789ABCDEFull);

		const std::uint64_t First64  = Hasher.Finalize64();
		const std::uint64_t Second64 = Hasher.Finalize64();
		const FContentHash128 Hash128 = Hasher.Finalize128();
		const FContentHash256 Hash256 = Hasher.Finalize256();

		Expect(First64 == Second64,
			"M0.A2: Finalize64 is non-destructive (two calls on one hasher agree)");
		Expect(Hash128.High == First64, "M0.A2: Finalize128().High == Finalize64()");
		Expect(Hash256.ToHash128() == Hash128, "M0.A2: Finalize256() carries the same 128-bit prefix");
		Expect(Hash256.ToHash64() == First64, "M0.A2: Finalize256().Words[0] == Finalize64()");

		// Hex round trips.
		FContentHash128 Parsed128{};
		Expect(FContentHash128::FromHexString(Hash128.ToHexString(), Parsed128) && Parsed128 == Hash128,
			"M0.A2: FContentHash128 ToHexString / FromHexString round trips");
		FContentHash256 Parsed256{};
		Expect(FContentHash256::FromHexString(Hash256.ToHexString(), Parsed256) && Parsed256 == Hash256,
			"M0.A2: FContentHash256 ToHexString / FromHexString round trips");
		Expect(!FContentHash128::FromHexString("zz", Parsed128) && Parsed128 == Hash128,
			"M0.A2: FromHexString rejects a malformed string and leaves the output untouched");
		Expect(Hash128.IsValid() && Hash256.IsValid(), "M0.A2: a real digest reports IsValid()");
		Expect(!FContentHash128{}.IsValid(), "M0.A2: the zero hash reports !IsValid()");
	}

	// 鈹€鈹€ A3: the appends are ORDER SENSITIVE and LENGTH SEPARATED 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FContentHasher Left;
		Left.AppendText("ab");
		Left.AppendText("c");

		FContentHasher Right;
		Right.AppendText("a");
		Right.AppendText("bc");

		Expect(Left.Finalize128() != Right.Finalize128(),
			"M0.A3: AppendText is length-prefixed, so \"ab\"+\"c\" != \"a\"+\"bc\"");

		FContentHasher Floats;
		Floats.AppendFloat(0.0f);
		const FContentHash128 PositiveZero = Floats.Finalize128();
		FContentHasher Negated;
		Negated.AppendFloat(-0.0f);
		Expect(PositiveZero == Negated.Finalize128(),
			"M0.A3: -0.0f folds onto +0.0f (a material authored elsewhere cannot change the key)");
	}

	// 鈹€鈹€ A4: `MaterialShaderABI.h` aliases THE SAME implementation (no second SHA-256) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		static_assert(std::is_same_v<Maho::FMaterialHash128, Maho::FContentHash128>,
			"FMaterialHash128 must be an alias of FContentHash128, not a second type");
		static_assert(std::is_same_v<Maho::FMaterialHasher, Maho::FContentHasher>,
			"FMaterialHasher must be an alias of FContentHasher, not a second implementation");

		Maho::FMaterialHasher MaterialHasher;
		MaterialHasher.AppendText("MahoMaterialStageBlob");
		MaterialHasher.AppendU32(7u);
		const Maho::FMaterialHash128 MaterialHash = MaterialHasher.Finalize128();

		FContentHasher ContentHasher;
		ContentHasher.AppendText("MahoMaterialStageBlob");
		ContentHasher.AppendU32(7u);
		const FContentHash128 ContentHash = ContentHasher.Finalize128();

		Expect(MaterialHash == ContentHash,
			"M0.A4: the material alias and the shader hasher produce the SAME 128-bit digest");
	}
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// B. ShaderProgramKey -- the content key
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

inline void RunM0ProgramKeyTests()
{
	constexpr std::uint32_t KAbi       = 0x01020304u;
	constexpr std::uint64_t KToolchain = 0x926C165CD837D2F9ull;
	constexpr std::string_view KSource =
		"#version 450\nlayout(local_size_x = 64) in;\nvoid main() {}\n";

	const FProgramKey Base = MakeKey(KSource, EShaderStageType::Compute, EShaderPlatformType::Vulkan11,
		KAbi, KToolchain);

	// 鈹€鈹€ B1: same source, same key 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Base.IsValid(), "M0.B1: a program key is valid (non-zero)");
	Expect(Base == MakeKey(KSource, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, KAbi,
		KToolchain),
		"M0.B1: the same assembled GLSL produces the same key (content addressing)");

	// 鈹€鈹€ B2: every input that changes the BYTECODE changes the key 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::string Mutated(KSource);
		Mutated[Mutated.size() / 2u] = 'x';
		Expect(Base != MakeKey(Mutated, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, KAbi,
			KToolchain),
			"M0.B2: changing ONE byte of the assembled GLSL changes the key");
	}
	Expect(Base != MakeKey(KSource, EShaderStageType::Fragment, EShaderPlatformType::Vulkan11, KAbi,
		KToolchain),
		"M0.B2: changing the STAGE changes the key");
	Expect(Base != MakeKey(KSource, EShaderStageType::Compute, EShaderPlatformType::Vulkan12, KAbi,
		KToolchain),
		"M0.B2: changing the PLATFORM changes the key");
	Expect(Base != MakeKey(KSource, EShaderStageType::Compute, EShaderPlatformType::Vulkan11,
		KAbi + 1u, KToolchain),
		"M0.B2: changing the COMPILER ABI changes the key");
	Expect(Base != MakeKey(KSource, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, KAbi,
		KToolchain + 1ull),
		"M0.B2: changing the TOOLCHAIN digest changes the key (a Vulkan SDK upgrade invalidates the DDC)");

	// 鈹€鈹€ B3: defines are order-INdependent in the catalog hash, set-INdependent otherwise 鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const std::array<FShaderDefineItem, 3> Forward{ {
			FShaderDefineItem::Make("MAHO_A", "1"),
			FShaderDefineItem::Make("MAHO_B", "2"),
			FShaderDefineItem::Make("MAHO_C"),
		} };
		const std::array<FShaderDefineItem, 3> Reversed{ {
			Forward[2], Forward[0], Forward[1],
		} };

		Expect(ComputeDefinesHash64(Forward) == ComputeDefinesHash64(Reversed),
			"M0.B3: ComputeDefinesHash64 is order-independent (the list is sorted first)");

		const std::array<FShaderDefineItem, 2> Subset{ { Forward[0], Forward[1] } };
		Expect(ComputeDefinesHash64(Forward) != ComputeDefinesHash64(Subset),
			"M0.B3: dropping one define changes the defines hash");
		Expect(ComputeDefinesHash64(Subset) != 0u, "M0.B3: a non-empty define set hashes to non-zero");

		const std::array<FShaderDefineItem, 1> Bare{ { FShaderDefineItem::Make("MAHO_A") } };
		const std::array<FShaderDefineItem, 1> Valued{ { FShaderDefineItem::Make("MAHO_A", "0") } };
		Expect(ComputeDefinesHash64(Bare) != ComputeDefinesHash64(Valued),
			"M0.B3: a bare `#define NAME` differs from `#define NAME 0`");
	}

	// 鈹€鈹€ B4: program ids 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const FProgramId Cull = FProgramId::FromLiteral("GPUDriven.Cull");
		const FProgramId CullAgain = FProgramId::FromName("GPUDriven.Cull");
		const FProgramId Depth = FProgramId::FromLiteral("GPUDriven.Depth");
		Expect(Cull.IsValid() && Cull == CullAgain,
			"M0.B4: FProgramId::FromLiteral and ::FromName agree (both hash the text)");
		Expect(ComputeProgramIdHash64(Cull) == ComputeProgramIdHash64(CullAgain),
			"M0.B4: the same id hashes to the same IdHash");
		Expect(ComputeProgramIdHash64(Cull) != ComputeProgramIdHash64(Depth),
			"M0.B4: a rename changes the IdHash (a rename IS a different program)");
		Expect(!FProgramId{}.IsValid(), "M0.B4: the empty id is invalid");
	}

	// 鈹€鈹€ B5: key hex round trip 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const std::string Hex = Base.ToHexString();
		Expect(Hex.size() == 32u, "M0.B5: a program key prints as 32 lower-case hex characters");
		FProgramKey Parsed{};
		Expect(FProgramKey::FromHexString(Hex, Parsed) && Parsed == Base,
			"M0.B5: FProgramKey ToHexString / FromHexString round trips");
		FProgramKey Untouched = Base;
		Expect(!FProgramKey::FromHexString("not-a-key", Untouched) && Untouched == Base,
			"M0.B5: FromHexString rejects a malformed string and leaves the output untouched");
		const FProgramKey Smaller{ 0u, 1u };
		const FProgramKey Larger{ 1u, 0u };
		Expect(Smaller < Larger,
			"M0.B5: the key order is (High, Low), the same relation MHSL sorts blobs by");
	}
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// C. ShaderVariantDomain -- the engine-level declarative variant framework
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief A four-axis family: three values on the draw stage, two on skinning, two on bindless, two on
///        shadows. Pinned at COMPILE time by `MakeAxisTable`, so a malformed table would not build.
inline constexpr std::array<Maho::FAxisDesc, 4> KFamilyAxes = Maho::MakeAxisTable(
	std::array<Maho::FAxisDesc, 4>{ {
		Maho::FAxisDesc{ 0u, "DrawVertex", 3u, false },
		Maho::FAxisDesc{ 1u, "bSkinned", 2u, false },
		Maho::FAxisDesc{ 2u, "bBindless", 2u, true },
		Maho::FAxisDesc{ 3u, "ShadowFilter", 2u, false },
	} });

/// @brief The HONEST usage table: the family really reads the first three axes; `ShadowFilter` is a
///        depth-only concern. `MakeAxisUsageTable<4>` fails the build if any axis is missing.
inline constexpr std::array<Maho::FAxisUsageEntry, 4> KFamilyUsage =
	Maho::MakeAxisUsageTable<4>(std::array<Maho::FAxisUsageEntry, 4>{ {
		Maho::FAxisUsageEntry{ 0u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 1u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 2u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 3u, Maho::EAxisUsageType::NotApplicable,
			"ShadowFilter only affects the depth-only variants" },
	} });

/// @brief A LYING usage table: it declares `ShadowFilter` consumed although nothing reads it.
inline constexpr std::array<Maho::FAxisUsageEntry, 4> KLyingUsage =
	Maho::MakeAxisUsageTable<4>(std::array<Maho::FAxisUsageEntry, 4>{ {
		Maho::FAxisUsageEntry{ 0u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 1u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 2u, Maho::EAxisUsageType::Consumed, {} },
		Maho::FAxisUsageEntry{ 3u, Maho::EAxisUsageType::Consumed, {} },
	} });

/// @brief A BROKEN usage table (axis 2 missing, axis 3 duplicated) -- what `MakeAxisUsageTable` refuses.
inline constexpr std::array<Maho::FAxisUsageEntry, 4> KBrokenUsage{ {
	Maho::FAxisUsageEntry{ 0u, Maho::EAxisUsageType::Consumed, {} },
	Maho::FAxisUsageEntry{ 1u, Maho::EAxisUsageType::Consumed, {} },
	Maho::FAxisUsageEntry{ 3u, Maho::EAxisUsageType::Consumed, {} },
	Maho::FAxisUsageEntry{ 3u, Maho::EAxisUsageType::Consumed, {} },
} };

/// @brief The family's legality function.
///
/// Two rules, chosen so that every axis keeps BOTH of its values reachable in the legal set (which is
/// what the G5b sensitivity gate below requires of a genuinely consumed axis):
///   - `DrawVertex = 2` is the depth-only path and cannot be skinned -> `IllegalByDesign`;
///   - skinned + bindless needs a buffer device address, which the Vulkan 1.1 track lacks ->
///     `IllegalOnPlatform`.
[[nodiscard]] inline Maho::EVariantLegalityType ClassifyFamily(
	std::span<const std::uint32_t> Values, std::string_view& OutReason) noexcept
{
	OutReason = {};
	if (Values.size() < 4u)
	{
		OutReason = "a candidate must carry one value per axis";
		return Maho::EVariantLegalityType::IllegalByDesign;
	}
	if (Values[0] == 2u && Values[1] == 1u)
	{
		OutReason = "DrawVertex=2 is the depth-only path and cannot be skinned";
		return Maho::EVariantLegalityType::IllegalByDesign;
	}
	if (Values[1] == 1u && Values[2] == 1u)
	{
		OutReason = "skinned + bindless needs a buffer device address (Vulkan 1.2)";
		return Maho::EVariantLegalityType::IllegalOnPlatform;
	}
	return Maho::EVariantLegalityType::Legal;
}

/// @brief The family's REAL emitter: it reads `DrawVertex` / `bSkinned` / `bBindless` and nothing else.
///
/// It deliberately does NOT consult the usage table -- that is the whole point of the G5b gate: a table
/// that claims an axis this function ignores must FAIL, and it can only fail if the oracle is the real
/// emitter rather than a reflection of the table.
[[nodiscard]] inline std::string EmitFamilySignature(std::span<const std::uint32_t> Values)
{
	std::string Signature;
	if (Values.size() < 3u)
	{
		return Signature;
	}
	Signature += "Draw=";
	Signature += std::to_string(Values[0]);
	Signature += ";Skinned=";
	Signature += std::to_string(Values[1]);
	Signature += ";Bindless=";
	Signature += std::to_string(Values[2]);
	Signature += ';';
	return Signature;
}

/// @brief The G5b gate: every `Consumed` axis must have a pair of LEGAL candidates that differ ONLY in
///        that axis and produce a DIFFERENT output.
/// @param OutFailingAxis Optional: the axis index that broke the property (for the caller's diagnostic).
[[nodiscard]] inline bool SingleAxisSensitivityHolds(std::span<const Maho::FAxisDesc> Axes,
	std::span<const Maho::FAxisUsageEntry> Usage,
	const Maho::FVariantDomain& Domain, std::size_t* OutFailingAxis = nullptr)
{
	if (OutFailingAxis != nullptr)
	{
		*OutFailingAxis = 0u;
	}
	struct FSamples
	{
		std::array<std::uint32_t, 4> Values{};
		std::string Signature;
	};
	std::vector<FSamples> Legal;
	Maho::EnumerateVariantDomain(Domain,
		[&](std::span<const std::uint32_t> Values, Maho::EVariantLegalityType Legality,
			std::string_view)
		{
			if (Legality != Maho::EVariantLegalityType::Legal)
			{
				return;
			}
			FSamples Sample{};
			for (std::size_t Index = 0; Index < Values.size() && Index < 4u; ++Index)
			{
				Sample.Values[Index] = Values[Index];
			}
			Sample.Signature = EmitFamilySignature(Values);
			Legal.push_back(std::move(Sample));
		});

	for (std::size_t Axis = 0; Axis < Axes.size(); ++Axis)
	{
		if (!Maho::IsAxisConsumed(Usage, static_cast<std::uint32_t>(Axis)))
		{
			continue;
		}
		bool bSensitive = false;
		for (std::size_t Left = 0; Left < Legal.size() && !bSensitive; ++Left)
		{
			for (std::size_t Right = Left + 1u; Right < Legal.size() && !bSensitive; ++Right)
			{
				bool bDiffersOnlyHere = Legal[Left].Values[Axis] != Legal[Right].Values[Axis];
				for (std::size_t Other = 0; Other < Axes.size() && bDiffersOnlyHere; ++Other)
				{
					if (Other != Axis && Legal[Left].Values[Other] != Legal[Right].Values[Other])
					{
						bDiffersOnlyHere = false;
					}
				}
				if (bDiffersOnlyHere && Legal[Left].Signature != Legal[Right].Signature)
				{
					bSensitive = true;
				}
			}
		}
		if (!bSensitive)
		{
			if (OutFailingAxis != nullptr)
			{
				*OutFailingAxis = Axis;
			}
			return false;
		}
	}
	return true;
}

inline void RunM0VariantDomainTests()
{
	// 鈹€鈹€ C1: the consteval tables are valid (and the malformed one is not) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	static_assert(Maho::IsAxisTableValid(std::span<const Maho::FAxisDesc>(KFamilyAxes)),
		"the fixture's axis table is complete, gap-free and uniquely named");
	static_assert(Maho::IsAxisUsageTableValid(std::span<const Maho::FAxisUsageEntry>(KFamilyUsage), 4u),
		"the honest usage table covers all four axes exactly once");
	static_assert(Maho::IsAxisUsageTableValid(std::span<const Maho::FAxisUsageEntry>(KLyingUsage), 4u),
		"the lying table is STRUCTURALLY valid -- only the sensitivity gate can catch it");
	static_assert(!Maho::IsAxisUsageTableValid(std::span<const Maho::FAxisUsageEntry>(KBrokenUsage), 4u),
		"MakeAxisUsageTable refuses an axis that is missing / duplicated (the G4 compile-time gate)");
	Expect(true, "M0.C1: MakeAxisTable / MakeAxisUsageTable validated the fixture tables at COMPILE time");

	Expect(!Maho::IsAxisConsumed(std::span<const Maho::FAxisUsageEntry>(KFamilyUsage), 3u),
		"M0.C1: ShadowFilter is declared NotApplicable with a reason");
	Expect(Maho::IsAxisConsumed(std::span<const Maho::FAxisUsageEntry>(KFamilyUsage), 2u),
		"M0.C1: bBindless is declared Consumed");

	// 鈹€鈹€ C2: the domain size and the mixed-radix enumeration 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	const Maho::FVariantDomain Domain{ "M0.Fixture", std::span<const Maho::FAxisDesc>(KFamilyAxes),
		&ClassifyFamily, 48u };
	const std::uint64_t ExpectedSize = 3ull * 2ull * 2ull * 2ull;
	Expect(Maho::GetVariantDomainSize(std::span<const Maho::FAxisDesc>(KFamilyAxes)) == ExpectedSize,
		"M0.C2: the mixed-radix domain size is 3 x 2 x 2 x 2 = 24");

	std::vector<std::array<std::uint32_t, 4>> FirstPass;
	std::uint32_t LegalCount = 0;
	std::uint32_t ByDesignCount = 0;
	std::uint32_t ByPlatformCount = 0;
	const std::uint64_t Reported = Maho::EnumerateVariantDomain(Domain,
		[&](std::span<const std::uint32_t> Values, Maho::EVariantLegalityType Legality, std::string_view)
		{
			std::array<std::uint32_t, 4> Copy{};
			for (std::size_t Index = 0; Index < 4u; ++Index)
			{
				Copy[Index] = Values[Index];
			}
			FirstPass.push_back(Copy);
			switch (Legality)
			{
			case Maho::EVariantLegalityType::Legal:             ++LegalCount; break;
			case Maho::EVariantLegalityType::IllegalByDesign:   ++ByDesignCount; break;
			case Maho::EVariantLegalityType::IllegalOnPlatform: ++ByPlatformCount; break;
			}
		});
	Expect(Reported == ExpectedSize && FirstPass.size() == ExpectedSize,
		"M0.C2: every assignment in the domain is reported (illegal ones included, with their verdict)");
	Expect(LegalCount + ByDesignCount + ByPlatformCount == ExpectedSize,
		"M0.C2: the three verdicts partition the domain");

	// `DrawVertex = 2` (the depth-only path) cannot be skinned: 1 x 1 x 2 bindless x 2 shadows = 4.
	Expect(ByDesignCount == 4u, "M0.C2: exactly 4 combinations are illegal by design");
	// Skinned + bindless is illegal on the Vulkan 1.1 track: 3 draws x 1 x 1 x 2 shadows = 6, minus the
	// 2 that are already illegal by design (draw = 2) = 4.
	Expect(ByPlatformCount == 4u, "M0.C2: exactly 4 combinations are illegal on the platform");
	Expect(LegalCount == 16u, "M0.C2: the fan-out of legal combinations is exactly 16");

	// Determinism: a second pass produces the identical sequence, in the identical order.
	{
		std::vector<std::array<std::uint32_t, 4>> SecondPass;
		Maho::EnumerateVariantDomain(Domain,
			[&](std::span<const std::uint32_t> Values, Maho::EVariantLegalityType, std::string_view)
			{
				std::array<std::uint32_t, 4> Copy{};
				for (std::size_t Index = 0; Index < 4u; ++Index)
				{
					Copy[Index] = Values[Index];
				}
				SecondPass.push_back(Copy);
			});
		Expect(FirstPass == SecondPass,
			"M0.C2: two enumerations of one domain are byte-identical (axis 0 most significant)");
		Expect(FirstPass.front()[0] == 0u && FirstPass.front()[3] == 0u,
			"M0.C2: the sequence starts at (0, 0, 0, 0)");
		Expect(FirstPass.back()[0] == 2u && FirstPass.back()[3] == 1u,
			"M0.C2: the sequence ends at the all-ones corner (the last axis moves fastest)");
		// The first four candidates differ only in the LAST axis -- the fixed radix order.
		Expect(FirstPass[0][3] == 0u && FirstPass[1][3] == 1u && FirstPass[1][0] == FirstPass[0][0],
			"M0.C2: the last axis is the fastest-moving digit");
	}

	// 鈹€鈹€ C3: single-axis coverage (G5a) and sensitivity (G5b) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::array<bool, 4> AxisSeen{ { false, false, false, false } };
		for (const std::array<std::uint32_t, 4>& Values : FirstPass)
		{
			for (std::size_t Axis = 0; Axis < 4u; ++Axis)
			{
				if (Values[Axis] > 0u)
				{
					AxisSeen[Axis] = true;
				}
			}
		}
		Expect(AxisSeen[0] && AxisSeen[1] && AxisSeen[2] && AxisSeen[3],
			"M0.C3: every axis takes a non-zero value in at least one candidate (G5a coverage)");

		std::size_t FailingAxis = 0;
		const bool bSensitive = SingleAxisSensitivityHolds(
			std::span<const Maho::FAxisDesc>(KFamilyAxes),
			std::span<const Maho::FAxisUsageEntry>(KFamilyUsage), Domain, &FailingAxis);
		if (!bSensitive)
		{
			std::fprintf(stderr, "[M0] single-axis sensitivity FAILED for axis %zu (%s)\n", FailingAxis,
				KFamilyAxes[FailingAxis].Name.data());
		}
		Expect(bSensitive,
			"M0.C3: every CONSUMED axis really changes the emitted output (G5b sensitivity)");

		// The gate must REJECT a table that claims an axis it does not read: this is the assertion that
		// makes "declared Consumed but never read" impossible to ship.
		Expect(!SingleAxisSensitivityHolds(std::span<const Maho::FAxisDesc>(KFamilyAxes),
			std::span<const Maho::FAxisUsageEntry>(KLyingUsage), Domain),
			"M0.C3: the SAME gate rejects a family that declares ShadowFilter consumed but never reads it");

		Expect(Maho::ToString(Maho::EVariantLegalityType::IllegalOnPlatform) ==
			std::string_view("IllegalOnPlatform"),
			"M0.C3: the legality names are stable (they are the test labels and the manifest text)");
	}

	// 鈹€鈹€ C4: the combination upper bound is a declared constant (G8) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Domain.MaxCandidates >= ExpectedSize,
		"M0.C4: the domain declares a static combination bound that its fan-out respects");
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// D. MHSL v1 -- the shader library container
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

/// @brief The fixture's build identity.
inline constexpr std::uint64_t KM0LibraryRevision  = 42ull;
inline constexpr std::uint64_t KM0ToolchainDigest  = 0x926C165CD837D2F9ull;
inline constexpr std::uint32_t KM0CompilerAbi      = 0x01020304u;

/// @brief Builds the canonical single-platform fixture (two blobs, two catalog rows that share an id and
///        differ only in `Stage`, plus a DUPLICATE blob add that must de-duplicate).
[[nodiscard]] inline bool BuildSinglePlatformLibrary(std::vector<std::byte>& OutBytes,
	std::vector<std::uint32_t>& OutComputeBlob, std::vector<std::uint32_t>& OutFragmentBlob,
	FProgramKey& OutComputeKey, FProgramKey& OutFragmentKey, std::uint64_t& OutIdHash,
	std::uint64_t& OutDefinesHash)
{
	OutComputeBlob  = MakeComputeBlob(0x11u);
	OutFragmentBlob = MakeComputeBlob(0x77u);

	OutComputeKey = MakeKey("M0.Library.Compute", EShaderStageType::Compute,
		EShaderPlatformType::Vulkan11, KM0CompilerAbi, KM0ToolchainDigest);
	OutFragmentKey = MakeKey("M0.Library.Fragment", EShaderStageType::Fragment,
		EShaderPlatformType::Vulkan11, KM0CompilerAbi, KM0ToolchainDigest);
	OutIdHash      = ComputeProgramIdHash64(FProgramId::FromLiteral("M0.Library.Shared"));
	OutDefinesHash = ComputeDefinesHash64({});

	FShaderLibraryWriter Writer;
	Writer.Reset(KM0LibraryRevision, KM0ToolchainDigest, KM0CompilerAbi);

	if (!Writer.AddBlob(EShaderPlatformType::Vulkan11, OutComputeKey, EShaderStageType::Compute,
			EShaderProgramEntryType::Builtin,
			std::span<const std::uint32_t>(OutComputeBlob.data(), OutComputeBlob.size())))
	{
		return false;
	}
	if (!Writer.AddBlob(EShaderPlatformType::Vulkan11, OutFragmentKey, EShaderStageType::Fragment,
			EShaderProgramEntryType::Material,
			std::span<const std::uint32_t>(OutFragmentBlob.data(), OutFragmentBlob.size())))
	{
		return false;
	}
	// The SAME key twice: a no-op, and the blob table must still hold exactly two rows.
	if (!Writer.AddBlob(EShaderPlatformType::Vulkan11, OutComputeKey, EShaderStageType::Compute,
			EShaderProgramEntryType::Builtin,
			std::span<const std::uint32_t>(OutComputeBlob.data(), OutComputeBlob.size())))
	{
		return false;
	}
	// The SAME id at two stages: both rows must survive, and the sort key keeps them apart.
	if (!Writer.AddCatalogEntry(EShaderPlatformType::Vulkan11, OutIdHash, OutDefinesHash, OutComputeKey,
			EShaderStageType::Compute))
	{
		return false;
	}
	if (!Writer.AddCatalogEntry(EShaderPlatformType::Vulkan11, OutIdHash, OutDefinesHash, OutFragmentKey,
			EShaderStageType::Fragment))
	{
		return false;
	}
	return Writer.Write(OutBytes);
}

/// @brief Asserts that `Bytes` is REJECTED with exactly `Expected`.
inline void ExpectLibraryRejected(const std::vector<std::byte>& Bytes, std::uint64_t Revision,
	EShaderLibraryLoadErrorType Expected, const char* Label)
{
	FShaderLibraryReader Reader;
	const bool bLoaded = Reader.Load(std::span<const std::byte>(Bytes.data(), Bytes.size()), Revision);
	if (bLoaded)
	{
		std::fprintf(stderr, "[M0] expected %s, but the library LOADED\n", Maho::ToString(Expected));
	}
	else if (Reader.GetLastError() != Expected)
	{
		std::fprintf(stderr, "[M0] expected %s, got %s (%s)\n", Maho::ToString(Expected),
			Maho::ToString(Reader.GetLastError()), Reader.GetLastErrorMessage().c_str());
	}
	Expect(!bLoaded && Reader.GetLastError() == Expected, Label);
}

/// @brief The section's field offsets, restated here so the negative tests read the file the way an audit
///        script would (an INDEPENDENT decoder, not the reader under test).
namespace M0File
{
inline constexpr std::size_t KHeaderBytes   = 64u;
inline constexpr std::size_t KSectionBytes  = 56u;
inline constexpr std::size_t KCatalogBytes  = 40u;
inline constexpr std::size_t KBlobRowBytes  = 32u;

[[nodiscard]] inline std::size_t SectionBase(std::size_t Index) noexcept
{
	return KHeaderBytes + KSectionBytes * Index;
}
[[nodiscard]] inline std::uint32_t CatalogCount(const std::vector<std::byte>& Bytes, std::size_t Index)
{
	return Maho::ShaderLibraryDetail::ReadU32(
		std::span<const std::byte>(Bytes.data(), Bytes.size()), SectionBase(Index) + 8u);
}
[[nodiscard]] inline std::uint64_t CatalogOffset(const std::vector<std::byte>& Bytes, std::size_t Index)
{
	return Maho::ShaderLibraryDetail::ReadU64(
		std::span<const std::byte>(Bytes.data(), Bytes.size()), SectionBase(Index) + 16u);
}
[[nodiscard]] inline std::uint64_t BlobOffset(const std::vector<std::byte>& Bytes, std::size_t Index)
{
	return Maho::ShaderLibraryDetail::ReadU64(
		std::span<const std::byte>(Bytes.data(), Bytes.size()), SectionBase(Index) + 32u);
}
[[nodiscard]] inline std::uint64_t BlobBytesValue(const std::vector<std::byte>& Bytes, std::size_t Index)
{
	return Maho::ShaderLibraryDetail::ReadU64(
		std::span<const std::byte>(Bytes.data(), Bytes.size()), SectionBase(Index) + 40u);
}
} // namespace M0File

inline void RunM0ShaderLibraryFormatTests()
{
	static_assert(Maho::KShaderLibraryHeaderBytes == 64u, "the MHSL header is 64 bytes");
	static_assert(Maho::KShaderLibrarySectionBytes == 56u, "the MHSL platform section is 56 bytes");
	static_assert(Maho::KShaderLibraryCatalogEntryBytes == 40u,
		"the MHSL catalog entry is 40 bytes (Stage stored EXPLICITLY, contract 搂2.2)");
	static_assert(Maho::KShaderLibraryBlobEntryBytes == 32u, "the MHSL blob entry is 32 bytes");

	std::vector<std::byte> Bytes;
	std::vector<std::uint32_t> ComputeBlob;
	std::vector<std::uint32_t> FragmentBlob;
	FProgramKey ComputeKey{};
	FProgramKey FragmentKey{};
	std::uint64_t IdHash = 0;
	std::uint64_t DefinesHash = 0;
	const bool bBuilt = BuildSinglePlatformLibrary(Bytes, ComputeBlob, FragmentBlob, ComputeKey,
		FragmentKey, IdHash, DefinesHash);
	Expect(bBuilt, "M0.D1: the writer produced a MHSL image");
	if (!bBuilt)
	{
		return;
	}

	// 鈹€鈹€ D1: shape 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Bytes.size() == M0File::KHeaderBytes + M0File::KSectionBytes
			+ 2u * M0File::KCatalogBytes + 2u * M0File::KBlobRowBytes
			+ (ComputeBlob.size() + FragmentBlob.size()) * 4u,
		"M0.D1: the image is exactly header + section + 2 catalog + 2 blob rows + payload");
	Expect(Maho::ShaderLibraryDetail::ReadU32(
			std::span<const std::byte>(Bytes.data(), Bytes.size()), 0u) == Maho::KShaderLibraryMagic,
		"M0.D1: the image starts with the 'MHSL' magic");

	// 鈹€鈹€ D2: round trip, the 40-byte catalog carrying Stage, and blob de-duplication 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	FShaderLibraryReader Reader;
	Expect(Reader.Load(std::span<const std::byte>(Bytes.data(), Bytes.size()), KM0LibraryRevision),
		"M0.D2: the reader accepted the writer's image");
	Expect(Reader.GetHeader().ShaderRevision == KM0LibraryRevision
			&& Reader.GetHeader().ToolchainDigest64 == KM0ToolchainDigest
			&& Reader.GetHeader().CompilerAbi == KM0CompilerAbi,
		"M0.D2: the build identity survives the round trip");
	Expect(Reader.GetPlatformCount() == 1u, "M0.D2: one platform section");
	Expect(Reader.GetBlobEntries(EShaderPlatformType::Vulkan11).size() == 2u,
		"M0.D2: adding the same key twice still yields exactly TWO blob rows (automatic de-duplication)");
	Expect(Reader.GetCatalog(EShaderPlatformType::Vulkan11).size() == 2u,
		"M0.D2: the same id at two STAGES yields two catalog rows");

	const auto CatalogRows = Reader.GetCatalog(EShaderPlatformType::Vulkan11);
	Expect(CatalogRows.size() == 2u && CatalogRows[0].IdHash == CatalogRows[1].IdHash
			&& CatalogRows[0].Stage != CatalogRows[1].Stage && CatalogRows[0].Key != CatalogRows[1].Key,
		"M0.D2: the two rows share an IdHash and differ in the EXPLICIT Stage (F7's hole is closed)");

	FProgramKey Resolved{};
	Expect(Reader.Resolve(IdHash, EShaderStageType::Compute, DefinesHash, EShaderPlatformType::Vulkan11,
			Resolved) && Resolved == ComputeKey,
		"M0.D2: Resolve(Compute) returns the compute key");
	Expect(Reader.Resolve(IdHash, EShaderStageType::Fragment, DefinesHash, EShaderPlatformType::Vulkan11,
			Resolved) && Resolved == FragmentKey,
		"M0.D2: Resolve(Fragment) returns the FRAGMENT key -- the stage really disambiguates");
	Expect(!Reader.Resolve(IdHash, EShaderStageType::Vertex, DefinesHash, EShaderPlatformType::Vulkan11,
			Resolved),
		"M0.D2: Resolve(Vertex) misses (the id was never baked for that stage)");

	std::span<const std::uint32_t> Words;
	Expect(Reader.Acquire(ComputeKey, EShaderPlatformType::Vulkan11, Words)
			&& Words.size() == ComputeBlob.size()
			&& std::equal(Words.begin(), Words.end(), ComputeBlob.begin()),
		"M0.D2: Acquire returns the compute blob byte for byte");
	Expect(Words.data() != ComputeBlob.data(),
		"M0.D2: Acquire hands out a view into the READER's payload buffer (no aliasing of the caller's)");
	Expect(Reader.Acquire(FragmentKey, EShaderPlatformType::Vulkan11, Words)
			&& Words.size() == FragmentBlob.size()
			&& std::equal(Words.begin(), Words.end(), FragmentBlob.begin()),
		"M0.D2: Acquire returns the fragment blob byte for byte");
	Expect(!Reader.Acquire(MakeKey("M0.Never.Baked", EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KM0CompilerAbi, KM0ToolchainDigest),
			EShaderPlatformType::Vulkan11, Words),
		"M0.D2: Acquire misses for a key that was never baked");

	// 鈹€鈹€ D3: determinism -- two INDEPENDENT writes are byte-identical 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		std::vector<std::byte> Again;
		std::vector<std::uint32_t> ComputeBlob2;
		std::vector<std::uint32_t> FragmentBlob2;
		FProgramKey ComputeKey2{};
		FProgramKey FragmentKey2{};
		std::uint64_t IdHash2 = 0;
		std::uint64_t DefinesHash2 = 0;
		const bool bRebuilt = BuildSinglePlatformLibrary(Again, ComputeBlob2, FragmentBlob2, ComputeKey2,
			FragmentKey2, IdHash2, DefinesHash2);
		Expect(bRebuilt && Again.size() == Bytes.size()
				&& std::equal(Again.begin(), Again.end(), Bytes.begin()),
			"M0.D3: two independent writes are byte-for-byte identical (deterministic ordering, no time, "
			"no path, no pointer)");
	}

	// 鈹€鈹€ D4: multi-platform 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const FProgramKey Vulkan12Key = MakeKey("M0.Library.Compute", EShaderStageType::Compute,
			EShaderPlatformType::Vulkan12, KM0CompilerAbi, KM0ToolchainDigest);
		const std::vector<std::uint32_t> Vulkan12Blob = MakeComputeBlob(0x99u);

		FShaderLibraryWriter Writer;
		Writer.Reset(KM0LibraryRevision, KM0ToolchainDigest, KM0CompilerAbi);
		(void)Writer.AddBlob(EShaderPlatformType::Vulkan12, Vulkan12Key, EShaderStageType::Compute,
			EShaderProgramEntryType::Builtin,
			std::span<const std::uint32_t>(Vulkan12Blob.data(), Vulkan12Blob.size()));
		(void)Writer.AddCatalogEntry(EShaderPlatformType::Vulkan12, IdHash, DefinesHash, Vulkan12Key,
			EShaderStageType::Compute);
		(void)Writer.AddBlob(EShaderPlatformType::Vulkan11, ComputeKey, EShaderStageType::Compute,
			EShaderProgramEntryType::Builtin,
			std::span<const std::uint32_t>(ComputeBlob.data(), ComputeBlob.size()));
		(void)Writer.AddCatalogEntry(EShaderPlatformType::Vulkan11, IdHash, DefinesHash, ComputeKey,
			EShaderStageType::Compute);

		std::vector<std::byte> MultiBytes;
		Expect(Writer.Write(MultiBytes), "M0.D4: the writer produced a two-platform image");

		FShaderLibraryReader MultiReader;
		Expect(MultiReader.Load(std::span<const std::byte>(MultiBytes.data(), MultiBytes.size()),
				KM0LibraryRevision) && MultiReader.GetPlatformCount() == 2u,
			"M0.D4: both platform sections round-trip");
		FProgramKey MultiKey{};
		Expect(MultiReader.Resolve(IdHash, EShaderStageType::Compute, DefinesHash,
				EShaderPlatformType::Vulkan11, MultiKey) && MultiKey == ComputeKey,
			"M0.D4: the Vulkan11 row resolves to the Vulkan11 key");
		Expect(MultiReader.Resolve(IdHash, EShaderStageType::Compute, DefinesHash,
				EShaderPlatformType::Vulkan12, MultiKey) && MultiKey == Vulkan12Key,
			"M0.D4: the Vulkan12 row resolves to a DIFFERENT key (the platform is part of the key)");
	}

	// 鈹€鈹€ D5: SEVEN distinct corruptions, SEVEN distinct error codes 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		// 1) bad magic
		std::vector<std::byte> Corrupt = Bytes;
		Corrupt[0] = static_cast<std::byte>(0x00u);
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision, EShaderLibraryLoadErrorType::BadMagic,
			"M0.D5.1: a broken 'MHSL' magic is refused as BadMagic");

		// 2) bad version
		Corrupt = Bytes;
		Maho::ShaderLibraryDetail::WriteU16(std::span<std::byte>(Corrupt.data(), Corrupt.size()), 4u,
			99u);
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision,
			EShaderLibraryLoadErrorType::UnsupportedVersion,
			"M0.D5.2: an unknown container version is refused as UnsupportedVersion");

		// 3) truncation
		Corrupt = Bytes;
		Corrupt.resize(Corrupt.size() - 8u);
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision,
			EShaderLibraryLoadErrorType::TotalBytesMismatch,
			"M0.D5.3: a truncated image is refused as TotalBytesMismatch");

		// 4) tampered header (the platform count, which the header checksum covers)
		Corrupt = Bytes;
		Maho::ShaderLibraryDetail::WriteU32(std::span<std::byte>(Corrupt.data(), Corrupt.size()), 8u, 2u);
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision,
			EShaderLibraryLoadErrorType::HeaderHashMismatch,
			"M0.D5.4: a tampered header byte is refused as HeaderHashMismatch");

		// 5) tampered BLOB PAYLOAD -- the section checksum covers the payload, so a flipped word inside a
		//    SPIR-V module is a load error rather than a silently-wrong shader.
		Corrupt = Bytes;
		{
			const std::uint64_t PayloadOffset = M0File::BlobOffset(Corrupt, 0u);
			Expect(PayloadOffset > 0u && PayloadOffset + 8u < Corrupt.size(),
				"M0.D5.5: the fixture's blob region is inside the image");
			Corrupt[static_cast<std::size_t>(PayloadOffset) + 4u] =
				static_cast<std::byte>(0xFFu);
		}
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision,
			EShaderLibraryLoadErrorType::SectionHashMismatch,
			"M0.D5.5: a flipped byte inside a SPIR-V blob is refused as SectionHashMismatch");

		// 6) out-of-order catalog: swap the two rows. The catalog region is NOT covered by the section
		//    checksum, so this isolates the ordering rule.
		Corrupt = Bytes;
		{
			const std::uint64_t CatalogBegin = M0File::CatalogOffset(Corrupt, 0u);
			Expect(M0File::CatalogCount(Corrupt, 0u) == 2u,
				"M0.D5.6: the fixture has two catalog rows to swap");
			std::vector<std::byte> FirstRow(M0File::KCatalogBytes);
			std::vector<std::byte> SecondRow(M0File::KCatalogBytes);
			for (std::size_t Index = 0; Index < M0File::KCatalogBytes; ++Index)
			{
				FirstRow[Index]  = Corrupt[static_cast<std::size_t>(CatalogBegin) + Index];
				SecondRow[Index] = Corrupt[static_cast<std::size_t>(CatalogBegin)
					+ M0File::KCatalogBytes + Index];
			}
			for (std::size_t Index = 0; Index < M0File::KCatalogBytes; ++Index)
			{
				Corrupt[static_cast<std::size_t>(CatalogBegin) + Index] = SecondRow[Index];
				Corrupt[static_cast<std::size_t>(CatalogBegin) + M0File::KCatalogBytes + Index] =
					FirstRow[Index];
			}
		}
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision, EShaderLibraryLoadErrorType::CatalogOrder,
			"M0.D5.6: out-of-order catalog rows are refused as CatalogOrder");

		// 7) out-of-range offset: point the catalog past the end of the image. The section checksum is
		//    recomputed so this really tests the RANGE rule rather than the checksum.
		Corrupt = Bytes;
		{
			auto Image = std::span<std::byte>(Corrupt.data(), Corrupt.size());
			Maho::ShaderLibraryDetail::WriteU64(Image, M0File::SectionBase(0u) + 16u,
				static_cast<std::uint64_t>(Corrupt.size()) + 4096u);
			const std::uint64_t NewHash = Maho::ShaderLibraryDetail::Hash64OfSectionAndBlobs(
				std::span<const std::byte>(Corrupt.data(), Corrupt.size()),
				M0File::SectionBase(0u), M0File::BlobOffset(Corrupt, 0u),
				M0File::BlobBytesValue(Corrupt, 0u));
			Maho::ShaderLibraryDetail::WriteU64(Image, M0File::SectionBase(0u) + 48u, NewHash);
		}
		ExpectLibraryRejected(Corrupt, KM0LibraryRevision,
			EShaderLibraryLoadErrorType::CatalogOutOfRange,
			"M0.D5.7: a catalog offset past the end of the image is refused as CatalogOutOfRange, even "
			"with a recomputed section checksum");

		// 8) revision mismatch (the "library baked for another source revision" case)
		FShaderLibraryReader RevisionReader;
		Expect(!RevisionReader.Load(std::span<const std::byte>(Bytes.data(), Bytes.size()),
				KM0LibraryRevision + 1u),
			"M0.D5.8: a library baked for a DIFFERENT shader revision is refused");
	}

	// 鈹€鈹€ D6: the SERVICE-level path (load / resolve / acquire through the plugin) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 4> Batch{ "Paths", "Config", "Log", "ShaderProgram" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("ShaderProgram"),
			"M0.D6: ShaderProgram.dll installs with only the leaf modules it declares");
		IShaderProgramLibrary* Library = Maho::GetShaderProgramLibrary();
		Expect(Library != nullptr, "M0.D6: IShaderProgramLibrary resolved anonymously (zero .lib link)");
		if (Library == nullptr)
		{
			Modules.UninstallAll();
			return;
		}

		std::string LoadError;
		Expect(!Library->IsLibraryLoaded(), "M0.D6: no library is loaded before LoadLibrary");
		Expect(Library->LoadLibraryFromBytes(std::span<const std::byte>(Bytes.data(), Bytes.size()),
				KM0LibraryRevision, &LoadError) && Library->IsLibraryLoaded(),
			"M0.D6: the service loaded the writer's MHSL image");
		Expect(LoadError.empty(), "M0.D6: a successful load reports no error");

		const FShaderLibraryStats Before = Library->GetStats();
		FProgramKey ServiceKey{};
		Expect(Library->Resolve(FProgramId::FromLiteral("M0.Library.Shared"), EShaderStageType::Compute,
				{}, EShaderPlatformType::Vulkan11, ServiceKey) && ServiceKey == ComputeKey,
			"M0.D6: the service Resolve maps (id, stage, defines, platform) to the baked key");

		std::vector<std::uint32_t> BakedWords;
		Expect(Library->AcquireProgram(FProgramId::FromLiteral("M0.Library.Shared"),
				EShaderStageType::Compute, {}, EShaderPlatformType::Vulkan11, BakedWords, ServiceKey,
				&LoadError) && BakedWords.size() == ComputeBlob.size()
				&& BakedWords.back() == ComputeBlob.back(),
			"M0.D6: AcquireProgram returned the BAKED module with no compiler installed at all");
		Expect(Library->GetStats().CatalogHits >= Before.CatalogHits + 1u
				&& Library->GetStats().BlobHits >= Before.BlobHits + 1u,
			"M0.D6: the catalog / blob hit counters advanced");

		Library->UnloadLibrary();
		Expect(!Library->IsLibraryLoaded(), "M0.D6: UnloadLibrary drops the library");
		Expect(!Library->Resolve(FProgramId::FromLiteral("M0.Library.Shared"), EShaderStageType::Compute,
				{}, EShaderPlatformType::Vulkan11, ServiceKey),
			"M0.D6: Resolve misses once the library is unloaded");
		Modules.UninstallAll();
	}
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// E. ShaderProgramCacheCore -- LRU / in-flight / ShaderDDC
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

inline void RunM0ShaderProgramCacheTests()
{
	using Maho::ShaderCompiler::FShaderProgramCacheConfig;
	using Maho::ShaderCompiler::FShaderProgramCacheCore;

	constexpr std::uint64_t KToolchain = 0x926C165CD837D2F9ull;
	constexpr std::uint32_t KAbi       = 0x01020304u;
	constexpr std::size_t KWordsPerProgram = 32u;
	const std::size_t KBytesPerProgram = KWordsPerProgram * 4u;

	const auto MakeSource = [](int Index)
	{
		return std::string("#version 450\n// M0 cache fixture ") + std::to_string(Index) + "\nvoid main() {}\n";
	};

	// The compile callback: counts invocations and produces a deterministic word list. The counter lives
// behind a `shared_ptr` so the functor stays COPYABLE into `FCompileFn` while still being safe to call
// from the eight threads of `M0.E6`.
	struct FCompileCounter
	{
		std::shared_ptr<std::atomic<int>> Calls = std::make_shared<std::atomic<int>>(0);

		[[nodiscard]] int Count() const noexcept { return Calls->load(std::memory_order_relaxed); }

		[[nodiscard]] bool operator()(const FProgramKey& Key, std::vector<std::uint32_t>& OutWords,
			std::string& OutDiagnostic) const
		{
			Calls->fetch_add(1, std::memory_order_relaxed);
			OutWords.assign(KWordsPerProgram, 0x07230203u);
			OutWords[1] = static_cast<std::uint32_t>(Key.High & 0xFFFFFFFFu);
			OutDiagnostic.clear();
			return true;
		}
	};

	// 鈹€鈹€ E1: a memory hit does not compile twice 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FShaderProgramCacheConfig Config;
		Config.MaxMemoryBytes    = 1u << 20u;
		Config.bEnableDiskLayer  = false;
		Config.ToolchainDigest64 = KToolchain;
		Config.CompilerAbi       = KAbi;
		FShaderProgramCacheCore Cache(Config);

		const FProgramKey Key = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(0));

		FCompileCounter Counter;
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
		Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
				Words, &Diagnostic) && Words.size() == KWordsPerProgram,
			"M0.E1: the first request compiles and returns the words");
		Expect(Counter.Count() == 1 && Cache.GetStats().Compiles == 1u,
			"M0.E1: exactly one compile happened");

		Words.clear();
		Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
				Words, &Diagnostic) && Words.size() == KWordsPerProgram,
			"M0.E1: the second request is served");
		Expect(Counter.Count() == 1 && Cache.GetStats().MemoryHits == 1u,
			"M0.E1: the second request was a MEMORY HIT (the compile callback did not run again)");
	}

	// 鈹€鈹€ E2: exact LRU eviction accounting 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		FShaderProgramCacheConfig Config;
		// Room for exactly two payloads.
		Config.MaxMemoryBytes    = KBytesPerProgram * 2u;
		Config.bEnableDiskLayer  = false;
		Config.ToolchainDigest64 = KToolchain;
		Config.CompilerAbi       = KAbi;
		FShaderProgramCacheCore Cache(Config);

		FCompileCounter Counter;
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
		for (int Index = 0; Index < 3; ++Index)
		{
			const FProgramKey Key = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(100 + Index));
			(void)Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11,
				Counter, Words, &Diagnostic);
		}
		Expect(Cache.GetEntryCount() == 2u && Cache.GetCachedBytes() == KBytesPerProgram * 2u,
			"M0.E2: three payloads into a two-payload budget leaves exactly two resident");
		Expect(Cache.GetStats().Evictions == 1u,
			"M0.E2: exactly ONE eviction happened (not zero, not three)");

		// The MOST RECENTLY used entries survived: key #1 and #2, not #0.
		const FProgramKey First = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(100));
		const FProgramKey Third = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(102));
		const int CompilesBefore = Counter.Count();
		(void)Cache.GetOrCompile(Third, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
			Words, &Diagnostic);
		Expect(Counter.Count() == CompilesBefore,
			"M0.E2: the newest entry is still a hit");
		(void)Cache.GetOrCompile(First, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
			Words, &Diagnostic);
		Expect(Counter.Count() == CompilesBefore + 1,
			"M0.E2: the EVICTED (oldest) entry has to be recompiled -- LRU, not FIFO / random");
	}

	// 鈹€鈹€ E3..E5: the /Saved/ShaderDDC layer, through a real VFS memory mount 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		Maho::FModuleManager Modules;
		Modules.SetShadowCopyEnabled(true);
		const std::array<std::string_view, 4> Batch{ "Paths", "Config", "Log", "VFS" };
		Expect(Modules.InstallBatch(Batch) && Modules.IsInstalled("VFS"),
			"M0.E3: VFS.dll installs (the ShaderDDC's optional storage layer)");
		Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
		Expect(Vfs != nullptr, "M0.E3: IVirtualFileSystem resolved anonymously");
		if (Vfs == nullptr)
		{
			Modules.UninstallAll();
			return;
		}

		// Mount the DDC directory itself as the memory root, so a key's path is `<32-hex>.mspirv`.
		const Maho::FVFSMountHandle Mount =
			Vfs->MountMemory(Maho::ShaderCompiler::KShaderDdcDirectory, 0);
		Expect(Mount.IsValid(), "M0.E3: a memory mount was created over /Saved/ShaderDDC");

		FShaderProgramCacheConfig Config;
		Config.MaxMemoryBytes    = 1u << 20u;
		Config.bEnableDiskLayer  = true;
		Config.DiskDirectory     = std::string(Maho::ShaderCompiler::KShaderDdcDirectory);
		Config.ToolchainDigest64 = KToolchain;
		Config.CompilerAbi       = KAbi;
		FShaderProgramCacheCore Cache(Config);

		const FProgramKey Key = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(200));
		const std::string Path = Maho::ShaderCompiler::GetShaderDdcPath(Config.DiskDirectory, Key);

		FCompileCounter Counter;
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
		Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
				Words, &Diagnostic) && Counter.Count() == 1,
			"M0.E3: a cold request compiles");
		Expect(Vfs->Exists(Path), "M0.E3: the compiled module was written to /Saved/ShaderDDC");
		Expect(Cache.GetStats().DiskWrites == 1u, "M0.E3: exactly one .mspirv file was written");

		// A cold PROCESS would start with an empty memory LRU: simulate that, and the disk layer must
		// answer without a compile.
		Cache.ClearMemory();
		Words.clear();
		Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11, Counter,
				Words, &Diagnostic) && Words.size() == KWordsPerProgram,
			"M0.E3: after ClearMemory the request is served again");
		Expect(Counter.Count() == 1 && Cache.GetStats().DiskHits == 1u,
			"M0.E3: it was a DISK HIT -- the compile callback did not run a second time");

		// 鈹€鈹€ E4: a tampered .mspirv self-heals (never served, recompiled, overwritten) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		{
			std::vector<std::byte> Raw;
			Expect(Vfs->ReadFile(Path, Raw) && Raw.size() > 64u,
				"M0.E4: the .mspirv file is readable and carries a header");
			Raw[Raw.size() - 4u] = static_cast<std::byte>(0xABu);
			Expect(Vfs->WriteFile(Path, std::span<const std::byte>(Raw.data(), Raw.size())),
				"M0.E4: the test corrupted the payload on purpose");

			Cache.ClearMemory();
			const int CompilesBefore = Counter.Count();
			Words.clear();
			Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11,
					Counter, Words, &Diagnostic) && Words.size() == KWordsPerProgram,
				"M0.E4: the corrupted entry still produced the module (by recompiling it)");
			Expect(Counter.Count() == CompilesBefore + 1,
				"M0.E4: the corrupt blob was NOT served -- the compile ran again");
			Expect(Cache.GetStats().InvalidBlobs == 1u,
				"M0.E4: the rejection was counted as an invalid blob");
			Expect(Cache.GetStats().DiskWrites == 2u,
				"M0.E4: the self-healed module was written back over the corrupt file");

			// ... and the healed file is a HIT again.
			Cache.ClearMemory();
			Words.clear();
			const int CompilesAfterHeal = Counter.Count();
			Expect(Cache.GetOrCompile(Key, EShaderStageType::Compute, EShaderPlatformType::Vulkan11,
					Counter, Words, &Diagnostic) && Counter.Count() == CompilesAfterHeal,
				"M0.E4: the healed .mspirv is a disk hit again");
		}

		// 鈹€鈹€ E5: a FAILED compile is never persisted 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		{
			const FProgramKey FailureKey = Maho::ShaderCompiler::ComputeProgramKey(
				EShaderStageType::Fragment, EShaderPlatformType::Vulkan11, KAbi, KToolchain,
				MakeSource(300));
			const std::string FailurePath =
				Maho::ShaderCompiler::GetShaderDdcPath(Config.DiskDirectory, FailureKey);

			const auto Failing = [](const FProgramKey&, std::vector<std::uint32_t>& OutWords,
				std::string& OutDiagnostic) -> bool
			{
				OutWords.clear();
				OutDiagnostic = "M0.E5: the fixture compiler refuses this source";
				return false;
			};

			Words.clear();
			Expect(!Cache.GetOrCompile(FailureKey, EShaderStageType::Fragment,
					EShaderPlatformType::Vulkan11, Failing, Words, &Diagnostic)
					&& Words.empty() && !Diagnostic.empty(),
				"M0.E5: a refused compile reports failure, empty words and the diagnostic");
			Expect(!Vfs->Exists(FailurePath),
				"M0.E5: the FAILED compile was not written to /Saved/ShaderDDC (a cache cannot remember a "
				"failure)");

			// The same key with a WORKING compiler must compile again, not read a poisoned entry.
			const int CompilesBefore = Counter.Count();
			Expect(Cache.GetOrCompile(FailureKey, EShaderStageType::Fragment,
					EShaderPlatformType::Vulkan11, Counter, Words, &Diagnostic)
					&& Counter.Count() == CompilesBefore + 1,
				"M0.E5: the key is still a miss afterwards, so it compiles once the compiler works");
			Expect(Vfs->Exists(FailurePath), "M0.E5: the successful retry IS cached");
		}

		// 鈹€鈹€ E6: eight threads, one key, exactly ONE compile (in-flight de-duplication) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		{
			FShaderProgramCacheConfig ParallelConfig = Config;
			ParallelConfig.bEnableDiskLayer = false;
			FShaderProgramCacheCore ParallelCache(ParallelConfig);

			const FProgramKey ParallelKey = Maho::ShaderCompiler::ComputeProgramKey(
				EShaderStageType::Compute, EShaderPlatformType::Vulkan11, KAbi, KToolchain,
				MakeSource(400));

			std::atomic<int> Compiles{ 0 };
			const auto SlowCompile = [&Compiles](const FProgramKey& Key,
				std::vector<std::uint32_t>& OutWords, std::string& OutDiagnostic) -> bool
			{
				Compiles.fetch_add(1, std::memory_order_relaxed);
				// Long enough that every worker is inside GetOrCompile while the owner works.
				std::this_thread::sleep_for(std::chrono::milliseconds(60));
				OutWords.assign(KWordsPerProgram, 0x07230203u);
				OutWords[1] = static_cast<std::uint32_t>(Key.Low & 0xFFFFFFFFu);
				OutDiagnostic.clear();
				return true;
			};

			constexpr int KThreads = 8;
			std::array<std::thread, KThreads> Workers;
			std::array<std::atomic<int>, KThreads> Succeeded{};
			for (int Index = 0; Index < KThreads; ++Index)
			{
				Succeeded[Index].store(0);
			}
			for (int Index = 0; Index < KThreads; ++Index)
			{
				Workers[Index] = std::thread([&ParallelCache, &ParallelKey, &SlowCompile, &Succeeded,
					Index]()
				{
					std::vector<std::uint32_t> LocalWords;
					std::string LocalDiagnostic;
					if (ParallelCache.GetOrCompile(ParallelKey, EShaderStageType::Compute,
							EShaderPlatformType::Vulkan11, SlowCompile, LocalWords, &LocalDiagnostic)
						&& LocalWords.size() == KWordsPerProgram)
					{
						Succeeded[Index].store(1);
					}
				});
			}
			for (std::thread& Worker : Workers)
			{
				Worker.join();
			}

			int SuccessCount = 0;
			for (int Index = 0; Index < KThreads; ++Index)
			{
				SuccessCount += Succeeded[Index].load();
			}
			Expect(SuccessCount == KThreads,
				"M0.E6: every one of the eight concurrent callers received the module");
			Expect(Compiles.load() == 1,
				"M0.E6: they produced exactly ONE compile (in-flight de-duplication)");
			// Every caller is accounted for exactly once: the owner by the compile, and each of the other
			// seven either as an in-flight WAITER (it arrived while the owner was compiling) or as a memory
			// hit (it arrived after the result was published). The partition is exact, so this assertion
			// does not depend on thread scheduling.
			const FShaderCompilerCacheStats ParallelStats = ParallelCache.GetStats();
			Expect(ParallelStats.InFlightWaits
					+ ParallelStats.MemoryHits == static_cast<std::uint64_t>(KThreads - 1),
				"M0.E6: the other seven callers are partitioned into in-flight waits + memory hits");
			Expect(ParallelStats.InFlightWaits >= 1u,
				"M0.E6: at least one caller really WAITED on the condition variable (the dedup path ran)");
		}

		(void)Vfs->Unmount(Mount);
		Modules.UninstallAll();
	}

	// 鈹€鈹€ E7: the toolchain / ABI identity is part of every key 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	{
		const FProgramKey Baseline = Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, KAbi, KToolchain, MakeSource(500));
		Expect(Baseline != Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, KAbi, KToolchain + 1ull, MakeSource(500)),
			"M0.E7: the toolchain digest is part of the key (an SDK upgrade invalidates the DDC)");
		Expect(Baseline != Maho::ShaderCompiler::ComputeProgramKey(EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, KAbi + 1u, KToolchain, MakeSource(500)),
			"M0.E7: the compiler ABI is part of the key (a changed option set invalidates the DDC)");
	}
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// F. The anonymous DLL integration -- the real GLSL -> SPIR-V round trip
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

inline void RunM0ShaderProgramIntegrationTests()
{
	Maho::FModuleManager Modules;
	Modules.SetShadowCopyEnabled(true);

	Expect(Maho::GetShaderProgramLibrary() == nullptr,
		"M0.F1: no IShaderProgramLibrary exists before ShaderProgram.dll is installed");

	const std::array<std::string_view, 4> LibraryBatch{ "Paths", "Config", "Log", "ShaderProgram" };
	Expect(Modules.InstallBatch(LibraryBatch) && Modules.IsInstalled("ShaderProgram"),
		"M0.F1: ShaderProgram.dll installed anonymously (zero .lib import)");
	IShaderProgramLibrary* Library = Maho::GetShaderProgramLibrary();
	Expect(Library != nullptr, "M0.F1: IShaderProgramLibrary resolved across the DLL boundary");
	if (Library == nullptr)
	{
		Modules.UninstallAll();
		return;
	}

	Expect(!Library->HasFallbackCompiler(),
		"M0.F1: no fallback compiler is registered (ShaderProgram has no compiler dependency)");

	constexpr std::string_view KComputeGlsl =
		"#version 450\n"
		"layout(local_size_x = 64) in;\n"
		"layout(binding = 0) buffer M0Output { uint Values[]; } Output;\n"
		"void main()\n"
		"{\n"
		"    Output.Values[gl_GlobalInvocationID.x] = gl_GlobalInvocationID.x * 2u;\n"
		"}\n";

	// A process without the compiler must REFUSE cleanly, not crash and not silently succeed.
	{
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
		Expect(!Library->CompileGlslViaFallback(KComputeGlsl, EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, "M0.NoCompiler", Words, Diagnostic)
				&& Words.empty() && !Diagnostic.empty(),
			"M0.F1: without a compiler the library returns false, clears the words and explains why");
	}

	// 鈹€鈹€ F2: install the compiler; its Startup() must REVERSE-REGISTER itself 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Maho::GetShaderProgramCompiler() == nullptr,
		"M0.F2: no IShaderProgramCompiler exists before the compiler DLL is installed");
	const std::array<std::string_view, 1> CompilerBatch{ "ShaderProgramCompiler" };
	Expect(Modules.InstallBatch(CompilerBatch) && Modules.IsInstalled("ShaderProgramCompiler"),
		"M0.F2: ShaderProgramCompiler.dll installed anonymously");
	IShaderProgramCompiler* Compiler = Maho::GetShaderProgramCompiler();
	Expect(Compiler != nullptr, "M0.F2: IShaderProgramCompiler resolved across the DLL boundary");
	Expect(Library->HasFallbackCompiler(),
		"M0.F2: the compiler's Startup() registered it INTO the shader library (dependency inversion)");
	Expect(Compiler != nullptr && Compiler->GetToolchainDigest64() != 0u,
		"M0.F2: CMake injected a real MAHO_SHADERC_TOOLCHAIN_DIGEST64 (a zero digest would mean the "
		"configure-time fingerprint never reached the translation unit)");
	Expect(Compiler != nullptr && Compiler->GetCompilerAbi() != 0u,
		"M0.F2: the compiler ABI is a non-zero identity");

	// 鈹€鈹€ F3: a REAL GLSL 450 compute shader -> SPIR-V 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	std::vector<std::uint32_t> Spirv;
	std::string Diagnostic;
	Expect(Library->CompileGlslViaFallback(KComputeGlsl, EShaderStageType::Compute,
			EShaderPlatformType::Vulkan11, "M0.Probe", Spirv, Diagnostic) && Spirv.size() >= 5u,
		"M0.F3: the real GLSL 450 compute shader compiled through the reverse-registered fallback");
	Expect(Spirv.size() >= 5u && Spirv[0] == 0x07230203u,
		"M0.F3: the produced module starts with the SPIR-V magic 0x07230203");
	Expect(Diagnostic.empty(), "M0.F3: a successful compile leaves the diagnostic empty");

	// 鈹€鈹€ F4: the second identical request is a cache hit 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	if (Compiler != nullptr)
	{
		const FShaderCompilerCacheStats AfterFirst = Compiler->GetCacheStats();
		std::vector<std::uint32_t> Again;
		std::string AgainDiagnostic;
		Expect(Library->CompileGlslViaFallback(KComputeGlsl, EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, "M0.Probe", Again, AgainDiagnostic)
				&& Again.size() == Spirv.size(),
			"M0.F4: the second identical request compiled/replayed to the same module");
		const FShaderCompilerCacheStats AfterSecond = Compiler->GetCacheStats();
		Expect(AfterSecond.Compiles == AfterFirst.Compiles,
			"M0.F4: the second request did NOT invoke shaderc again (the ShaderDDC answered it)");
		Expect(AfterSecond.MemoryHits > AfterFirst.MemoryHits
				|| AfterSecond.DiskHits > AfterFirst.DiskHits,
			"M0.F4: the hit was counted (memory LRU or the /Saved/ShaderDDC layer)");

		// A DIFFERENT source must be a DIFFERENT key and a different module.
		std::vector<std::uint32_t> Other;
		std::string OtherDiagnostic;
		Expect(Library->CompileGlslViaFallback(
				"#version 450\nlayout(local_size_x = 32) in;\nvoid main() {}\n",
				EShaderStageType::Compute, EShaderPlatformType::Vulkan11, "M0.Probe.Other", Other,
				OtherDiagnostic) && Other.size() >= 5u && Other.size() != Spirv.size(),
			"M0.F4: a different source produces a different module");
		Expect(Compiler->GetCacheStats().Compiles > AfterSecond.Compiles,
			"M0.F4: ... and it did require a compile (no false hit)");
	}

	// 鈹€鈹€ F5: id-only resolution of an UNREGISTERED id is refused with a readable reason 鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// Since M1-Core the refusal is no longer "there is no catalog mechanism": the registry exists and is
	// populated (F5b proves it), so the only honest reason left is that THIS id was never registered.
	{
		std::vector<std::uint32_t> Words;
		std::string IdDiagnostic;
		FProgramKey Key{};
		Expect(!Library->AcquireProgram(FProgramId::FromLiteral("GPUDriven.Cull"),
				EShaderStageType::Compute, {}, EShaderPlatformType::Vulkan11, Words, Key, &IdDiagnostic)
				&& !IdDiagnostic.empty(),
			"M0.F5: AcquireProgram for an id no catalog registered fails with a diagnostic (no silent "
			"success)");
	}

	// 鈹€鈹€ F5b: the ShaderCatalog is LIVE -- a REGISTERED id assembles and compiles end to end 鈹€鈹€鈹€
	//
	// This block is the M1-Core deliverable in assertions. The chain it proves is the whole mechanism:
	//
	//   maho_register_shader_catalog (configure time)
	//     -> RegisterEngineShaderCatalogs.generated.cpp (build time)
	//     -> RegisterAllEngineShaderCatalogs in ShaderProgramCompiler::Startup()
	//     -> Registry.Find(Id, Stage)
	//     -> Entry.Assemble() = AssembleShaderProgram(KGpuSkinComputeProgramDesc)
	//     -> CompileGlsl -> ShaderDDC content key -> LRU / shaderc -> SPIR-V
	{
		const IShaderProgramRegistry* Registry =
			Compiler != nullptr ? Compiler->GetProgramRegistry() : nullptr;
		Expect(Registry != nullptr,
			"M0.F5b: IShaderProgramCompiler::GetProgramRegistry() is non-null (the cook enumerates it)");
		Expect(Registry != nullptr && Registry->GetRegisteredCount() >= 1u,
			"M0.F5b: the generated RegisterAllEngineShaderCatalogs filled the registry during Startup()");

		std::vector<std::string> RegisteredNames;
		if (Registry != nullptr)
		{
			Registry->ForEachProgram([&RegisteredNames](const FRegisteredShaderProgram& Entry)
			{
				RegisteredNames.push_back(Entry.Name);
			});
		}
		Expect(std::find(RegisteredNames.begin(), RegisteredNames.end(),
				std::string("Render.GpuSkinCompute")) != RegisteredNames.end(),
			"M0.F5b: 'Render.GpuSkinCompute' is one of the registered engine programs (Render's catalog)");
		Expect(std::find(RegisteredNames.begin(), RegisteredNames.end(),
				std::string("VoxelSDF.CullObjectsToClipmap")) != RegisteredNames.end()
				&& std::find(RegisteredNames.begin(), RegisteredNames.end(),
					std::string("VoxelSDF.CompositeObjects")) != RegisteredNames.end(),
			"M0.F5b: BOTH VoxelSDF kernels are registered too (two owners, one aggregation)");
		Expect(Registry == nullptr
				|| RegisteredNames.size() == Registry->GetRegisteredCount(),
			"M0.F5b: ForEachProgram visits exactly GetRegisteredCount() programs (no duplicate, no skip)");

		Expect(Registry != nullptr
				&& Registry->Find(FProgramId::FromLiteral("Render.GpuSkinCompute"),
					EShaderStageType::Compute) != nullptr,
			"M0.F5b: Find(id, Compute) resolves the GPU-skinning program");
		Expect(Registry != nullptr
				&& Registry->Find(FProgramId::FromLiteral("Render.GpuSkinCompute"),
					EShaderStageType::Vertex) == nullptr,
			"M0.F5b: the lookup is (Id, Stage) -- the same id at another stage misses");

		std::vector<std::uint32_t> Words;
		std::string CatalogDiagnostic;
		FProgramKey CatalogKey{};
		const bool bCatalogCompiled = Library->AcquireProgram(
			FProgramId::FromLiteral("Render.GpuSkinCompute"), EShaderStageType::Compute, {},
			EShaderPlatformType::Vulkan11, Words, CatalogKey, &CatalogDiagnostic);
		if (!bCatalogCompiled)
		{
			std::fprintf(stderr, "[M0] catalog compile refused: %s\n", CatalogDiagnostic.c_str());
		}
		Expect(bCatalogCompiled && Words.size() >= 5u && Words[0] == 0x07230203u,
			"M0.F5b: AcquireProgram(registered id) assembled + compiled a REAL SPIR-V module through the "
			"catalog");
		Expect(bCatalogCompiled && CatalogKey.IsValid(),
			"M0.F5b: the catalog path filled the program key");
		Expect(CatalogDiagnostic.empty(),
			"M0.F5b: a successful catalog compile leaves the diagnostic empty");

		// The SECOND request is a cache hit: the assembly is deterministic, so it derives the SAME key and
		// the ShaderDDC answers it without a second `shaderc` invocation. This is what makes the catalog
		// path the SAME cache the 130 direct call sites use, rather than a private compile.
		if (bCatalogCompiled && Compiler != nullptr)
		{
			const FShaderCompilerCacheStats BeforeSecond = Compiler->GetCacheStats();
			std::vector<std::uint32_t> Again;
			std::string AgainDiagnostic;
			FProgramKey AgainKey{};
			const bool bAgain = Library->AcquireProgram(FProgramId::FromLiteral("Render.GpuSkinCompute"),
				EShaderStageType::Compute, {}, EShaderPlatformType::Vulkan11, Again, AgainKey,
				&AgainDiagnostic);
			Expect(bAgain && Again == Words && AgainKey == CatalogKey,
				"M0.F5b: the second catalog request returns the IDENTICAL module and the identical key");
			Expect(Compiler->GetCacheStats().Compiles == BeforeSecond.Compiles,
				"M0.F5b: ... and it did NOT invoke shaderc again (the ShaderDDC answered it)");
		}

		// A define set the program does not implement is REFUSED, never silently dropped from the key.
		if (bCatalogCompiled)
		{
			const std::array<FShaderDefineItem, 1> Defines{ { FShaderDefineItem::Make("MAHO_UNUSED", "1") } };
			std::vector<std::uint32_t> Defined;
			std::string DefineDiagnostic;
			FProgramKey DefineKey{};
			Expect(!Library->AcquireProgram(FProgramId::FromLiteral("Render.GpuSkinCompute"),
					EShaderStageType::Compute, Defines, EShaderPlatformType::Vulkan11, Defined, DefineKey,
					&DefineDiagnostic)
					&& Defined.empty() && !DefineDiagnostic.empty(),
				"M0.F5b: a non-empty define set is REFUSED by a program with no variant table (the key must "
				"never claim a variant the module is not)");
		}

		// A program that is registered under a DIFFERENT id must not be reachable through this one.
		{
			std::vector<std::uint32_t> Unregistered;
			std::string UnregisteredDiagnostic;
			FProgramKey UnregisteredKey{};
			Expect(!Library->AcquireProgram(FProgramId::FromLiteral("Render.NotRegistered"),
					EShaderStageType::Compute, {}, EShaderPlatformType::Vulkan11, Unregistered,
					UnregisteredKey, &UnregisteredDiagnostic)
					&& Unregistered.empty() && !UnregisteredDiagnostic.empty(),
				"M0.F5b: an UNREGISTERED id is still refused with a diagnostic (no silent success, no "
				"crash)");
		}
	}

	// 鈹€鈹€ F5c: the library's forwarded cache control (the three M1 additions) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// `GetFallbackCacheStats` / `ClearFallbackCacheMemory` / `SetFallbackCacheDirectory` are the Runtime
	// spellings of the compiler's ShaderDDC control. They are what the material system (M1-P4) will use, so
	// they are graded here, with a REAL VFS write, before the material migration depends on them.
	{
		Expect(Compiler != nullptr, "M0.F5c: the compiler is installed");
		if (Compiler != nullptr)
		{
			const FShaderCompilerCacheStats Forwarded = Library->GetFallbackCacheStats();
			const FShaderCompilerCacheStats Direct    = Compiler->GetCacheStats();
			Expect(Forwarded.Compiles == Direct.Compiles
					&& Forwarded.DiskWrites == Direct.DiskWrites
					&& Forwarded.ToolchainDigest64 == Compiler->GetToolchainDigest64(),
				"M0.F5c: GetFallbackCacheStats forwards to the reverse-registered compiler (Runtime prints "
				"the numbers without seeing a compiler type)");

			Library->ClearFallbackCacheMemory();
			Expect(Library->GetFallbackCacheStats().EntryCount == 0u
					&& Library->GetFallbackCacheStats().CachedBytes == 0u,
				"M0.F5c: ClearFallbackCacheMemory() dropped the in-memory LRU (and left the disk layer "
				"alone)");

			const std::array<std::string_view, 1> VfsBatch{ "VFS" };
			if (Modules.InstallBatch(VfsBatch) && Modules.IsInstalled("VFS"))
			{
				Maho::IVirtualFileSystem* Vfs = Maho::GetVFS();
				Expect(Vfs != nullptr, "M0.F5c: VFS.dll installed for the custom-DDC-directory test");
				if (Vfs != nullptr)
				{
					constexpr std::string_view KCustomDdc = "/Saved/M1ShaderCatalogDDC";
					const Maho::FVFSMountHandle CustomMount = Vfs->MountMemory(KCustomDdc, 0);
					Expect(CustomMount.IsValid(),
						"M0.F5c: a memory mount was created over the custom DDC directory");

					Library->SetFallbackCacheDirectory(KCustomDdc);
					std::vector<std::uint32_t> Words;
					std::string CustomDiagnostic;
					FProgramKey Key{};
					const bool bCustom = Library->AcquireProgram(
						FProgramId::FromLiteral("Render.GpuSkinCompute"), EShaderStageType::Compute, {},
						EShaderPlatformType::Vulkan11, Words, Key, &CustomDiagnostic);
					Expect(bCustom && Key.IsValid(),
						"M0.F5c: the program compiled into the retargeted cache");
					Expect(bCustom
							&& Vfs->Exists(Maho::ShaderCompiler::GetShaderDdcPath(KCustomDdc, Key)),
						"M0.F5c: SetFallbackCacheDirectory() really retargeted the disk layer -- the "
						".mspirv landed in the CUSTOM directory");
					Expect(Library->GetFallbackCacheStats().DiskWrites >= 1u,
						"M0.F5c: the write is visible through the forwarded stats");

					// An EMPTY directory restores `/Saved/ShaderDDC` -- it does NOT disable the layer.
					const Maho::FVFSMountHandle DefaultMount =
						Vfs->MountMemory(Maho::ShaderCompiler::KShaderDdcDirectory, 0);
					Expect(DefaultMount.IsValid(),
						"M0.F5c: a memory mount was created over the default DDC directory");
					Library->SetFallbackCacheDirectory({});
					Library->ClearFallbackCacheMemory();
					std::vector<std::uint32_t> DefaultWords;
					std::string DefaultDiagnostic;
					FProgramKey DefaultKey{};
					const bool bDefault = Library->AcquireProgram(
						FProgramId::FromLiteral("Render.GpuSkinCompute"), EShaderStageType::Compute, {},
						EShaderPlatformType::Vulkan11, DefaultWords, DefaultKey, &DefaultDiagnostic);
					Expect(bDefault && DefaultKey == Key && DefaultWords == Words,
						"M0.F5c: the same program resolves to the same key and module after the retarget "
						"(the directory is not part of the key)");
					Expect(Vfs->Exists(Maho::ShaderCompiler::GetShaderDdcPath(
							Maho::ShaderCompiler::KShaderDdcDirectory, DefaultKey)),
						"M0.F5c: an EMPTY SetFallbackCacheDirectory restored /Saved/ShaderDDC instead of "
						"disabling the disk layer");

					(void)Vfs->Unmount(DefaultMount);
					(void)Vfs->Unmount(CustomMount);
				}
				(void)Modules.Uninstall("VFS");
			}
		}
	}

	// 鈹€鈹€ F6: uninstalling the compiler WITHDRAWS the callback 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	Expect(Modules.Uninstall("ShaderProgramCompiler") && !Modules.IsInstalled("ShaderProgramCompiler"),
		"M0.F6: ShaderProgramCompiler.dll was uninstalled");
	Expect(Maho::GetShaderProgramCompiler() == nullptr,
		"M0.F6: its service was withdrawn with the module");
	Expect(!Library->HasFallbackCompiler(),
		"M0.F6: its Shutdown() unregistered the fallback (no dangling callback in the library)");
	{
		std::vector<std::uint32_t> Words;
		std::string RemovedDiagnostic;
		Expect(!Library->CompileGlslViaFallback(KComputeGlsl, EShaderStageType::Compute,
				EShaderPlatformType::Vulkan11, "M0.Probe", Words, RemovedDiagnostic),
			"M0.F6: after the uninstall the library refuses to compile again (no crash, no stale pointer)");
	}

	Modules.UninstallAll();
	Expect(Maho::GetShaderProgramLibrary() == nullptr,
		"M0.F6: ShaderProgram.dll uninstalled cleanly as well");
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// The entry point
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

inline void RunM0ShaderProgramTests()
{
	std::printf("[M0] F3-F7 shader-program split: ContentHash / ShaderProgramKey / ShaderVariantDomain / "
		"MHSL / ShaderDDC / anonymous DLL integration\n");
	std::fflush(stdout);

	RunM0ContentHashTests();
	RunM0ProgramKeyTests();
	RunM0VariantDomainTests();
	RunM0ShaderLibraryFormatTests();
	RunM0ShaderProgramCacheTests();
	RunM0ShaderProgramIntegrationTests();

	std::printf("[M0] shader-program split done\n");
	std::fflush(stdout);
}

} // namespace MahoSandboxM0