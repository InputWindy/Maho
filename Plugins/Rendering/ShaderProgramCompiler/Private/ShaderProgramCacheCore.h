/// @file
/// @brief The shader-program cache CORE: the content key, the in-memory LRU, the in-flight de-duplication
///        and the `/Saved/ShaderDDC` persistence layer -- header-only, so a Sandbox test can grade all
///        four with no device, no `shaderc` and no plugin.
///
/// ## Why this is a header and not part of the compiler module
///
/// The cache is the part of the compiler that has the most ways to be WRONG and the fewest ways to be
/// observed: an LRU that evicts the wrong entry, a concurrent miss that compiles the same shader twice,
/// a corrupt `.mspirv` that is served instead of recompiled, a failed compile that poisons the cache.
/// None of those need `shaderc` to demonstrate, so none of them should need a Vulkan device to test.
/// Keeping the core header-only is what makes `Samples/Sandbox` able to include it by relative path
/// (`#include "../../../Plugins/Rendering/ShaderProgramCompiler/Private/ShaderProgramCacheCore.h"`) and
/// assert every one of them -- while the compile CALLBACK stays in the `.cpp`, where the third-party stack
/// is.
///
/// ## The content key (contract §2.2, restated as code)
///
/// ```text
///   SourceDigest = SHA256_128(AssembledGlslBytes)
///   ProgramKey   = SHA256_128( "Maho.ShaderProgram/1"
///                            ‖ schemaVersion(u32) ‖ Stage(u8) ‖ Platform(u8)
///                            ‖ CompilerAbi(u32) ‖ ToolchainDigest64(u64)
///                            ‖ SourceDigest(16 B) )
/// ```
///
/// The key is computed from the VERY SAME bytes that are handed to `shaderc`, which is what makes
/// "the defines in the key" and "the defines in the compiled module" impossible to drift: there is only
/// one byte string, and both sides read it. A change to the shaderc build (`ToolchainDigest64`), to the
/// backend's options (`CompilerAbi`), to the stage or to the platform all produce a different key, i.e.
/// a different DDC file -- never a stale hit.
///
/// ## The disk layer (`MSPV` v2)
///
/// One file per key: `/Saved/ShaderDDC/<32-hex>.mspirv`.
///
/// | offset | width | field                                                   |
/// |---|---|---|
/// | 0      | 4     | `'MSPV'` magic                                          |
/// | 4      | 2     | version = 2                                             |
/// | 6      | 2     | header bytes = 64                                       |
/// | 8      | 8     | `ToolchainDigest64`                                      |
/// | 16     | 4     | `CompilerAbi`                                            |
/// | 20     | 1     | platform                                                 |
/// | 21     | 1     | stage                                                    |
/// | 22     | 2     | reserved                                                 |
/// | 24     | 4     | word count                                               |
/// | 28     | 8     | key high                                                 |
/// | 36     | 8     | key low                                                  |
/// | 44     | 8     | `SHA256_64` of the words                                 |
/// | 52     | 12    | reserved                                                 |
///
/// Any mismatch -- magic, version, toolchain, ABI, platform, stage, key, word count, payload size or
/// checksum -- counts `InvalidBlobs` and returns a MISS, so the caller recompiles and overwrites the
/// file. Corruption therefore self-heals instead of becoming a permanently poisoned entry, and a failed
/// compile is never written at all (there is nothing worse than a cache that remembers a failure).
#pragma once

#include <Shader/ContentHash.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderLibraryFormat.h>
#include <Shader/ShaderPlatform.h>
#include <Shader/ShaderProgramKey.h>
#include <VFS/IVFS.h>

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::ShaderCompiler
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The frozen dimensions of the on-disk blob
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `'M','S','P','V'` read as a little-endian `uint32`.
inline constexpr std::uint32_t KMspirvMagic = 0x5650534Du;

/// @brief The blob version (v2 introduced the SHA-256 checksum and the toolchain / ABI identity).
inline constexpr std::uint16_t KMspirvVersion = 2u;

/// @brief The fixed blob header size.
inline constexpr std::uint16_t KMspirvHeaderBytes = 64u;

/// @brief The default in-memory capacity (256 MiB, per contract §2.3).
inline constexpr std::size_t KDefaultShaderCacheCapacityBytes = 256ull * 1024ull * 1024ull;

/// @brief The virtual directory the disk layer writes to.
inline constexpr std::string_view KShaderDdcDirectory = "/Saved/ShaderDDC";

