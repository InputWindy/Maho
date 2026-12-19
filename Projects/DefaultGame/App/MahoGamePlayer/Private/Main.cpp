/// @file
/// @brief MahoGamePlayer -- one world loop shared by simulation and presentation.
///
/// SIMULATION (--simulate, with or without scripts): the CPU-only module set drives fixed
/// steps and retains the logical viewport, without loading any platform or graphics plugin.
///
/// PRESENTATION (zero script DLLs on disk):
///   boots the Runtime presentation modules only (`Paths` .. `ProjectImporter`), loads a native Studio
///   scene package (`--content-dir` / `--pak`) or the explicit `--demo` 48-cube benchmark, renders, and
///   captures an honest frame. `Script.dll` / `LuaScript.dll` / `ScriptBindings.dll` are PROBED on disk
///   (next to this executable) and are added to the startup batch only when all three are present and
///   `--no-scripts` was not passed -- so a standalone presentation bundle that simply deletes the three
///   files starts with zero load errors.
///
/// SCRIPTED GAME (the three DLLs present):
///   additionally loads project Lua (`--script=<file>` or `<content-dir>/Scripts/Main.lua`), publishes
///   `World.*` / `Input.*` / `Time.*` / `Log.*` through `IScriptBindingsService`, feeds a DETERMINISTIC
///   input schedule, advances the world at a fixed timestep, and verifies a `.mscene` save / load round
///   trip against an isolated save path (never a source content file).
///
/// HONESTY RULES THIS FILE ENFORCES (ME-01 §5):
///   * the CLI gate runs BEFORE any device is created and BEFORE any output file is touched, and it
///     registers EVERY declared input (`--content-dir` / `--pak` / `--script` / `--shader-library` /
///     `--input-script` / `--pipeline-cache`) into one protected-input list FIRST -- so even the
///     conflicting argument combinations (`--pak` + `--content-dir`, `--demo` + `--content-dir`,
///     `--demo` + `--pak`) can never write a report or a screenshot over a declared input;
///   * an output (`--capture` / `--runtime-report` / `--save-file` / `--pipeline-cache`) may not alias
///     another output, may not target or sit inside a protected input, and may not name a directory;
///   * a capture is written to a UNIQUE attempt temp file, re-read for its exact byte size and SHA-256
///     (through `Maho::FContentHasher`), and only THEN promoted over `--capture` -- and only when the
///     whole run succeeded. Any failure deletes the temp file and removes a stale image at the
///     destination, so `captured=true` can never describe a picture from an earlier run;
///   * an ABSENT optional script callback is not an error; a DEFINED callback that throws is (the run
///     halts immediately with `scriptErrorStage` / `scriptError` / `framesCompleted` recorded);
///   * Vulkan validation counters and the GPU live-handle / reclaimed-leak counts are read at the only
///     two instants that make them meaningful (after every owner released its handles, and again AFTER
///     `ShutdownDevice`), and a non-zero value of any of them fails the run.
///
/// LIFECYCLE NOTE (load-bearing): `FEngineRuntime::Run` unloads every module before it returns, so the
/// whole honest teardown -- world release, service shutdowns, the R13/R14 counter reads, the capture
/// promotion -- happens inside the final callback. CPU-only report serialization can follow Run
/// after frame-end trace notifications and module unload. It never uses a released service.
///
/// Everything the player drives is resolved through `Maho::GetService<T>()` on a header-only
/// `*.Interfaces` target, so this executable links NO plugin import library (R3).

#include "GameplaySession.h"
#include "PlayerWorldTrace.h"
#include "RenderInputInspection.h"
#include "RenderSceneInspection.h"
#include "GeometryGpuInspection.h"
#include "PageStreamingInspection.h"
#include "GeometryResidencyInspection.h"
#include "TextureResidencyInspection.h"
#include "GpuSceneInspection.h"
#include "VertexFactoryInspection.h"
#include "VirtualPageInspection.h"
#include "QualityPreset.h"
#include "SimulationMetrics.h"
#include "SimulationTrace.h"
#include <Core/Task/WorkerPool.h>
#include <Runtime/CommandLine.h>
#include <Runtime/EngineRuntime.h>

#include <Asset/IAsset.h>
#include <Atmosphere/IAtmosphere.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
#include <GameWorld/SceneStep3d.h>
#include <Math/IMath.h>
#include <Material/IMaterial.h>
#include <Paths/IPaths.h>
#include <Platform/SimulationInput.h>
#include <PostProcess/IPostProcess.h>
#include <ProjectImporter/IProjectImporter.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
#include <Shader/ContentHash.h>
#include <Shader/IShaderProgramLibrary.h>
#include <ShaderRevision.generated.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <format>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <Windows.h>
// `Windows.h` defines `CreateWindow` as a macro while `IPlatform::CreateWindow` is a member of our own
// interface, so the macro must go before the first `Platform->CreateWindow(...)` call.
#	ifdef CreateWindow
#		undef CreateWindow
#	endif
#endif

namespace
{

using FClock     = std::chrono::steady_clock;
using FTimePoint = FClock::time_point;

constexpr const char* KAppName = "MahoGamePlayer";

/// @brief How many bytes of a file's header the capture verification inspects (the PNG signature).
constexpr std::size_t KCaptureSignatureBytes = 8u;

/// @brief The eight bytes every PNG starts with, so a capture can never be a text file that a failed
///        write left behind.
constexpr std::array<std::uint8_t, KCaptureSignatureBytes> KPngSignature{ 0x89u, 0x50u, 0x4Eu,
	0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au };

/// @brief Upper bound on a requested viewport edge. The device probes its real limit later; this only
///        rejects an argument that cannot be a real extent.
constexpr std::int64_t KMaxViewportEdge = 16384;

/// @brief The script backend this player can drive (and probe for optional callbacks).
constexpr std::string_view KSupportedScriptLanguage = "Lua";

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) Small, dependency-free helpers (time, text, numbers, paths, files, hashing)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] FTimePoint Now() noexcept
{
	return FClock::now();
}

[[nodiscard]] double ElapsedMs(FTimePoint Begin, FTimePoint End) noexcept
{
	const std::chrono::duration<double, std::milli> Span = End - Begin;
	return Span.count();
}

[[nodiscard]] std::string_view TrimAscii(std::string_view Text) noexcept
{
	auto IsSpace = [](char Character) noexcept
	{
		return Character == ' ' || Character == '\t' || Character == '\r' || Character == '\n'
			|| Character == '\v' || Character == '\f';
	};
	while (!Text.empty() && IsSpace(Text.front()))
	{
		Text.remove_prefix(1);
	}
	while (!Text.empty() && IsSpace(Text.back()))
	{
		Text.remove_suffix(1);
	}
	return Text;
}

[[nodiscard]] std::string ToLowerAscii(std::string_view Text)
{
	std::string Result(Text);
	for (char& Character : Result)
	{
		if (Character >= 'A' && Character <= 'Z')
		{
			Character = static_cast<char>(Character - 'A' + 'a');
		}
	}
	return Result;
}

/// @brief Parses a decimal / `0x`-prefixed unsigned integer (used for frame numbers and key codes).
[[nodiscard]] bool ParseUnsignedToken(std::string_view Text, std::uint64_t& OutValue) noexcept
{
	const std::string_view Trimmed = TrimAscii(Text);
	if (Trimmed.empty())
	{
		return false;
	}
	std::string_view Digits = Trimmed;
	int              Base   = 10;
	if (Digits.size() > 2u && Digits[0] == '0' && (Digits[1] == 'x' || Digits[1] == 'X'))
	{
		Digits.remove_prefix(2);
		Base = 16;
	}
	if (Digits.empty())
	{
		return false;
	}
	std::uint64_t Value = 0;
	const auto [Ptr, Ec] = std::from_chars(Digits.data(), Digits.data() + Digits.size(), Value, Base);
	if (Ec != std::errc{} || Ptr != Digits.data() + Digits.size())
	{
		return false;
	}
	OutValue = Value;
	return true;
}

[[nodiscard]] bool ParseSignedToken(std::string_view Text, std::int64_t& OutValue) noexcept
{
	const std::string_view Trimmed = TrimAscii(Text);
	if (Trimmed.empty())
	{
		return false;
	}
	std::int64_t Value = 0;
	const auto [Ptr, Ec] = std::from_chars(Trimmed.data(), Trimmed.data() + Trimmed.size(), Value);
	if (Ec != std::errc{} || Ptr != Trimmed.data() + Trimmed.size())
	{
		return false;
	}
	OutValue = Value;
	return true;
}

[[nodiscard]] bool ParseDoubleToken(std::string_view Text, double& OutValue) noexcept
{
	const std::string_view Trimmed = TrimAscii(Text);
	if (Trimmed.empty())
	{
		return false;
	}
	double Value = 0.0;
	const auto [Ptr, Ec] = std::from_chars(Trimmed.data(), Trimmed.data() + Trimmed.size(), Value,
		std::chars_format::general);
	if (Ec != std::errc{} || Ptr != Trimmed.data() + Trimmed.size())
	{
		return false;
	}
	OutValue = Value;
	return true;
}

[[nodiscard]] std::string FormatFixed(double Value, int Decimals)
{
	char Buffer[64] = {};
	std::snprintf(Buffer, sizeof(Buffer), "%.*f", Decimals, Value);
	return std::string(Buffer);
}

/// @brief The running executable's own path (`{}` when the platform cannot answer).
///
/// The player resolves `ShaderLibrary.bin`, its plugin DLLs and every derived default output relative to
/// THIS directory -- never relative to the process working directory, which a debugger, a shortcut and a
/// shipped launcher each set to something different.
[[nodiscard]] std::filesystem::path QueryExecutablePath()
{
#if defined(_WIN32)
	// `GetModuleFileNameW` truncates instead of failing on a short buffer, so the buffer grows until the
	// answer fits.
	std::wstring Buffer(512u, L'\0');
	for (int Attempt = 0; Attempt < 8; ++Attempt)
	{
		const DWORD Written = ::GetModuleFileNameW(nullptr, Buffer.data(), static_cast<DWORD>(Buffer.size()));
		if (Written == 0u)
		{
			return {};
		}
		if (static_cast<std::size_t>(Written) < Buffer.size())
		{
			Buffer.resize(static_cast<std::size_t>(Written));
			return std::filesystem::path(Buffer);
		}
		Buffer.resize(Buffer.size() * 2u, L'\0');
	}
	return {};
#else
	return {};
#endif
}

/// @brief A case-folded, separator-normalised, `.`/`..`-resolved comparison key for a path.
///
/// Windows paths are case insensitive, so a raw string comparison would let `--capture=<ROOT>/OUT/f.png`
/// overwrite `--content-dir=<root>/out`. The key is what every protection check compares: absolute,
/// canonical where the prefix exists, `/`-separated, lower-cased, without a trailing separator.
[[nodiscard]] std::string NormalizeComparePath(const std::filesystem::path& Path)
{
	std::error_code Error;
	std::filesystem::path Working = Path;
	if (!Working.is_absolute())
	{
		const std::filesystem::path Absolute = std::filesystem::absolute(Working, Error);
		if (!Error)
		{
			Working = Absolute;
		}
		Error.clear();
	}
	std::filesystem::path Canonical = std::filesystem::weakly_canonical(Working, Error);
	if (Error)
	{
		Error.clear();
		Canonical = Working.lexically_normal();
	}
	const std::u8string Utf8 = Canonical.generic_u8string();
	std::string Text(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	for (char& Character : Text)
	{
		if (Character >= 'A' && Character <= 'Z')
		{
			Character = static_cast<char>(Character - 'A' + 'a');
		}
	}
	while (Text.size() > 1u && Text.back() == '/')
	{
		Text.pop_back();
	}
	return Text;
}

/// @brief `true` when the comparison keys name the same path or `Child` sits inside `Parent`.
[[nodiscard]] bool PathIsSameOrUnder(std::string_view Child, std::string_view Parent) noexcept
{
	if (Parent.empty() || Child.empty())
	{
		return false;
	}
	if (Child == Parent)
	{
		return true;
	}
	if (Child.size() <= Parent.size())
	{
		return false;
	}
	if (Child.compare(0, Parent.size(), Parent) != 0)
	{
		return false;
	}
	return Child[Parent.size()] == '/';
}

// ── JSON text ───────────────────────────────────────────────────────────────────────────────────

using Maho::Inspection::JsonQuoted;
using Maho::Inspection::JsonStringArray;

// ── Files ───────────────────────────────────────────────────────────────────────────────────────

/// @brief Reads a whole file (`false` when it cannot be opened or is larger than `MaxBytes`).
[[nodiscard]] bool ReadWholeFile(const std::filesystem::path& Path, std::uintmax_t MaxBytes,
	std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	std::error_code Error;
	const std::uintmax_t Size = std::filesystem::file_size(Path, Error);
	if (Error || Size > MaxBytes)
	{
		return false;
	}
	std::ifstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return false;
	}
	OutBytes.resize(static_cast<std::size_t>(Size));
	if (Size > 0u)
	{
		Stream.read(reinterpret_cast<char*>(OutBytes.data()), static_cast<std::streamsize>(Size));
		if (!Stream)
		{
			OutBytes.clear();
			return false;
		}
	}
	return true;
}

/// @brief Writes `Text` to `Path` through a sibling temp file, then renames it into place.
///
/// The temp step is what makes a half-written report impossible to mistake for a complete one.
[[nodiscard]] bool WriteTextFileAtomic(const std::filesystem::path& Path, std::string_view Text,
	const std::string& AttemptTag, std::string& OutError)
{
	std::error_code Error;
	const std::filesystem::path Parent = Path.parent_path();
	if (!Parent.empty())
	{
		std::filesystem::create_directories(Parent, Error);
		if (Error)
		{
			OutError = "cannot create '" + Maho::ProjectImport::ToUtf8Text(Parent) + "': " + Error.message();
			return false;
		}
	}

	std::filesystem::path Temp = Parent / Path.stem();
	Temp += ".tmp-" + AttemptTag;
	Temp += Path.extension();
	{
		std::ofstream Stream(Temp, std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			OutError = "cannot open '" + Maho::ProjectImport::ToUtf8Text(Temp) + "' for writing";
			return false;
		}
		Stream.write(Text.data(), static_cast<std::streamsize>(Text.size()));
		Stream.flush();
		if (!Stream)
		{
			OutError = "cannot write '" + Maho::ProjectImport::ToUtf8Text(Temp) + "'";
			Stream.close();
			std::filesystem::remove(Temp, Error);
			return false;
		}
	}

	std::filesystem::rename(Temp, Path, Error);
	if (Error)
	{
		// A pre-existing destination cannot be replaced by `rename` on Windows: remove it explicitly and
		// retry once. The temp file is already complete by then.
		Error.clear();
		std::filesystem::remove(Path, Error);
		Error.clear();
		std::filesystem::rename(Temp, Path, Error);
		if (Error)
		{
			OutError = "cannot move '" + Maho::ProjectImport::ToUtf8Text(Temp) + "' onto '" + Maho::ProjectImport::ToUtf8Text(Path)
				+ "': " + Error.message();
			std::error_code Cleanup;
			std::filesystem::remove(Temp, Cleanup);
			return false;
		}
	}
	return true;
}

/// @brief Measured facts about one file on disk (the capture verification's evidence).
struct FFileFacts
{
	std::uint64_t                                    SizeBytes = 0;
	Maho::FContentHash256                            Sha256{};
	std::array<std::uint8_t, KCaptureSignatureBytes> Signature{};
	bool                                             bSignatureValid = false;
};

/// @brief Hashes a file in 64 KiB blocks and captures its signature, WITHOUT trusting its name.
[[nodiscard]] bool InspectFile(const std::filesystem::path& Path, FFileFacts& OutFacts,
	std::string& OutError)
{
	std::error_code Error;
	const std::uintmax_t Size = std::filesystem::file_size(Path, Error);
	if (Error)
	{
		OutError = "cannot stat '" + Maho::ProjectImport::ToUtf8Text(Path) + "': " + Error.message();
		return false;
	}

	std::ifstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		OutError = "cannot open '" + Maho::ProjectImport::ToUtf8Text(Path) + "' for reading";
		return false;
	}

	Maho::FContentHasher     Hasher;
	std::array<char, 65536>  Block{};
	std::uint64_t            Total = 0;
	while (Stream)
	{
		Stream.read(Block.data(), static_cast<std::streamsize>(Block.size()));
		const std::streamsize Read = Stream.gcount();
		if (Read <= 0)
		{
			break;
		}
		if (Total < KCaptureSignatureBytes)
		{
			const std::uint64_t Wanted = (std::min)(static_cast<std::uint64_t>(KCaptureSignatureBytes)
					- Total, static_cast<std::uint64_t>(Read));
			for (std::uint64_t Index = 0; Index < Wanted; ++Index)
			{
				OutFacts.Signature[static_cast<std::size_t>(Total + Index)] =
					static_cast<std::uint8_t>(static_cast<unsigned char>(Block[static_cast<std::size_t>(Index)]));
			}
		}
		Hasher.AppendBytes(Block.data(), static_cast<std::size_t>(Read));
		Total += static_cast<std::uint64_t>(Read);
	}
	if (!Stream.eof() && Stream.fail())
	{
		OutError = "cannot read '" + Maho::ProjectImport::ToUtf8Text(Path) + "' to its end";
		return false;
	}

	OutFacts.SizeBytes       = static_cast<std::uint64_t>(Size);
	OutFacts.Sha256          = Hasher.Finalize256();
	OutFacts.bSignatureValid = (OutFacts.SizeBytes >= KCaptureSignatureBytes)
		&& (OutFacts.Signature == KPngSignature);
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Report vocabulary (every classification field is spelled `Type`, per the engine-wide rule)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

enum class EWorldModeType : std::uint8_t
{
	None = 0,
	Demo48Cube,
	NativePackage,
	EmptyWorld,
	LoadFailed,
};

enum class ECameraSourceType : std::uint8_t
{
	None = 0,
	Authored,
	BoundsDiagnostic,
	DemoDefault,
};

enum class EScriptModeType : std::uint8_t
{
	None = 0,
	Scripted,
};

[[nodiscard]] const char* WorldModeName(EWorldModeType Type) noexcept
{
	switch (Type)
	{
	case EWorldModeType::Demo48Cube:    return "Demo48Cube";
	case EWorldModeType::NativePackage: return "NativePackage";
	case EWorldModeType::EmptyWorld:    return "EmptyWorld";
	case EWorldModeType::LoadFailed:    return "LoadFailed";
	case EWorldModeType::None:          break;
	}
	return "None";
}

[[nodiscard]] const char* CameraSourceName(ECameraSourceType Type) noexcept
{
	switch (Type)
	{
	case ECameraSourceType::Authored:         return "Authored";
	case ECameraSourceType::BoundsDiagnostic: return "BoundsDiagnostic";
	case ECameraSourceType::DemoDefault:      return "DemoDefault";
	case ECameraSourceType::None:             break;
	}
	return "None";
}

[[nodiscard]] const char* ScriptModeName(EScriptModeType Type) noexcept
{
	return (Type == EScriptModeType::Scripted) ? "Scripted" : "None";
}

[[nodiscard]] const char* AssetReferenceTypeName(Maho::EProjectAssetReferenceType Type) noexcept
{
	switch (Type)
	{
	case Maho::EProjectAssetReferenceType::Manifest:         return "Manifest";
	case Maho::EProjectAssetReferenceType::Mesh:             return "Mesh";
	case Maho::EProjectAssetReferenceType::Instance:         return "Instance";
	case Maho::EProjectAssetReferenceType::SkeletalInstance: return "SkeletalInstance";
	case Maho::EProjectAssetReferenceType::Material:         return "Material";
	case Maho::EProjectAssetReferenceType::Texture:          return "Texture";
	case Maho::EProjectAssetReferenceType::MaterialAsset:    return "MaterialAsset";
	case Maho::EProjectAssetReferenceType::ScenePackage:     return "ScenePackage";
	case Maho::EProjectAssetReferenceType::Light:            return "Light";
	case Maho::EProjectAssetReferenceType::None:             break;
	}
	return "None";
}