static_assert(4u + 2u + 2u + 8u + 4u + 1u + 1u + 2u + 4u + 8u + 8u + 8u + 12u == KMspirvHeaderBytes,
	"the MSPV header fields must sum to exactly 64 bytes");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The content key
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `FProgramKey` of one assembled GLSL program (formula in the file comment).
///
/// @param AssembledGlslBytes The EXACT bytes handed to `shaderc` (defines already spliced in).
[[nodiscard]] inline FProgramKey ComputeProgramKey(EShaderStageType Stage,
	EShaderPlatformType Platform, std::uint32_t CompilerAbi, std::uint64_t ToolchainDigest64,
	std::string_view AssembledGlslBytes) noexcept
{
	const FContentHash128 SourceDigest = ComputeSha256_128(AssembledGlslBytes);

	FContentHasher Hasher;
	Hasher.AppendBytes(KProgramKeyDomain.data(), KProgramKeyDomain.size());
	Hasher.AppendU32(KProgramKeySchemaVersion);
	Hasher.AppendU8(static_cast<std::uint8_t>(Stage));
	Hasher.AppendU8(static_cast<std::uint8_t>(Platform));
	Hasher.AppendU32(CompilerAbi);
	Hasher.AppendU64(ToolchainDigest64);
	Hasher.AppendU64(SourceDigest.High);
	Hasher.AppendU64(SourceDigest.Low);
	const FContentHash128 Key = Hasher.Finalize128();
	return FProgramKey{ Key.High, Key.Low };
}