[[nodiscard]] const char* AssetStageTypeName(Maho::EProjectImportStageType Type) noexcept
{
	switch (Type)
	{
	case Maho::EProjectImportStageType::Locate:            return "Locate";
	case Maho::EProjectImportStageType::Parse:             return "Parse";
	case Maho::EProjectImportStageType::ValidateStructure: return "ValidateStructure";
	case Maho::EProjectImportStageType::ValidateReference: return "ValidateReference";
	case Maho::EProjectImportStageType::Decode:            return "Decode";
	case Maho::EProjectImportStageType::Upload:            return "Upload";
	case Maho::EProjectImportStageType::Spawn:             return "Spawn";
	case Maho::EProjectImportStageType::Environment:       return "Environment";
	case Maho::EProjectImportStageType::Streaming:         return "Streaming";
	case Maho::EProjectImportStageType::None:              break;
	}
	return "None";
}

[[nodiscard]] const char* AssetValidationTypeName(Maho::EProjectImportValidationType Type) noexcept
{
	switch (Type)
	{
	case Maho::EProjectImportValidationType::MissingField:          return "MissingField";
	case Maho::EProjectImportValidationType::EmptyField:            return "EmptyField";
	case Maho::EProjectImportValidationType::WrongFieldType:        return "WrongFieldType";
	case Maho::EProjectImportValidationType::MalformedRecord:       return "MalformedRecord";
	case Maho::EProjectImportValidationType::DuplicateId:           return "DuplicateId";
	case Maho::EProjectImportValidationType::DanglingReference:     return "DanglingReference";
	case Maho::EProjectImportValidationType::UnsupportedCapability: return "UnsupportedCapability";
	case Maho::EProjectImportValidationType::UnreadableFile:        return "UnreadableFile";
	case Maho::EProjectImportValidationType::TruncatedFile:         return "TruncatedFile";
	case Maho::EProjectImportValidationType::CorruptFile:           return "CorruptFile";
	case Maho::EProjectImportValidationType::UnsupportedRevision:   return "UnsupportedRevision";
	case Maho::EProjectImportValidationType::EmptyWorldNotAllowed:  return "EmptyWorldNotAllowed";
	case Maho::EProjectImportValidationType::None:                  break;
	}
	return "None";
}