/// @brief `std::span<const std::byte>` overload of the same formula.
[[nodiscard]] inline FProgramKey ComputeProgramKey(EShaderStageType Stage,
	EShaderPlatformType Platform, std::uint32_t CompilerAbi, std::uint64_t ToolchainDigest64,
	std::span<const std::byte> AssembledGlslBytes) noexcept
{
	FContentHasher Hasher;
	Hasher.AppendBytes(AssembledGlslBytes.data(), AssembledGlslBytes.size());
	const FContentHash128 SourceDigest = Hasher.Finalize128();

	FContentHasher Outer;
	Outer.AppendBytes(KProgramKeyDomain.data(), KProgramKeyDomain.size());
	Outer.AppendU32(KProgramKeySchemaVersion);
	Outer.AppendU8(static_cast<std::uint8_t>(Stage));
	Outer.AppendU8(static_cast<std::uint8_t>(Platform));
	Outer.AppendU32(CompilerAbi);
	Outer.AppendU64(ToolchainDigest64);
	Outer.AppendU64(SourceDigest.High);
	Outer.AppendU64(SourceDigest.Low);
	const FContentHash128 Key = Outer.Finalize128();
	return FProgramKey{ Key.High, Key.Low };
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The MSPV v2 blob codec (exposed so a test can corrupt a file ON PURPOSE)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The virtual path of one key's blob: `<Directory>/<32-hex>.mspirv`.
[[nodiscard]] inline std::string GetShaderDdcPath(std::string_view Directory, const FProgramKey& Key)
{
	std::string Path(Directory.data(), Directory.size());
	Path.push_back('/');
	Path += Key.ToHexString();
	Path += ".mspirv";
	return Path;
}

/// @brief Serializes one blob into `OutBytes` (replaced). Always succeeds for a non-empty word list.
inline void WriteMspirvBlob(std::vector<std::byte>& OutBytes, const FProgramKey& Key,
	EShaderStageType Stage, EShaderPlatformType Platform, std::uint64_t ToolchainDigest64,
	std::uint32_t CompilerAbi, std::span<const std::uint32_t> Words)
{
	OutBytes.assign(static_cast<std::size_t>(KMspirvHeaderBytes) + Words.size() * 4u, std::byte{ 0 });
	std::span<std::byte> Bytes(OutBytes.data(), OutBytes.size());

	ShaderLibraryDetail::WriteU32(Bytes, 0u, KMspirvMagic);
	ShaderLibraryDetail::WriteU16(Bytes, 4u, KMspirvVersion);
	ShaderLibraryDetail::WriteU16(Bytes, 6u, KMspirvHeaderBytes);
	ShaderLibraryDetail::WriteU64(Bytes, 8u, ToolchainDigest64);
	ShaderLibraryDetail::WriteU32(Bytes, 16u, CompilerAbi);
	ShaderLibraryDetail::WriteU8(Bytes, 20u, static_cast<std::uint8_t>(Platform));
	ShaderLibraryDetail::WriteU8(Bytes, 21u, static_cast<std::uint8_t>(Stage));
	ShaderLibraryDetail::WriteU32(Bytes, 24u, static_cast<std::uint32_t>(Words.size()));
	ShaderLibraryDetail::WriteU64(Bytes, 28u, Key.High);
	ShaderLibraryDetail::WriteU64(Bytes, 36u, Key.Low);

	FContentHasher Hasher;
	for (const std::uint32_t Word : Words)
	{
		Hasher.AppendU32(Word);
	}
	ShaderLibraryDetail::WriteU64(Bytes, 44u, Hasher.Finalize64());

	for (std::size_t Index = 0; Index < Words.size(); ++Index)
	{
		ShaderLibraryDetail::WriteU32(Bytes, static_cast<std::size_t>(KMspirvHeaderBytes) + Index * 4u,
			Words[Index]);
	}
}

/// @brief Why `ReadMspirvBlob` refused a file (the disk layer's `InvalidBlobs` counter is per-call, so
///        the reason is only needed by a test / a diagnostic line).
enum class EMspirvReadErrorType : std::uint8_t
{
	None = 0,
	TooSmall,
	BadMagic,
	BadVersion,
	BadHeaderBytes,
	ToolchainMismatch,
	AbiMismatch,
	PlatformMismatch,
	StageMismatch,
	KeyMismatch,
	WordCountMismatch,
	ChecksumMismatch,
};

/// @brief Parses one blob. Every field is validated against the REQUEST, so a stale or foreign file can
///        never be served as a hit.
/// @param OutError Optional: the precise rejection reason.
[[nodiscard]] inline bool ReadMspirvBlob(std::span<const std::byte> Bytes, const FProgramKey& Key,
	EShaderStageType Stage, EShaderPlatformType Platform, std::uint64_t ToolchainDigest64,
	std::uint32_t CompilerAbi, std::vector<std::uint32_t>& OutWords,
	EMspirvReadErrorType* OutError = nullptr)
{
	OutWords.clear();
	const auto Fail = [OutError](EMspirvReadErrorType Error) -> bool
	{
		if (OutError != nullptr)
		{
			*OutError = Error;
		}
		return false;
	};

	if (Bytes.size() < KMspirvHeaderBytes)
	{
		return Fail(EMspirvReadErrorType::TooSmall);
	}
	if (ShaderLibraryDetail::ReadU32(Bytes, 0u) != KMspirvMagic)
	{
		return Fail(EMspirvReadErrorType::BadMagic);
	}
	if (ShaderLibraryDetail::ReadU16(Bytes, 4u) != KMspirvVersion)
	{
		return Fail(EMspirvReadErrorType::BadVersion);
	}
	if (ShaderLibraryDetail::ReadU16(Bytes, 6u) != KMspirvHeaderBytes)
	{
		return Fail(EMspirvReadErrorType::BadHeaderBytes);
	}
	if (ShaderLibraryDetail::ReadU64(Bytes, 8u) != ToolchainDigest64)
	{
		return Fail(EMspirvReadErrorType::ToolchainMismatch);
	}
	if (ShaderLibraryDetail::ReadU32(Bytes, 16u) != CompilerAbi)
	{
		return Fail(EMspirvReadErrorType::AbiMismatch);
	}
	if (ShaderLibraryDetail::ReadU8(Bytes, 20u) != static_cast<std::uint8_t>(Platform))
	{
		return Fail(EMspirvReadErrorType::PlatformMismatch);
	}
	if (ShaderLibraryDetail::ReadU8(Bytes, 21u) != static_cast<std::uint8_t>(Stage))
	{
		return Fail(EMspirvReadErrorType::StageMismatch);
	}
	if (ShaderLibraryDetail::ReadU64(Bytes, 28u) != Key.High
		|| ShaderLibraryDetail::ReadU64(Bytes, 36u) != Key.Low)
	{
		return Fail(EMspirvReadErrorType::KeyMismatch);
	}

	const std::uint32_t WordCount = ShaderLibraryDetail::ReadU32(Bytes, 24u);
	if (WordCount == 0u
		|| static_cast<std::size_t>(KMspirvHeaderBytes) + static_cast<std::size_t>(WordCount) * 4u
			!= Bytes.size())
	{
		return Fail(EMspirvReadErrorType::WordCountMismatch);
	}

	FContentHasher Hasher;
	for (std::uint32_t Index = 0; Index < WordCount; ++Index)
	{
		Hasher.AppendU32(ShaderLibraryDetail::ReadU32(Bytes,
			static_cast<std::size_t>(KMspirvHeaderBytes) + Index * 4u));
	}
	if (Hasher.Finalize64() != ShaderLibraryDetail::ReadU64(Bytes, 44u))
	{
		return Fail(EMspirvReadErrorType::ChecksumMismatch);
	}

	OutWords.resize(WordCount);
	for (std::uint32_t Index = 0; Index < WordCount; ++Index)
	{
		OutWords[Index] = ShaderLibraryDetail::ReadU32(Bytes,
			static_cast<std::size_t>(KMspirvHeaderBytes) + Index * 4u);
	}
	if (OutError != nullptr)
	{
		*OutError = EMspirvReadErrorType::None;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The cache core
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything the core needs to know that is not per-request.
struct FShaderProgramCacheConfig
{
	/// @brief The in-memory LRU's payload budget in bytes (default 256 MiB).
	std::size_t MaxMemoryBytes = KDefaultShaderCacheCapacityBytes;

	/// @brief `true` to read / write `/Saved/ShaderDDC` through the VFS (a miss when no VFS is installed).
	bool bEnableDiskLayer = true;

	/// @brief The virtual directory the disk layer uses.
	std::string DiskDirectory = std::string(KShaderDdcDirectory);

	/// @brief The toolchain fingerprint this cache keys and validates with.
	std::uint64_t ToolchainDigest64 = 0;

	/// @brief The compiler ABI this cache keys and validates with.
	std::uint32_t CompilerAbi = 0;
};

/// @brief The ShaderDDC: memory LRU + in-flight de-duplication + VFS persistence.
///
/// ### In-flight de-duplication (why it exists, and how it is proven)
///
/// A shader-heavy boot asks for the same program from several threads at once (the render setup thread
/// and a streaming worker, or the editor's async shader map). Without de-duplication every one of them
/// pays a full `shaderc` invocation and all but one result is thrown away. With it, the FIRST caller owns
/// the compilation and every other caller WAITS on a condition variable and reuses the words.
///
/// The contract a test grades (`stats.InFlightWaits`, `stats.Compiles`) is: N concurrent requests for the
/// same key produce exactly ONE compile and N-1 waits.
class FShaderProgramCacheCore
{
public:
	/// @brief The compile callback: fills `OutWords`, or `OutDiagnostic` + `false`.
	using FCompileFn =
		std::function<bool(const FProgramKey& Key, std::vector<std::uint32_t>& OutWords,
			std::string& OutDiagnostic)>;

	explicit FShaderProgramCacheCore(FShaderProgramCacheConfig Config = {})
		: Settings(std::move(Config))
	{
	}

	FShaderProgramCacheCore(const FShaderProgramCacheCore&) = delete;
	FShaderProgramCacheCore& operator=(const FShaderProgramCacheCore&) = delete;

	/// @brief Memory first, then disk, then `Compile` -- with same-key requests de-duplicated.
	/// @param OutSpirv Replaced with the words on success (cleared on failure).
	/// @param OutDiagnostic Optional: the compile diagnostic on failure.
	[[nodiscard]] bool GetOrCompile(const FProgramKey& Key, EShaderStageType Stage,
		EShaderPlatformType Platform, const FCompileFn& Compile,
		std::vector<std::uint32_t>& OutSpirv, std::string* OutDiagnostic = nullptr)
	{
		OutSpirv.clear();
		if (OutDiagnostic != nullptr)
		{
			OutDiagnostic->clear();
		}
		if (!Key.IsValid())
		{
			if (OutDiagnostic != nullptr)
			{
				*OutDiagnostic = "the program key is invalid (all zero)";
			}
			return false;
		}

		// ── 1) Memory hit, or join (or create) the in-flight slot for this key ────────────────────
		std::shared_ptr<FInFlight> Slot;
		bool bOwner = false;
		{
			const std::lock_guard Lock(StateMutex);
			if (TryMemoryHit(Key, OutSpirv))
			{
				++Stats.MemoryHits;
				return true;
			}
			++Stats.MemoryMisses;

			const auto Found = InFlight.find(Key);
			if (Found != InFlight.end())
			{
				Slot = Found->second;
				++Stats.InFlightWaits;
			}
			else
			{
				Slot = std::make_shared<FInFlight>();
				InFlight.emplace(Key, Slot);
				bOwner = true;
			}
		}

		// ── 2) A waiter: the owner publishes the words, or the diagnostic, or both ───────────────
		if (!bOwner)
		{
			std::unique_lock Lock(Slot->Mutex);
			Slot->Condition.wait(Lock, [&Slot] { return Slot->bDone; });
			OutSpirv = Slot->Words;
			if (OutDiagnostic != nullptr)
			{
				*OutDiagnostic = Slot->Diagnostic;
			}
			return Slot->bSuccess;
		}

		// ── 3) The owner: disk first (a cook or an earlier run may already have it), then compile ──
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
		bool bSuccess = false;
		std::uint64_t LocalDiskHits   = 0;
		std::uint64_t LocalDiskMisses = 0;
		std::uint64_t LocalDiskWrites = 0;
		std::uint64_t LocalInvalid    = 0;
		std::uint64_t LocalCompiles   = 0;

		if (Settings.bEnableDiskLayer)
		{
			if (IVirtualFileSystem* Vfs = GetVFS())
			{
				const std::string Path = GetShaderDdcPath(Settings.DiskDirectory, Key);
				std::vector<std::byte> RawBytes;
				if (Vfs->ReadFile(Path, RawBytes)
					&& ReadMspirvBlob(std::span<const std::byte>(RawBytes.data(), RawBytes.size()), Key,
						Stage, Platform, Settings.ToolchainDigest64, Settings.CompilerAbi, Words))
				{
					bSuccess = true;
					++LocalDiskHits;
				}
				else
				{
					++LocalDiskMisses;
					if (!RawBytes.empty())
					{
						// The file exists but is unusable (corrupt / baked by another toolchain / wrong
						// stage): count it and let the compile below OVERWRITE it -- self-healing.
						++LocalInvalid;
					}
				}
			}
		}

		if (!bSuccess)
		{
			try
			{
				bSuccess = Compile(Key, Words, Diagnostic);
			}
			catch (...)
			{
				bSuccess = false;
				Diagnostic = "the compile callback threw an exception";
			}
			if (bSuccess)
			{
				++LocalCompiles;
				if (Words.empty())
				{
					bSuccess  = false;
					Words.clear();
					Diagnostic = "the compile callback reported success but produced no SPIR-V words";
				}
			}
			else
			{
				Words.clear();
				if (Diagnostic.empty())
				{
					Diagnostic = "the compile callback failed without a diagnostic";
				}
			}

			// A FAILED compile is never persisted: a cache that remembers a failure cannot heal.
			if (bSuccess && Settings.bEnableDiskLayer)
			{
				if (IVirtualFileSystem* Vfs = GetVFS())
				{
					std::vector<std::byte> RawBytes;
					WriteMspirvBlob(RawBytes, Key, Stage, Platform, Settings.ToolchainDigest64,
						Settings.CompilerAbi, std::span<const std::uint32_t>(Words.data(), Words.size()));
					if (!Vfs->WriteFile(GetShaderDdcPath(Settings.DiskDirectory, Key),
							std::span<const std::byte>(RawBytes.data(), RawBytes.size())))
					{
						// A read-only / full DDC is not a compile failure: the words are still returned.
						Diagnostic.clear();
					}
					else
					{
						++LocalDiskWrites;
					}
				}
			}
		}

		// ── 4) Publish to the waiters BEFORE dropping the slot, then fold the counters in ─────────
		{
			const std::lock_guard Lock(Slot->Mutex);
			Slot->bDone      = true;
			Slot->bSuccess   = bSuccess;
			Slot->Words      = Words;
			Slot->Diagnostic = Diagnostic;
		}
		Slot->Condition.notify_all();

		{
			const std::lock_guard Lock(StateMutex);
			InFlight.erase(Key);
			Stats.DiskHits   += LocalDiskHits;
			Stats.DiskMisses += LocalDiskMisses;
			Stats.DiskWrites += LocalDiskWrites;
			Stats.InvalidBlobs += LocalInvalid;
			Stats.Compiles   += LocalCompiles;
			if (bSuccess)
			{
				InsertMemoryUnlocked(Key, Words, Stage, Platform);
			}
		}

		OutSpirv = Words;
		if (OutDiagnostic != nullptr)
		{
			*OutDiagnostic = Diagnostic;
		}
		return bSuccess;
	}

	/// @brief Drops every in-memory entry (the disk layer is untouched).
	void ClearMemory()
	{
		const std::lock_guard Lock(StateMutex);
		Lru.clear();
		Index.clear();
		CachedBytes = 0;
	}

	/// @brief Retargets the disk layer at `VirtualDirectory` (`StateMutex` held for the write).
	///
	/// An EMPTY directory restores `KShaderDdcDirectory` rather than disabling the layer, so "clear my
	/// custom setting" can never silently turn a cold cache into a never-cached one. Resident memory
	/// entries are KEPT: the directory decides where a blob is FILED, not what a key means, so a retarget
	/// only changes the next disk read / write.
	void SetDirectory(std::string_view VirtualDirectory)
	{
		const std::lock_guard Lock(StateMutex);
		Settings.DiskDirectory = VirtualDirectory.empty()
			? std::string(KShaderDdcDirectory)
			: std::string(VirtualDirectory.data(), VirtualDirectory.size());
	}

	/// @brief The directory the disk layer currently writes to.
	[[nodiscard]] std::string GetDirectory() const
	{
		const std::lock_guard Lock(StateMutex);
		return Settings.DiskDirectory;
	}

	[[nodiscard]] FShaderCompilerCacheStats GetStats() const
	{
		const std::lock_guard Lock(StateMutex);
		FShaderCompilerCacheStats Copy = Stats;
		Copy.ToolchainDigest64 = Settings.ToolchainDigest64;
		Copy.CompilerAbi       = Settings.CompilerAbi;
		Copy.CachedBytes       = CachedBytes;
		Copy.EntryCount        = static_cast<std::uint64_t>(Lru.size());
		return Copy;
	}

	[[nodiscard]] std::size_t GetEntryCount() const
	{
		const std::lock_guard Lock(StateMutex);
		return Lru.size();
	}

	[[nodiscard]] std::size_t GetCachedBytes() const
	{
		const std::lock_guard Lock(StateMutex);
		return CachedBytes;
	}

	[[nodiscard]] const FShaderProgramCacheConfig& GetConfig() const noexcept { return Settings; }

private:
	/// @brief One in-flight compilation other threads may wait on.
	struct FInFlight
	{
		std::mutex Mutex;
		std::condition_variable Condition;
		bool bDone    = false;
		bool bSuccess = false;
		std::vector<std::uint32_t> Words;
		std::string Diagnostic;
	};

	/// @brief One resident memory entry.
	struct FMemoryEntry
	{
		std::vector<std::uint32_t> Words;
		EShaderStageType Stage = EShaderStageType::Vertex;
		EShaderPlatformType Platform = EShaderPlatformType::Vulkan11;

		[[nodiscard]] std::size_t PayloadBytes() const noexcept { return Words.size() * 4u; }
	};

	using FEntryList = std::list<std::pair<FProgramKey, FMemoryEntry>>;

	/// @brief Moves `Key` to the front of the LRU and copies its words into `OutWords` (`StateMutex` held).
	[[nodiscard]] bool TryMemoryHit(const FProgramKey& Key, std::vector<std::uint32_t>& OutWords)
	{
		if (Index.empty())
		{
			return false;
		}
		const auto Found = Index.find(Key);
		if (Found == Index.end())
		{
			return false;
		}
		Lru.splice(Lru.begin(), Lru, Found->second);
		OutWords = Found->second->second.Words;
		return !OutWords.empty();
	}

	/// @brief Inserts / refreshes one entry and trims the LRU to capacity (`StateMutex` held).
	void InsertMemoryUnlocked(const FProgramKey& Key, const std::vector<std::uint32_t>& Words,
		EShaderStageType Stage, EShaderPlatformType Platform)
	{
		const auto Found = Index.find(Key);
		if (Found != Index.end())
		{
			CachedBytes -= Found->second->second.PayloadBytes();
			Lru.erase(Found->second);
			Index.erase(Found);
		}

		FMemoryEntry Entry;
		Entry.Words    = Words;
		Entry.Stage    = Stage;
		Entry.Platform = Platform;
		Lru.emplace_front(Key, std::move(Entry));
		Index[Key] = Lru.begin();
		CachedBytes += Lru.front().second.PayloadBytes();

		while (CachedBytes > Settings.MaxMemoryBytes && !Lru.empty())
		{
			CachedBytes -= Lru.back().second.PayloadBytes();
			Index.erase(Lru.back().first);
			Lru.pop_back();
			++Stats.Evictions;
		}
	}

	mutable std::mutex StateMutex;
	FShaderProgramCacheConfig Settings;

	FEntryList Lru;
	std::unordered_map<FProgramKey, FEntryList::iterator, FProgramKeyHash> Index;
	std::size_t CachedBytes = 0;

	std::unordered_map<FProgramKey, std::shared_ptr<FInFlight>, FProgramKeyHash> InFlight;

	FShaderCompilerCacheStats Stats;
};

} // namespace Maho::ShaderCompiler