/// @brief One falsifiable row this host itself grades (the demo's structural checks live here).
struct FPlayerCheck
{
	std::string Label;
	bool        bPassed = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Deterministic input schedule (`--input-events` / `--input-script`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

using FInputEventSpec = Maho::FScheduledInput;

/// @brief Maps a symbolic key name onto its virtual-key code.
[[nodiscard]] bool ParseKeyToken(std::string_view Token, std::uint32_t& OutKey) noexcept
{
	const std::string Name = ToLowerAscii(TrimAscii(Token));
	if (Name.empty())
	{
		return false;
	}
	if (Name.size() == 1u)
	{
		const char Character = Name[0];
		if (Character >= 'a' && Character <= 'z')
		{
			OutKey = static_cast<std::uint32_t>(Character - 'a' + 'A');
			return true;
		}
		if (Character >= '0' && Character <= '9')
		{
			OutKey = static_cast<std::uint32_t>(Character);
			return true;
		}
	}

	struct FNamedKey
	{
		const char*   Name;
		std::uint32_t Code;
	};
	static constexpr FNamedKey KNamedKeys[] = {
		{ "space", 0x20u },   { "escape", 0x1Bu }, { "esc", 0x1Bu },  { "enter", 0x0Du },
		{ "return", 0x0Du },  { "tab", 0x09u },    { "shift", 0x10u },
		{ "control", 0x11u }, { "ctrl", 0x11u },   { "alt", 0x12u },  { "up", 0x26u },
		{ "down", 0x28u },    { "left", 0x25u },   { "right", 0x27u },
		{ "backspace", 0x08u },
	};
	for (const FNamedKey& Key : KNamedKeys)
	{
		if (Name == Key.Name)
		{
			OutKey = Key.Code;
			return true;
		}
	}

	std::uint64_t Raw = 0;
	if (!ParseUnsignedToken(Name, Raw) || Raw == 0u || Raw > 0xFFu)
	{
		return false;
	}
	OutKey = static_cast<std::uint32_t>(Raw);
	return true;
}

/// @brief Maps an edge name onto the event type the bindings service folds into its DOWN / PRESSED sets.
[[nodiscard]] bool ParseEdgeToken(std::string_view Token, Maho::EInputEventType& OutType) noexcept
{
	const std::string Name = ToLowerAscii(TrimAscii(Token));
	if (Name.empty() || Name == "down" || Name == "press" || Name == "hold")
	{
		OutType = Maho::EInputEventType::KeyDown;
		return true;
	}
	if (Name == "up" || Name == "release")
	{
		OutType = Maho::EInputEventType::KeyUp;
		return true;
	}
	return false;
}

/// @brief Parse step:key[:edge], step:mouse:dx:dy or step:focus:lost|gained in source order.
[[nodiscard]] bool ParseInputSpec(std::string_view Text, std::vector<FInputEventSpec>& OutSpecs,
	std::string& OutError)
{
	std::size_t Begin = 0;
	while (Begin <= Text.size())
	{
		std::size_t End = Begin;
		while (End < Text.size() && Text[End] != ',' && Text[End] != ';' && Text[End] != '\n'
			&& Text[End] != '\r')
		{
			++End;
		}
		const std::string_view Entry = TrimAscii(Text.substr(Begin, End - Begin));
		Begin = End + 1u;
		if (Entry.empty() || Entry.front() == '#')
		{
			continue; // blank line or a comment line in an `--input-script` file
		}

		std::string_view Fields[4]  = {};
		std::size_t      FieldCount = 0;
		std::size_t      Cursor     = 0;
		while (Cursor <= Entry.size() && FieldCount < std::size(Fields))
		{
			const std::size_t Colon = Entry.find(':', Cursor);
			const std::size_t Stop  = (Colon == std::string_view::npos) ? Entry.size() : Colon;
			Fields[FieldCount]      = TrimAscii(Entry.substr(Cursor, Stop - Cursor));
			++FieldCount;
			Cursor = (Colon == std::string_view::npos) ? (Entry.size() + 1u) : (Colon + 1u);
		}
		if (FieldCount < 2u || Cursor <= Entry.size())
		{
			OutError = "input event '" + std::string(Entry) + "' has an invalid number of fields";
			return false;
		}

		std::uint64_t FrameNumber = 0;
		if (!ParseUnsignedToken(Fields[0], FrameNumber) || FrameNumber == 0u)
		{
			OutError = "input event '" + std::string(Entry) + "' has no valid 1-based frame number";
			return false;
		}
		FInputEventSpec Spec;
		Spec.FrameNumber = FrameNumber;
		const auto Action = ToLowerAscii(Fields[1]);
		if (Action == "mouse")
		{
			const auto ParseMotion = [](std::string_view Field, float& Value)
			{
				if (Field.empty())
				{
					return false;
				}
				const auto FieldEnd = Field.data() + Field.size();
				const auto [Ptr, Error] = std::from_chars(Field.data(), FieldEnd, Value);
				return Error == std::errc{} && Ptr == FieldEnd && std::isfinite(Value);
			};
			if (FieldCount != 4 || !ParseMotion(Fields[2], Spec.MouseDeltaX)
				|| !ParseMotion(Fields[3], Spec.MouseDeltaY))
			{
				OutError = "input event '" + std::string(Entry) + "' requires finite mouse:dx:dy";
				return false;
			}
			Spec.Type = Maho::EInputEventType::MouseMove;
		}
		else if (Action == "focus")
		{
			const auto State = ToLowerAscii(Fields[2]);
			if (FieldCount != 3 || (State != "lost" && State != "gained"))
			{
				OutError = "input event '" + std::string(Entry) + "' requires focus:lost or focus:gained";
				return false;
			}
			Spec.Type = Maho::EInputEventType::WindowFocus;
			Spec.bFocused = State == "gained";
		}
		else if (!ParseKeyToken(Fields[1], Spec.KeyCode))
		{
			OutError = "input event '" + std::string(Entry) + "' names an unknown key '"
				+ std::string(Fields[1]) + "'";
			return false;
		}
		else if (FieldCount > 3 || (FieldCount == 3 && !ParseEdgeToken(Fields[2], Spec.Type)))
		{
			OutError = "input event '" + std::string(Entry) + "' names an unknown edge '"
				+ std::string(Fields[2]) + "' (expected down/up)";
			return false;
		}

		OutSpecs.push_back(Spec);
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Options + the strict CLI / input-protection gate
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One declared INPUT of this run. Every one of them is registered BEFORE any conflict check, so
///        an argument combination that is refused later still cannot let an output overwrite an input.
struct FProtectedInput
{
	std::string Flag;        ///< the argument that declared it (`--content-dir`, ...)
	std::string Raw;         ///< the text the caller wrote (for diagnostics)
	std::string Compare;     ///< the canonical comparison key
	bool        bDirectory = false;
};

/// @brief One output this run is asked to produce.
struct FOutputRequest
{
	std::string           Flag;
	std::string           Raw;
	std::string           Compare;
	std::filesystem::path Path;
};

/// @brief Everything the gate resolved. Nothing here is written to disk.
struct FRunOptions
{
	bool bDemo          = false;
	bool bSimulate      = false;
	bool bHeadless      = false;
	bool bHdrPipeline   = true;
	// WAVE 2C: the optional AAA quality preset. `Default` (the only state a baseline run ever sees)
	// leaves every parameter untouched.
	Maho::EQualityPresetType QualityPreset = Maho::EQualityPresetType::Default;
	bool  bQualityPresetGiven = false;
	bool  bRenderScaleGiven   = false;
	float RenderScale         = 1.0f;
	bool bNoScripts     = false;
	bool bRequireScript = false;
	bool bShadowCopy    = false;

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	std::uint64_t FramesRequested  = 0; ///< `0` == unlimited (windowed only)
	bool          bFramesUnlimited = false;

	std::filesystem::path RecordPath;
	std::filesystem::path ComparePath;
	[[nodiscard]] bool Observing() const { return !RecordPath.empty() || !ComparePath.empty(); }

	std::filesystem::path PerfPath;
	Maho::FTaskTraceCaptureConfig Perf;
	bool bTrace = false;

	[[nodiscard]] std::uint64_t PerfFirst() const { return std::uint64_t{ Perf.WarmupFrames } + 1u; }
	[[nodiscard]] std::uint64_t PerfLast() const { return std::uint64_t{ Perf.WarmupFrames } + Perf.MaxFrames; }
	[[nodiscard]] bool Measuring(std::uint64_t Step) const { return Step >= PerfFirst() && Step <= PerfLast(); }

	double FixedDeltaSeconds = 1.0 / 60.0;

	std::filesystem::path ContentDir;
	std::filesystem::path PakPath;
	std::filesystem::path ScriptPath;
	std::filesystem::path ShaderLibraryPath;
	std::filesystem::path CapturePath;
	std::filesystem::path ReportPath;
	std::filesystem::path SaveFilePath;
	std::filesystem::path PipelineCachePath;
	std::filesystem::path InputScriptPath;

	std::string InputEventsInline;

	EScriptModeType ScriptMode      = EScriptModeType::None;
	bool            bScripted       = false;
	bool            bScriptDllsComplete = false;
	bool            bBuildScriptModules = false;
	bool            bInputScheduleGiven = false;

	[[nodiscard]] bool IsRealtime() const noexcept { return !bHeadless && !bInputScheduleGiven; }

	/// @brief `--script` names a path INSIDE the `--pak` archive (staged out before the import).
	bool            bScriptRelativeToPak = false;

	std::string ContentDirText;
	std::string PakText;
	std::string ScriptText;
	std::string ShaderLibraryText;
	std::string CaptureText;
	std::string ReportText;
	std::string SaveFileText;
	std::string PipelineCacheText;
	std::string InputScriptText;

	std::string ProgramDirectoryText;
	std::string AttemptTag;

	std::vector<std::string>     StartupModules;
	std::vector<FProtectedInput> ProtectedInputs;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The report
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FReport
{
	std::string Status = "Failed";
	std::string Error;

	EWorldModeType    WorldMode    = EWorldModeType::None;
	ECameraSourceType CameraSource = ECameraSourceType::None;
	EScriptModeType   ScriptMode   = EScriptModeType::None;

	std::string ShaderMode;
	std::string ShaderRevision;
	std::string ShaderLibraryPath;

	std::uint64_t FramesRequested  = 0;
	std::uint64_t FramesCompleted  = 0;
	std::uint64_t SimulationSteps = 0;
	std::uint64_t PendingSteps = 0;
	bool          bFramesUnlimited = false;

	std::uint64_t EntityCount   = 0;
	std::uint64_t MeshCount     = 0;
	std::uint64_t InstanceCount = 0;
	std::uint64_t DemoCubeCount = 0;

	bool          bCaptured            = false;
	std::uint64_t CaptureBytes         = 0;
	std::string   CaptureSha256;
	std::string   CapturePath;
	bool          bStaleCaptureRemoved = false;

	std::uint64_t ValidationErrors               = 0;
	std::uint64_t ValidationWarnings             = 0;
	std::uint64_t LiveGpuResourcesBeforeShutdown = 0;
	std::uint64_t ReclaimedGpuLeaks              = 0;

	double StartupMs  = 0.0;
	double AvgFrameMs = 0.0;

	bool        bHdrEnabled       = false;
	double      FixedDeltaSeconds = 1.0 / 60.0;
	std::string ScriptPath;
	std::string ScriptStartCallback;
	std::string ScriptTickCallback;
	std::string ScriptStopCallback;
	std::string ScriptErrorStage;
	std::string ScriptError;

	bool          bSaveLoadPerformed = false;
	bool          bSaveLoadRoundTrip = false;
	std::uint64_t SavedEntityCount   = 0;
	std::uint64_t LoadedEntityCount  = 0;
	std::string   SaveFilePath;

	std::uint32_t WindowWidth  = 0;
	std::uint32_t WindowHeight = 0;

	std::string ContentDir;
	std::string PakPath;
	std::string PipelineCachePath;
	bool        bPipelineCacheUsed  = false;
	bool        bPipelineCacheSaved = false;

	std::vector<std::string>     InstalledModules;
	bool                         bVulkanLoadedAtFinalization = false;
	std::vector<std::string>     Failures;
	std::vector<std::string>     Notes;
	std::vector<FPlayerCheck>    Checks;
	std::vector<FProtectedInput> ProtectedInputs;
};

[[nodiscard]] std::string ScheduledInputDigest(const std::vector<FInputEventSpec>& Input)
{
	Maho::FContentHasher InputHash;
	for (const auto& Event : Input)
	{
		InputHash.AppendU64(Event.FrameNumber);
		InputHash.AppendU32(Event.KeyCode);
		InputHash.AppendU32(static_cast<std::uint32_t>(Event.Type));
		// Preserve existing key-only recordings. Extra payload length follows the type.
		if (Event.Type == Maho::EInputEventType::MouseMove)
		{
			InputHash.AppendU32(std::bit_cast<std::uint32_t>(Event.MouseDeltaX));
			InputHash.AppendU32(std::bit_cast<std::uint32_t>(Event.MouseDeltaY));
		}
		else if (Event.Type == Maho::EInputEventType::WindowFocus)
		{
			InputHash.AppendU32(Event.bFocused ? 1u : 0u);
		}
	}
	return InputHash.Finalize256().ToHexString();
}

/// One bounded measurement. All serialization and trace analysis happen after the final
/// Runtime.OnFrame scope ends. Only CPU-owned values may survive runtime shutdown.
struct FPlayerPerf
{
	std::uint32_t WorkerCount = 0;
	std::uint32_t Measured = 0;
	std::uint32_t GpuFrames = 0;
	bool bGpuTruncated = false;
	Maho::SimulationPerf::FStepMetrics Metrics;
	std::vector<Maho::FRDGPassGpuTiming> Scratch;
	std::vector<Maho::FRDGPassGpuTiming> Gpu;

	void Start(const FRunOptions& Options, Maho::FEngineRuntime& Runtime)
	{
		WorkerCount = Runtime.GetWorkerPool()->GetWorkerCount();
		Metrics.Reserve(Options.Perf.MaxFrames);
		if (Options.bTrace)
		{
			Maho::GetTaskTrace().BeginCaptureWindow(Options.Perf);
		}
	}

	// The renderer publishes one earlier submission per slot reuse. Never wait for missing
	// tail frames or charge the returned GPU work to the CPU frame reading it back.
	void CollectGpu(const FRunOptions& Options, const Maho::IRenderService& Render)
	{
		if (bGpuTruncated || GpuFrames == Options.Perf.MaxFrames ||
			!Render.GetLastFrameGpuTimings(Scratch) || Scratch.empty())
		{
			return;
		}
		const std::uint64_t Frame = Scratch.front().FrameNumber;
		if (!Options.Measuring(Frame) || (!Gpu.empty() && Frame <= Gpu.back().FrameNumber))
		{
			return;
		}
		if (Scratch.size() > Options.Perf.MaxSpans - Gpu.size())
		{
			bGpuTruncated = true;
			return;
		}
		for (auto& Pass : Scratch)
		{
			Gpu.push_back(std::move(Pass));
		}
		++GpuFrames;
	}

	[[nodiscard]] std::string Finish(const FRunOptions& Options, const FReport& Report,
		const std::vector<FInputEventSpec>& Input, bool& Complete) const
	{
		Complete = Report.Failures.empty() && Measured == Options.Perf.MaxFrames;
		if (Options.bTrace)
		{
			auto& Trace = Maho::GetTaskTrace();
			const auto Status = Trace.GetCaptureStatus();
			Complete = Complete && Status.bCompleted && !Status.bTruncated
				&& Status.CapturedFrames == Measured && Status.StartFrame == Options.PerfFirst()
				&& Status.EndFrame == Options.PerfLast();
			if (!Status.bCompleted)
			{
				Trace.StopCaptureWindow();
			}
		}

		// ObserveWorld runs before the sample ends. Opening the stream, step
		// zero and final flush/close are outside these per-step measurements.
		const auto ObservationScope = !Options.RecordPath.empty()
			? " + per-step observation and recording (including buffered write I/O)"
			: !Options.ComparePath.empty()
				? " + per-step observation and comparison (including buffered read I/O)" : "";
		std::string Json = std::format(
			"{{\"schemaVersion\":1,\"complete\":{},\"warmupSteps\":{},\"requestedSteps\":{},"
			"\"context\":{{\"buildType\":\"{}\",\"workerCount\":{},\"worldModeType\":{},"
			"\"scriptModeType\":{},\"scheduledInputSha256\":\"{}\",\"shaderRevision\":{},"
			"\"width\":{},\"height\":{},\"headless\":{},\"simulationOnly\":{},\"startupMs\":{},\"framesCompleted\":{},"
			"\"fixedDeltaSeconds\":{},\"timeBudgetMs\":null,\"memoryBudgetBytes\":null}},"
			"\"simulationScope\":\"input + script + world through post-simulation barrier{}\","
			"\"memoryScope\":\"process FMemory including measurement and rendering\","
			"\"traceScope\":\"whole host frames including rendering and any final teardown\","
			"\"metrics\":",
			Complete, Options.Perf.WarmupFrames, Options.Perf.MaxFrames,
#if defined(MAHO_BUILD_DEBUG)
			"Debug",
#else
			"Release",
#endif
			WorkerCount, JsonQuoted(WorldModeName(Report.WorldMode)), JsonQuoted(ScriptModeName(Report.ScriptMode)),
			ScheduledInputDigest(Input), JsonQuoted(Report.ShaderRevision),
			Options.Width, Options.Height, Options.bHeadless, Options.bSimulate, Report.StartupMs, Report.FramesCompleted,
			Options.FixedDeltaSeconds, ObservationScope);
		Json += Metrics.ToJson();
		Json += ",\"trace\":";
		Json += Options.bTrace ? Maho::SimulationPerf::BuildTraceJson() : "null";
		Json += std::format(",\"gpu\":{{\"requested\":{},\"observedFrames\":{},\"truncated\":{},\"passes\":[",
			Options.bTrace && !Options.bSimulate, GpuFrames, bGpuTruncated);
		for (const auto& Pass : Gpu)
		{
			if (&Pass != &Gpu.front())
			{
				Json += ',';
			}
			Json += std::format("{{\"frame\":{},\"pass\":{},\"durationMs\":{}}}",
				Pass.FrameNumber, JsonQuoted(Pass.PassName), Pass.DurationMs);
		}
		Json += "]}}\n";
		return Json;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The service bundle (every entry optional: each phase checks what it actually got)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

struct FServices
{
	Maho::IRHI*                   Rhi        = nullptr;
	Maho::IRenderService*         Render     = nullptr;
	Maho::IRenderKitService*      Kit        = nullptr;
	Maho::IMaterialService*       Material   = nullptr;
	Maho::IPostProcessService*    Post       = nullptr;
	Maho::IAtmosphereService*     Atmosphere = nullptr;
	Maho::IAssetService*          Asset      = nullptr;
	Maho::IGameWorld*             World      = nullptr;
	Maho::ISceneMirror*           Mirror     = nullptr;
	Maho::IVirtualFileSystem*     Vfs        = nullptr;
	Maho::IPlatform*              Platform   = nullptr;
	Maho::IScriptService*         Script     = nullptr;
	Maho::IScriptBindingsService* Bindings   = nullptr;
	Maho::IProjectImporter*       Importer   = nullptr;
	Maho::IShaderProgramLibrary*  Shaders    = nullptr;
};

/// @brief One optional script callback, resolved ONCE by an existence probe (never by catching an error
///        that a defined-but-throwing callback would produce).
struct FScriptCallback
{
	bool        bPresent = false;
	std::string Name;
};

struct FScriptCallbacks
{
	FScriptCallback Start;
	FScriptCallback Tick;
	FScriptCallback Stop;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The player
// ══════════════════════════════════════════════════════════════════════════════════════════════════

class FPlayer
{
public:
	explicit FPlayer(std::string AttemptTag)
	{
		Options.AttemptTag = std::move(AttemptTag);
	}

	/// @brief Runs one complete invocation and returns the process exit code (0 == success).
	[[nodiscard]] int Execute(int Argc, char** Argv);

private:
	// ── The gate (touches NO output file and creates NO device) ────────────────────────────────
	[[nodiscard]] bool BuildOptions(const Maho::FCommandLine& CommandLine);
	[[nodiscard]] bool ResolveScriptCapability();
	[[nodiscard]] bool ValidateOutputs();
	void                 RegisterProtectedInput(std::string Flag, std::string Raw,
		const std::filesystem::path& Path, bool bDirectory);

	// ── Phases ─────────────────────────────────────────────────────────────────────────────────
	void                 ResolveServices();
	[[nodiscard]] bool LoadShaderLibrary();
	[[nodiscard]] bool CreatePlatformWindow();
	[[nodiscard]] bool CreateDevice();
	[[nodiscard]] bool InitializeAssets();
	[[nodiscard]] bool CreateRenderStack();
	[[nodiscard]] bool LoadContent();
	[[nodiscard]] bool LoadDemoWorld();
	[[nodiscard]] bool LoadImportedWorld(const std::filesystem::path& ProjectDir);
	[[nodiscard]] bool StagePakContent();
	[[nodiscard]] bool ResolveCameraFromManifest();
	[[nodiscard]] bool LoadScripts();
	[[nodiscard]] bool BeginWorldTrace();
	[[nodiscard]] bool ObserveWorld(std::uint64_t Step);
	[[nodiscard]] bool SubmitRenderFrame(Maho::FTaskSystem& Tasks, const Maho::FFrameAdvance& Advance);
	[[nodiscard]] bool RunFrames();

	// ── The single honest teardown (called INSIDE the final frame callback) ───────────────────
	void FinalizeRun();
	void SnapshotSceneCounters();
	void Teardown();
	[[nodiscard]] bool RunScriptStopCallback();
	[[nodiscard]] bool SaveLoadRoundTrip();
	[[nodiscard]] bool CaptureToTemp();
	[[nodiscard]] bool PromoteCapture();
	[[nodiscard]] bool WriteReport();

	// ── Helpers ────────────────────────────────────────────────────────────────────────────────
	void Fail(std::string Message);
	void Note(std::string Message);
	void AddCheck(std::string Label, bool bPassed);
	void PrintSummary();
	[[nodiscard]] bool ProbeScriptCallback(std::string_view Preferred, std::string_view Fallback,
		FScriptCallback& OutCallback);
	[[nodiscard]] std::string ModuleDllPath(std::string_view ModuleName) const;

	FRunOptions           Options;
	FServices             Services;
	FReport               Report;
	FScriptCallbacks      Callbacks;
	Maho::FEngineRuntime  Runtime;

	// The importer's result must OUTLIVE `ReleaseWorld()` (the importer writes live statistics into it).
	Maho::FProjectImportResult ImportResult;
	Maho::FWorldObjects Objects;
	Maho::Simulation::FGameplaySession Gameplay;
	std::unique_ptr<Maho::Simulation::FPlayerWorldTrace> WorldTrace;
	double ObservationMs = 0;
	double MaxObservationMs = 0;

	std::vector<FInputEventSpec> InputSchedule;

	Maho::FVFSMountHandle ContentMount{};
	std::filesystem::path PakStagingDir;
	std::string           CaptureTempPath;
	FFileFacts            CaptureFacts;

	std::uint64_t LastSlot       = 0;

	bool bProceed        = false;
	bool bRuntimeStarted = false;
	bool bAssetStarted   = false;
	bool bRhiStarted     = false;
	bool bRenderStarted  = false;
	bool bKitStarted     = false;
	bool bMaterialStarted = false;
	bool bPostStarted    = false;
	bool bScriptStarted  = false;
	bool bClosedByUser   = false;
	bool bFrameError     = false;
	bool bFramesAttempted = false;
	bool bFinalized      = false;
	bool bReportWritten  = false;

	std::uint64_t FramesCompleted = 0;
	double        TotalFrameMs    = 0.0;
};

// ── Diagnostics ────────────────────────────────────────────────────────────────────────────────

void FPlayer::Fail(std::string Message)
{
	if (Report.Error.empty())
	{
		Report.Error = Message;
	}
	Report.Failures.push_back(std::move(Message));
}

void FPlayer::Note(std::string Message)
{
	Report.Notes.push_back(std::move(Message));
}

void FPlayer::AddCheck(std::string Label, bool bPassed)
{
	FPlayerCheck Check;
	Check.Label   = std::move(Label);
	Check.bPassed = bPassed;
	Report.Checks.push_back(Check);
	if (!bPassed)
	{
		Fail("CheckFailed: " + Report.Checks.back().Label);
	}
}

std::string FPlayer::ModuleDllPath(std::string_view ModuleName) const
{
	return Options.ProgramDirectoryText + "/" + std::string(ModuleName) + ".dll";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CLI / input-protection gate
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPlayer::RegisterProtectedInput(std::string Flag, std::string Raw,
	const std::filesystem::path& Path, bool bDirectory)
{
	if (Raw.empty() || Path.empty())
	{
		return;
	}
	FProtectedInput Input;
	Input.Flag       = std::move(Flag);
	Input.Raw        = std::move(Raw);
	Input.Compare    = NormalizeComparePath(Path);
	Input.bDirectory = bDirectory;
	Options.ProtectedInputs.push_back(std::move(Input));
}

bool FPlayer::BuildOptions(const Maho::FCommandLine& CommandLine)
{
	// ── (1) Explicit empty / whitespace values are REFUSED, for every value-taking option ───────
	//
	// A `--content-dir=` is not "the default": it is a caller mistake that would otherwise degrade into
	// "some other content, silently". This list is the complete set of value-taking options, so a new one
	// cannot be added without landing in the gate.
	struct FValueOption
	{
		const char* Key;
		const char* Flag;
	};
	static constexpr FValueOption KValueOptions[] = {
		{ "content-dir", "--content-dir" },
		{ "pak", "--pak" },
		{ "quality-preset", "--quality-preset" },
		{ "render-scale", "--render-scale" },
		{ "capture", "--capture" },
		{ "runtime-report", "--runtime-report" },
		{ "world-record", "--world-record" },
		{ "world-compare", "--world-compare" },
		{ "perf-report", "--perf-report" },
		{ "perf-mode", "--perf-mode" },
		{ "perf-warmup", "--perf-warmup" },
		{ "perf-steps", "--perf-steps" },
		{ "shader-library", "--shader-library" },
		{ "pipeline-cache", "--pipeline-cache" },
		{ "width", "--width" },
		{ "height", "--height" },
		{ "frames", "--frames" },
		{ "script", "--script" },
		{ "save-file", "--save-file" },
		{ "input-script", "--input-script" },
		{ "input-events", "--input-events" },
		{ "fixed-dt", "--fixed-dt" },
	};
	for (const FValueOption& Option : KValueOptions)
	{
		if (CommandLine.Has(Option.Key) && TrimAscii(CommandLine.Get(Option.Key)).empty())
		{
			Fail(std::string("CliEmptyArgument: ") + Option.Flag
				+ " was given an empty / whitespace value");
			return false;
		}
	}

	// ── (2) Register EVERY declared input FIRST, before a conflict is even considered ──────────
	//
	// This is the load-bearing ordering: `--pak` + `--content-dir` is refused BELOW, but by then both
	// paths are already protected, so even the refused combination cannot let an output land on one.
	const std::filesystem::path ProgramDirectory =
		Maho::ProjectImport::PathFromText(Options.ProgramDirectoryText);
	if (Options.ProgramDirectoryText.empty() || ProgramDirectory.empty())
	{
		Fail("ExecutableDirectoryUnknown: the host cannot determine its own directory");
		return false;
	}
	if (!std::filesystem::is_directory(ProgramDirectory))
	{
		Fail("ExecutableDirectoryUnknown: '" + Options.ProgramDirectoryText + "' is not a directory");
		return false;
	}

	if (CommandLine.Has("content-dir"))
	{
		Options.ContentDirText = CommandLine.Get("content-dir");
		Options.ContentDir     = Maho::ProjectImport::PathFromText(Options.ContentDirText);
		RegisterProtectedInput("--content-dir", Options.ContentDirText, Options.ContentDir, true);
	}
	if (CommandLine.Has("pak"))
	{
		Options.PakText = CommandLine.Get("pak");
		Options.PakPath = Maho::ProjectImport::PathFromText(Options.PakText);
		RegisterProtectedInput("--pak", Options.PakText, Options.PakPath, false);
	}
	if (CommandLine.Has("script"))
	{
		Options.ScriptText = CommandLine.Get("script");
		Options.ScriptPath = Maho::ProjectImport::PathFromText(Options.ScriptText);
		RegisterProtectedInput("--script", Options.ScriptText, Options.ScriptPath, false);
	}
	if (CommandLine.Has("world-compare"))
	{
		Options.ComparePath = Maho::ProjectImport::PathFromText(CommandLine.Get("world-compare"));
		RegisterProtectedInput("--world-compare", CommandLine.Get("world-compare"), Options.ComparePath, false);
	}
	if (CommandLine.Has("world-record"))
	{
		Options.RecordPath = Maho::ProjectImport::PathFromText(CommandLine.Get("world-record"));
	}
	if (CommandLine.Has("input-script"))
	{
		Options.InputScriptText = CommandLine.Get("input-script");
		Options.InputScriptPath = Maho::ProjectImport::PathFromText(Options.InputScriptText);
		RegisterProtectedInput("--input-script", Options.InputScriptText, Options.InputScriptPath, false);
	}
	if (CommandLine.Has("shader-library"))
	{
		Options.ShaderLibraryText = CommandLine.Get("shader-library");
		Options.ShaderLibraryPath = Maho::ProjectImport::PathFromText(Options.ShaderLibraryText);
	}
	else
	{
		Options.ShaderLibraryPath = ProgramDirectory / "ShaderLibrary.bin";
		Options.ShaderLibraryText = Maho::ProjectImport::ToUtf8Text(Options.ShaderLibraryPath);
	}
	// The shader library is a declared INPUT either way (it is read before the device exists), so an
	// output can never be pointed at it.
	RegisterProtectedInput("--shader-library", Options.ShaderLibraryText, Options.ShaderLibraryPath, false);

	if (CommandLine.Has("pipeline-cache"))
	{
		Options.PipelineCacheText = CommandLine.Get("pipeline-cache");
		Options.PipelineCachePath = Maho::ProjectImport::PathFromText(Options.PipelineCacheText);
	}
	if (CommandLine.Has("capture"))
	{
		Options.CaptureText = CommandLine.Get("capture");
		Options.CapturePath = Maho::ProjectImport::PathFromText(Options.CaptureText);
	}
	if (CommandLine.Has("runtime-report"))
	{
		Options.ReportText = CommandLine.Get("runtime-report");
		Options.ReportPath = Maho::ProjectImport::PathFromText(Options.ReportText);
	}

	// ── (3) Conflicting sources are REFUSED (never resolved by a silent preference) ────────────
	Options.bDemo = CommandLine.GetBool("demo", false);
	if (Options.bDemo && CommandLine.Has("content-dir"))
	{
		Fail("CliConflictingSources: --demo and --content-dir name two different worlds");
		return false;
	}
	if (Options.bDemo && CommandLine.Has("pak"))
	{
		Fail("CliConflictingSources: --demo and --pak name two different worlds");
		return false;
	}
	if (CommandLine.Has("content-dir") && CommandLine.Has("pak"))
	{
		Fail("CliConflictingSources: --content-dir and --pak name two different content sources");
		return false;
	}
	if (!Options.bDemo && !CommandLine.Has("content-dir") && !CommandLine.Has("pak"))
	{
		Fail("CliMissingWorldSource: pass --demo, --content-dir=<dir> or --pak=<file>");
		return false;
	}
	if (CommandLine.Has("input-events") && CommandLine.Has("input-script"))
	{
		Fail("CliConflictingSources: --input-events and --input-script both declare an input schedule");
		return false;
	}

	// ── (4) Flags / numbers, with every conversion checked ────────────────────────────────────
	// Simulation has a logical viewport, but no display device. Reject conflicting
	// requests before any output file can be written or device created.
	Options.bSimulate = CommandLine.GetBool("simulate", false);
	// An unrecognized boolean returns its supplied default, hence two defaults
	// distinguish malformed input from both explicit true and explicit false.
	if (CommandLine.Has("simulate") && Options.bSimulate != CommandLine.GetBool("simulate", true))
	{
		Fail("CliInvalidValue: --simulate expects a boolean");
		return false;
	}
	if (Options.bSimulate && (CommandLine.GetBool("headless", false) || CommandLine.Has("capture")
		|| CommandLine.Has("shader-library") || CommandLine.Has("pipeline-cache") || CommandLine.Has("hdr")))
	{
		Fail("CliConflictingSources: --simulate cannot request offscreen rendering or graphics options");
		return false;
	}
	Options.bHeadless      = Options.bSimulate || CommandLine.GetBool("headless", false);
	Options.bHdrPipeline   = CommandLine.GetBool("hdr", true);
	// WAVE 2C: the optional AAA quality preset + its explicit render-scale override. Absent means the
	// historical baseline: `Default` changes nothing and the report gains no new fields.
	Options.QualityPreset = Maho::EQualityPresetType::Default;
	if (CommandLine.Has("quality-preset"))
	{
		if (!Maho::ParseQualityPreset(CommandLine.Get("quality-preset"), Options.QualityPreset))
		{
			Fail("CliInvalidValue: --quality-preset must be default or aaa");
			return false;
		}
		Options.bQualityPresetGiven = true;
	}
	if (CommandLine.Has("render-scale"))
	{
		double Scale = 0.0;
		if (!ParseDoubleToken(CommandLine.Get("render-scale"), Scale) || !std::isfinite(Scale)
			|| Scale < Maho::KPostProcessTsrMinRenderScale
			|| Scale > Maho::KPostProcessTsrMaxRenderScale)
		{
			Fail("CliInvalidValue: --render-scale must be a finite number in 0.5..1.0");
			return false;
		}
		Options.RenderScale = static_cast<float>(Scale);
		Options.bRenderScaleGiven = true;
	}
	Options.RenderScale = Options.bRenderScaleGiven
		? Maho::ResolveTsrRenderScale(Options.QualityPreset, std::optional<float>(Options.RenderScale))
		: Maho::ResolveTsrRenderScale(Options.QualityPreset, std::nullopt);
	Options.bNoScripts     = CommandLine.GetBool("no-scripts", false);
	Options.bShadowCopy    = CommandLine.GetBool("shadow-copy", false);
	Options.bRequireScript = CommandLine.GetBool("require-script", false)
		|| CommandLine.GetBool("script-mode", false);

	if (Options.bNoScripts && Options.bRequireScript)
	{
		Fail("CliConflictingSources: --no-scripts and --script-mode/--require-script contradict each other");
		return false;
	}
	if (Options.bNoScripts && CommandLine.Has("script"))
	{
		Fail("CliConflictingSources: --script names a script while --no-scripts forbids loading one");
		return false;
	}

	std::int64_t Width = 0;
	if (CommandLine.Has("width"))
	{
		if (!ParseSignedToken(CommandLine.Get("width"), Width) || Width <= 0 || Width > KMaxViewportEdge)
		{
			Fail("CliInvalidValue: --width must be an integer in 1.." + std::to_string(KMaxViewportEdge));
			return false;
		}
	}
	else
	{
		Width = Options.bHeadless ? 640 : 1280;
	}
	std::int64_t Height = 0;
	if (CommandLine.Has("height"))
	{
		if (!ParseSignedToken(CommandLine.Get("height"), Height) || Height <= 0
			|| Height > KMaxViewportEdge)
		{
			Fail("CliInvalidValue: --height must be an integer in 1.." + std::to_string(KMaxViewportEdge));
			return false;
		}
	}
	else
	{
		Height = Options.bHeadless ? 360 : 720;
	}
	Options.Width  = static_cast<std::uint32_t>(Width);
	Options.Height = static_cast<std::uint32_t>(Height);

	if (CommandLine.Has("frames"))
	{
		std::int64_t Frames = 0;
		if (!ParseSignedToken(CommandLine.Get("frames"), Frames) || Frames < 0)
		{
			Fail("CliInvalidValue: --frames must be a non-negative integer (0 == unlimited)");
			return false;
		}
		Options.FramesRequested  = static_cast<std::uint64_t>(Frames);
		Options.bFramesUnlimited = (Frames == 0);
	}
	else if (Options.bHeadless)
	{
		// A headless run must terminate: the documented benchmark default.
		Options.FramesRequested  = 30u;
		Options.bFramesUnlimited = false;
	}
	else
	{
		Options.FramesRequested  = 0u;
		Options.bFramesUnlimited = true;
	}
	if (Options.bFramesUnlimited && Options.bHeadless)
	{
		Fail("CliInvalidValue: --frames=0 (unlimited) cannot be combined with --headless or --simulate: an unbounded "
			"headless run can never terminate");
		return false;
	}

	if (CommandLine.Has("perf-report"))
	{
#if !MAHO_WITH_TRACE || !MAHO_WITH_STATS
		Fail("ProfilingUnavailable: --perf-report requires a Debug or Release build");
		return false;
#else
		Options.PerfPath = Maho::ProjectImport::PathFromText(CommandLine.Get("perf-report"));
		const auto Mode = CommandLine.Get("perf-mode", "trace");
		if (Mode != "trace" && Mode != "steps")
		{
			Fail("CliInvalidValue: --perf-mode must be trace or steps");
			return false;
		}
		Options.bTrace = Mode == "trace";
		std::uint64_t Warmup = 0;
		if (CommandLine.Has("perf-warmup") && !ParseUnsignedToken(CommandLine.Get("perf-warmup"), Warmup))
		{
			Fail("CliInvalidValue: --perf-warmup must be a non-negative integer");
			return false;
		}
		if (Warmup > UINT32_MAX || (!Options.bFramesUnlimited && Warmup >= Options.FramesRequested))
		{
			Fail("CliInvalidValue: --perf-warmup exceeds the capture range");
			return false;
		}
		// Even an unlimited windowed run must specify a bounded observation window.
		// One Runtime.OnFrame span per step is the minimum trace storage required.
		const auto Remaining = Options.bFramesUnlimited ? 0u : Options.FramesRequested - Warmup;
		std::uint64_t Steps = Remaining;
		if ((CommandLine.Has("perf-steps") && !ParseUnsignedToken(CommandLine.Get("perf-steps"), Steps))
			|| Steps == 0 || Steps > Options.Perf.MaxSpans || (!Options.bFramesUnlimited && Steps > Remaining))
		{
			Fail("CliInvalidValue: --perf-steps must be positive, fit the run and not exceed "
				+ std::to_string(Options.Perf.MaxSpans));
			return false;
		}
		// Mirror the private KMaxFrameBoundaries in Engine/Core/Private/Task/TaskTrace.cpp.
		// The independent MaxSpans limit can still truncate a dense trace earlier.
		constexpr std::uint64_t KMaxTraceFrames = 8192;
		if (Options.bTrace && Steps > KMaxTraceFrames)
		{
			Fail("CliInvalidValue: trace supports at most 8192 frames, use --perf-mode=steps for longer runs");
			return false;
		}
		Options.Perf.WarmupFrames = static_cast<std::uint32_t>(Warmup);
		Options.Perf.MaxFrames = static_cast<std::uint32_t>(Steps);
#endif
	}
	else if (CommandLine.Has("perf-warmup") || CommandLine.Has("perf-steps") || CommandLine.Has("perf-mode"))
	{
		Fail("CliInvalidValue: performance options require --perf-report");
		return false;
	}

	if (CommandLine.Has("fixed-dt"))
	{
		double FixedDelta = 0.0;
		if (!ParseDoubleToken(CommandLine.Get("fixed-dt"), FixedDelta) || !(FixedDelta > 0.0)
			|| !(FixedDelta <= 1.0) || !std::isfinite(FixedDelta))
		{
			Fail("CliInvalidValue: --fixed-dt must be a finite step in (0, 1] seconds");
			return false;
		}
		Options.FixedDeltaSeconds = FixedDelta;
	}

	// ── (5) Script capability: probed on disk, never assumed ──────────────────────────────────
	//
	// A `--script` path that does not exist as a PHYSICAL file is resolved INSIDE the `--pak` archive
	// (staged out before the import), which is the only way a packaged project can name its own entry
	// point. Without a `--pak` such a path is a plain input error and the gate refuses it.
	if (!Options.PakPath.empty() && !Options.ScriptPath.empty())
	{
		std::error_code ScriptFileError;
		Options.bScriptRelativeToPak =
			!std::filesystem::is_regular_file(Options.ScriptPath, ScriptFileError);
	}
	if (!ResolveScriptCapability())
	{
		return false;
	}

	// ── (6) The deterministic input schedule (inline spec or a file of the same grammar) ───────
	if (CommandLine.Has("input-events"))
	{
		Options.InputEventsInline = CommandLine.Get("input-events");
		std::string ParseError;
		if (!ParseInputSpec(Options.InputEventsInline, InputSchedule, ParseError))
		{
			Fail("CliInvalidValue: " + ParseError);
			return false;
		}
		Options.bInputScheduleGiven = true;
	}
	if (!Options.InputScriptPath.empty())
	{
		std::vector<std::byte> Bytes;
		if (!ReadWholeFile(Options.InputScriptPath, 4u * 1024u * 1024u, Bytes))
		{
			Fail("CliInvalidValue: --input-script '" + Options.InputScriptText + "' cannot be read");
			return false;
		}
		const std::string Text = Bytes.empty()
			? std::string()
			: std::string(reinterpret_cast<const char*>(Bytes.data()), Bytes.size());
		std::string ParseError;
		if (!ParseInputSpec(Text, InputSchedule, ParseError))
		{
			Fail("CliInvalidValue: --input-script " + ParseError);
			return false;
		}
		Options.bInputScheduleGiven = true;
	}
	// The frame trace measures one complete simulation step per host frame. A live render
	// callback can execute zero or several steps, so it cannot satisfy that measurement contract.
	if (!Options.RecordPath.empty() && !Options.ComparePath.empty())
	{
		Fail("CliInvalidValue: --world-record and --world-compare are mutually exclusive");
		return false;
	}
	if (Options.Observing() && (Options.IsRealtime() || Options.bFramesUnlimited))
	{
		Fail("CliInvalidValue: world traces require a finite fixed-step run");
		return false;
	}
	if (Options.IsRealtime() && !Options.PerfPath.empty())
	{
		Fail("CliInvalidValue: --perf-report needs --headless or an explicit input schedule");
		return false;
	}

	// ── (7) The save file: only the scripted game produces one, and never inside content ───────
	if (CommandLine.Has("save-file"))
	{
		Options.SaveFileText = CommandLine.Get("save-file");
		Options.SaveFilePath = Maho::ProjectImport::PathFromText(Options.SaveFileText);
	}
	else if (Options.bScripted)
	{
		const std::filesystem::path SaveRoot = ProgramDirectory / "Saved" / KAppName;
		Options.SaveFilePath = SaveRoot / "GameState.mscene";
		Options.SaveFileText = Maho::ProjectImport::ToUtf8Text(Options.SaveFilePath);
	}

	// ── (8) Every output is validated against every input and every other output ──────────────
	if (!ValidateOutputs())
	{
		return false;
	}

	// Keep one CPU module closure for both paths. Display plugins are resolved only
	// for rendered runs. InstallBatch determines actual startup order by dependency.
	for (const char* ModuleName : { "Paths", "Name", "Config", "Log", "VFS", "Reflect", "Archive",
		"Asset", "StandardAssets", "ECS", "WorldPartition", "GameWorld", "ProjectImporter" })
	{
		Options.StartupModules.push_back(ModuleDllPath(ModuleName));
	}
	if (!Options.bSimulate)
	{
		for (const char* ModuleName : { "Platform", "RHI", "ShaderProgram", "Render", "Material",
			"Atmosphere", "PostProcess", "SceneMirror", "RenderKit", "SceneRenderer" })
		{
			Options.StartupModules.push_back(ModuleDllPath(ModuleName));
		}
	}
	if (Options.bBuildScriptModules)
	{
		Options.StartupModules.push_back(ModuleDllPath("Script"));
		Options.StartupModules.push_back(ModuleDllPath("LuaScript"));
		Options.StartupModules.push_back(ModuleDllPath("ScriptBindings"));
	}
	else
	{
		Note("zero script DLLs requested in the startup batch");
	}
	return true;
}

bool FPlayer::ResolveScriptCapability()
{
	const std::filesystem::path ProgramDirectory =
		Maho::ProjectImport::PathFromText(Options.ProgramDirectoryText);

	const std::filesystem::path ScriptDll         = ProgramDirectory / "Script.dll";
	const std::filesystem::path LuaScriptDll      = ProgramDirectory / "LuaScript.dll";
	const std::filesystem::path ScriptBindingsDll = ProgramDirectory / "ScriptBindings.dll";

	std::size_t PresentCount = 0;
	std::error_code Error;
	if (std::filesystem::is_regular_file(ScriptDll, Error))
	{
		++PresentCount;
	}
	Error.clear();
	if (std::filesystem::is_regular_file(LuaScriptDll, Error))
	{
		++PresentCount;
	}
	Error.clear();
	if (std::filesystem::is_regular_file(ScriptBindingsDll, Error))
	{
		++PresentCount;
	}

	Options.bScriptDllsComplete = (PresentCount == 3u);
	const bool bPartialInstall   = (PresentCount != 0u) && (PresentCount != 3u);
	if (bPartialInstall)
	{
		// A partial script install is a BROKEN deployment, not a presentation bundle: running it as
		// Presentation would silently drop scripting the operator believes is shipped.
		Fail("CapabilityMissing: the script plugin set is INCOMPLETE (" + std::to_string(PresentCount)
			+ " of 3 present: Script.dll / LuaScript.dll / ScriptBindings.dll). Ship all three or none.");
		return false;
	}

	// Does the CONTENT ask for a script? A `<content-dir>/Scripts/Main.lua` is the project's own entry
	// point, so its presence is a request -- `--no-scripts` is the explicit opt-out.
	bool bContentHasScript = false;
	if (!Options.ContentDir.empty())
	{
		std::error_code ScriptError;
		bContentHasScript = std::filesystem::is_regular_file(Options.ContentDir / "Scripts" / "Main.lua",
			ScriptError);
	}

	const bool bScriptRequested = Options.bRequireScript || !Options.ScriptPath.empty()
		|| (bContentHasScript && !Options.bNoScripts);

	if (!Options.bScriptDllsComplete)
	{
		if (bScriptRequested)
		{
			const char* Reason = Options.bRequireScript
				? "--script-mode/--require-script"
				: (!Options.ScriptPath.empty() ? "--script" : "content Scripts/Main.lua");
			Fail(std::string("CapabilityMissing: this run requires scripting (") + Reason
				+ ") but Script.dll / LuaScript.dll / ScriptBindings.dll are absent from '"
				+ Options.ProgramDirectoryText + "'");
			return false;
		}
		Options.ScriptMode          = EScriptModeType::None;
		Options.bBuildScriptModules = false;
		Options.bScripted           = false;
		return true;
	}

	if (Options.bNoScripts)
	{
		Options.ScriptMode          = EScriptModeType::None;
		Options.bBuildScriptModules = false;
		Options.bScripted           = false;
		Note("--no-scripts: the script plugins are present but deliberately NOT loaded (Presentation)");
		return true;
	}

	const bool bHasEntryPoint = !Options.ScriptPath.empty() || bContentHasScript
		// A `--pak` bundle's entry point can only be inspected AFTER the archive is mounted and staged, so a
		// `--require-script` run against an archive DEFERS that decision to `LoadScripts` (which refuses
		// with `ScriptLoadFailed` when the staged tree really has no entry point).
		|| (!Options.PakPath.empty() && Options.bRequireScript);
	Options.bBuildScriptModules = !Options.bSimulate || bHasEntryPoint;
	Options.ScriptMode          = bHasEntryPoint ? EScriptModeType::Scripted : EScriptModeType::None;
	Options.bScripted           = bHasEntryPoint;

	if (Options.bRequireScript && !bHasEntryPoint)
	{
		Fail("CapabilityMissing: --script-mode/--require-script was requested but no script entry point "
			"exists (--script=<file> or <content-dir>/Scripts/Main.lua)");
		return false;
	}
	return true;
}

bool FPlayer::ValidateOutputs()
{
	std::vector<FOutputRequest> Outputs;
	auto AddOutput = [&Outputs](const char* Flag, const std::string& Raw,
		const std::filesystem::path& Path)
	{
		if (Raw.empty() || Path.empty())
		{
			return;
		}
		FOutputRequest Request;
		Request.Flag    = Flag;
		Request.Raw     = Raw;
		Request.Path    = Path;
		Request.Compare = NormalizeComparePath(Path);
		Outputs.push_back(std::move(Request));
	};

	AddOutput("--world-record", Maho::ProjectImport::ToUtf8Text(Options.RecordPath), Options.RecordPath);
	AddOutput("--capture", Options.CaptureText, Options.CapturePath);
	AddOutput("--perf-report", Maho::ProjectImport::ToUtf8Text(Options.PerfPath), Options.PerfPath);
	AddOutput("--runtime-report", Options.ReportText, Options.ReportPath);
	AddOutput("--save-file", Options.SaveFileText, Options.SaveFilePath);
	AddOutput("--pipeline-cache", Options.PipelineCacheText, Options.PipelineCachePath);

	// (a) two outputs may never name the same file.
	for (std::size_t Left = 0; Left < Outputs.size(); ++Left)
	{
		for (std::size_t Right = Left + 1u; Right < Outputs.size(); ++Right)
		{
			if (Outputs[Left].Compare == Outputs[Right].Compare)
			{
				Fail("OutputAliases: " + Outputs[Left].Flag + " and " + Outputs[Right].Flag
					+ " name the same path '" + Outputs[Left].Raw + "'");
				return false;
			}
		}
	}

	// (b) an output may never target or sit inside a protected INPUT. `--pipeline-cache` is compared
	//     against every input EXCEPT its own registration (it is the same file on purpose).
	for (const FOutputRequest& Output : Outputs)
	{
		for (const FProtectedInput& Input : Options.ProtectedInputs)
		{
			if (Output.Flag == Input.Flag)
			{
				continue;
			}
			const bool bAliases = Input.bDirectory ? PathIsSameOrUnder(Output.Compare, Input.Compare)
												   : (Output.Compare == Input.Compare);
			if (bAliases)
			{
				Fail("OutputInsideInput: " + Output.Flag + " '" + Output.Raw + "' "
					+ (Input.bDirectory ? "sits inside" : "aliases") + " the declared input " + Input.Flag
					+ " '" + Input.Raw + "'");
				return false;
			}
		}
	}

	// (c) an output may never name an EXISTING directory (a capture written "into" a directory is a
	//     silent no-op the operator would read as success), and its parent must not be a plain file.
	for (const FOutputRequest& Output : Outputs)
	{
		std::error_code Error;
		if (std::filesystem::is_directory(Output.Path, Error))
		{
			Fail("OutputIsDirectory: " + Output.Flag + " '" + Output.Raw + "' names an existing directory");
			return false;
		}
		Error.clear();
		const std::filesystem::path Parent = Output.Path.parent_path();
		if (!Parent.empty() && std::filesystem::exists(Parent, Error)
			&& !std::filesystem::is_directory(Parent, Error))
		{
			Fail("OutputParentNotDirectory: " + Output.Flag + " '" + Output.Raw
				+ "' has a parent that is not a directory");
			return false;
		}
	}

	// (d) inputs that must EXIST are checked here (still before any device or output is touched).
	if (!Options.ContentDir.empty())
	{
		std::error_code Error;
		if (!std::filesystem::is_directory(Options.ContentDir, Error))
		{
			Fail("InputMissing: --content-dir '" + Options.ContentDirText + "' is not a directory");
			return false;
		}
	}
	if (!Options.PakPath.empty())
	{
		std::error_code Error;
		if (!std::filesystem::is_regular_file(Options.PakPath, Error))
		{
			Fail("InputMissing: --pak '" + Options.PakText + "' is not a file");
			return false;
		}
	}
	if (!Options.ComparePath.empty())
	{
		std::error_code Error;
		if (!std::filesystem::is_regular_file(Options.ComparePath, Error))
		{
			Fail("InputMissing: --world-compare is not a file");
			return false;
		}
	}
	if (!Options.ScriptPath.empty() && !Options.bScriptRelativeToPak)
	{
		std::error_code Error;
		if (!std::filesystem::is_regular_file(Options.ScriptPath, Error))
		{
			Fail("InputMissing: --script '" + Options.ScriptText + "' is not a file");
			return false;
		}
	}

	Report.ProtectedInputs = Options.ProtectedInputs;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Services / shader library / window / device / render stack
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPlayer::ResolveServices()
{
	Services.Rhi        = Maho::GetRHI();
	Services.Render     = Maho::GetRenderService();
	Services.Kit        = Maho::GetRenderKit();
	Services.Material   = Maho::GetMaterialService();
	Services.Post       = Maho::GetPostProcess();
	Services.Atmosphere = Maho::GetAtmosphere();
	Services.Asset      = Maho::GetAssetService();
	Services.World      = Maho::GetGameWorld();
	Services.Mirror     = Maho::GetSceneMirror();
	Services.Vfs        = Maho::GetVFS();
	Services.Platform   = Maho::GetPlatform();
	Services.Script     = Maho::GetScriptService();
	Services.Bindings   = Maho::GetScriptBindings();
	Services.Importer   = Maho::GetProjectImporter();
	Services.Shaders    = Maho::GetShaderProgramLibrary();
}

bool FPlayer::LoadShaderLibrary()
{
	Report.ShaderLibraryPath = Options.ShaderLibraryText;
	if (Services.Shaders == nullptr)
	{
		Fail("ShaderLibraryLoadFailed: the ShaderProgram service is absent");
		return false;
	}

	std::error_code Error;
	if (!std::filesystem::is_regular_file(Options.ShaderLibraryPath, Error))
	{
		Fail("ShaderLibraryLoadFailed: '" + Options.ShaderLibraryText
			+ "' does not exist (pass --shader-library=<path>)");
		return false;
	}

	std::string Diagnostic;
	if (!Services.Shaders->LoadLibraryFromFile(Options.ShaderLibraryText, Maho::KShaderRevision,
			&Diagnostic))
	{
		Fail("ShaderLibraryLoadFailed: '" + Options.ShaderLibraryText + "' was refused: "
			+ (Diagnostic.empty() ? std::string("no diagnostic") : Diagnostic));
		return false;
	}

	Report.ShaderRevision = std::string(Maho::KShaderRevisionHex);
	Report.ShaderMode     = "spirv-only";
	return true;
}

bool FPlayer::CreatePlatformWindow()
{
	Maho::FWindowDesc Desc;
	Desc.Title     = KAppName;
	Desc.Width     = Options.Width;
	Desc.Height    = Options.Height;
	Desc.bHeadless = Options.bHeadless;

	if (Services.Platform == nullptr)
	{
		if (!Options.bHeadless)
		{
			Fail("PlatformMissing: Platform.dll is not installed, so no window can be created "
				"(--headless renders off-screen instead)");
			return false;
		}
		Note("Platform.dll is absent: the device renders headless (the documented CLI shape)");
		return true;
	}

	if (!Services.Platform->CreateWindow(Desc))
	{
		Fail("WindowCreationFailed: IPlatform::CreateWindow refused the window descriptor");
		return false;
	}

	Report.WindowWidth  = Services.Platform->GetWidth();
	Report.WindowHeight = Services.Platform->GetHeight();
	if (Report.WindowWidth == 0u || Report.WindowHeight == 0u)
	{
		Fail("WindowCreationFailed: the platform reports a zero-sized window");
		return false;
	}
	return true;
}

bool FPlayer::CreateDevice()
{
	if (Services.Rhi == nullptr)
	{
		Fail("DeviceInitFailed: RHI.dll is not installed (Maho::GetRHI() == nullptr)");
		return false;
	}
	Maho::FTaskSystem* const Tasks = Runtime.GetTaskSystem();
	if (Tasks == nullptr)
	{
		Fail("DeviceInitFailed: the runtime has no task system");
		return false;
	}

	// `K` is the DEVICE's own ring depth, read from the task system the runtime created for it, so the
	// renderer's ring and the device's ring can never disagree.
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = (Runtime.GetWorkerPool() != nullptr)
		? Runtime.GetWorkerPool()->GetParallelSlotCount()
		: 1u;

	if (!Services.Rhi->InitializeForPlatform(FramesInFlight, WorkerSlots))
	{
		Fail("DeviceInitFailed: IRHI::InitializeForPlatform failed (see the log for the driver's reason)");
		return false;
	}
	bRhiStarted = true;

	if (Options.PipelineCachePath.empty())
	{
		return true;
	}

	std::vector<std::byte> CacheBytes;
	if (ReadWholeFile(Options.PipelineCachePath, 64u * 1024u * 1024u, CacheBytes))
	{
		// A rejected blob is NOT fatal: the device simply recompiles its PSOs, and the RHI logs why.
		Report.bPipelineCacheUsed = Services.Rhi->LoadPipelineCacheBytes(
			std::span<const std::byte>(CacheBytes.data(), CacheBytes.size()));
		if (!Report.bPipelineCacheUsed)
		{
			Note("--pipeline-cache: the device refused the cached blob (it recompiles from scratch)");
		}
	}
	else
	{
		Note("--pipeline-cache: '" + Options.PipelineCacheText
			+ "' does not exist yet; this run creates it");
	}
	return true;
}

bool FPlayer::InitializeAssets()
{
	if (Services.World == nullptr || Services.Asset == nullptr || !Services.Asset->Initialize())
	{
		Fail("AssetInitFailed: required world or asset service unavailable");
		return false;
	}
	bAssetStarted = true;
	return true;
}

bool FPlayer::CreateRenderStack()
{
	if (Services.Render == nullptr)
	{
		Fail("RenderInitFailed: Render.dll is not installed");
		return false;
	}
	if (Services.Mirror == nullptr)
	{
		Fail("RenderInitFailed: SceneMirror.dll is not installed");
		return false;
	}
	if (Runtime.GetWorkerPool() == nullptr)
	{
		Fail("RenderInitFailed: the host has no worker pool");
		return false;
	}

	const std::size_t FramesInFlight = Services.Rhi->GetFramesInFlight();
	if (FramesInFlight == 0u)
	{
		Fail("RenderInitFailed: the device reports a ring depth of 0");
		return false;
	}
	if (!Services.Render->Initialize(*Runtime.GetWorkerPool(), FramesInFlight))
	{
		Fail("RenderInitFailed: IRenderService::Initialize refused the ring depth "
			+ std::to_string(FramesInFlight));
		return false;
	}
	bRenderStarted = true;

	if (!InitializeAssets())
	{
		return false;
	}

	if (Services.Post != nullptr)
	{
		Maho::FPostProcessConfig PostConfig;
		const Maho::FRHIExtent2D Extent = Services.Render->GetSwapchainExtent();
		PostConfig.InitialWidth  = (Extent.Width != 0u) ? Extent.Width : Options.Width;
		PostConfig.InitialHeight = (Extent.Height != 0u) ? Extent.Height : Options.Height;
		// `SceneColorTargetName` / `LdrColorTargetName` stay nullptr ON PURPOSE: `RenderKit`'s HDR resolve
		// feature is the ONE place that drives the chain (the kit owns the transfer function), so
		// registering the chain twice would resolve the same image twice.
		if (!Services.Post->Initialize(PostConfig))
		{
			Fail("PostProcessInitFailed: IPostProcessService::Initialize failed");
			return false;
		}
		bPostStarted = true;
	}

	if (Services.Material != nullptr)
	{
		if (!Services.Material->Initialize(Maho::FMaterialServiceConfig{}))
		{
			Fail("MaterialInitFailed: IMaterialService::Initialize failed");
			return false;
		}
		bMaterialStarted = true;
	}

	if (Services.Kit == nullptr)
	{
		Fail("RenderKitMissing: RenderKit.dll is not installed (no built-in geometry or 3D targets)");
		return false;
	}
	if (!Services.Kit->Initialize())
	{
		Fail("RenderKitInitFailed: IRenderKitService::Initialize failed");
		return false;
	}
	bKitStarted = true;

	Services.Kit->SetHdrPipelineEnabled(Options.bHdrPipeline);
	Report.bHdrEnabled = Services.Kit->IsHdrPipelineEnabled();
	// WAVE 2C: the presentation path publishes the AAA block LAST, after RenderKit's own `SetTaaEnabled`
	// (which runs inside `Kit->Initialize` and would otherwise force TAA over the preset's TSR). RenderKit
	// does not own the chain on this path (the host initialized it first), so its per-frame environment
	// sync is a strict no-op and cannot overwrite these parameters.
	if (Options.QualityPreset == Maho::EQualityPresetType::Aaa)
	{
		if (Services.Post == nullptr || !Services.Post->IsInitialized())
		{
			Fail("PostProcessInitFailed: --quality-preset=aaa requires the PostProcess chain");
			return false;
		}
		Maho::FPostProcessParams Params = Services.Post->GetParams();
		Maho::ApplyQualityPresetToPostProcess(Options.QualityPreset, Options.RenderScale, Params);
		Services.Post->SetParams(Params);
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// World loading
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FPlayer::LoadDemoWorld()
{
	if (Services.World == nullptr || (!Options.bSimulate && Services.Kit == nullptr))
	{
		Fail("DemoInitFailed: the world or the render kit is unavailable");
		return false;
	}

	// The same scene data is retained on the CPU. Only a renderer owns GPU mesh IDs.
	const std::uint32_t CubeMeshId = Options.bSimulate ? Maho::KInvalidMeshId : Services.Kit->GetBuiltinMeshId(0);
	if (!Options.bSimulate && CubeMeshId == Maho::KInvalidMeshId)
	{
		Fail("DemoInitFailed: the render kit has no built-in cube mesh");
		return false;
	}

	// The documented benchmark layout: an 8 x 6 grid of 48 cubes, deterministic in position, scale and
	// colour, so two runs of the same build are comparable by eye and by hash.
	constexpr std::uint32_t KColumns = 8u;
	constexpr std::uint32_t KRows    = 6u;
	constexpr float         KSpacing = 2.6f;

	std::uint32_t Spawned = 0;
	for (std::uint32_t Row = 0; Row < KRows; ++Row)
	{
		for (std::uint32_t Column = 0; Column < KColumns; ++Column)
		{
			Maho::FTransformComponent Transform;
			Transform.Position = Maho::FVec3{
				(static_cast<float>(Column) - 0.5f * static_cast<float>(KColumns - 1u)) * KSpacing,
				0.75f,
				-(static_cast<float>(Row) - 0.5f * static_cast<float>(KRows - 1u)) * KSpacing };
			Transform.RotationEuler = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			Transform.Scale         = Maho::FVec3{ 0.9f, 0.9f, 0.9f };

			// A deterministic hue ramp: identical on every run and every machine.
			const float Hue = static_cast<float>(Spawned) / 48.0f;
			const float R   = 0.35f + 0.6f * ((std::sin(Hue * 6.2831853f) + 1.0f) * 0.5f);
			const float G   = 0.35f + 0.6f * ((std::sin(Hue * 6.2831853f + 2.0943951f) + 1.0f) * 0.5f);
			const float B   = 0.35f + 0.6f * ((std::sin(Hue * 6.2831853f + 4.1887902f) + 1.0f) * 0.5f);

			Maho::FMeshRenderComponent Mesh;
			Mesh.MeshId      = CubeMeshId;
			Mesh.BaseColor   = Maho::FVec4{ R, G, B, 1.0f };
			Mesh.Roughness   = 0.35f;
			Mesh.Metallic    = 0.0f;
			Mesh.bVisible    = true;
			Mesh.bCastShadow = true;

			const auto Entity = Services.World->CreateEntity(Transform, Mesh);
			const auto Id = Maho::FEntityGuid::FromName("maho.demo.cube/1", Spawned);
			if (!Entity.IsValid() || !Services.World->RegisterEntityGuid(Entity, Id)
				|| !Objects.Add(*Services.World, Id, "Cube_" + std::to_string(Spawned), { Entity }))
			{
				Fail("DemoInitFailed: the world refused cube entity " + std::to_string(Spawned));
				return false;
			}
			++Spawned;
		}
	}

	// The demo camera is part of the benchmark scenery and it is reported as `DemoDefault` -- never as an
	// authored camera, because no manifest authored it.
	Maho::FTransformComponent CameraTransform;
	CameraTransform.Position = Maho::FVec3{ 0.0f, 7.5f, 18.0f };
	Maho::FCameraComponent Camera;
	Camera.Target      = Maho::FVec3{ 0.0f, 0.6f, 0.0f };
	Camera.Up          = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Camera.FovYRadians = 55.0f * Maho::KDegToRad;
	Camera.NearZ       = 0.1f;
	Camera.FarZ        = 250.0f;
	Camera.bPrimary    = true;
	const auto View = Services.World->CreateEntity(CameraTransform, Camera);
	const auto ViewId = Maho::FEntityGuid::FromName("maho.demo.camera/1");
	if (!View.IsValid() || !Services.World->RegisterEntityGuid(View, ViewId)
		|| !Objects.Add(*Services.World, ViewId, "Camera", { View }))
	{
		Fail("DemoInitFailed: the world refused the demo camera entity");
		return false;
	}

	if (Services.Mirror != nullptr)
	{
		// A physical mid-day key light + sky, in the engine's own units. The values are the documented
		// defaults of `FRenderSceneEnvironment`, written out so a reader sees what the benchmark is lit by.
		Maho::FRenderSceneEnvironment Environment;
		Environment.SunDirection        = Maho::FVec3{ 0.35f, 0.86f, 0.36f }.Normalized();
		Environment.SunColor            = Maho::FVec3{ 1.0f, 0.96f, 0.88f };
		Environment.SunIntensity        = 3.14f;
		Environment.SkyColor            = Maho::FVec3{ 0.55f, 0.72f, 0.95f };
		Environment.SkyIntensity        = 0.55f;
		Environment.GroundBounceColor   = Maho::FVec3{ 0.22f, 0.20f, 0.18f };
		Environment.FogDensity          = 0.0f;
		Environment.ExposureBias        = 0.0f;
		Environment.BloomIntensity      = 0.675f;
		Environment.ToneMapperType      = Maho::ProjectImport::KToneMapperAces;
		Environment.bEnableSky          = true;
		Environment.bAutoExposure       = false;
		Environment.AutoExposureMinEv100 = -4.0f;
		Environment.AutoExposureMaxEv100 = 12.0f;
		Environment.SunVolumetricScatteringIntensity = 1.0f;
		Services.Mirror->SetEnvironment(Environment);
	}

	Report.WorldMode     = EWorldModeType::Demo48Cube;
	Report.CameraSource  = ECameraSourceType::DemoDefault;
	Report.DemoCubeCount = Spawned;
	return true;
}

bool FPlayer::StagePakContent()
{
	if (Services.Vfs == nullptr)
	{
		Fail("PakStageFailed: --pak needs the VFS service, and VFS.dll is not installed");
		return false;
	}

	const Maho::FVFSMountHandle Mount = Services.Vfs->MountPak("/", Options.PakText, 0);
	if (!Mount.IsValid())
	{
		Fail("PakStageFailed: VFS refused to mount '" + Options.PakText
			+ "' (absent, or its header / table of contents is corrupt)");
		return false;
	}
	ContentMount = Mount;

	std::vector<Maho::FVFSFileInfo> Files;
	Services.Vfs->EnumerateFiles("/", true, Files);
	if (Files.empty())
	{
		Fail("PakStageFailed: '" + Options.PakText + "' contains no file");
		return false;
	}

	// The importer consumes a DIRECTORY (physical `.glb` / `.png` / `.mcmat` payloads), so an archive is
	// staged into an isolated scratch directory derived from this run's tag. Nothing is ever written back
	// into the archive or next to it.
	const std::filesystem::path Staging = Maho::ProjectImport::PathFromText(Options.ProgramDirectoryText)
		/ "Saved" / KAppName / "PakStaging" / Options.AttemptTag;

	std::error_code Error;
	std::filesystem::remove_all(Staging, Error);
	Error.clear();
	std::filesystem::create_directories(Staging, Error);
	if (Error)
	{
		Fail("PakStageFailed: cannot create the staging directory '" + Staging.generic_string()
			+ "': " + Error.message());
		return false;
	}

	for (const Maho::FVFSFileInfo& File : Files)
	{
		std::vector<std::byte> Bytes;
		if (!Services.Vfs->ReadFile(File.VirtualPath, Bytes))
		{
			Fail("PakStageFailed: cannot read '" + File.VirtualPath + "' out of the archive");
			return false;
		}
		std::string Relative = File.VirtualPath;
		while (!Relative.empty() && Relative.front() == '/')
		{
			Relative.erase(Relative.begin());
		}
		const std::filesystem::path Destination =
			Staging / Maho::ProjectImport::PathFromText(Relative);
		std::error_code DirectoryError;
		if (!Destination.parent_path().empty())
		{
			std::filesystem::create_directories(Destination.parent_path(), DirectoryError);
		}
		if (DirectoryError)
		{
			Fail("PakStageFailed: cannot create '" + Destination.parent_path().generic_string() + "'");
			return false;
		}
		std::ofstream Stream(Destination, std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			Fail("PakStageFailed: cannot write '" + Destination.generic_string() + "'");
			return false;
		}
		if (!Bytes.empty())
		{
			Stream.write(reinterpret_cast<const char*>(Bytes.data()),
				static_cast<std::streamsize>(Bytes.size()));
		}
		Stream.flush();
		if (!Stream)
		{
			Fail("PakStageFailed: cannot write '" + Destination.generic_string() + "' to its end");
			return false;
		}
	}

	PakStagingDir = Staging;
	return true;
}

bool FPlayer::LoadImportedWorld(const std::filesystem::path& ProjectDir)
{
	if (Services.Importer == nullptr)
	{
		Fail("WorldLoadFailed: ProjectImporter.dll is not installed");
		Report.WorldMode = EWorldModeType::LoadFailed;
		return false;
	}

	Maho::FProjectImportConfig Config;
	Config.ProjectDir      = ProjectDir;
	Config.bMountStreaming = true;
	Config.bSimulationOnly = Options.bSimulate;
	Config.bRequireInstanceIds = Options.Observing();
	// The host ACCEPTS a legal empty world (a benchmark bundle that only ships an environment), and the
	// import still reports `Manifest.bEmptyWorld` so the run states which world it really got.
	Config.bAllowEmptyWorld = true;

	std::string ImportError;
	if (!Services.Importer->ImportWorld(Config, ImportResult, &ImportError))
	{
		Report.WorldMode = EWorldModeType::LoadFailed;
		Fail("WorldLoadFailed: "
			+ (ImportError.empty() ? std::string("the importer refused the bundle") : ImportError));
		return false;
	}

	// Keep gameplay identity separate from the per-material ECS handles.
	for (auto& Logical : ImportResult.LogicalInstances)
	{
		if (!Logical.MasterGuid.IsValid())
		{
			continue; // Presentation-only legacy bundles have no gameplay identity.
		}
		std::ranges::sort(Logical.Parts, {}, &Maho::FProjectInstancePart::MaterialSlotIndex);
		std::vector<Maho::FEntity> Parts;
		Parts.reserve(Logical.Parts.size());
		for (const auto& Part : Logical.Parts)
		{
			Parts.push_back(Part.Entity);
		}
		const auto& Name = ImportResult.Manifest.Instances.at(Logical.ManifestIndex).InstanceId;
		if (!Objects.Add(*Services.World, Logical.MasterGuid, Name, std::move(Parts)))
		{
			Fail("WorldLoadFailed: ambiguous or stale logical instance " + Name);
			return false;
		}
	}
	Report.WorldMode = ImportResult.Manifest.bEmptyWorld ? EWorldModeType::EmptyWorld
														: EWorldModeType::NativePackage;
	return true;
}

bool FPlayer::ResolveCameraFromManifest()
{
	if (Services.World == nullptr)
	{
		return false;
	}

	const Maho::FProjectManifest& Manifest = ImportResult.Manifest;

	Maho::FTransformComponent Transform;
	Maho::FCameraComponent    Camera;
	Camera.Up       = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Camera.bPrimary = true;

	if (!Manifest.BenchmarkCameras.empty())
	{
		const Maho::FProjectBenchmarkCameraDesc& Authored = Manifest.BenchmarkCameras.front();
		Transform.Position  = Authored.Position;
		Camera.Target       = Authored.Target;
		Camera.FovYRadians  = Authored.FovYRadians;
		Camera.NearZ        = Authored.NearZ;
		Camera.FarZ         = Authored.FarZ;
		Report.CameraSource = ECameraSourceType::Authored;
	}
	else if (!Manifest.PlayerStarts.empty())
	{
		const Maho::FProjectPlayerStartDesc& Start = Manifest.PlayerStarts.front();
		// Eye height above the authored spawn point: a player start names FEET, a camera sits at the eyes.
		Transform.Position = Maho::FVec3{ Start.Position.X, Start.Position.Y + 1.6f, Start.Position.Z };
		const float Sin    = std::sin(Start.YawRadians);
		const float Cos    = std::cos(Start.YawRadians);
		Camera.Target      = Maho::FVec3{ Transform.Position.X + Sin, Transform.Position.Y,
			Transform.Position.Z + Cos };
		Camera.FovYRadians  = 60.0f * Maho::KDegToRad;
		Report.CameraSource = ECameraSourceType::Authored;
	}
	else
	{
		const Maho::FVec3 Extent = Manifest.BoundsMax - Manifest.BoundsMin;
		if (Extent.Length() <= 1.0e-3f)
		{
			// No authored camera and no usable bounds: report "no camera" instead of inventing a work
			// camera nobody authored.
			Report.CameraSource = ECameraSourceType::None;
			Note("the bundle authored no camera and declares no usable bounds: cameraSourceType=None");
			return true;
		}

		// A DIAGNOSTIC view derived from the world's own bounds. Reported as `BoundsDiagnostic`, never as
		// `Authored`, because no author placed it.
		const Maho::FVec3 Center = (Manifest.BoundsMin + Manifest.BoundsMax) * 0.5f;
		const float       Reach  = Extent.Length();
		const Maho::FVec3 Direction = Maho::FVec3{ 0.62f, 0.55f, 0.56f }.Normalized();
		Transform.Position = Maho::FVec3{ Center.X + Direction.X * Reach, Center.Y + Direction.Y * Reach,
			Center.Z + Direction.Z * Reach };
		Camera.Target       = Center;
		Camera.FovYRadians  = 60.0f * Maho::KDegToRad;
		Camera.NearZ        = 0.1f;
		Camera.FarZ         = (std::max)(500.0f, Reach * 8.0f);
		Report.CameraSource = ECameraSourceType::BoundsDiagnostic;
	}

	const auto View = Services.World->CreateEntity(Transform, Camera);
	const auto ViewId = Maho::FEntityGuid::FromName("maho.project.camera/1:" + Manifest.WorldName);
	if (!View.IsValid() || !Services.World->RegisterEntityGuid(View, ViewId)
		|| !Objects.Add(*Services.World, ViewId, "Camera", { View }))
	{
		Fail("WorldLoadFailed: the world refused the camera entity");
		return false;
	}

	if (Services.Importer != nullptr)
	{
		// The local-light table is ranked around the CAMERA, not around the spawn point.
		Services.Importer->RefreshEnvironmentLights(Transform.Position);
	}
	return true;
}

bool FPlayer::LoadContent()
{
	if (Options.bDemo)
	{
		return LoadDemoWorld();
	}

	std::filesystem::path ProjectDir = Options.ContentDir;
	if (!Options.PakPath.empty())
	{
		if (!StagePakContent())
		{
			return false;
		}
		ProjectDir = PakStagingDir;
		if (!Options.bScripted)
		{
			std::error_code ScriptError;
			if (std::filesystem::is_regular_file(PakStagingDir / "Scripts" / "Main.lua", ScriptError))
			{
				// Never a silent drop: the archive's own entry point is published as a note, with the exact
				// argument that would run it.
				Note("the archive carries 'Scripts/Main.lua' but this run is Presentation; pass "
					 "--script=Scripts/Main.lua (or --require-script) to run it as the scripted game");
			}
		}
	}

	if (Services.Vfs != nullptr && !Options.ContentDir.empty())
	{
		// A real VFS mount of the content directory: the project's own `Scripts/` tree is reachable through
		// the same mount table every other consumer reads. A refused mount is not fatal (the import reads
		// the physical path directly).
		ContentMount = Services.Vfs->MountPhysical("/Game",
			Maho::ProjectImport::ToUtf8Text(Options.ContentDir), 0, /*bReadOnly=*/true);
		if (!ContentMount.IsValid())
		{
			Note("VFS refused to mount the content directory at '/Game' (the import uses the physical path)");
		}
	}

	if (!LoadImportedWorld(ProjectDir))
	{
		return false;
	}
	if (ImportResult.Manifest.bEmptyWorld)
	{
		Report.CameraSource = ECameraSourceType::None;
		Note("the bundle declared an explicit EMPTY world (worldModeType=EmptyWorld)");
		return true;
	}
	return ResolveCameraFromManifest();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Scripting
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FPlayer::ProbeScriptCallback(std::string_view Preferred, std::string_view Fallback,
	FScriptCallback& OutCallback)
{
	OutCallback = FScriptCallback{};
	if (Services.Script == nullptr)
	{
		return true;
	}

	Maho::IScriptLanguage* Language = Services.Script->GetActiveLanguage();
	if (Language == nullptr)
	{
		Note("no active script language: optional callbacks are treated as absent");
		return true;
	}

	if (Language->GetName() != KSupportedScriptLanguage)
	{
		// The absent-vs-throwing distinction needs a language-level existence probe (`type(f)` in Lua). A
		// backend without one cannot answer the question, and guessing would either swallow a real error
		// or report a missing optional callback as a failure -- both dishonest. So it is refused.
		Fail("ScriptCapabilityUnsupported: the active script language '"
			+ std::string(Language->GetName())
			+ "' has no existence probe, so an absent optional callback cannot be told apart from a "
			  "throwing one");
		return false;
	}

	const std::string_view Candidates[2] = { Preferred, Fallback };
	for (const std::string_view Candidate : Candidates)
	{
		if (Candidate.empty())
		{
			continue;
		}
		const std::string Code = "return type(" + std::string(Candidate) + ")";
		const Maho::FScriptCallResult Result = Services.Script->ExecuteString(Code, "maho_probe");
		if (!Result.bSucceeded)
		{
			// The PROBE failing means the VM is broken: that is a real error, not "absent".
			Report.ScriptErrorStage = "Probe";
			Report.ScriptError      = Result.ErrorMessage;
			Fail("ScriptError: probing '" + std::string(Candidate) + "' failed: " + Result.ErrorMessage);
			return false;
		}
		const bool bIsFunction = (Result.ReturnValue.Type == Maho::EScriptValueType::String)
			&& (Result.ReturnValue.AsString() == "function");
		if (bIsFunction)
		{
			OutCallback.bPresent = true;
			OutCallback.Name     = std::string(Candidate);
			return true;
		}
	}
	OutCallback.bPresent = false;
	return true;
}

bool FPlayer::LoadScripts()
{
	if (!Options.bScripted)
	{
		Report.ScriptMode = EScriptModeType::None;
		return true;
	}
	if (Services.Script == nullptr || Services.Bindings == nullptr)
	{
		Fail("CapabilityMissing: the script service or the script bindings are absent");
		return false;
	}

	std::filesystem::path ScriptPath = Options.ScriptPath;
	if (!ScriptPath.empty() && Options.bScriptRelativeToPak)
	{
		ScriptPath = PakStagingDir / ScriptPath;
	}
	if (ScriptPath.empty())
	{
		// A project's own entry point: `<content-dir>/Scripts/Main.lua`, or the same path inside a `--pak`
		// bundle once the archive has been staged out.
		ScriptPath = (PakStagingDir.empty() ? Options.ContentDir : PakStagingDir) / "Scripts" / "Main.lua";
	}
	std::error_code Error;
	if (!std::filesystem::is_regular_file(ScriptPath, Error))
	{
		Report.ScriptErrorStage = "Load";
		Fail("ScriptLoadFailed: the script entry point '" + Maho::ProjectImport::ToUtf8Text(ScriptPath)
			+ "' does not exist");
		return false;
	}
	Report.ScriptPath = Maho::ProjectImport::ToUtf8Text(ScriptPath);
	Report.ScriptMode = EScriptModeType::Scripted;

	// A VM already initialized at plugin startup may resolve relative scripts
	// against its original root. Execute the same physical file we validated.
	const auto Entry = std::filesystem::absolute(ScriptPath, Error);
	if (Error)
	{
		Report.ScriptErrorStage = "Load";
		Fail("ScriptLoadFailed: cannot resolve " + Report.ScriptPath + ": " + Error.message());
		return false;
	}
	const auto ScriptsDirectory = Entry.parent_path();
	if (!Services.Script->Initialize(Maho::ProjectImport::ToUtf8Text(ScriptsDirectory)))
	{
		Report.ScriptErrorStage = "Load";
		Fail("ScriptLoadFailed: IScriptService::Initialize('"
			+ Maho::ProjectImport::ToUtf8Text(ScriptsDirectory) + "') failed");
		return false;
	}
	bScriptStarted = true;

	// The bindings publish `World.*` / `Input.*` / `Time.*` / `Log.*`. `BindAll` is idempotent, and it is
	// called AFTER `Initialize` because the service replays whatever was registered before the VM existed.
	Services.Bindings->SetWorldObjects(&Objects);
	if (!Services.Bindings->BindAll())
	{
		Note("IScriptBindingsService::BindAll reported no script service; the script API is unavailable");
	}

	if (!Gameplay.Register(*Services.Script))
	{
		Fail("GameplayRegistrationFailed: " + Gameplay.Error());
		return false;
	}
	const Maho::FScriptCallResult LoadResult =
		Services.Script->ExecuteFile(Maho::ProjectImport::ToUtf8Text(Entry));
	if (!LoadResult.bSucceeded)
	{
		Report.ScriptErrorStage = "Load";
		Report.ScriptError      = LoadResult.ErrorMessage;
		Fail("ScriptError: loading '" + Report.ScriptPath + "' failed: " + LoadResult.ErrorMessage);
		return false;
	}

	if (!ProbeScriptCallback("OnPlayStart", "OnStart", Callbacks.Start)
		|| !ProbeScriptCallback("OnPlayTick", "OnTick", Callbacks.Tick)
		|| !ProbeScriptCallback("OnPlayStop", "OnShutdown", Callbacks.Stop))
	{
		return false;
	}
	Report.ScriptStartCallback = Callbacks.Start.bPresent ? Callbacks.Start.Name : std::string("<absent>");
	Report.ScriptTickCallback  = Callbacks.Tick.bPresent ? Callbacks.Tick.Name : std::string("<absent>");
	Report.ScriptStopCallback  = Callbacks.Stop.bPresent ? Callbacks.Stop.Name : std::string("<absent>");

	if (Callbacks.Start.bPresent)
	{
		const Maho::FScriptCallResult Result = Services.Script->CallGlobal(Callbacks.Start.Name);
		if (!Result.bSucceeded)
		{
			Report.ScriptErrorStage = "Start";
			Report.ScriptError      = Result.ErrorMessage;
			Fail("ScriptError: " + Callbacks.Start.Name + "() failed: " + Result.ErrorMessage);
			return false;
		}
	}
	// Scripts may declare geometry and actors when loading or in OnStart.
	// Resolve references only after all startup declarations are complete.
	if (!Gameplay.Seal(*Services.World, Objects))
	{
		Fail("GameplayConfigurationFailed: " + Gameplay.Error());
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Frames
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FPlayer::BeginWorldTrace()
{
	auto Digest = [this](const std::string& File, std::string& Out)
	{
		Out = "-";
		if (File.empty())
		{
			return true;
		}
		FFileFacts Facts;
		std::string Error;
		if (!InspectFile(Maho::ProjectImport::PathFromText(File), Facts, Error))
		{
			Fail("WorldTraceFailed: " + Error);
			return false;
		}
		Out = Facts.Sha256.ToHexString();
		return true;
	};
	std::string ManifestHash, ScriptHash;
	if (!Digest(ImportResult.Manifest.ManifestPath, ManifestHash) || !Digest(Report.ScriptPath, ScriptHash))
	{
		return false;
	}
#if defined(MAHO_BUILD_DEBUG)
	constexpr auto Build = "Debug";
#elif defined(MAHO_BUILD_SHIPPING)
	constexpr auto Build = "Shipping";
#else
	constexpr auto Build = "Release";
#endif
	const auto Descriptor = std::format(
		"world={} build={} workers={} steps={} dt={} viewport={}x{} manifest={} script={} input={}",
		WorldModeName(Report.WorldMode), Build, Runtime.GetWorkerPool()->GetWorkerCount(),
		Options.FramesRequested, Options.FixedDeltaSeconds, Options.Width, Options.Height,
		ManifestHash, ScriptHash, ScheduledInputDigest(InputSchedule));
	WorldTrace = std::make_unique<Maho::Simulation::FPlayerWorldTrace>(
		Maho::FEntityGuid::FromName(Options.AttemptTag));
	if (!WorldTrace->Open(Options.RecordPath, Options.ComparePath, Options.AttemptTag, Descriptor))
	{
		Fail(WorldTrace->Error());
		return false;
	}
	return ObserveWorld(0);
}

bool FPlayer::ObserveWorld(std::uint64_t Step)
{
	MAHO_TRACE_SCOPE("Simulation.Observation", Maho::ETraceSpanCategoryType::FrameScope);
	const auto Started = Now();
	Maho::FWorldObservation Observation;
	Observation.Step = Step;
	if (!Observation.Capture(*Services.World, Objects))
	{
		Fail(std::format("WorldTraceFailed: step={} missing logical identity or inconsistent parts", Step));
		return false;
	}
	Gameplay.Record(Observation);
	Observation.RecordWork(Maho::FEntityGuid::FromName("maho.world/1"), "objectVisits", Objects.Ordered().size());
	if (!WorldTrace->Emit(std::move(Observation)))
	{
		Fail(WorldTrace->Error());
		return false;
	}
	const auto Elapsed = ElapsedMs(Started, Now());
	ObservationMs += Elapsed;
	MaxObservationMs = (std::max)(Elapsed, MaxObservationMs);
	return true;
}

bool FPlayer::SubmitRenderFrame(Maho::FTaskSystem& Tasks, const Maho::FFrameAdvance& Advance)
{
	// The world has finished publishing. Recording workers may still read
	// its component columns until they publish every list to Render.SubmitFrame.
	Maho::FRenderSceneRead Read(*Services.Mirror, Advance.Frame);
	if (!Read)
	{
		Fail("RenderFrameFailed: could not open the scene read phase");
		return false;
	}

	try
	{
		const auto Previous = Services.Rhi->GetCurrentFrameEpoch();
		Services.Render->BuildFrame(Tasks, Advance);
		const auto Submit = Services.Render->GetLastSubmitTaskHandle();
		if (Submit.IsValid())
		{
			Tasks.Wait(Submit);
			const auto Receipt = Services.Render->GetLastFrameReceipt();
			if (Receipt.Epoch <= Previous || Receipt.Slot != Advance.Slot ||
				!Receipt.DeviceGeneration || Receipt.DeviceGeneration != Services.Rhi->GetDeviceGeneration())
			{
				Fail("RenderFrameFailed: graphics submission rejected");
				return false;
			}
			if (Receipt.PresentStatus == Maho::ERHIPresentStatus::Failed)
			{
				Fail("RenderFrameFailed: presentation failed after submission");
				return false;
			}
			return true;
		}
	}
	catch (...)
	{
		Tasks.Wait();
		Fail("RenderFrameFailed: exception during frame construction or submission");
		return false;
	}

	// A partial graph may have readers but no submit task to join them.
	Tasks.Wait();
	Fail("RenderFrameFailed: no submit task for the current frame");
	return false;
}

bool FPlayer::RunFrames()
{
	Maho::FTaskSystem* const           Tasks    = Runtime.GetTaskSystem();
	Maho::IGameWorld* const            World    = Services.World;
	Maho::IRenderService* const        Render   = Services.Render;
	Maho::IPlatform* const             Platform = Services.Platform;
	Maho::IScriptBindingsService* const Bindings = Services.Bindings;
	Maho::IScriptService* const        Script   = Services.Script;

	if (Tasks == nullptr)
	{
		Fail("FrameLoopFailed: the runtime has no task system");
		return false;
	}

	const bool         bScripted    = Options.bScripted;
	const bool         bTickPresent = Callbacks.Tick.bPresent;
	const std::string  TickName     = Callbacks.Tick.Name;
	const double       FixedDelta   = Options.FixedDeltaSeconds;
	const std::uint64_t Requested   = Options.FramesRequested;
	const bool         bUnlimited   = Options.bFramesUnlimited;

	// Canonicalize the schedule once before either the recording or performance digest.
	const bool bRealtime = Options.IsRealtime();
	Maho::FSimulationInput Input(InputSchedule, !bRealtime);
	if (Options.Observing() && !BeginWorldTrace())
	{
		return false;
	}
	bFramesAttempted = true;
	Maho::Simulation::FSceneStep3d Driver(World, *Tasks, FixedDelta);
	const auto& Clock = Driver.Clock();
	auto ViewWidth = Options.Width;
	auto ViewHeight = Options.Height;
	std::uint64_t LiveCursor = 0;
	std::vector<Maho::FInputFrame> LiveFrames;
	const bool bProfiling = !Options.PerfPath.empty();
	FPlayerPerf Perf;
	if (bProfiling)
	{
		Perf.Start(Options, Runtime);
	}

	Runtime.Run([&](Maho::FEngineRuntime& RuntimeRef, const Maho::FFrameAdvance& Advance,
		double DeltaSeconds)
	{
		const FTimePoint FrameBegin = Now();

		if (Platform != nullptr)
		{
			Platform->PollEvents(Advance.Frame);
			if (Platform->ShouldClose())
			{
				bClosedByUser = true;
				RuntimeRef.RequestExit();
			}
		}

		if (bRealtime && Platform != nullptr)
		{
			// Live windows follow resize events. A minimized window has no new
			// viewport; retain the last drawable extent until the window returns.
			const auto Width = Platform->GetWidth();
			const auto Height = Platform->GetHeight();
			if (Width && Height)
			{
				ViewWidth = Width;
				ViewHeight = Height;
			}
			Platform->ReadInputFrames(LiveCursor, LiveFrames);
			for (const auto& Frame : LiveFrames)
			{
				if (!Input.PushLive(Frame))
				{
					Fail("InputError: duplicate or out-of-order platform frame or nonfinite mouse motion");
					bFrameError = true;
					break;
				}
			}
		}

		// Runtime starts at dt=0. Request one initial playable step, then
		// render the latest committed world after zero or more fixed steps.
		if (!(bRealtime && Advance.Frame != 1 ? Driver.Accumulate(DeltaSeconds) : Driver.RequestSteps()))
		{
			Fail("SimulationClockError: invalid time or unrepresentable step count");
			bFrameError = true;
		}

		const bool bMeasure = bProfiling && Options.Measuring(Advance.Frame);
		if (bMeasure && Perf.Measured == 0)
		{
			Perf.Metrics.Begin();
		}
		const auto SimulationStart = bMeasure ? Now() : FTimePoint{};
		while (!bFrameError && Clock.CanStep())
		{
			const auto Step = Clock.CompletedSteps() + 1;
			{
				MAHO_TRACE_SCOPE("Simulation.Input", Maho::ETraceSpanCategoryType::FrameScope);
				if (!Input.BeginStep(Step))
				{
					Fail("InputError: duplicate, late or skipped simulation step or nonfinite mouse motion");
					bFrameError = true;
					break;
				}
				if (Bindings != nullptr)
				{
					Bindings->UpdateInputSnapshot(Input.GetFrame());
					Maho::FScriptTimeFrame TimeFrame;
					TimeFrame.FrameNumber       = Step;
					TimeFrame.DeltaSeconds      = FixedDelta;
					TimeFrame.ElapsedSeconds    = Clock.ElapsedSeconds();
					TimeFrame.FixedDeltaSeconds = FixedDelta;
					Bindings->UpdateTimeSnapshot(TimeFrame);
				}
			}

			const auto StepResult = Driver.Advance(Advance, Step, [&]
			{
				if (bScripted && bTickPresent && Script != nullptr)
				{
					MAHO_TRACE_SCOPE("Simulation.ScriptTick", Maho::ETraceSpanCategoryType::FrameScope);
					const Maho::FScriptValue Arguments[1] = { Maho::FScriptValue::MakeDouble(FixedDelta) };
					const Maho::FScriptCallResult Result = Script->CallGlobal(TickName, Arguments);
					if (!Result.bSucceeded)
					{
						Report.ScriptErrorStage = "Tick";
						Report.ScriptError = Result.ErrorMessage;
						Fail("ScriptError: " + TickName + "() failed on frame " + std::to_string(Step)
							+ ": " + Result.ErrorMessage);
						bFrameError = true;
						return false;
					}
				}
				// OnTick sees the last committed step. Commit the character and
				// camera before building world tasks. Rendering follows the final commit.
				if (bScripted && !Gameplay.Advance(*World, Input.GetControls(), FixedDelta, ViewWidth, ViewHeight))
				{
					Fail(std::format("GameplayStepFailed: step={} {}", Step, Gameplay.Error()));
					bFrameError = true;
					return false;
				}
				return true;
			});
			if (StepResult.Status != Maho::Simulation::ESceneStepType::Committed)
			{
				if (!bFrameError)
				{
					Fail(std::format("SimulationPublicationFailed: step={} status={}", Step,
						static_cast<unsigned>(StepResult.Status)));
				}
				bFrameError = true;
				break;
			}
			if (WorldTrace && !ObserveWorld(Step))
			{
				bFrameError = true;
				break;
			}
			// Bound real-time catch-up by a simulation interval, preserving unpaid steps for
			// the next callback. Replays never read wall time here.
			if (bRealtime && Clock.CanStep() && ElapsedMs(FrameBegin, Now()) >= FixedDelta * 1000.0)
			{
				break;
			}
		}
		Report.SimulationSteps = Clock.CompletedSteps();
		Report.PendingSteps = Clock.PendingSteps();

		if (!bFrameError)
		{
			if (bMeasure && World != nullptr)
			{
				const double SimulationMs = ElapsedMs(SimulationStart, Now());
				Perf.Metrics.Record(Advance.Frame, SimulationMs, World->GetEntityCount());
				++Perf.Measured;
			}

			if (Render != nullptr)
			{
				bFrameError = !SubmitRenderFrame(*Tasks, Advance);
				if (!bFrameError && Options.bTrace && Advance.Frame >= Options.PerfFirst())
				{
					Perf.CollectGpu(Options, *Render);
				}
			}
		}

		if (!bFrameError)
		{
			LastSlot = Advance.Slot;
			++FramesCompleted;
			TotalFrameMs += ElapsedMs(FrameBegin, Now());
		}

		const bool bLastFrame = bFrameError || bClosedByUser
			|| (!bUnlimited && Advance.Frame >= Requested);
		if (bLastFrame)
		{
			// The WHOLE honest teardown happens here, while every service is still loaded: the runtime
			// unloads its module batch as soon as this callback returns.
			FinalizeRun();
			RuntimeRef.RequestExit();
		}
	});

	// No service pointer may be touched past this point: `Run` has already unloaded the module batch.
	if (!bFinalized)
	{
		Fail("FrameLoopFailed: the frame loop ended without reaching its finalization boundary");
	}
	if (Options.bSimulate && Runtime.GetModules().InstalledCount() != 0u)
	{
		Fail("SimulationShutdownFailed: runtime modules remain installed");
	}
	if (bProfiling)
	{
		bool Complete = false;
		const auto Json = Perf.Finish(Options, Report, InputSchedule, Complete);
		std::string Error;
		if (!WriteTextFileAtomic(Options.PerfPath, Json, Options.AttemptTag, Error))
		{
			Fail("PerfReportWriteFailed: " + Error);
		}
		if (!Complete)
		{
			Fail("PerfCaptureIncomplete: failed run, partial window or truncated trace");
		}
	}
	if (WorldTrace && Report.Failures.empty())
	{
		if (Report.SimulationSteps != Requested)
		{
			Fail("WorldTraceFailed: incomplete run");
		}
		else if (!WorldTrace->Finish())
		{
			Fail(WorldTrace->Error());
		}
	}
	if (bProfiling || Options.bSimulate || WorldTrace)
	{
		bReportWritten = WriteReport();
	}
	return Report.Failures.empty();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The single honest teardown
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FPlayer::SnapshotSceneCounters()
{
	if (Services.World != nullptr)
	{
		Report.EntityCount = static_cast<std::uint64_t>(Services.World->GetEntityCount());
	}
	if (Services.Render != nullptr)
	{
		Report.MeshCount = static_cast<std::uint64_t>(Services.Render->GetLiveMeshGeometryCount());
	}
	if (Options.bSimulate && Services.World != nullptr)
	{
		Report.InstanceCount = Services.World->Query().WithAll<Maho::FTransformComponent,
			Maho::FMeshRenderComponent>().Count();
	}
	else if (Services.World && Services.Render && !bFrameError && FramesCompleted)
	{
		// One final census while the last rendered world is still intact.
		// The CPU-only report above intentionally counts hidden meshes too.
		Services.World->Query().WithAll<Maho::FTransformComponent>().ForEach(
			[this](const Maho::FMeshRenderComponent& Mesh)
			{
				if (Mesh.bVisible) { ++Report.InstanceCount; }
			});
	}
}

bool FPlayer::RunScriptStopCallback()
{
	if (!Options.bScripted || !Callbacks.Stop.bPresent || Services.Script == nullptr)
	{
		return true;
	}
	const Maho::FScriptCallResult Result = Services.Script->CallGlobal(Callbacks.Stop.Name);
	if (!Result.bSucceeded)
	{
		Report.ScriptErrorStage = "Stop";
		Report.ScriptError      = Result.ErrorMessage;
		Fail("ScriptError: " + Callbacks.Stop.Name + "() failed: " + Result.ErrorMessage);
		return false;
	}
	return true;
}

bool FPlayer::SaveLoadRoundTrip()
{
	if (Options.SaveFilePath.empty() || Services.World == nullptr)
	{
		return true;
	}

	Report.bSaveLoadPerformed = true;
	Report.SaveFilePath       = Options.SaveFileText;

	if (!Services.World->SaveSceneFile(Options.SaveFileText))
	{
		Fail("SaveLoadFailed: SaveSceneFile('" + Options.SaveFileText + "') failed");
		return false;
	}
	Report.SavedEntityCount = static_cast<std::uint64_t>(Services.World->GetEntityCount());

	if (!Services.World->LoadSceneFile(Options.SaveFileText, /*bClearFirst=*/true))
	{
		Fail("SaveLoadFailed: LoadSceneFile('" + Options.SaveFileText + "') failed");
		return false;
	}
	Report.LoadedEntityCount = static_cast<std::uint64_t>(Services.World->GetEntityCount());

	Report.bSaveLoadRoundTrip = (Report.SavedEntityCount == Report.LoadedEntityCount)
		&& (Report.SavedEntityCount > 0u);
	AddCheck("saveLoad.roundTrip", Report.bSaveLoadRoundTrip);
	return Report.bSaveLoadRoundTrip;
}

bool FPlayer::CaptureToTemp()
{
	if (Options.CapturePath.empty())
	{
		return true;
	}
	if (Services.Kit == nullptr)
	{
		Fail("CaptureFailed: RenderKit.dll is not installed, so no frame can be captured");
		return false;
	}

	// A UNIQUE attempt-scoped sibling of the requested path: a previous run's file can never be mistaken
	// for this run's attempt, and a failed attempt can never be promoted by accident.
	const std::filesystem::path Capture = Options.CapturePath;
	const std::filesystem::path Temp    = Capture.parent_path()
		/ (Capture.stem().generic_string() + ".attempt-" + Options.AttemptTag
			+ Capture.extension().generic_string());

	const std::string TempText = Maho::ProjectImport::ToUtf8Text(Temp);
	std::error_code   Cleanup;

	if (!Services.Kit->CaptureFrameToPng(LastSlot, TempText))
	{
		std::filesystem::remove(Temp, Cleanup);
		Fail("CaptureFailed: RenderKit could not capture ring slot " + std::to_string(LastSlot)
			+ " into '" + TempText + "'");
		return false;
	}

	FFileFacts  Facts;
	std::string Error;
	if (!InspectFile(Temp, Facts, Error))
	{
		std::filesystem::remove(Temp, Cleanup);
		Fail("CaptureVerificationFailed: " + Error);
		return false;
	}
	if (Facts.SizeBytes == 0u)
	{
		std::filesystem::remove(Temp, Cleanup);
		Fail("CaptureVerificationFailed: the attempt file is empty");
		return false;
	}
	if (!Facts.bSignatureValid)
	{
		std::filesystem::remove(Temp, Cleanup);
		Fail("CaptureVerificationFailed: the attempt file is not a PNG (its 8-byte signature is wrong)");
		return false;
	}

	CaptureTempPath = TempText;
	CaptureFacts    = Facts;
	Note("capture verified at the attempt path: " + std::to_string(Facts.SizeBytes) + " bytes, sha256="
		+ Facts.Sha256.ToHexString());
	return true;
}

void FPlayer::Teardown()
{
	// 1) Release the imported world while the GPU is unquestionably alive (the importer's own rollback
	//    contract, and what returns its textures / meshes / entities).
	if (Services.Importer != nullptr && Services.Importer->IsWorldImported())
	{
		Services.Importer->ReleaseWorld();
	}

	// 2) Scripts: every published function is a closure that captures the module instance, so the VM goes
	//    away BEFORE any script plugin is unloaded.
	if (Services.Bindings != nullptr)
	{
		Services.Bindings->UnbindAll();
	}
	if (Services.Script != nullptr && bScriptStarted)
	{
		Services.Script->UnregisterNativeModule("Simulation");
		Services.Script->Shutdown();
		bScriptStarted = false;
	}

	// 3) The graphics stack, in the reverse order of construction. Every feature's GPU objects are
	//    released through `IRenderService::Shutdown` (which calls `ReleaseResources` on every registered
	//    feature, the scene renderer's uniform buffers included).
	if (Services.Post != nullptr && bPostStarted)
	{
		Services.Post->Shutdown();
		bPostStarted = false;
	}
	if (Services.Atmosphere != nullptr)
	{
		// `RenderKit` initializes the atmosphere lazily (it is the only sky owner); releasing it here keeps
		// its five LUT textures out of the live-handle count below.
		Services.Atmosphere->Shutdown();
	}
	if (Services.Kit != nullptr && bKitStarted)
	{
		Services.Kit->Shutdown();
		bKitStarted = false;
	}
	if (Services.Render != nullptr && bRenderStarted)
	{
		Services.Render->Shutdown();
		bRenderStarted = false;
	}
	if (Services.Material != nullptr && bMaterialStarted)
	{
		Services.Material->Shutdown();
		bMaterialStarted = false;
	}
	if (Services.Asset != nullptr && bAssetStarted)
	{
		Services.Asset->Shutdown();
		bAssetStarted = false;
	}

	// 4) This run's own scratch tree and its VFS mounts.
	if (Services.Vfs != nullptr && ContentMount.IsValid())
	{
		(void)Services.Vfs->Unmount(ContentMount);
		ContentMount = Maho::FVFSMountHandle{};
	}
	if (!PakStagingDir.empty())
	{
		std::error_code Error;
		std::filesystem::remove_all(PakStagingDir, Error);
		PakStagingDir.clear();
	}

	// 5) The device's own pipeline cache (an OPTIONAL, REQUESTED output), serialized while the device is
	//    still alive -- the only legal moment.
	if (!Options.PipelineCachePath.empty() && bRhiStarted && Services.Rhi != nullptr)
	{
		std::vector<std::byte> CacheBytes;
		if (Services.Rhi->SavePipelineCacheBytes(CacheBytes))
		{
			std::error_code DirectoryError;
			if (!Options.PipelineCachePath.parent_path().empty())
			{
				std::filesystem::create_directories(Options.PipelineCachePath.parent_path(),
					DirectoryError);
			}
			std::ofstream Stream(Options.PipelineCachePath, std::ios::binary | std::ios::trunc);
			if (Stream)
			{
				if (!CacheBytes.empty())
				{
					Stream.write(reinterpret_cast<const char*>(CacheBytes.data()),
						static_cast<std::streamsize>(CacheBytes.size()));
				}
				Stream.flush();
				Report.bPipelineCacheSaved = static_cast<bool>(Stream);
			}
			if (!Report.bPipelineCacheSaved)
			{
				Fail("PipelineCacheWriteFailed: '" + Options.PipelineCacheText
					+ "' could not be written");
			}
		}
		else
		{
			Fail("PipelineCacheWriteFailed: the device produced no pipeline-cache container");
		}
	}

	// 6) THE R14 READ, BEFORE shutdown: every owner above has released what it created, so anything still
	//    live names a handle whose owner forgot it.
	if (Services.Rhi != nullptr && bRhiStarted)
	{
		Report.LiveGpuResourcesBeforeShutdown = Services.Rhi->GetLiveResourceCount();
		Services.Rhi->ShutdownDevice();
		// 7) THE R13/R14 READ, AFTER shutdown: the counters stay readable through the teardown, and
		//    `GetLastReclaimedLeakCount` only has a value once the shutdown path drained the pools.
		Report.ValidationErrors   = Services.Rhi->GetValidationErrorCount();
		Report.ValidationWarnings = Services.Rhi->GetValidationWarningCount();
		Report.ReclaimedGpuLeaks  = Services.Rhi->GetLastReclaimedLeakCount();
		bRhiStarted               = false;
	}

	// 8) The honest verdict on the machine-checkable rows.
	if (Report.ValidationErrors > 0u)
	{
		Fail("ValidationErrors: " + std::to_string(Report.ValidationErrors)
			+ " Vulkan validation error(s) were reported");
	}
	if (Report.ValidationWarnings > 0u)
	{
		Fail("ValidationWarnings: " + std::to_string(Report.ValidationWarnings)
			+ " Vulkan validation warning(s) were reported");
	}
	if (Report.LiveGpuResourcesBeforeShutdown > 0u)
	{
		Fail("GpuLeak: " + std::to_string(Report.LiveGpuResourcesBeforeShutdown)
			+ " GPU handle(s) were still live before ShutdownDevice()");
	}
	if (Report.ReclaimedGpuLeaks > 0u)
	{
		Fail("GpuLeakReclaimed: ShutdownDevice() had to reclaim " + std::to_string(Report.ReclaimedGpuLeaks)
			+ " leaked GPU handle(s)");
	}
}

bool FPlayer::PromoteCapture()
{
	if (Options.CapturePath.empty())
	{
		return true;
	}

	const std::filesystem::path Capture = Options.CapturePath;
	const std::filesystem::path Temp    = CaptureTempPath.empty()
		? std::filesystem::path{}
		: Maho::ProjectImport::PathFromText(CaptureTempPath);
	const bool bRunSucceeded = Report.Failures.empty();

	if (!bRunSucceeded || Temp.empty())
	{
		// STALE-SCREENSHOT PROTECTION: the run failed, so its attempt file is deleted AND a pre-existing
		// image at the destination is removed. A stale file left in place is exactly the lie this rule
		// prevents ("captured=true" describing last week's picture).
		if (!Temp.empty())
		{
			std::error_code Cleanup;
			std::filesystem::remove(Temp, Cleanup);
			CaptureTempPath.clear();
		}
		std::error_code Error;
		if (std::filesystem::is_regular_file(Capture, Error))
		{
			Error.clear();
			const bool bRemoved = std::filesystem::remove(Capture, Error);
			if (bRemoved && !Error)
			{
				Report.bStaleCaptureRemoved = true;
				Note("a stale capture at '" + Options.CaptureText
					+ "' was removed: this run failed, so it must not be able to describe that image");
			}
		}
		return false;
	}

	std::error_code Error;
	std::filesystem::rename(Temp, Capture, Error);
	if (Error)
	{
		// A pre-existing destination cannot be replaced by `rename` on Windows: remove it and retry once.
		// The attempt file is already complete and verified at this point.
		Error.clear();
		std::filesystem::remove(Capture, Error);
		Error.clear();
		std::filesystem::rename(Temp, Capture, Error);
		if (Error)
		{
			std::error_code Cleanup;
			std::filesystem::remove(Temp, Cleanup);
			CaptureTempPath.clear();
			Fail("CaptureVerificationFailed: the verified attempt file could not be promoted onto '"
				+ Options.CaptureText + "': " + Error.message());
			return false;
		}
	}
	CaptureTempPath.clear();

	// Re-read the DESTINATION: the report must describe the file a consumer will actually open.
	FFileFacts  Final;
	std::string InspectError;
	if (!InspectFile(Capture, Final, InspectError))
	{
		Fail("CaptureVerificationFailed: " + InspectError);
		return false;
	}
	if (Final.SizeBytes != CaptureFacts.SizeBytes || Final.Sha256 != CaptureFacts.Sha256)
	{
		Fail("CaptureVerificationFailed: the promoted file differs from the verified attempt");
		return false;
	}

	Report.bCaptured     = true;
	Report.CaptureBytes  = Final.SizeBytes;
	Report.CaptureSha256 = Final.Sha256.ToHexString();
	Report.CapturePath   = Options.CaptureText;
	return true;
}

void FPlayer::FinalizeRun()
{
	if (bFinalized)
	{
		return;
	}
	bFinalized = true;

#if defined(_WIN32)
	// Inspect the process before any plugin is released. GetModuleHandle never loads a DLL.
	Report.bVulkanLoadedAtFinalization = ::GetModuleHandleW(L"vulkan-1.dll") != nullptr;
#endif
	// The counters describe the frame that was really drawn, so they are read before the save / load
	// round trip replaces the world.
	SnapshotSceneCounters();
	Report.FramesCompleted = FramesCompleted;
	Report.AvgFrameMs = (FramesCompleted > 0u) ? (TotalFrameMs / static_cast<double>(FramesCompleted)) : 0.0;

	if (bFramesAttempted && FramesCompleted == 0u)
	{
		Fail("FrameLoopFailed: the run completed no frame");
	}
	else if (bFramesAttempted && !Options.bFramesUnlimited && FramesCompleted < Options.FramesRequested
		&& !bClosedByUser)
	{
		Fail("FrameLoopFailed: only " + std::to_string(FramesCompleted) + " of "
			+ std::to_string(Options.FramesRequested) + " requested frames ran");
	}
	else if (bFramesAttempted && bClosedByUser && !Options.bHeadless)
	{
		Note("the window was closed after " + std::to_string(FramesCompleted) + " of "
			+ std::to_string(Options.FramesRequested) + " requested frames");
	}

	// The demo's structural checks are graded on the frames that really ran.
	if (Options.bDemo && bFramesAttempted)
	{
		AddCheck("demo.cubeCount==48", Report.DemoCubeCount == 48u);
		AddCheck("demo.entityCount==49", Report.EntityCount == 49u);
		AddCheck("demo.instanceCount>=48", Report.InstanceCount >= 48u);
		AddCheck("demo.cameraSource==DemoDefault", Report.CameraSource == ECameraSourceType::DemoDefault);
	}

	// A script that advanced frames gets its stop callback; a run that never started or already threw is
	// not driven further.
	if (Report.Failures.empty() && Report.ScriptError.empty())
	{
		(void)RunScriptStopCallback();
	}

	// The capture is taken while the frame is still on the device, but it is promoted only after every
	// teardown check below passed.
	if (Report.Failures.empty())
	{
		(void)CaptureToTemp();
	}

	// The save / load round trip runs against the live world (the only moment it exists).
	if (Report.Failures.empty())
	{
		(void)SaveLoadRoundTrip();
	}

	Teardown();

	if (Options.CapturePath.empty())
	{
		Report.bCaptured = false;
	}
	else
	{
		(void)PromoteCapture();
	}

	Report.Status = Report.Failures.empty() ? "Succeeded" : "Failed";
	// Include the capture outcome. Trace has not yet seen the final frame end here.
	if (bFramesAttempted && (!Options.PerfPath.empty() || Options.bSimulate || WorldTrace))
	{
		return;
	}
	bReportWritten = WriteReport();
	if (!bReportWritten)
	{
		Report.Status = "Failed";
	}
}

bool FPlayer::WriteReport()
{
	if (Options.ReportPath.empty())
	{
		return true;
	}

	Report.Status = Report.Failures.empty() ? "Succeeded" : "Failed";
	if (Report.ShaderMode.empty())
	{
		Report.ShaderMode = "spirv-only";
	}
	if (!Options.bSimulate && Report.ShaderRevision.empty())
	{
		Report.ShaderRevision = std::string(Maho::KShaderRevisionHex);
	}

	std::string Json;
	Json.reserve(4096u);
	Json += "{\n";
	Json += "  \"status\": " + JsonQuoted(Report.Status) + ",\n";
	Json += "  \"error\": " + JsonQuoted(Report.Error) + ",\n";
	Json += "  \"worldModeType\": " + JsonQuoted(WorldModeName(Report.WorldMode)) + ",\n";
	Json += "  \"cameraSourceType\": " + JsonQuoted(CameraSourceName(Report.CameraSource)) + ",\n";
	Json += "  \"scriptModeType\": " + JsonQuoted(ScriptModeName(Report.ScriptMode)) + ",\n";
	if (WorldTrace)
	{
		Json += std::format("  \"worldTrace\":{{\"modeType\":\"{}\",\"bytes\":{},\"totalMs\":{},"
			"\"maxStepMs\":{},\"publishMs\":{},\"peakRetainedVectorBytes\":{},\"work\":{{",
			Options.ComparePath.empty() ? "record" : "compare", WorldTrace->SizeBytes(), ObservationMs,
			MaxObservationMs, WorldTrace->PublicationMs(), WorldTrace->PeakPayloadBytes());
		bool bFirst = true;
		for (const auto& [Name, Counter] : WorldTrace->WorkCounters())
		{
			Json += std::format("{}{}:{{\"total\":{},\"maxSample\":{}}}", bFirst ? "" : ",",
				JsonQuoted(Name), Counter.Total, Counter.Maximum);
			bFirst = false;
		}
		Json += "}},\n";
	}
	Json += "  \"simulationOnly\": " + std::string(Options.bSimulate ? "true" : "false") + ",\n";
	if (Options.bSimulate && bFramesAttempted)
	{
		Json += "  \"modulesAfterShutdown\": " + std::to_string(Runtime.GetModules().InstalledCount()) + ",\n";
	}
#if defined(_WIN32)
	Json += "  \"vulkanLoadedAtFinalization\": "
		+ std::string(Report.bVulkanLoadedAtFinalization ? "true" : "false") + ",\n";
#endif
	Json += "  \"installedModules\": " + JsonStringArray(Report.InstalledModules) + ",\n";
	Json += "  \"shaderMode\": " + JsonQuoted(Report.ShaderMode) + ",\n";
	Json += "  \"shaderRevision\": " + JsonQuoted(Report.ShaderRevision) + ",\n";
	Json += "  \"shaderLibrary\": " + JsonQuoted(Report.ShaderLibraryPath) + ",\n";
	Json += "  \"framesRequested\": " + std::to_string(Report.FramesRequested) + ",\n";
	Json += "  \"framesUnlimited\": " + std::string(Report.bFramesUnlimited ? "true" : "false") + ",\n";
	Json += "  \"framesCompleted\": " + std::to_string(Report.FramesCompleted) + ",\n";
	Json += "  \"simulationSteps\": " + std::to_string(Report.SimulationSteps) + ",\n";
	Json += "  \"pendingSimulationSteps\": " + std::to_string(Report.PendingSteps) + ",\n";
	Json += "  \"entityCount\": " + std::to_string(Report.EntityCount) + ",\n";
	Json += "  \"meshCount\": " + std::to_string(Report.MeshCount) + ",\n";
	Json += "  \"instanceCount\": " + std::to_string(Report.InstanceCount) + ",\n";
	Json += "  \"demoCubeCount\": " + std::to_string(Report.DemoCubeCount) + ",\n";
	Json += "  \"captured\": " + std::string(Report.bCaptured ? "true" : "false") + ",\n";
	Json += "  \"capturePath\": " + JsonQuoted(Report.CapturePath) + ",\n";
	Json += "  \"captureBytes\": " + std::to_string(Report.CaptureBytes) + ",\n";
	Json += "  \"captureSha256\": " + JsonQuoted(Report.CaptureSha256) + ",\n";
	Json += "  \"staleCaptureRemoved\": " + std::string(Report.bStaleCaptureRemoved ? "true" : "false")
		+ ",\n";
	Json += "  \"validationErrors\": " + std::to_string(Report.ValidationErrors) + ",\n";
	Json += "  \"validationWarnings\": " + std::to_string(Report.ValidationWarnings) + ",\n";
	Json += "  \"liveGpuResourcesBeforeShutdown\": "
		+ std::to_string(Report.LiveGpuResourcesBeforeShutdown) + ",\n";
	Json += "  \"reclaimedGpuLeaks\": " + std::to_string(Report.ReclaimedGpuLeaks) + ",\n";
	Json += "  \"startupMs\": " + FormatFixed(Report.StartupMs, 3) + ",\n";
	Json += "  \"avgFrameMs\": " + FormatFixed(Report.AvgFrameMs, 3) + ",\n";
	Json += "  \"hdrEnabled\": " + std::string(Report.bHdrEnabled ? "true" : "false") + ",\n";
	if (Options.bQualityPresetGiven)
	{
		Json += "  \"qualityPreset\": " + JsonQuoted(Maho::QualityPresetName(Options.QualityPreset)) + ",\n";
		Json += "  \"renderScale\": " + FormatFixed(Options.RenderScale, 6) + ",\n";
	}
	Json += "  \"fixedDt\": " + FormatFixed(Report.FixedDeltaSeconds, 6) + ",\n";
	Json += "  \"windowWidth\": " + std::to_string(Report.WindowWidth) + ",\n";
	Json += "  \"windowHeight\": " + std::to_string(Report.WindowHeight) + ",\n";
	Json += "  \"contentDir\": " + JsonQuoted(Report.ContentDir) + ",\n";
	Json += "  \"pak\": " + JsonQuoted(Report.PakPath) + ",\n";
	Json += "  \"scriptPath\": " + JsonQuoted(Report.ScriptPath) + ",\n";
	Json += "  \"scriptStartCallback\": " + JsonQuoted(Report.ScriptStartCallback) + ",\n";
	Json += "  \"scriptTickCallback\": " + JsonQuoted(Report.ScriptTickCallback) + ",\n";
	Json += "  \"scriptStopCallback\": " + JsonQuoted(Report.ScriptStopCallback) + ",\n";
	Json += "  \"scriptErrorStage\": " + JsonQuoted(Report.ScriptErrorStage) + ",\n";
	Json += "  \"scriptError\": " + JsonQuoted(Report.ScriptError) + ",\n";
	Json += "  \"saveFile\": " + JsonQuoted(Report.SaveFilePath) + ",\n";
	Json += "  \"saveLoadPerformed\": " + std::string(Report.bSaveLoadPerformed ? "true" : "false") + ",\n";
	Json += "  \"saveLoadRoundTrip\": " + std::string(Report.bSaveLoadRoundTrip ? "true" : "false") + ",\n";
	Json += "  \"savedEntityCount\": " + std::to_string(Report.SavedEntityCount) + ",\n";
	Json += "  \"loadedEntityCount\": " + std::to_string(Report.LoadedEntityCount) + ",\n";
	Json += "  \"pipelineCache\": " + JsonQuoted(Report.PipelineCachePath) + ",\n";
	Json += "  \"pipelineCacheUsed\": " + std::string(Report.bPipelineCacheUsed ? "true" : "false") + ",\n";
	Json += "  \"pipelineCacheSaved\": " + std::string(Report.bPipelineCacheSaved ? "true" : "false")
		+ ",\n";

	Json += "  \"protectedInputs\": [";
	for (std::size_t Index = 0; Index < Report.ProtectedInputs.size(); ++Index)
	{
		if (Index != 0u)
		{
			Json += ", ";
		}
		Json += "{\"flag\": " + JsonQuoted(Report.ProtectedInputs[Index].Flag) + ", \"path\": "
			+ JsonQuoted(Report.ProtectedInputs[Index].Raw) + ", \"directory\": "
			+ std::string(Report.ProtectedInputs[Index].bDirectory ? "true" : "false") + "}";
	}
	Json += "],\n";

	Json += "  \"failures\": " + JsonStringArray(Report.Failures) + ",\n";
	Json += "  \"notes\": " + JsonStringArray(Report.Notes) + ",\n";

	Json += "  \"checks\": [";
	for (std::size_t Index = 0; Index < Report.Checks.size(); ++Index)
	{
		if (Index != 0u)
		{
			Json += ", ";
		}
		Json += "{\"label\": " + JsonQuoted(Report.Checks[Index].Label) + ", \"passed\": "
			+ std::string(Report.Checks[Index].bPassed ? "true" : "false") + "}";
	}
	Json += "],\n";

	Json += "  \"assetDiagnostics\": [";
	const std::vector<Maho::FProjectAssetDiagnostic>& Diagnostics =
		ImportResult.Manifest.AssetDiagnostics.Items;
	for (std::size_t Index = 0; Index < Diagnostics.size(); ++Index)
	{
		const Maho::FProjectAssetDiagnostic& Diagnostic = Diagnostics[Index];
		if (Index != 0u)
		{
			Json += ", ";
		}
		Json += "{\"ReferenceType\": " + JsonQuoted(AssetReferenceTypeName(Diagnostic.ReferenceType));
		Json += ", \"StageType\": " + JsonQuoted(AssetStageTypeName(Diagnostic.StageType));
		Json += ", \"ValidationType\": " + JsonQuoted(AssetValidationTypeName(Diagnostic.ValidationType));
		Json += ", \"Required\": " + std::string(Diagnostic.bRequired ? "true" : "false");
		Json += ", \"AssetId\": " + JsonQuoted(Diagnostic.AssetId);
		Json += ", \"OwnerId\": " + JsonQuoted(Diagnostic.OwnerId);
		Json += ", \"ResolvedPath\": " + JsonQuoted(Diagnostic.ResolvedPath);
		Json += ", \"RecordIndex\": " + std::to_string(Diagnostic.RecordIndex);
		Json += ", \"Reason\": " + JsonQuoted(Diagnostic.Reason) + "}";
	}
	Json += "]\n";
	Json += "}\n";

	std::string WriteError;
	if (!WriteTextFileAtomic(Options.ReportPath, Json, Options.AttemptTag, WriteError))
	{
		std::fprintf(stderr, "[%s] error: --runtime-report could not be written: %s\n", KAppName,
			WriteError.c_str());
		Fail("ReportWriteFailed: " + WriteError);
		return false;
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The one orchestration
// ══════════════════════════════════════════════════════════════════════════════════════════════════

int FPlayer::Execute(int Argc, char** Argv)
{
	const FTimePoint ProcessStart = Now();

	Maho::FCommandLine CommandLine;
	CommandLine.Parse(Argc, Argv);

	// `--version`: one machine-readable line, no device, no file, exit 0.
	const bool InspectVertex = CommandLine.Has("inspect-vertex-factory") || CommandLine.Has("inspect-view-culling");
	const bool InspectGpuScene = CommandLine.Has("inspect-gpu-scene");
	const bool InspectTexture = CommandLine.Has("inspect-texture-residency");
	const bool InspectStream = CommandLine.Has("inspect-page-streaming");
	const bool InspectResidency = CommandLine.Has("inspect-geometry-residency");
	const bool InspectPage = CommandLine.Has("inspect-virtual-page");
	const bool InspectInputs = CommandLine.Has("inspect-render-inputs") || CommandLine.Has("build-render-assets")
		|| CommandLine.Has("publish-render-scene");
	const bool InspectScene = CommandLine.Has("inspect-render-scene");
	const bool InspectGeometry = CommandLine.Has("inspect-geometry-gpu");
	if (!InspectTexture && !InspectStream && !InspectResidency && !InspectPage && !InspectInputs && !InspectScene &&
		!InspectGeometry && !InspectGpuScene && !InspectVertex && CommandLine.Has("version"))
	{
#if defined(MAHO_SPIRV_ONLY) && (MAHO_SPIRV_ONLY != 0)
		const char* Mode = "spirv-only";
#else
		const char* Mode = "compiler";
#endif
		std::printf("%s shaderMode=%s shaderRevision=%s\n", KAppName, Mode,
			std::string(Maho::KShaderRevisionHex).c_str());
		std::fflush(stdout);
		return 0;
	}

	// The executable's own directory: the anchor for the plugin DLLs, `ShaderLibrary.bin` and every derived
	// default output. It is resolved BEFORE the gate, because the gate must know where the three script
	// DLLs are.
	std::filesystem::path ProgramPath = QueryExecutablePath();
	if (ProgramPath.empty() && Argc > 0 && Argv != nullptr && Argv[0] != nullptr && Argv[0][0] != '\0')
	{
		std::error_code Error;
		const std::filesystem::path Absolute =
			std::filesystem::absolute(Maho::ProjectImport::PathFromText(Argv[0]), Error);
		if (!Error)
		{
			ProgramPath = Absolute;
		}
	}
	if (ProgramPath.empty())
	{
		std::fprintf(stderr, "[%s] error: cannot determine the executable path\n", KAppName);
		return 1;
	}
	if (InspectVertex)
	{
		return Maho::Inspection::RunVertexFactoryInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectGpuScene)
	{
		return Maho::Inspection::RunGpuSceneInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectTexture)
	{
		return Maho::Inspection::RunTextureResidencyInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectResidency)
	{
		return Maho::Inspection::RunGeometryResidencyInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectStream)
	{
		return Maho::Inspection::RunPageStreamingInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectGeometry)
	{
		return Maho::Inspection::RunGeometryGpuInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectScene)
	{
		return Maho::Inspection::RunRenderSceneInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectPage)
	{
		return Maho::Inspection::RunVirtualPageInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	if (InspectInputs)
	{
		return Maho::Inspection::RunRenderInputInspection(Argc, Argv, CommandLine, ProgramPath.parent_path());
	}
	Options.ProgramDirectoryText = Maho::ProjectImport::ToUtf8Text(ProgramPath.parent_path());

	// ── The gate: no device, no output file, no report ─────────────────────────────────────────
	if (!BuildOptions(CommandLine))
	{
		for (const std::string& Failure : Report.Failures)
		{
			std::fprintf(stderr, "[%s] error: %s\n", KAppName, Failure.c_str());
		}
		std::fflush(stderr);
		return 1;
	}

	Report.FramesRequested   = Options.FramesRequested;
	Report.bFramesUnlimited  = Options.bFramesUnlimited;
	Report.ScriptMode        = Options.ScriptMode;
	Report.FixedDeltaSeconds = Options.FixedDeltaSeconds;
	Report.ContentDir        = Options.ContentDirText;
	Report.PakPath           = Options.PakText;
	Report.PipelineCachePath = Options.PipelineCacheText;
	Report.ShaderLibraryPath = Options.bSimulate ? "" : Options.ShaderLibraryText;
	Report.WindowWidth       = Options.Width;
	Report.WindowHeight      = Options.Height;
	Report.ShaderMode        = Options.bSimulate ? "none" : "spirv-only";
	Report.ShaderRevision    = Options.bSimulate ? "" : std::string(Maho::KShaderRevisionHex);

	// ── Boot the process: the startup batch already reflects the probed capability ─────────────
	{
		Maho::FEngineConfig Config;
		Config.StartupModules        = Options.StartupModules;
		Config.MaxFrames             = Options.FramesRequested;
		Config.MaxDeltaTime          = 0.0; // The fixed-step accumulator retains slow-frame time.
		Config.bEnableShadowCopy     = Options.bShadowCopy;
		Config.ResolveFramesInFlight = [](Maho::FEngineRuntime& RuntimeRef) -> std::size_t
		{
			(void)RuntimeRef;
			if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
			{
				if (Maho::IConsoleVariable* Variable = CVars->Find("r.FramesInFlight"))
				{
					const int Value = Variable->GetInt();
					if (Value > 0)
					{
						return static_cast<std::size_t>(Value);
					}
				}
			}
			return 0u;
		};

		if (!Runtime.Initialize(Argc, Argv, Config))
		{
			Fail("ModuleLoadFailed: the startup module batch could not be installed ('"
				+ Options.ProgramDirectoryText
				+ "'). A Runtime plugin DLL is missing or failed its Startup().");
			Report.StartupMs = ElapsedMs(ProcessStart, Now());
			// This is a RUNTIME failure, so the report is the one file that must still describe it.
			bReportWritten = WriteReport();
			PrintSummary();
			return 1;
		}
		bRuntimeStarted = true;
	}

	ResolveServices();
	Report.InstalledModules = Runtime.GetModules().ListInstalled();
	if (Options.bSimulate)
	{
		if (Services.Platform || Services.Rhi || Services.Shaders || Services.Render || Services.Mirror
			|| Services.Kit || Services.Material || Services.Atmosphere || Services.Post)
		{
			Fail("SimulationIsolationFailed: display services present in CPU-only runtime");
		}
		else
		{
			bProceed = InitializeAssets();
		}
	}
	else
	{
		bProceed = LoadShaderLibrary() && CreatePlatformWindow() && CreateDevice() && CreateRenderStack();
	}
	if (bProceed)
	{
		bProceed = LoadContent();
	}
	if (bProceed)
	{
		bProceed = LoadScripts();
	}

	Report.StartupMs = ElapsedMs(ProcessStart, Now());

	if (bProceed)
	{
		// `RunFrames` finalizes the run from inside its last frame callback, while the module batch is
		// still loaded.
		(void)RunFrames();
	}

	if (!bFinalized)
	{
		if (bRuntimeStarted && Runtime.IsInitialized())
		{
			FinalizeRun();
		}
		else
		{
			// Defensive: the runtime already unloaded its modules, so no service may be touched. The report
			// still records why the run could not finish.
			if (bRuntimeStarted)
			{
				Fail("FrameLoopFailed: the frame loop ended without reaching its finalization boundary");
			}
			Report.Status = Report.Failures.empty() ? "Succeeded" : "Failed";
			bReportWritten = WriteReport();
		}
	}

	PrintSummary();

	const bool bOk = Report.Failures.empty() && bReportWritten;
	return bOk ? 0 : 1;
}

void FPlayer::PrintSummary()
{
	if (!Report.Error.empty())
	{
		std::fprintf(stderr, "[%s] error: %s\n", KAppName, Report.Error.c_str());
	}
	std::fflush(stderr);

	// A summary line a CI log can grep, printed exactly once.
	std::printf("[%s] status=%s world=%s camera=%s script=%s frames=%llu/%llu captured=%s "
				"validation=%llu/%llu liveGpu=%llu reclaimed=%llu\n",
		KAppName, Report.Status.c_str(), WorldModeName(Report.WorldMode),
		CameraSourceName(Report.CameraSource), ScriptModeName(Report.ScriptMode),
		static_cast<unsigned long long>(Report.FramesCompleted),
		static_cast<unsigned long long>(Report.FramesRequested),
		Report.bCaptured ? "true" : "false",
		static_cast<unsigned long long>(Report.ValidationErrors),
		static_cast<unsigned long long>(Report.ValidationWarnings),
		static_cast<unsigned long long>(Report.LiveGpuResourcesBeforeShutdown),
		static_cast<unsigned long long>(Report.ReclaimedGpuLeaks));

	// The STRUCTURED stats block: the numbers a benchmark log is read for, one line, stable key order.
	std::printf("[%s] stats entities=%llu meshes=%llu instances=%llu cubes=%llu hdr=%s "
				"startupMs=%s avgFrameMs=%s captureBytes=%llu captureSha256=%s\n",
		KAppName, static_cast<unsigned long long>(Report.EntityCount),
		static_cast<unsigned long long>(Report.MeshCount),
		static_cast<unsigned long long>(Report.InstanceCount),
		static_cast<unsigned long long>(Report.DemoCubeCount), Report.bHdrEnabled ? "true" : "false",
		FormatFixed(Report.StartupMs, 3).c_str(), FormatFixed(Report.AvgFrameMs, 3).c_str(),
		static_cast<unsigned long long>(Report.CaptureBytes),
		Report.CaptureSha256.empty() ? "<none>" : Report.CaptureSha256.c_str());
	for (const FPlayerCheck& Check : Report.Checks)
	{
		std::printf("[%s] check %s=%s\n", KAppName, Check.Label.c_str(), Check.bPassed ? "PASS" : "FAIL");
	}
	for (const std::string& Failure : Report.Failures)
	{
		std::printf("[%s] failure %s\n", KAppName, Failure.c_str());
	}
	std::fflush(stdout);
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

static int RunPlayer(int Argc, char** Argv)
{
	// The attempt tag makes this process's temp files unique (a capture attempt, a report flush). It is
	// derived from the clock and the process id so two concurrent runs can never collide.
	std::uint64_t TagSource = static_cast<std::uint64_t>(
		std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now()
			.time_since_epoch())
			.count());
#if defined(_WIN32)
	TagSource ^= static_cast<std::uint64_t>(::GetCurrentProcessId()) << 32u;
#endif
	char TagBuffer[32] = {};
	std::snprintf(TagBuffer, sizeof(TagBuffer), "%016llx", static_cast<unsigned long long>(TagSource));

	// Brace initialisation, NOT `FPlayer Player(std::string(TagBuffer))`: the parenthesised form is the
	// classic most-vexing parse -- `std::string (TagBuffer)` reads as a parameter DECLARATION, so the line
	// declares a FUNCTION named `Player` and the very next statement (`Player.Execute(...)`) then reports
	// `C2228: left of '.Execute' must have class/struct/union` instead of the intended constructor call.
	FPlayer Player{ std::string(TagBuffer) };
	return Player.Execute(Argc, Argv);
}

#if defined(_WIN32)
// The narrow Windows CRT entry point uses the active code page. The parser,
// runtime and project paths all expect UTF-8, including the executable name.
int wmain(int Argc, wchar_t** WideArgv)
{
	std::vector<std::string> Storage(static_cast<std::size_t>(Argc));
	std::vector<char*> Argv(Storage.size() + 1, nullptr);
	for (std::size_t I = 0; I < Storage.size(); ++I)
	{
		const int Bytes = ::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, WideArgv[I], -1,
			nullptr, 0, nullptr, nullptr);
		if (Bytes <= 0)
		{
			std::fprintf(stderr, "[MahoGamePlayer] error: invalid UTF-16 argument %zu\n", I);
			return 1;
		}
		Storage[I].resize(static_cast<std::size_t>(Bytes));
		Argv[I] = Storage[I].data();
		if (::WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, WideArgv[I], -1,
			Argv[I], Bytes, nullptr, nullptr) != Bytes)
		{
			std::fprintf(stderr, "[MahoGamePlayer] error: cannot encode argument %zu as UTF-8\n", I);
			return 1;
		}
	}
	return RunPlayer(Argc, Argv.data());
}
#else
int main(int Argc, char** Argv)
{
	return RunPlayer(Argc, Argv);
}
#endif
