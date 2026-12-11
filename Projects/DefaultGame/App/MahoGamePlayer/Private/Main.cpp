/// @file
/// @brief `MahoGamePlayer`: the ZERO-RESIDUE pure Runtime shipping game host (M-F4-A).
///
/// What it is: the executable a SHIPPED self-built Maho game boots from. It is the runtime counterpart of
/// `MahoAgentHost.exe` (which is `TYPE Editor` and deliberately carries the whole MCP / agent-bus /
/// DCC-import surface), and it is built to a much stricter contract:
///
///   1. **Zero cross-plugin `.lib` import.** The ONLY import library this executable links is
///      `MahoRuntime` (plus the header-only `*.Interfaces` include paths and `Math` / `Components`), so
///      `dumpbin /DEPENDENTS` answers exactly `MahoRuntime.dll + MahoCore.dll + CRT + KERNEL32.dll`.
///      Every capability below -- the ECS, the world, the renderer, the kit, the VFS, the script VM --
///      is resolved through `Maho::GetService<T>()` at run time, never through a load-time import.
///   2. **Zero editor residue.** `Config.StartupModules` names ONLY `TYPE Runtime` plugins: no
///      `MahoMCP`, no `MahoAgentBus`, no `AssimpImporter`, no `MahoAgentHost`. A `runtime` configure
///      therefore cannot even produce those DLLs, and the shipping output directory stays clean.
///   3. **Content, not source tree.** The game's assets live in a `Content.mpak` next to the executable
///      (or in a `--content-dir=<path>`), mounted read-only on the VFS at `/Game`. Nothing here reads a
///      project source directory, so the same binary runs from `dist/<Game>/` on any machine.
///   4. **Working directory independence.** `<exe>/Content.mpak` is found through
///      `IPaths::GetExecutableDir()`, and a relative `--capture` / `--pak` / `--content-dir` is resolved
///      against that same directory, exactly like every other `Saved/...` artefact this engine writes.
///      `cd` wherever you like: the game still boots its own content.
///   5. **No black screens.** The OFPA world restored from `/Game/World/` is checked for a primary
///      camera and re-framed around its own bounding box when it has none; a package that carries no
///      world at all gets a small, real demo scene (checkerboard ground + rotating cubes + sun + sky),
///      so a double-click always shows geometry instead of an empty backdrop.
///   6. **The game's Lua is the game.** `/Game/game_manifest.json` names the module order and an
///      optional authored camera pose; without a manifest every `.lua` under `/Game/Scripts/` is loaded
///      in lexicographic order. Each script is read straight out of the VFS and executed through
///      `IScriptService::ExecuteString`, so a `.mpak` entry executes exactly like a loose file. A tiny
///      host-side VFS `require` searcher is installed in Lua so multi-file game logic (`require`
///      "Systems.Movement") also resolves out of the mount instead of the working directory.
///   7. **Real 3D PBR content, imported by a plugin it does not link (M-F5-A).** When the package
///      carries `world_scene_manifest.json` (a converted project bundle: real `.glb` meshes with
///      multi-material slots, PNG PBR maps, a 3A HDR sky / sun / local industrial lamps and
///      triangle-mesh collision), the host stages `/Game/**` into a process-private directory and hands
///      it to `ProjectImporter.dll` through `Maho::GetProjectImporter()::ImportWorld` -- one call, no
///      half-loaded state, no plugin `.lib`. The local-light table then follows the camera every frame
///      (`RefreshEnvironmentLights`), and the staged tree plus every GPU handle the import created are
///      released BEFORE the renderer / device teardown. A package without that manifest is untouched:
///      it restores its OFPA world (`.mworld` / `.mentity`) exactly as it did before M-F5-A.
///
/// Automation switches (all of them work headless AND on a real window):
///   - `--headless`                     no OS window (automated acceptance / CI);
///   - `--autoplay`                     drives the Lua convention `OnAutoplayTick(dt, frameIndex)`;
///   - `--frames=N`                     render N frames and exit (`--headless` defaults to 60, a window
///                                      to 0 == run until ESC / the close button);
///   - `--capture=<pngPath>`            writes a REAL presented frame through
///                                      `IRenderKitService::CaptureFrameToPng` on the second-to-last
///                                      frame (relative paths resolve against the executable directory);
///   - `--pak=<path>`                   explicit `.mpak` (a mount failure is a hard, non-zero exit);
///   - `--content-dir=<path>`           mount a loose content directory read-only at `/Game` instead;
///   - `--feature-level=desktop|mobile|highend`  the `r.RHI.MaxFeatureLevel` ceiling before the device
///                                      is created (`mobile` maps onto this engine's `Desktop` tier);
///   - `--version`                      prints ONE machine-readable self-proof line and exits `0` with no
///                                      window, no device and no content:
///                                      `MahoGamePlayer buildType=<Debug|Release|Shipping>
///                                       shaderMode=<spirv-only|dev-fallback> shaderRevision=<16-hex>`;
///   - `--shader-library=<path>`         explicit baked `ShaderLibrary.bin` (default `<exe>/ShaderLibrary.bin`).
///                                      A `MAHO_SPIRV_ONLY` (Shipping) build REQUIRES it and exits `1` when
///                                      it is missing or its revision is not `KShaderRevision`;
///   - `--pipeline-cache=<path>`         explicit persisted PSO container (default `<exe>/PipelineCache.bin`),
///                                      merged into the live `VkPipelineCache` and replayed as a boot-time
///                                      prewarm pass (`IRHI::LoadPipelineCacheBytes` + the F5r pass).
///
/// Every frame is exactly: poll input -> publish the `Input.*` snapshot -> optional Lua autoplay / play
/// tick -> `IGameWorld::BuildFrame` -> `IRenderService::BuildFrame` -> wait for the submit task.
///
/// Teardown order is load-bearing and is asserted by the run itself:
/// `ScriptBindings->UnbindAll()` -> `IRenderService::Shutdown()` -> `IRHI::ShutdownDevice()` ->
/// `FEngineRuntime::Shutdown()`. The one-line summary
/// `[MahoGamePlayer] pakMounted=... entities=... scripts=... frames=... captured=... autoplayCompleted=...
/// validationErrors=... failures=...` is printed to `stdout` at the very end, and the process exits `0`
/// only when `failures == 0`.

#include <Asset/IAsset.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <Core/Task/TaskSystem.h>
#include <GameWorld/IGameWorld.h>
#include <Material/IMaterial.h>
#include <Math/IMath.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
// M-F5-A: INCLUDE PATH ONLY. `IProjectImporter.h` is header-only (`ProjectImporter.Interfaces`), the
// service is resolved through `Maho::GetProjectImporter()` at run time, so this host never imports
// `ProjectImporter.dll` at load time -- a build without it degrades to "no project bundle" instead of
// failing to start.
#include <ProjectImporter/IProjectImporter.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
// F3-F7 / M5-2: INCLUDE PATH ONLY (`ShaderProgram.Interfaces`). `IShaderProgramLibrary` is installed from
// `Config.StartupModules` exactly like every other plugin and reached through `Maho::GetShaderProgramLibrary()`,
// so `ShaderProgram.dll` is never linked here. This host is the one place a SHIPPED build proves the baked
// library is what it draws from: it loads `ShaderLibrary.bin` with `KShaderRevision` and refuses to start
// (exit 1) when a `MAHO_SPIRV_ONLY` build has none.
#include <Shader/IShaderProgramLibrary.h>
// The build-time deterministic revision (`cmake/MahoShaderRevision.cmake`): a single 64-bit value derived
// from every `.glsl` / `.block` / compiler source byte in the tree, exposed as both the integer and its
// 16-hex spelling. It is what a `MHSL` container must match and what `--version` prints.
#include <ShaderRevision.generated.h>
#include <StandardAssets/StandardAssets.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{

// ── The virtual key codes this host reacts to (the Platform plugin publishes raw Win32 `VK_*`) ──────
constexpr std::uint32_t KVkEscape = 0x1Bu;

/// @brief `VK_TAB`: releases the cursor lock, so a windowed game never traps the mouse.
constexpr std::uint32_t KVkTab = 0x09u;

/// @brief Frames a `--headless` run renders when the caller gave no explicit `--frames=N`.
constexpr std::uint64_t KDefaultHeadlessFrames = 60;

/// @brief The VFS mount point every content lookup goes through.
constexpr std::string_view KContentMountPoint = "/Game";

/// @brief A mount priority that beats every other mount of the same point (patch / mod layering).
constexpr std::int32_t KContentMountPriority = 100;

/// @brief Log / summary prefix, so a line is attributable in a merged CI transcript.
constexpr const char* KHostTag = "[MahoGamePlayer]";

// ── `--version`'s two build-shape facts (M5-2) ────────────────────────────────────────────────────
//
// Both are read from the SAME per-configuration macros `cmake/MahoBuildConfig.cmake` defines, which is what
// makes the printed line evidence about this binary rather than a string someone typed:
//   * `buildType`  <- `MAHO_BUILD_SHIPPING` / `MAHO_BUILD_RELEASE` / `MAHO_BUILD_DEBUG`
//                     (`$<CONFIG:...>`, so it is the configuration that was really compiled);
//   * `shaderMode` <- `MAHO_SPIRV_ONLY`. `spirv-only` means the fallback-compiler path was COMPILED OUT of
//     `ShaderProgram.dll` / `Material.dll` and no compiler module is started; `dev-fallback` means this
//     build can still compile GLSL in process.
//
// They are queried independently on purpose: a build that claimed `Shipping` but kept the fallback would be
// a real (and fatal) inconsistency, and printing both is what makes it visible instead of assumed away.
#if defined(MAHO_BUILD_SHIPPING) && MAHO_BUILD_SHIPPING
constexpr const char* KBuildTypeName = "Shipping";
#elif defined(MAHO_BUILD_RELEASE) && MAHO_BUILD_RELEASE
constexpr const char* KBuildTypeName = "Release";
#elif defined(MAHO_BUILD_DEBUG) && MAHO_BUILD_DEBUG
constexpr const char* KBuildTypeName = "Debug";
#else
// A configuration that defines none of them is not one of the three presets R7 allows; naming it keeps
// `--version` honest instead of silently reporting the wrong build shape.
constexpr const char* KBuildTypeName = "Unknown";
#endif

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
constexpr const char* KShaderModeName = "spirv-only";
#else
constexpr const char* KShaderModeName = "dev-fallback";
#endif

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Path / text helpers (UTF-8 in, native `std::filesystem::path` out, never throwing)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief Converts UTF-8 text into a native path WITHOUT ever throwing.
///
/// Two spellings reach this function and both must work: UTF-8 (anything the engine built, e.g.
/// `Paths->GetExecutableDir() / "Saved"`) and the process's own narrow encoding (a `--capture=<path>`
/// handed in through `argv`, which on a CJK install is NOT valid UTF-8). The UTF-8 constructor is tried
/// first and a malformed sequence falls back to the narrow one -- a path argument must never abort a
/// run, and a workspace under `.../书架/...` is exactly the case that used to.
[[nodiscard]] std::filesystem::path PathFromUtf8(std::string_view Text)
{
	const std::u8string Utf8(reinterpret_cast<const char8_t*>(Text.data()), Text.size());
	try
	{
		return std::filesystem::path(Utf8);
	}
	catch (const std::exception&)
	{
		return std::filesystem::path(std::string(Text));
	}
}

[[nodiscard]] bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		const auto Left       = static_cast<unsigned char>(Lhs[Index]);
		const auto Right      = static_cast<unsigned char>(Rhs[Index]);
		const auto LowerLeft  = static_cast<unsigned char>((Left >= 'A' && Left <= 'Z') ? Left + 32 : Left);
		const auto LowerRight = static_cast<unsigned char>((Right >= 'A' && Right <= 'Z') ? Right + 32 : Right);
		if (LowerLeft != LowerRight)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] bool EndsWith(std::string_view Text, std::string_view Suffix) noexcept
{
	return Text.size() >= Suffix.size() && Text.compare(Text.size() - Suffix.size(), Suffix.size(), Suffix) == 0;
}

/// @brief `Scripts\Systems\Movement.lua` -> `Scripts/Systems/Movement.lua` (mount-relative form).
///
/// A manifest authored on Windows, a `.mpak` TOC entry authored on Linux and a hand-written CLI argument
/// all have to land on the same virtual path, so every separator is normalized here -- the ONE place
/// that decides what a "relative content path" means.
[[nodiscard]] std::string NormalizeContentRelativePath(std::string_view Path)
{
	std::string Out;
	Out.reserve(Path.size() + 1);
	bool bPreviousWasSlash = true; // collapses a leading '/' as well as a duplicated one
	for (const char Character : Path)
	{
		const char Normalized = (Character == '\\') ? '/' : Character;
		if (Normalized == '/')
		{
			if (bPreviousWasSlash)
			{
				continue;
			}
			bPreviousWasSlash = true;
			Out.push_back('/');
			continue;
		}
		bPreviousWasSlash = false;
		Out.push_back(Normalized);
	}
	if (Out.size() > 2 && Out[0] == '.' && Out[1] == '/')
	{
		Out.erase(0, 2);
	}
	return Out;
}

/// @brief The canonical virtual path of one mount-relative content path
///        (`"Scripts/a.lua"` -> `"/Game/Scripts/a.lua"`).
[[nodiscard]] std::string ToContentVirtualPath(std::string_view RelativePath)
{
	std::string Virtual(KContentMountPoint);
	const std::string Normalized = NormalizeContentRelativePath(RelativePath);
	if (!Normalized.empty())
	{
		Virtual.push_back('/');
		Virtual.append(Normalized);
	}
	return Virtual;
}

/// @brief Reads one file out of the VFS as UTF-8 text, dropping a UTF-8 BOM.
///
/// The BOM matters: a Lua chunk that starts with `EF BB BF` fails to compile with a message that looks
/// like a syntax error in the game's own first line, so the host strips it instead of forwarding it.
[[nodiscard]] bool ReadContentText(Maho::IVirtualFileSystem& Vfs, std::string_view VirtualPath,
	std::string& OutText)
{
	std::vector<std::byte> Bytes;
	if (!Vfs.ReadFile(VirtualPath, Bytes))
	{
		OutText.clear();
		return false;
	}

	std::size_t Start = 0;
	if (Bytes.size() >= 3 && std::to_integer<unsigned char>(Bytes[0]) == 0xEF
		&& std::to_integer<unsigned char>(Bytes[1]) == 0xBB
		&& std::to_integer<unsigned char>(Bytes[2]) == 0xBF)
	{
		Start = 3;
	}
	if (Start >= Bytes.size())
	{
		OutText.clear();
		return true;
	}
	OutText.assign(reinterpret_cast<const char*>(Bytes.data()) + Start, Bytes.size() - Start);
	return true;
}

[[nodiscard]] bool WritePhysicalFile(const std::filesystem::path& Destination,
	std::span<const std::byte> Bytes)
{
	std::error_code ErrorCode;
	if (!Destination.parent_path().empty())
	{
		std::filesystem::create_directories(Destination.parent_path(), ErrorCode);
	}
	std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		return false;
	}
	if (!Bytes.empty())
	{
		File.write(reinterpret_cast<const char*>(Bytes.data()), static_cast<std::streamsize>(Bytes.size()));
	}
	return !File.fail();
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// A minimal, string-aware JSON reader (the `game_manifest.json` subset)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// Deliberately NOT a general parser: the manifest format this host has to read is tiny and fixed-shape,
// and pulling a full JSON engine into a shipping executable for two fields would be the kind of
// dependency a zero-residue host exists to avoid. Every scanner below is string-literal aware, so a
// `"camera"` inside a description string can never be mistaken for the key.

/// @brief Cuts the raw JSON value that starts at `Begin` (quotes / brackets included).
[[nodiscard]] std::string_view JsonScanValue(std::string_view Text, std::size_t Begin)
{
	if (Begin >= Text.size())
	{
		return {};
	}
	const char First = Text[Begin];
	if (First == '"')
	{
		std::size_t End = Begin + 1;
		while (End < Text.size())
		{
			if (Text[End] == '\\')
			{
				End += 2;
				continue;
			}
			if (Text[End] == '"')
			{
				++End;
				break;
			}
			++End;
		}
		return Text.substr(Begin, End - Begin);
	}
	if (First == '{' || First == '[')
	{
		int         Depth   = 0;
		bool        bString = false;
		std::size_t End     = Begin;
		for (; End < Text.size(); ++End)
		{
			const char Character = Text[End];
			if (bString)
			{
				if (Character == '\\')
				{
					++End;
				}
				else if (Character == '"')
				{
					bString = false;
				}
				continue;
			}
			if (Character == '"')
			{
				bString = true;
				continue;
			}
			if (Character == '{' || Character == '[')
			{
				++Depth;
				continue;
			}
			if (Character == '}' || Character == ']')
			{
				--Depth;
				if (Depth == 0)
				{
					++End;
					break;
				}
			}
		}
		return Text.substr(Begin, End - Begin);
	}
	std::size_t End = Begin;
	while (End < Text.size() && Text[End] != ',' && Text[End] != '}' && Text[End] != ']')
	{
		++End;
	}
	while (End > Begin && (Text[End - 1] == ' ' || Text[End - 1] == '\n' || Text[End - 1] == '\r'
			|| Text[End - 1] == '\t'))
	{
		--End;
	}
	return Text.substr(Begin, End - Begin);
}

/// @brief The raw value of `Key` anywhere in the document (first match, string-aware).
[[nodiscard]] std::string_view JsonFindRaw(std::string_view Object, std::string_view Key)
{
	if (Key.empty())
	{
		return {};
	}
	bool bInString = false;
	for (std::size_t Cursor = 0; Cursor < Object.size(); ++Cursor)
	{
		const char Character = Object[Cursor];
		if (bInString)
		{
			if (Character == '\\')
			{
				++Cursor;
			}
			else if (Character == '"')
			{
				bInString = false;
			}
			continue;
		}
		if (Character != '"')
		{
			continue;
		}
		const std::size_t KeyEnd = Cursor + 1 + Key.size();
		if (KeyEnd < Object.size() && Object.compare(Cursor + 1, Key.size(), Key) == 0
			&& Object[KeyEnd] == '"')
		{
			std::size_t After = KeyEnd + 1;
			while (After < Object.size() && (Object[After] == ' ' || Object[After] == '\t'
					|| Object[After] == '\n' || Object[After] == '\r'))
			{
				++After;
			}
			if (After < Object.size() && Object[After] == ':')
			{
				++After;
				while (After < Object.size() && (Object[After] == ' ' || Object[After] == '\t'
						|| Object[After] == '\n' || Object[After] == '\r'))
				{
					++After;
				}
				return JsonScanValue(Object, After);
			}
		}
		bInString = true; // skip to the closing quote of this non-matching string
	}
	return {};
}

/// @brief Decodes one quoted JSON string (`RawQuoted` includes the surrounding quotes).
[[nodiscard]] std::string JsonDecodeString(std::string_view RawQuoted)
{
	if (RawQuoted.size() < 2 || RawQuoted.front() != '"')
	{
		return std::string(RawQuoted);
	}
	std::string Out;
	Out.reserve(RawQuoted.size());
	for (std::size_t Index = 1; Index + 1 < RawQuoted.size(); ++Index)
	{
		const char Character = RawQuoted[Index];
		if (Character != '\\' || Index + 2 >= RawQuoted.size())
		{
			Out.push_back(Character);
			continue;
		}
		const char Escape = RawQuoted[++Index];
		switch (Escape)
		{
		case '"':  Out.push_back('"'); break;
		case '\\': Out.push_back('\\'); break;
		case '/':  Out.push_back('/'); break;
		case 'b':  Out.push_back('\b'); break;
		case 'f':  Out.push_back('\f'); break;
		case 'n':  Out.push_back('\n'); break;
		case 'r':  Out.push_back('\r'); break;
		case 't':  Out.push_back('\t'); break;
		default:   Out.push_back(Escape); break;
		}
	}
	return Out;
}

/// @brief Every string item of a raw JSON array (`{}` / non-array answers an empty list).
[[nodiscard]] std::vector<std::string> JsonStringArray(std::string_view Array)
{
	std::vector<std::string> Items;
	if (Array.size() < 2 || Array.front() != '[')
	{
		return Items;
	}
	std::size_t Cursor = 1;
	while (Cursor < Array.size())
	{
		while (Cursor < Array.size() && (Array[Cursor] == ' ' || Array[Cursor] == ',' || Array[Cursor] == '\n'
				|| Array[Cursor] == '\r' || Array[Cursor] == '\t'))
		{
			++Cursor;
		}
		if (Cursor >= Array.size() || Array[Cursor] == ']')
		{
			break;
		}
		const std::string_view Item = JsonScanValue(Array, Cursor);
		if (Item.empty())
		{
			break;
		}
		if (Item.front() == '"')
		{
			Items.push_back(JsonDecodeString(Item));
		}
		Cursor += Item.size();
	}
	return Items;
}

/// @brief The three numbers of a raw JSON `[x, y, z]` array (`false` when it is not one).
[[nodiscard]] bool JsonNumberTriple(std::string_view Raw, double& OutX, double& OutY, double& OutZ)
{
	if (Raw.size() < 2 || Raw.front() != '[')
	{
		return false;
	}
	std::array<double, 3> Values{};
	std::size_t           Cursor = 1;
	std::size_t           Found  = 0;
	while (Cursor < Raw.size() && Found < 3)
	{
		while (Cursor < Raw.size() && (Raw[Cursor] == ' ' || Raw[Cursor] == ',' || Raw[Cursor] == '\n'
				|| Raw[Cursor] == '\r' || Raw[Cursor] == '\t'))
		{
			++Cursor;
		}
		if (Cursor >= Raw.size() || Raw[Cursor] == ']')
		{
			break;
		}
		const std::string_view Item = JsonScanValue(Raw, Cursor);
		if (Item.empty())
		{
			break;
		}
		Values[Found++] = std::strtod(std::string(Item).c_str(), nullptr);
		Cursor += Item.size();
	}
	if (Found < 3)
	{
		return false;
	}
	OutX = Values[0];
	OutY = Values[1];
	OutZ = Values[2];
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// `game_manifest.json`: the game's own table of contents
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief What `/Game/game_manifest.json` says about the game (every field optional).
struct FGameManifest
{
	/// @brief Lua module order, mount-relative (`"Scripts/Systems/Movement.lua"`).
	std::vector<std::string> ScriptPaths;

	/// @brief `true` when the manifest authored a camera pose (the host then uses it verbatim).
	bool bHasCamera = false;

	/// @brief The authored camera eye (`camera.position`).
	Maho::FVec3 CameraPosition{ 14.0f, 3.0f, 14.0f };

	/// @brief The authored camera target (`camera.target`).
	Maho::FVec3 CameraTarget{ 0.0f, 1.0f, 0.0f };
};

[[nodiscard]] FGameManifest ParseGameManifest(std::string_view Text)
{
	FGameManifest Manifest;

	for (const std::string& Entry : JsonStringArray(JsonFindRaw(Text, "scripts")))
	{
		const std::string Normalized = NormalizeContentRelativePath(Entry);
		if (!Normalized.empty())
		{
			Manifest.ScriptPaths.push_back(Normalized);
		}
	}

	const std::string_view Camera = JsonFindRaw(Text, "camera");
	if (Camera.size() >= 2 && Camera.front() == '{')
	{
		double X = 0.0;
		double Y = 0.0;
		double Z = 0.0;
		if (JsonNumberTriple(JsonFindRaw(Camera, "position"), X, Y, Z))
		{
			Manifest.CameraPosition = Maho::FVec3{ static_cast<float>(X), static_cast<float>(Y),
				static_cast<float>(Z) };
			Manifest.bHasCamera = true;
		}
		if (JsonNumberTriple(JsonFindRaw(Camera, "target"), X, Y, Z))
		{
			Manifest.CameraTarget = Maho::FVec3{ static_cast<float>(X), static_cast<float>(Y),
				static_cast<float>(Z) };
			Manifest.bHasCamera = true;
		}
	}
	return Manifest;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The demo scene's own gameplay system
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Integrates every `FVelocityComponent` into its transform -- the "something is alive" signal.
///
/// It exists for the ZERO-CONTENT case only (a bare `MahoGamePlayer.exe` double-clicked out of the build
/// directory): with no `.mpak` and no `--content-dir` there is no game logic to run, and a static picture
/// would make "did the frame loop really tick?" impossible to see. The parallel task it schedules also
/// proves the ECS ledger + the host task system are live in the shipping build.
class FDemoSpinSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override { return "MahoGamePlayer.DemoSpin"; }

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World, const Maho::FFrameAdvance& Adv,
		double Dt) override
	{
		(void)Adv;
		const float Delta = static_cast<float>(Dt);
		(void)World.Query().WithAll<Maho::FTransformComponent, Maho::FVelocityComponent>()
			.ScheduleParallel(Tasks, "MahoGamePlayer.DemoSpin",
				[Delta](Maho::FTransformComponent& Transform, const Maho::FVelocityComponent& Velocity)
				{
					Transform.RotationEuler = Transform.RotationEuler + Velocity.AngularVelocity * Delta;
				});
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The scene helpers: framing, the guaranteed primary camera, the zero-content demo scene
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Axis-aligned bounds of every entity that owns a transform (a `scale/2` box per entity).
struct FSceneBounds
{
	bool        bValid = false;
	Maho::FVec3 Min{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Max{ 0.0f, 0.0f, 0.0f };
};

[[nodiscard]] FSceneBounds ComputeSceneBounds(Maho::IGameWorld& World)
{
	FSceneBounds Bounds;
	(void)World.Query().WithAll<Maho::FTransformComponent>().ForEach(
		[&Bounds](Maho::FEntity Entity, const Maho::FTransformComponent& Transform)
		{
			(void)Entity;
			const Maho::FVec3 Half{ std::fabs(Transform.Scale.X) * 0.5f,
				std::fabs(Transform.Scale.Y) * 0.5f, std::fabs(Transform.Scale.Z) * 0.5f };
			const Maho::FVec3 Low  = Transform.Position - Half;
			const Maho::FVec3 High = Transform.Position + Half;
			if (!Bounds.bValid)
			{
				Bounds.bValid = true;
				Bounds.Min    = Low;
				Bounds.Max    = High;
				return;
			}
			Bounds.Min = Maho::FVec3{ (std::min)(Bounds.Min.X, Low.X), (std::min)(Bounds.Min.Y, Low.Y),
				(std::min)(Bounds.Min.Z, Low.Z) };
			Bounds.Max = Maho::FVec3{ (std::max)(Bounds.Max.X, High.X), (std::max)(Bounds.Max.Y, High.Y),
				(std::max)(Bounds.Max.Z, High.Z) };
		});
	return Bounds;
}

[[nodiscard]] bool HasPrimaryCamera(Maho::IGameWorld& World)
{
	bool bFound = false;
	(void)World.Query().WithAll<Maho::FCameraComponent>().ForEach(
		[&bFound](Maho::FEntity Entity, const Maho::FCameraComponent& Camera)
		{
			(void)Entity;
			if (Camera.bPrimary)
			{
				bFound = true;
			}
		});
	return bFound;
}

/// @brief Creates the guaranteed primary camera and returns its entity.
///
/// The default framing is the documented `(14, 3, 14) -> (0, 1, 0)` eye. A world whose content is NOT
/// around the origin (a converted level's coordinates are routinely hundreds of metres out) would be
/// completely off screen at that fixed pose, so the bounds the caller already measured decide: a far or
/// large scene is framed from its own centre at a distance proportional to its radius, which is what
/// makes "the first frame shows the real geometry" true for ANY shipped content, not just for the demo.
[[nodiscard]] Maho::FEntity CreatePrimaryCamera(Maho::IGameWorld& World, const FSceneBounds& Bounds,
	bool bUseFixedPose, const Maho::FVec3& FixedPosition, const Maho::FVec3& FixedTarget)
{
	Maho::FVec3 Position{ 14.0f, 3.0f, 14.0f };
	Maho::FVec3 Target{ 0.0f, 1.0f, 0.0f };

	if (bUseFixedPose)
	{
		Position = FixedPosition;
		Target   = FixedTarget;
	}
	else if (Bounds.bValid)
	{
		const Maho::FVec3 Center = (Bounds.Min + Bounds.Max) * 0.5f;
		const Maho::FVec3 Extent = (Bounds.Max - Bounds.Min) * 0.5f;
		const float       Radius = (std::max)(Extent.Length(), 1.0f);
		if (Radius > 12.0f || Center.Length() > 8.0f)
		{
			const Maho::FVec3 Direction = Maho::FVec3{ 0.62f, 0.42f, 0.62f }.Normalized();
			const float       Distance  = std::clamp(Radius * 2.6f, 16.0f, 900.0f);
			Position = Center + Direction * Distance;
			Target   = Center;
		}
	}

	Maho::FTransformComponent Pose;
	Pose.Position = Position;

	Maho::FCameraComponent Lens;
	Lens.Target      = Target;
	Lens.Up          = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	Lens.FovYRadians = 60.0f * Maho::KDegToRad;
	Lens.NearZ       = 0.1f;
	Lens.FarZ        = 500.0f;
	Lens.bPrimary    = true;

	const Maho::FEntity Camera =
		World.CreateEntity<Maho::FTransformComponent, Maho::FCameraComponent>(Pose, Lens);
	if (!Camera.IsValid())
	{
		return Camera;
	}
	std::printf("%s camera=created position=(%.2f, %.2f, %.2f) target=(%.2f, %.2f, %.2f)\n", KHostTag,
		static_cast<double>(Position.X), static_cast<double>(Position.Y), static_cast<double>(Position.Z),
		static_cast<double>(Target.X), static_cast<double>(Target.Y), static_cast<double>(Target.Z));
	return Camera;
}

/// @brief Builds the zero-content demo scene: checkerboard ground + coloured objects + a real sun / sky.
///
/// Nothing here is a placeholder shape: the ground samples a procedurally registered albedo texture and
/// the objects carry distinct per-object colours and angular velocities, so the very first frame has
/// colour, lighting, a horizon and motion -- i.e. a person who double-clicks the executable can tell
/// within one second that the engine, the device, the pipeline and the frame loop are all alive.
void BuildDemoScene(Maho::IGameWorld& World, Maho::IAssetService* Asset, Maho::IRenderKitService& Kit)
{
	Maho::FRHITextureHandle CheckerTexture{};
	if (Asset != nullptr)
	{
		const Maho::FAssetHandle CheckerAsset = Asset->RegisterAsset("procedural://MahoGamePlayerChecker",
			Maho::MakeCheckerTextureAsset(128, 128, 16));
		if (CheckerAsset.IsValid())
		{
			CheckerTexture = Kit.ResolveTextureAsset(CheckerAsset);
		}
	}

	Maho::FTransformComponent GroundPose;
	GroundPose.Position = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
	GroundPose.Scale    = Maho::FVec3{ 40.0f, 1.0f, 40.0f };
	Maho::FMeshRenderComponent GroundMesh;
	GroundMesh.MeshId        = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Plane);
	GroundMesh.BaseColor     = Maho::FVec4{ 0.34f, 0.36f, 0.40f, 1.0f };
	GroundMesh.AlbedoTexture = CheckerTexture;
	GroundMesh.bVisible      = true;
	(void)World.CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(GroundPose, GroundMesh);

	// Nine objects in a 3x3 grid: cubes and spheres, each with its own colour and spin. The palette is a
	// FIXED table rather than an HSV sweep so the demo frame is byte-deterministic across runs.
	struct FDemoSwatch
	{
		Maho::EBuiltinMesh Mesh;
		Maho::FVec4        Color;
	};
	static constexpr FDemoSwatch KSwatches[] = {
		{ Maho::EBuiltinMesh::Cube,   Maho::FVec4{ 0.90f, 0.28f, 0.22f, 1.0f } },
		{ Maho::EBuiltinMesh::Cube,   Maho::FVec4{ 0.95f, 0.62f, 0.16f, 1.0f } },
		{ Maho::EBuiltinMesh::Sphere, Maho::FVec4{ 0.88f, 0.86f, 0.28f, 1.0f } },
		{ Maho::EBuiltinMesh::Cube,   Maho::FVec4{ 0.32f, 0.72f, 0.32f, 1.0f } },
		{ Maho::EBuiltinMesh::Sphere, Maho::FVec4{ 0.22f, 0.66f, 0.72f, 1.0f } },
		{ Maho::EBuiltinMesh::Cube,   Maho::FVec4{ 0.24f, 0.42f, 0.86f, 1.0f } },
		{ Maho::EBuiltinMesh::Sphere, Maho::FVec4{ 0.56f, 0.32f, 0.84f, 1.0f } },
		{ Maho::EBuiltinMesh::Cube,   Maho::FVec4{ 0.86f, 0.34f, 0.66f, 1.0f } },
		{ Maho::EBuiltinMesh::Sphere, Maho::FVec4{ 0.78f, 0.78f, 0.86f, 1.0f } },
	};
	constexpr int KDemoObjectCount = static_cast<int>(std::size(KSwatches));

	for (int Index = 0; Index < KDemoObjectCount; ++Index)
	{
		const int Column = Index % 3;
		const int Row    = Index / 3;

		Maho::FTransformComponent Transform;
		Transform.Position = Maho::FVec3{ (static_cast<float>(Column) - 1.0f) * 3.2f, 0.9f,
			(static_cast<float>(Row) - 1.0f) * 3.2f };
		Transform.RotationEuler = Maho::FVec3{ 0.0f, static_cast<float>(Index) * 0.41f, 0.0f };

		Maho::FVelocityComponent Velocity;
		Velocity.AngularVelocity = Maho::FVec3{ 0.10f * static_cast<float>((Index % 3) + 1),
			0.55f + 0.05f * static_cast<float>(Index % 4), 0.12f * static_cast<float>((Index % 2) + 1) };

		Maho::FMeshRenderComponent Mesh;
		Mesh.MeshId    = static_cast<std::uint32_t>(KSwatches[Index].Mesh);
		Mesh.BaseColor = KSwatches[Index].Color;
		Mesh.bVisible  = true;
		if (Index % 2 == 0)
		{
			Mesh.AlbedoTexture = CheckerTexture;
		}

		(void)World.CreateEntity<Maho::FTransformComponent, Maho::FVelocityComponent,
			Maho::FMeshRenderComponent>(Transform, Velocity, Mesh);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The OFPA world restore: `/Game/World/**` -> a private temp directory -> the official loader
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `IGameWorld::LoadWorldPackageFromDirectory` is the ONLY supported reader of the `.mworld` /
// `.mentity` / `.mcluster` / `.mlayer` / `world_scene_manifest.json` family, and it is the exact code
// path `MahoSandbox` grades, so re-parsing those documents here would be a second, diverging format
// implementation. The host therefore extracts the packaged bytes into a disposable directory, hands that
// directory to the loader, and deletes it IMMEDIATELY after the package has been spawned -- which reuses
// 100% of the official parsing logic with zero duplicated format code.

/// @brief `true` when a content file is part of the OFPA world document family.
[[nodiscard]] bool IsWorldDocumentPath(std::string_view Path) noexcept
{
	if (EndsWith(Path, ".mworldfx.json") || EndsWith(Path, "world_scene_manifest.json")
		|| EndsWith(Path, "benchmark_cameras.json"))
	{
		return true;
	}
	return EndsWith(Path, ".mworld") || EndsWith(Path, ".mentity") || EndsWith(Path, ".mcluster")
		|| EndsWith(Path, ".mlayer");
}

/// @brief What the world restore produced (`SpawnedEntities == 0` means "no world content at all").
struct FWorldRestoreResult
{
	bool        bDocumentsFound = false;
	bool        bPackageLoaded  = false;
	std::size_t SpawnedEntities = 0;
	std::string WorldName;
	std::string ErrorText;
};

/// @brief Restores `/Game/World/**` (or a flat `/Game/*` world) into the active ECS container.
/// @param TempRoot Disposable directory the packaged documents are materialized in; removed before return.
[[nodiscard]] FWorldRestoreResult RestoreWorldFromContent(Maho::IVirtualFileSystem& Vfs,
	Maho::IGameWorld& World, const std::filesystem::path& TempRoot)
{
	FWorldRestoreResult Result;

	std::vector<Maho::FVFSFileInfo> Candidates;
	Vfs.EnumerateFiles("/Game/World", true, Candidates);
	if (Candidates.empty())
	{
		// A flat package (`main.mworld` + `Regions/...` directly at the content root) is equally legal.
		Vfs.EnumerateFiles("/Game", true, Candidates);
	}

	std::vector<std::string> Documents;
	Documents.reserve(Candidates.size());
	for (const Maho::FVFSFileInfo& File : Candidates)
	{
		if (IsWorldDocumentPath(File.VirtualPath))
		{
			Documents.push_back(File.VirtualPath);
		}
	}
	if (Documents.empty())
	{
		return Result;
	}
	Result.bDocumentsFound = true;

	std::error_code ErrorCode;
	std::filesystem::remove_all(TempRoot, ErrorCode);
	std::filesystem::create_directories(TempRoot, ErrorCode);
	if (ErrorCode)
	{
		Result.ErrorText = "cannot create the world staging directory '" + ToUtf8(TempRoot) + "'";
		return Result;
	}

	std::size_t Extracted = 0;
	for (const std::string& VirtualPath : Documents)
	{
		const std::string Relative =
			NormalizeContentRelativePath(std::string_view(VirtualPath).substr(KContentMountPoint.size()));
		if (Relative.empty())
		{
			continue;
		}

		std::vector<std::byte> Bytes;
		if (!Vfs.ReadFile(VirtualPath, Bytes))
		{
			Result.ErrorText = "cannot read '" + VirtualPath + "' from the content mount";
			std::filesystem::remove_all(TempRoot, ErrorCode);
			return Result;
		}
		// A UTF-8 BOM makes the world-document JSON parser reject the file at offset 0, and a BOM is exactly
		// what a hand-authored / agent-authored document written by a Windows editor carries. The host is
		// the layer that stages these bytes, so it is the layer that normalizes them: shipped content and a
		// hand-edited `.mentity` then load through the SAME official parser.
		if (Bytes.size() >= 3 && std::to_integer<unsigned char>(Bytes[0]) == 0xEF
			&& std::to_integer<unsigned char>(Bytes[1]) == 0xBB
			&& std::to_integer<unsigned char>(Bytes[2]) == 0xBF)
		{
			Bytes.erase(Bytes.begin(), Bytes.begin() + 3);
		}
		if (!WritePhysicalFile(TempRoot / PathFromUtf8(Relative), Bytes))
		{
			Result.ErrorText = "cannot stage '" + Relative + "' into '" + ToUtf8(TempRoot) + "'";
			std::filesystem::remove_all(TempRoot, ErrorCode);
			return Result;
		}
		++Extracted;
	}

	Maho::FLoadedWorldPackage Package;
	std::string                 LoadError;
	if (!World.LoadWorldPackageFromDirectory(ToUtf8(TempRoot), Package, &LoadError))
	{
		Result.ErrorText = "LoadWorldPackageFromDirectory rejected the staged world: " + LoadError;
		std::filesystem::remove_all(TempRoot, ErrorCode);
		return Result;
	}

	Result.bPackageLoaded = Package.HasAnyContent();
	Result.WorldName      = Package.WorldName;
	if (Result.bPackageLoaded)
	{
		Result.SpawnedEntities = World.SpawnWorldPackage(Package, true);
	}

	// The staged copy exists for EXACTLY one call: once the package is in the ECS container the documents
	// are gone from disk, so a shipped game never leaves a mirrored world tree behind in `Saved/`.
	std::filesystem::remove_all(TempRoot, ErrorCode);

	std::printf("%s world: documents=%zu worldName='%s' packageLoaded=%d entities=%llu\n", KHostTag,
		Extracted, Result.WorldName.c_str(), Result.bPackageLoaded ? 1 : 0,
		static_cast<unsigned long long>(Result.SpawnedEntities));
	return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M-F5-A: the REAL 3D PBR project bundle -- `/Game/**` -> a private staging tree -> ProjectImporter
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `ProjectImporter.dll` is the ONLY supported reader of a converted project bundle (manifest -> `.glb`
// material slots -> PNG textures -> PBR surfaces -> instances -> 3A HDR environment -> triangle-mesh
// collision), and its contract is "tell me WHERE the bundle is": it reads PHYSICAL files. A shipped
// game's bundle lives inside `Content.mpak`, so this host does the one thing the importer cannot -- it
// materializes the packaged payload into a process-private staging directory, preserving the relative
// structure (`/Game/World/world_scene_manifest.json` -> `<StagingRoot>/World/world_scene_manifest.json`,
// `/Game/Library/...` -> `<StagingRoot>/Library/...`), hands that directory over, and deletes it at
// teardown. That reuses 100% of the official import pipeline with zero duplicated format code.
//
// The host itself reads exactly TWO things out of the manifest JSON: `windowTitle` (a window is created
// before the importer runs) and the set of asset paths it uses to decide WHICH staged directory is the
// bundle's project root. Nothing else is re-parsed here.

/// @brief `true` when `Text` ends with `Suffix`, comparing ASCII letters case-insensitively.
[[nodiscard]] bool EndsWithIgnoreCase(std::string_view Text, std::string_view Suffix) noexcept
{
	if (Text.size() < Suffix.size())
	{
		return false;
	}
	return EqualsIgnoreCase(Text.substr(Text.size() - Suffix.size()), Suffix);
}

/// @brief The content path of the bundle's `world_scene_manifest.json` (`""` when the package has none).
///
/// The search mirrors `ProjectImporter`'s own `FindManifestFile`: the SHALLOWEST manifest wins, so a
/// bundle that also ships a fixture / benchmark copy under a deeper directory still imports its world.
/// Both documented layouts resolve through this one rule -- `/Game/World/world_scene_manifest.json`
/// (a `Content/`-rooted bundle) and `/Game/world_scene_manifest.json` (a flat one).
[[nodiscard]] std::string FindProjectManifestPath(Maho::IVirtualFileSystem& Vfs)
{
	std::vector<Maho::FVFSFileInfo> Files;
	Vfs.EnumerateFiles(KContentMountPoint, true, Files);

	std::string Best;
	for (const Maho::FVFSFileInfo& File : Files)
	{
		if (!EndsWithIgnoreCase(File.VirtualPath, "world_scene_manifest.json"))
		{
			continue;
		}
		// `/Game` is a prefix of every candidate, so the shorter string is the shallower path.
		if (Best.empty() || File.VirtualPath.size() < Best.size())
		{
			Best = File.VirtualPath;
		}
	}
	return Best;
}

/// @brief Appends EVERY decoded string value of `Key` in the document (first-match is not enough here).
///
/// The scanner is string-literal aware exactly like `JsonFindRaw`, so a `"glbPath"` inside a
/// description string can never be mistaken for the key; unlike `JsonFindRaw` it continues AFTER the
/// value it consumed, which is what turns one key into its whole array of occurrences.
void CollectJsonStringValues(std::string_view Text, std::string_view Key, std::vector<std::string>& Out)
{
	if (Key.empty())
	{
		return;
	}
	bool bInString = false;
	for (std::size_t Cursor = 0; Cursor < Text.size(); ++Cursor)
	{
		const char Character = Text[Cursor];
		if (bInString)
		{
			if (Character == '\\')
			{
				++Cursor;
			}
			else if (Character == '"')
			{
				bInString = false;
			}
			continue;
		}
		if (Character != '"')
		{
			continue;
		}
		const std::size_t KeyEnd = Cursor + 1 + Key.size();
		if (KeyEnd < Text.size() && Text.compare(Cursor + 1, Key.size(), Key) == 0 && Text[KeyEnd] == '"')
		{
			std::size_t After = KeyEnd + 1;
			while (After < Text.size() && (Text[After] == ' ' || Text[After] == '\t' || Text[After] == '\n'
					|| Text[After] == '\r'))
			{
				++After;
			}
			if (After < Text.size() && Text[After] == ':')
			{
				++After;
				while (After < Text.size() && (Text[After] == ' ' || Text[After] == '\t'
						|| Text[After] == '\n' || Text[After] == '\r'))
				{
					++After;
				}
				const std::string_view Value = JsonScanValue(Text, After);
				if (Value.size() >= 2 && Value.front() == '"')
				{
					const std::string Decoded = JsonDecodeString(Value);
					if (!Decoded.empty())
					{
						Out.push_back(Decoded);
					}
				}
				if (!Value.empty())
				{
					Cursor = After + Value.size() - 1;
				}
				continue;
			}
		}
		bInString = true; // skip to the closing quote of this non-matching string
	}
}

/// @brief Every bundle-relative asset path the manifest itself names, normalized, sorted, deduplicated.
///
/// These are the paths `ProjectImporter` resolves against `FProjectImportConfig::ProjectDir`, so they
/// are also the ONLY honest evidence of where that directory is (see `ResolveStagedProjectDir`).
[[nodiscard]] std::vector<std::string> CollectManifestAssetPaths(std::string_view ManifestText)
{
	static constexpr std::string_view KPathKeys[] = { "glbPath", "pngPath", "relativePath", "mmatPath",
		"mmatinstPath" };

	std::vector<std::string> Collected;
	for (const std::string_view Key : KPathKeys)
	{
		CollectJsonStringValues(ManifestText, Key, Collected);
	}

	std::vector<std::string> Paths;
	Paths.reserve(Collected.size());
	for (const std::string& Entry : Collected)
	{
		const std::string Normalized = NormalizeContentRelativePath(Entry);
		// An ABSOLUTE path says nothing about the bundle root (the importer passes it through
		// untouched), and staging cannot reproduce a drive letter -- it is not a candidate.
		if (Normalized.empty() || PathFromUtf8(Normalized).is_absolute())
		{
			continue;
		}
		Paths.push_back(Normalized);
	}
	std::sort(Paths.begin(), Paths.end());
	Paths.erase(std::unique(Paths.begin(), Paths.end()), Paths.end());
	return Paths;
}

/// @brief `true` for the extensions whose staged copy must not keep a UTF-8 BOM.
///
/// A BOM makes the world / manifest JSON parsers reject the file at offset 0, and a BOM is exactly what
/// a Windows-authored document carries. Binary payloads (`.glb`, `.png`) are written verbatim always.
[[nodiscard]] bool IsStagedTextDocument(std::string_view Path) noexcept
{
	return EndsWithIgnoreCase(Path, ".json") || EndsWithIgnoreCase(Path, ".mworld")
		|| EndsWithIgnoreCase(Path, ".mentity") || EndsWithIgnoreCase(Path, ".mcluster")
		|| EndsWithIgnoreCase(Path, ".mlayer") || EndsWithIgnoreCase(Path, ".mmat")
		|| EndsWithIgnoreCase(Path, ".mat") || EndsWithIgnoreCase(Path, ".txt")
		|| EndsWithIgnoreCase(Path, ".ini");
}

/// @brief The first REAL directory segment of one manifest path (`"../Library/x.glb"` -> `"Library"`).
///
/// The leading `.` / `..` segments of a manifest-relative path say "relative to the manifest" and carry no
/// directory name of their own, so they must not become a staging root (`/Game/..` enumerates nothing).
[[nodiscard]] std::string FirstStagedDirectory(std::string_view DeclaredPath)
{
	std::size_t Begin = 0;
	while (Begin < DeclaredPath.size())
	{
		const std::size_t End = DeclaredPath.find('/', Begin);
		if (End == std::string_view::npos)
		{
			return {}; // a bare file name names no directory to stage
		}
		const std::string_view Segment = DeclaredPath.substr(Begin, End - Begin);
		if (!Segment.empty() && Segment != "." && Segment != "..")
		{
			return std::string(Segment);
		}
		Begin = End + 1;
	}
	return {};
}

/// @brief What the staging pass wrote (the count is part of the host's own diagnostics).
struct FProjectStagingResult
{
	bool        bOk       = false;
	std::size_t FileCount = 0;
	std::string ErrorText;
};

/// @brief Extracts the bundle's virtual directories into `StagingRoot`, preserving relative structure.
/// @param ManifestVirtualPath The manifest itself (staged unconditionally: it may live anywhere).
/// @param DeclaredPaths The asset paths the manifest names; their top-level directories are staged too,
///        so a bundle that keeps its payloads under a prefix this host never heard of still loads.
[[nodiscard]] FProjectStagingResult StageProjectContent(Maho::IVirtualFileSystem& Vfs,
	const std::filesystem::path& StagingRoot, const std::string& ManifestVirtualPath,
	const std::vector<std::string>& DeclaredPaths)
{
	FProjectStagingResult Result;

	std::error_code ErrorCode;
	std::filesystem::remove_all(StagingRoot, ErrorCode);
	ErrorCode.clear();
	std::filesystem::create_directories(StagingRoot, ErrorCode);
	if (ErrorCode)
	{
		Result.ErrorText = "cannot create the staging directory '" + ToUtf8(StagingRoot) + "'";
		return Result;
	}

	// The three documented payload roots, plus every top-level directory the MANIFEST names. The second
	// half is what makes a bundle rooted at `Content/` (or at a project name) stage correctly instead of
	// guessing a path convention -- the manifest already states it.
	std::vector<std::string> Roots{ std::string(KContentMountPoint) + "/World",
		std::string(KContentMountPoint) + "/Library", std::string(KContentMountPoint) + "/Assets" };
	for (const std::string& Declared : DeclaredPaths)
	{
		const std::string Directory = FirstStagedDirectory(Declared);
		if (Directory.empty())
		{
			continue;
		}
		Roots.push_back(std::string(KContentMountPoint) + "/" + Directory);
	}
	std::sort(Roots.begin(), Roots.end());
	Roots.erase(std::unique(Roots.begin(), Roots.end()), Roots.end());

	std::set<std::string>           Staged;
	std::vector<Maho::FVFSFileInfo> Files;

	const auto StageOne = [&](const std::string& VirtualPath) -> bool
	{
		const std::string Relative = NormalizeContentRelativePath(
			std::string_view(VirtualPath).substr(KContentMountPoint.size()));
		if (Relative.empty() || !Staged.insert(Relative).second)
		{
			return true;
		}

		std::vector<std::byte> Bytes;
		if (!Vfs.ReadFile(VirtualPath, Bytes))
		{
			Result.ErrorText = "cannot read '" + VirtualPath + "' from the content mount";
			return false;
		}
		if (IsStagedTextDocument(Relative) && Bytes.size() >= 3
			&& std::to_integer<unsigned char>(Bytes[0]) == 0xEF
			&& std::to_integer<unsigned char>(Bytes[1]) == 0xBB
			&& std::to_integer<unsigned char>(Bytes[2]) == 0xBF)
		{
			Bytes.erase(Bytes.begin(), Bytes.begin() + 3);
		}
		if (!WritePhysicalFile(StagingRoot / PathFromUtf8(Relative), Bytes))
		{
			Result.ErrorText = "cannot stage '" + Relative + "' into '" + ToUtf8(StagingRoot) + "'";
			return false;
		}
		++Result.FileCount;
		return true;
	};

	for (const std::string& Root : Roots)
	{
		Files.clear();
		Vfs.EnumerateFiles(Root, true, Files);
		for (const Maho::FVFSFileInfo& File : Files)
		{
			if (!StageOne(File.VirtualPath))
			{
				return Result;
			}
		}
	}
	// The manifest rides along explicitly: a bundle may keep it at the content root, outside every
	// directory above, and the importer finds it by SEARCHING the staged tree.
	if (!StageOne(ManifestVirtualPath))
	{
		return Result;
	}

	Result.bOk = true;
	return Result;
}

/// @brief Chooses the directory the manifest's relative paths resolve against.
///
/// WHY THIS IS A DECISION AND NOT A CONSTANT: `ProjectImporter` resolves every `glbPath` / `pngPath`
/// against `FProjectImportConfig::ProjectDir` (NOT against the manifest's own directory), and the
/// manifest JSON never says where that root is. Two conventions are in real use and both must load:
///   - paths relative to the CONTENT ROOT (`Library/Meshes/x.glb` with the manifest under `World/`),
///     which wants `ProjectDir == StagingRoot`;
///   - paths written relative to the MANIFEST (`../Library/Meshes/x.glb`, or a bundle whose assets sit
///     beside it), which wants `ProjectDir == <the manifest's directory>`.
///
/// So every directory between the staging root and the manifest's own directory is scored by how many
/// of the manifest's OWN declared paths actually exist under it, and the best one wins (the shallowest
/// on a tie). A bundle that authors neither convention still falls back to the staging root, which is
/// the documented default.
[[nodiscard]] std::filesystem::path ResolveStagedProjectDir(const std::filesystem::path& StagingRoot,
	const std::filesystem::path& ManifestDirectory, const std::vector<std::string>& DeclaredPaths)
{
	const std::filesystem::path Root = StagingRoot.lexically_normal();

	std::vector<std::filesystem::path> Candidates{ Root };
	{
		std::vector<std::filesystem::path> Chain; // deepest first, then reversed into the candidate order
		for (std::filesystem::path Current = ManifestDirectory.lexically_normal();
			Current != Root && !Current.empty() && Chain.size() < 8;
			Current = Current.parent_path())
		{
			Chain.push_back(Current);
		}
		for (auto It = Chain.rbegin(); It != Chain.rend(); ++It)
		{
			Candidates.push_back(*It);
		}
	}

	std::size_t           BestHits = 0;
	std::filesystem::path Best     = Root;
	std::error_code       ErrorCode;
	for (const std::filesystem::path& Candidate : Candidates)
	{
		std::size_t Hits = 0;
		for (const std::string& Declared : DeclaredPaths)
		{
			const std::filesystem::path Resolved = (Candidate / PathFromUtf8(Declared)).lexically_normal();
			ErrorCode.clear();
			if (std::filesystem::is_regular_file(Resolved, ErrorCode) && !ErrorCode)
			{
				++Hits;
			}
		}
		if (Hits > BestHits)
		{
			BestHits = Hits;
			Best     = Candidate;
		}
	}
	return Best;
}

/// @brief Reads the world's primary-camera position: the eye every per-frame light / streaming decision
///        follows (the game's own Lua moves that camera, the host only reads it).
class FCameraFocusProbe
{
public:
	/// @brief The camera's CURRENT world position (`Last` while the world still has no camera).
	[[nodiscard]] Maho::FVec3 Resolve(Maho::IGameWorld& World)
	{
		if (!bResolved)
		{
			bResolved = true; // one sweep: the camera entity is created once and then moved, never replaced
			(void)World.Query().WithAll<Maho::FCameraComponent, Maho::FTransformComponent>().ForEach(
				[this](Maho::FEntity Entity, const Maho::FCameraComponent& Camera,
					const Maho::FTransformComponent& Pose)
				{
					if (Camera.bPrimary && !Entity_.IsValid())
					{
						Entity_ = Entity;
						Last    = Pose.Position;
					}
				});
		}
		if (Entity_.IsValid())
		{
			if (const Maho::FTransformComponent* Pose =
					World.GetComponent<Maho::FTransformComponent>(Entity_);
				Pose != nullptr)
			{
				Last = Pose->Position;
			}
		}
		return Last;
	}

private:
	Maho::FEntity Entity_{};
	Maho::FVec3   Last{};
	bool          bResolved = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lua: the VFS `require` searcher + the autoplay result probe
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A pure-Lua `package.searchers` entry that resolves `require` out of the content mount.
///
/// Why this is installed by the HOST and not by a plugin: the Lua backend points `package.path` at its
/// own `ScriptsDirectory`, which is a working-directory-relative string created long before this process
/// knows where its content lives. A shipped game must be able to `require("Systems.Movement")` from a
/// `.mpak` regardless of the working directory, so the host publishes one native reader
/// (`MahoVfs.ReadText`) and installs -- from a Lua chunk, i.e. with zero `<lua.h>` in this executable --
/// the searcher that uses it. The candidates mirror Lua's own rule (`a/b.lua`, then `a/b/init.lua`).
constexpr const char* KVfsRequireShim = R"LUA(
-- Installed by MahoGamePlayer: `require` resolves through the content VFS (`/Game/Scripts/...`).
local read = MahoVfs and MahoVfs.ReadText
if type(read) ~= 'function' then
	return false
end

local roots = { '/Game/Scripts/', '/Game/' }

table.insert(package.searchers, 2, function(name)
	local relative = tostring(name):gsub('%.', '/')
	local tried = ''
	for rootIndex = 1, #roots do
		local root = roots[rootIndex]
		local candidates = { root .. relative .. '.lua', root .. relative .. '/init.lua' }
		for candidateIndex = 1, #candidates do
			local path = candidates[candidateIndex]
			local source = read(path)
			if type(source) == 'string' and #source > 0 then
				local loader, compileError = load(source, '@' .. path)
				if loader == nil then
					error(compileError, 0)
				end
				return loader, path
			end
			tried = tried .. "\n\tno file '" .. path .. "'"
		end
	end
	return tried
end)

return true
)LUA";

/// @brief Reads a Lua global's completion state as one boolean, tolerating every shape a game may use.
///
/// The probe is a Lua chunk (`ExecuteString` returns its top-level value) because `IScriptService` has no
/// "read a global variable" verb -- and it accepts ALL of the documented shapes: a table with
/// `completed`, a plain boolean, a status string, or a `GetMissionState()` function returning any of
/// those. A game that defines nothing answers `false`, which is what a non-autoplay run reports.
constexpr const char* KAutoplayResultProbe = R"LUA(
local value = nil

if type(MahoAutoplayResult) == 'table' then
	if MahoAutoplayResult.completed ~= nil then
		value = MahoAutoplayResult.completed and true or false
	elseif MahoAutoplayResult.status ~= nil then
		value = tostring(MahoAutoplayResult.status)
	elseif MahoAutoplayResult.state ~= nil then
		value = tostring(MahoAutoplayResult.state)
	end
elseif MahoAutoplayResult ~= nil then
	value = MahoAutoplayResult
end

if value == nil and type(GetMissionState) == 'function' then
	local state = GetMissionState()
	if type(state) == 'table' then
		if state.completed ~= nil then
			value = state.completed and true or false
		elseif state.state ~= nil then
			value = tostring(state.state)
		elseif state.status ~= nil then
			value = tostring(state.status)
		end
	elseif state ~= nil then
		value = state
	end
end

if type(value) == 'boolean' then
	return value
end
if type(value) == 'string' then
	return value
end
if type(value) == 'number' then
	return value ~= 0
end
return false
)LUA";

/// @brief `true` for every spelling of "the mission finished" a game might answer with.
[[nodiscard]] bool IsCompletedState(const Maho::FScriptValue& Value)
{
	switch (Value.Type)
	{
	case Maho::EScriptValueType::Bool:   return Value.BoolValue;
	case Maho::EScriptValueType::Int64:  return Value.IntValue != 0;
	case Maho::EScriptValueType::Double: return Value.DoubleValue != 0.0;
	case Maho::EScriptValueType::String:
		return EqualsIgnoreCase(Value.StringValue, "completed") || EqualsIgnoreCase(Value.StringValue, "true")
			|| EqualsIgnoreCase(Value.StringValue, "succeeded") || EqualsIgnoreCase(Value.StringValue, "success")
			|| EqualsIgnoreCase(Value.StringValue, "passed") || EqualsIgnoreCase(Value.StringValue, "won")
			|| EqualsIgnoreCase(Value.StringValue, "finished");
	default: return false;
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The baked artefacts a SHIPPED run boots from (F3-F7 / M5-2): `ShaderLibrary.bin` + `PipelineCache.bin`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Default file name of the baked shader library (`MahoShaderCook --out-library`).
///
/// It sits NEXT TO the executable, exactly like `Content.mpak`: `dist/<Game>/<Game>.exe`,
/// `dist/<Game>/ShaderLibrary.bin`. No path inside the game's assets is involved, so the binary is
/// relocatable and a `--shader-library=<path>` only exists for the acceptance harness.
constexpr const char* KShaderLibraryFileName = "ShaderLibrary.bin";

/// @brief `Maho::KShaderRevisionHex` as a NUL-terminated C string, for `printf("%s")`.
///
/// The generated constant (`cmake/MahoShaderRevision.cmake`) is a `std::string_view`, because it also has to
/// serve `std::string` callers -- and a `string_view` promises no terminator. It is materialized ONCE into a
/// function-local string: the value is a compile-time literal of exactly 16 lower-case hex digits, so this is
/// a copy, never a conversion, and the printed line and the `MHSL` header byte comparison stay the same number.
[[nodiscard]] const char* ShaderRevisionHex()
{
	static const std::string Text(Maho::KShaderRevisionHex);
	return Text.c_str();
}

/// @brief Default file name of the persisted PSO container (`IRHI::SavePipelineCacheBytes`'s output).
constexpr const char* KPipelineCacheFileName = "PipelineCache.bin";

/// @brief Pipelines one `IRHI::RunPipelinePrewarmBatch` may build during the boot-time drain.
///
/// The pass exists to move driver compilations OUT of the first frames, so the boot drain is deliberately
/// bounded: 64 per call (inside `KPipelinePrewarmMaxBatchSize`) keeps a load screen responsive while a
/// mid-sized catalog still finishes in a handful of calls.
constexpr std::uint32_t KPipelinePrewarmBatchSize = 64u;

/// @brief Ceiling on the number of boot-time batches, i.e. `KPipelinePrewarmBatchSize * this` keys.
///
/// A pathological demand (a container baked for a completely different game) must never turn startup into
/// an unbounded stall: after this many calls the remaining keys are simply reported as `remaining` and the
/// frame loop starts. The next arming (a level load) picks them up.
constexpr std::uint32_t KPipelinePrewarmMaxBatches = 256u;

/// @brief Reads a whole file into bytes; `false` when it cannot be opened, `OutBytes` is then empty.
///
/// Used for the two baked artefacts, both of which are read ONCE at startup: a `ShaderLibrary.bin` is
/// parsed by `LoadLibraryFromFile` itself, so only `PipelineCache.bin` travels through here (its container
/// is a byte span by contract -- the RHI validates magic / version / device / CRCs and needs no path).
[[nodiscard]] bool ReadAllBytes(const std::filesystem::path& Path, std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	std::ifstream Stream(Path, std::ios::binary);
	if (!Stream)
	{
		return false;
	}
	const std::vector<char> RawBytes((std::istreambuf_iterator<char>(Stream)),
		std::istreambuf_iterator<char>());
	OutBytes.resize(RawBytes.size());
	for (std::size_t Index = 0; Index < RawBytes.size(); ++Index)
	{
		OutBytes[Index] = static_cast<std::byte>(static_cast<unsigned char>(RawBytes[Index]));
	}
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// CLI helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The `r.RHI.MaxFeatureLevel` spelling of `--feature-level=<text>`.
///
/// This engine ships two tiers (`Desktop` / `HighEnd`), so `mobile` -- the vocabulary a shipping pipeline
/// uses for "the low tier" -- maps onto `Desktop`, the lowest tier that exists. Anything unknown keeps the
/// shipped default (`HighEnd`), which is what makes a bare run the highest-quality run.
[[nodiscard]] const char* ParseFeatureLevelCVar(std::string_view Text) noexcept
{
	if (EqualsIgnoreCase(Text, "desktop") || EqualsIgnoreCase(Text, "mobile")
		|| EqualsIgnoreCase(Text, "low") || EqualsIgnoreCase(Text, "es"))
	{
		return "Desktop";
	}
	return "HighEnd";
}

/// @brief Resolves a CLI path argument: absolute stays as given, relative joins the executable directory.
[[nodiscard]] std::filesystem::path ResolveAgainstExecutableDir(const std::filesystem::path& ExecutableDir,
	std::string_view Text)
{
	const std::filesystem::path Given = PathFromUtf8(Text);
	if (Given.is_absolute() || ExecutableDir.empty())
	{
		return Given;
	}
	return ExecutableDir / Given;
}

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// main
// ══════════════════════════════════════════════════════════════════════════════════════════════════

int main(int Argc, char** Argv)
{
	// ── 1. Command line ───────────────────────────────────────────────────────────────────────────
	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);

	// ── 1a. `--version`: the ship self-proof, before anything is initialized (M5-2) ───────────────
	//
	// Deliberately the FIRST thing handled: the line describes what THIS BINARY was compiled as, so it needs
	// no window, no Vulkan device, no content mount and no `ShaderLibrary.bin` on disk -- it is cheap enough
	// to run on a build machine with no GPU at all, which is exactly where the ship gate runs it.
	//
	// The acceptance contract is exact: a Shipping build prints `buildType=Shipping shaderMode=spirv-only`,
	// and `shaderRevision` is the same 16-hex value `MahoShaderCook --revision-file` bakes into the `MHSL`
	// header, so "this exe and this ShaderLibrary.bin belong together" is checkable from two one-line
	// outputs instead of a manual diff.
	if (Preview.GetBool("version", false))
	{
		std::printf("MahoGamePlayer buildType=%s shaderMode=%s shaderRevision=%s\n", KBuildTypeName,
			KShaderModeName, ShaderRevisionHex());
		return 0;
	}

	const bool        bHeadless     = Preview.GetBool("headless", false);
	const bool        bAutoplay     = Preview.GetBool("autoplay", false);
	const std::string CaptureArg    = Preview.Get("capture", "");
	const std::string PakArg        = Preview.Get("pak", "");
	const std::string ContentDirArg = Preview.Get("content-dir", "");
	const std::string FeatureText   = Preview.Get("feature-level", "highend");
	// The two baked artefacts (M5-2). `Get` returns `Default` for an absent OR bare flag, so `IsEmpty()`
	// is the one test for "the caller named no path" and the default probe takes over.
	const std::string ShaderLibraryArg = Preview.Get("shader-library", "");
	const std::string PipelineCacheArg = Preview.Get("pipeline-cache", "");

	// `--frames=N` is parsed by `FEngineRuntime` itself; the host only needs the DEFAULT it applies when
	// the switch is absent (a window runs until the user closes it, a headless acceptance run is bounded).
	const std::int64_t FramesArg = Preview.GetInt64("frames", -1);
	std::uint64_t      FrameBudget = 0;
	if (FramesArg >= 0)
	{
		FrameBudget = static_cast<std::uint64_t>(FramesArg);
	}
	else if (bHeadless)
	{
		FrameBudget = KDefaultHeadlessFrames;
	}

	std::printf("%s booting (headless=%d autoplay=%d frames=%llu featureLevel=%s)\n", KHostTag,
		bHeadless ? 1 : 0, bAutoplay ? 1 : 0, static_cast<unsigned long long>(FrameBudget),
		ParseFeatureLevelCVar(FeatureText));

	// ── 2. Runtime + the pure-Runtime plugin batch ────────────────────────────────────────────────
	//
	// EXACTLY the shipping set: foundation (`Paths`/`Name`/`Config`/`Log`/`Platform`), the project chain
	// (`ECS` -> `GameWorld` -> `SceneMirror` -> `Render` -> `SceneRenderer`), the asset/kit/UI trio, the
	// script pair plus the game control surface, the serialization pair plus `VFS`, and the optional
	// gameplay / highest-quality render providers. Every one of them is `TYPE Runtime`.
	//
	// Deliberately ABSENT: `MahoMCP` (the agent wire), `MahoAgentBus` (the IOCP bus), `AssimpImporter`
	// (the DCC half) and `MahoAgentHost` -- a shipping game cannot load an editor plugin even by accident.
	Maho::FEngineConfig Config;
	Config.StartupModules = { "Reflect", "Archive", "VFS", "LuaScript", "Script", "UIFeature", "UI",
		"SceneRenderer", "RenderKit", "StandardAssets", "Asset", "Render", "RHI", "SceneMirror", "GameWorld",
		"ECS", "Platform", "Log", "Config", "Name", "Paths", "NanoMesh", "GPUDriven", "Material", "Physics",
		"WorldPartition", "ProjectImporter", "ScriptBindings", "Atmosphere", "SurfaceCache", "PostProcess",
		"SpatialAccel", "VoxelSDF",
		// F3-F7 / M0: the shader IDENTITY layer (`ShaderProgram`, TYPE Runtime). `InstallBatch` sorts it
		// before `Render`, which declares `"ShaderProgram"` as a dependency. It is ALWAYS in the list: a
		// shipped build reads its cooked programs from this module.
		"ShaderProgram" };

	// ── F3-F7 / M5-1: the DEV-ONLY compiler modules ────────────────────────────────────────────────
	//
	// `ShaderProgramCompiler` and `MaterialCompiler` are `TYPE Compiler`: they own `shaderc` and the GLSL /
	// `.mmat` front ends, they exist so a Debug / Release developer run can compile in process, and they
	// must NOT exist in a shipped build. `MAHO_SPIRV_ONLY` is exactly the "this is a ship build" fact
	// (`cmake/MahoBuildConfig.cmake` sets it for the `Shipping` configuration), so the two names are added
	// only when it is 0.
	//
	// The `#if` is what makes the guarantee STRUCTURAL rather than a comment: in a Shipping build these two
	// string literals are not even in the binary's table, so no path through this host can ask
	// `FModuleManager` for a compiler. It also stays correct under `-DMAHO_BUILD_COMPILER=OFF` (no such DLL
	// is built at all) because the names are simply never requested.
#if !defined(MAHO_SPIRV_ONLY) || !MAHO_SPIRV_ONLY
	// M0..M4 transition entries: `Render` forwards `CompileGlsl*` into `ShaderProgram`, which forwards them to
	// whichever `IShaderFallbackCompiler` registered itself; `Material` does the same for `.mmat` source.
	// `InstallBatch` sorts them ahead of `Render` / `Material`, which name them as dependencies.
	Config.StartupModules.push_back("ShaderProgramCompiler");
	Config.StartupModules.push_back("MaterialCompiler");
#endif
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) -> std::size_t
	{
		// `r.FramesInFlight` is the single source of truth (the same rule every other Maho host follows);
		// the CVar is registered by `Config.dll` with a default of 2, so a missing one answers 2.
		constexpr std::size_t KFallback = 2;
		Maho::ICVarRegistry*  CVars     = Maho::GetCVarRegistry();
		if (CVars == nullptr)
		{
			return KFallback;
		}
		Maho::IConsoleVariable* Variable = CVars->Find("r.FramesInFlight");
		if (Variable == nullptr)
		{
			return KFallback;
		}
		const int Value = Variable->GetInt();
		return (Value > 0) ? static_cast<std::size_t>(Value) : KFallback;
	};
	Config.MaxFrames         = FrameBudget;
	Config.bEnableShadowCopy = false; // a shipped host never hot-reloads a module under itself

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "%s FEngineRuntime initialization failed\n", KHostTag);
		return 1;
	}

	Maho::IPlatform*              Platform = Maho::GetPlatform();
	Maho::ICVarRegistry*          CVars    = Maho::GetCVarRegistry();
	Maho::IRHI*                   RHI      = Maho::GetRHI();
	Maho::IGameWorld*             World    = Maho::GetGameWorld();
	Maho::IRenderService*         Render   = Maho::GetRenderService();
	Maho::IRenderKitService*      Kit      = Maho::GetRenderKit();
	Maho::IAssetService*          Asset    = Maho::GetAssetService();
	Maho::IMaterialService*       Material = Maho::GetMaterialService();
	Maho::IScriptService*         Script   = Maho::GetScriptService();
	Maho::IScriptBindingsService* Bindings = Maho::GetScriptBindings();
	Maho::IVirtualFileSystem*     Vfs      = Maho::GetVFS();
	Maho::IPaths*                 Paths    = Maho::GetPaths();
	Maho::FTaskSystem*            Tasks    = Runtime.GetTaskSystem();
	Maho::FWorkerPool*            Pool     = Runtime.GetWorkerPool();
	Maho::FFrameClock*            Clock    = &Runtime.GetClock();

	if (Platform == nullptr || CVars == nullptr || RHI == nullptr || World == nullptr || Render == nullptr
		|| Kit == nullptr || Asset == nullptr || Script == nullptr || Vfs == nullptr || Paths == nullptr
		|| Tasks == nullptr || Pool == nullptr)
	{
		std::fprintf(stderr,
			"%s bootstrap failure: a required Runtime service is missing (platform=%d rhi=%d world=%d "
			"render=%d kit=%d asset=%d script=%d vfs=%d paths=%d)\n",
			KHostTag, Platform != nullptr ? 1 : 0, RHI != nullptr ? 1 : 0, World != nullptr ? 1 : 0,
			Render != nullptr ? 1 : 0, Kit != nullptr ? 1 : 0, Asset != nullptr ? 1 : 0,
			Script != nullptr ? 1 : 0, Vfs != nullptr ? 1 : 0, Paths != nullptr ? 1 : 0);
		Runtime.Shutdown();
		return 1;
	}

	const std::filesystem::path ExecutableDir = Paths->GetExecutableDir();
	std::printf("%s exe=%s\n", KHostTag, ToUtf8(ExecutableDir).c_str());

	// ── 2b. The baked shader library (F3-F7 / M5-2) ────────────────────────────────────────────────
	//
	// A shipped Maho draws ONLY what `MahoShaderCook` baked: `ShaderLibrary.bin` next to the executable IS
	// the program catalog, and `KShaderRevision` is the build-time fingerprint of every `.glsl` / `.block` /
	// compiler source byte in the tree, so a container baked from DIFFERENT sources is refused by the reader
	// instead of silently resolving keys to programs nobody compiled.
	//
	// It is loaded HERE -- before a window exists, before `IRHI::InitializeForPlatform`, and before the
	// renderer -- because it is the first thing that decides whether this process can draw at all: a build
	// that is missing its shaders must fail immediately and readably, not after a device init and half a
	// frame. The load itself needs no device and no GPU (the `MHSL` reader is pure CPU), which is what lets
	// the same code path run on a build machine.
	//
	// Three cases, all explicit:
	//   * `MAHO_SPIRV_ONLY` (Shipping): the file is REQUIRED. Missing, unreadable, corrupt or baked for
	//     another revision is a hard `exit 1`, because a compiler-less build has nothing to fall back to and
	//     a shipped game that quietly renders nothing is far worse than one that refuses to start;
	//   * Debug / Release with the file present: load it, so a developer runs the SAME cooked data the ship
	//     runs; a stale or corrupt one is a WARNING and the in-process compiler serves the frame instead;
	//   * Debug / Release with no file: an ordinary dev run, nothing to say.
	//
	// `Failures` is declared HERE because this gate is the first step that can fail, and it must report
	// through the same running counter the one-line summary prints at the end.
	int Failures = 0;

	const std::filesystem::path ShaderLibraryPath = ShaderLibraryArg.empty()
		? (ExecutableDir / KShaderLibraryFileName)
		: ResolveAgainstExecutableDir(ExecutableDir, ShaderLibraryArg);
	bool        bShaderLibraryLoaded = false;
	std::string ShaderLibraryError;
	{
		Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
		std::error_code                    ProbeError;
		const bool bLibraryFileExists = std::filesystem::is_regular_file(ShaderLibraryPath, ProbeError);
		if (ShaderLib == nullptr)
		{
			ShaderLibraryError = "the ShaderProgram service is not installed";
		}
		else if (!bLibraryFileExists)
		{
			ShaderLibraryError = "the file does not exist";
		}
		else if (ShaderLib->LoadLibraryFromFile(ToUtf8(ShaderLibraryPath), Maho::KShaderRevision,
					 &ShaderLibraryError))
		{
			bShaderLibraryLoaded = true;
		}
		// else: `LoadLibraryFromFile` already wrote the reader's precise rejection reason (wrong magic,
		// unsupported version, header/section SHA-256 mismatch, or a different `KShaderRevision`).
	}

#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
	if (!bShaderLibraryLoaded)
	{
		++Failures;
		std::fprintf(stderr,
			"%s FATAL: ShaderLibrary.bin required in spirv-only shipping build (path='%s' "
			"shaderRevision=%s reason: %s)\n"
			"%s        bake it with `MahoShaderCook --enumerate --platform=Vulkan11,Vulkan12 "
			"--out-library=<dir>/ShaderLibrary.bin` and ship it next to the executable\n",
			KHostTag, ToUtf8(ShaderLibraryPath).c_str(), ShaderRevisionHex(),
			ShaderLibraryError.c_str(), KHostTag);
		std::printf(
			"%s pakMounted=false entities=0 scripts=0 frames=0 captured=false autoplayCompleted=false "
			"validationErrors=0 failures=%d\n",
			KHostTag, Failures);
		Runtime.Shutdown();
		return 1;
	}
	std::printf("%s shaderLibrary=%s shaderRevision=%s mode=spirv-only\n", KHostTag,
		ToUtf8(ShaderLibraryPath).c_str(), ShaderRevisionHex());
#else
	if (bShaderLibraryLoaded)
	{
		std::printf("%s shaderLibrary=%s shaderRevision=%s mode=dev-fallback\n", KHostTag,
			ToUtf8(ShaderLibraryPath).c_str(), ShaderRevisionHex());
	}
	else if (!ShaderLibraryArg.empty())
	{
		// A caller that NAMED a library meant it -- exactly like `--pak=` below, an explicit path that
		// cannot be used is a hard failure rather than a silent fall-through to the dev compiler.
		++Failures;
		std::fprintf(stderr, "%s FATAL: --shader-library='%s' could not be loaded: %s\n", KHostTag,
			ToUtf8(ShaderLibraryPath).c_str(), ShaderLibraryError.c_str());
		std::printf(
			"%s pakMounted=false entities=0 scripts=0 frames=0 captured=false autoplayCompleted=false "
			"validationErrors=0 failures=%d\n",
			KHostTag, Failures);
		Runtime.Shutdown();
		return 1;
	}
	else
	{
		// A library is present but was refused in a dev build: not fatal (the in-process compiler is the
		// fallback), but never silent either -- "why is this run not using the baked data?" must have an
		// answer. A library that is simply ABSENT stays silent: that is every ordinary dev run.
		std::error_code ExistsProbe;
		if (std::filesystem::is_regular_file(ShaderLibraryPath, ExistsProbe))
		{
			std::fprintf(stderr,
				"%s WARNING: '%s' was not loaded (%s); this dev run compiles its shaders in process\n",
				KHostTag, ToUtf8(ShaderLibraryPath).c_str(), ShaderLibraryError.c_str());
		}
	}
#endif

	// ── 3. Content mount: `/Game` is the one place the game's data comes from ──────────────────────
	//
	// Precedence is explicit and documented, because "which content did the process actually load?" is
	// the first question a failed ship has to answer:
	//   `--pak=<path>`         wins outright; a mount failure is FATAL (a caller that named an archive
	//                          must never silently fall back to a demo scene);
	//   `--content-dir=<path>` the loose-content path (a project checkout, a QA bundle);
	//   <exe>/Content.mpak     the shipped layout (`dist/<Game>/<Game>.exe` + `Content.mpak`);
	//   <exe>/Content          the loose equivalent of the same shipped layout.
	// `Failures` is already live (declared by the shader-library gate in section 2b).
	bool        bPakMounted        = false;
	bool        bContentMounted    = false;
	std::string ContentDescription = "none";

	if (!PakArg.empty())
	{
		const std::filesystem::path    PakPath = ResolveAgainstExecutableDir(ExecutableDir, PakArg);
		const Maho::FVFSMountHandle    Handle =
			Vfs->MountPak(KContentMountPoint, ToUtf8(PakPath), KContentMountPriority);
		bPakMounted        = Handle.IsValid();
		bContentMounted    = bPakMounted;
		ContentDescription = "pak:" + ToUtf8(PakPath);
		if (!bPakMounted)
		{
			++Failures;
			std::fprintf(stderr,
				"%s FATAL: --pak='%s' could not be mounted at '/Game' (missing file, or a corrupt header / "
				"table of contents)\n",
				KHostTag, ToUtf8(PakPath).c_str());
			std::printf(
				"%s pakMounted=false entities=0 scripts=0 frames=0 captured=false autoplayCompleted=false "
				"validationErrors=0 failures=%d\n",
				KHostTag, Failures);
			Runtime.Shutdown();
			return 1;
		}
	}
	else if (!ContentDirArg.empty())
	{
		const std::filesystem::path ContentDir = ResolveAgainstExecutableDir(ExecutableDir, ContentDirArg);
		std::error_code             ErrorCode;
		if (!std::filesystem::is_directory(ContentDir, ErrorCode))
		{
			++Failures;
			std::fprintf(stderr, "%s FATAL: --content-dir='%s' is not a directory\n", KHostTag,
				ToUtf8(ContentDir).c_str());
			std::printf(
				"%s pakMounted=false entities=0 scripts=0 frames=0 captured=false autoplayCompleted=false "
				"validationErrors=0 failures=%d\n",
				KHostTag, Failures);
			Runtime.Shutdown();
			return 1;
		}
		const Maho::FVFSMountHandle Handle =
			Vfs->MountPhysical(KContentMountPoint, ToUtf8(ContentDir), KContentMountPriority, true);
		bContentMounted    = Handle.IsValid();
		ContentDescription = "dir:" + ToUtf8(ContentDir);
		if (!bContentMounted)
		{
			++Failures;
			std::fprintf(stderr, "%s FATAL: --content-dir='%s' could not be mounted at '/Game'\n", KHostTag,
				ToUtf8(ContentDir).c_str());
			std::printf(
				"%s pakMounted=false entities=0 scripts=0 frames=0 captured=false autoplayCompleted=false "
				"validationErrors=0 failures=%d\n",
				KHostTag, Failures);
			Runtime.Shutdown();
			return 1;
		}
	}
	else
	{
		const std::filesystem::path ShippedPak = ExecutableDir / "Content.mpak";
		const std::filesystem::path ShippedDir = ExecutableDir / "Content";
		std::error_code             ErrorCode;
		if (std::filesystem::is_regular_file(ShippedPak, ErrorCode))
		{
			const Maho::FVFSMountHandle Handle =
				Vfs->MountPak(KContentMountPoint, ToUtf8(ShippedPak), KContentMountPriority);
			bPakMounted        = Handle.IsValid();
			bContentMounted    = bPakMounted;
			ContentDescription = "pak:" + ToUtf8(ShippedPak);
			if (!bPakMounted)
			{
				++Failures;
				std::fprintf(stderr,
					"%s WARNING: the shipped '%s' could not be mounted (corrupt archive); running the demo "
					"scene\n",
					KHostTag, ToUtf8(ShippedPak).c_str());
			}
		}
		else if (std::filesystem::is_directory(ShippedDir, ErrorCode))
		{
			const Maho::FVFSMountHandle Handle =
				Vfs->MountPhysical(KContentMountPoint, ToUtf8(ShippedDir), KContentMountPriority, true);
			bContentMounted    = Handle.IsValid();
			ContentDescription = "dir:" + ToUtf8(ShippedDir);
		}
	}
	std::printf("%s content=%s pakMounted=%d mounted=%d\n", KHostTag, ContentDescription.c_str(),
		bPakMounted ? 1 : 0, bContentMounted ? 1 : 0);

	// ── 3b. The project-bundle probe (M-F5-A) ─────────────────────────────────────────────────────
	//
	// A package that carries `world_scene_manifest.json` is a REAL converted project bundle. The window
	// title is authored inside it, and the window is created BEFORE the importer runs, so the JSON is
	// read once here for exactly two things -- the title, and the asset paths that tell the staging pass
	// where the bundle's project root is. Every other field stays the importer's business.
	std::string              ProjectManifestVirtualPath;
	std::string              ProjectManifestText;
	std::vector<std::string> ProjectAssetPaths;
	std::string              WindowTitle = "Maho Game Player";
	if (bContentMounted)
	{
		ProjectManifestVirtualPath = FindProjectManifestPath(*Vfs);
		if (!ProjectManifestVirtualPath.empty()
			&& !ReadContentText(*Vfs, ProjectManifestVirtualPath, ProjectManifestText))
		{
			ProjectManifestVirtualPath.clear();
			ProjectManifestText.clear();
		}
		if (!ProjectManifestVirtualPath.empty())
		{
			ProjectAssetPaths                = CollectManifestAssetPaths(ProjectManifestText);
			const std::string_view RawTitle  = JsonFindRaw(ProjectManifestText, "windowTitle");
			const bool             bAuthored = RawTitle.size() >= 2 && RawTitle.front() == '"';
			if (bAuthored)
			{
				const std::string AuthoredTitle = JsonDecodeString(RawTitle);
				if (!AuthoredTitle.empty())
				{
					WindowTitle = AuthoredTitle;
				}
			}
			std::printf("%s project: manifest='%s' authoredWindowTitle=%d assetPaths=%zu\n", KHostTag,
				ProjectManifestVirtualPath.c_str(), bAuthored ? 1 : 0, ProjectAssetPaths.size());
		}
	}

	// ── 4. Window / device / renderer / kit ────────────────────────────────────────────────────────
	Maho::FWindowDesc WindowDesc;
	WindowDesc.Title      = WindowTitle;
	WindowDesc.Width      = 1280;
	WindowDesc.Height     = 720;
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	if (!Platform->CreateWindow(WindowDesc))
	{
		std::fprintf(stderr, "%s FATAL: Platform window creation failed\n", KHostTag);
		Runtime.Shutdown();
		return 1;
	}

	// `--feature-level` has to be in effect BEFORE the device is created: the RHI resolves its
	// capabilities (and the CVar is the operator's documented ceiling switch) exactly once, here.
	if (Maho::IConsoleVariable* LevelVariable = CVars->Find("r.RHI.MaxFeatureLevel"))
	{
		(void)LevelVariable->SetString(ParseFeatureLevelCVar(FeatureText));
	}

	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	if (!RHI->InitializeForPlatform(FramesInFlight, Pool->GetParallelSlotCount()))
	{
		std::fprintf(stderr, "%s FATAL: IRHI::InitializeForPlatform failed\n", KHostTag);
		Runtime.Shutdown();
		return 1;
	}

	// ── 4a. The persisted PSO container (F5 / W2C.3) ───────────────────────────────────────────────
	//
	// `PipelineCache.bin` is the container `IRHI::SavePipelineCacheBytes` writes: the driver's own
	// `vkGetPipelineCacheData` payload PLUS the recorded `PSOKeySet` section, with a 32-byte header naming the
	// GPU and CRCs over both halves. Loading it is the one thing that makes a warm start actually warm: the
	// driver's compiled blobs are merged into the live `VkPipelineCache` (`vkMergePipelineCacheData`), so the
	// PSOs a level creates are found instead of compiled during the first frames.
	//
	// It MUST happen after `InitializeForPlatform` (the merge is marshalled onto the RHI thread and needs the
	// device's cache handle) and it is deliberately NOT fatal on failure: `LoadPipelineCacheBytes` validates
	// magic / version / device identity / both CRCs and rejects the whole blob, which is exactly the
	// cross-GPU crash this gate exists for -- a stale file simply recompiles the PSOs. The keyset half is the
	// DEMAND side of the prewarm pass, drained at the first safe point below.
	bool        bPipelineCacheLoaded  = false;
	std::size_t PipelineCacheFileSize = 0;
	{
		const std::filesystem::path CachePath = PipelineCacheArg.empty()
			? (ExecutableDir / KPipelineCacheFileName)
			: ResolveAgainstExecutableDir(ExecutableDir, PipelineCacheArg);
		std::error_code CacheProbe;
		if (!std::filesystem::is_regular_file(CachePath, CacheProbe))
		{
			if (!PipelineCacheArg.empty())
			{
				// Same rule as `--pak` / `--shader-library`: an explicitly named artefact that is not there
				// is the caller's mistake, not something to paper over with a silently cold cache.
				std::fprintf(stderr, "%s WARNING: --pipeline-cache='%s' does not exist; the run starts with a "
					"cold PSO cache\n", KHostTag, ToUtf8(CachePath).c_str());
			}
		}
		else
		{
			std::vector<std::byte> CacheBytes;
			if (!ReadAllBytes(CachePath, CacheBytes))
			{
				std::fprintf(stderr, "%s WARNING: '%s' could not be read; the run starts with a cold PSO "
					"cache\n", KHostTag, ToUtf8(CachePath).c_str());
			}
			else if (!RHI->LoadPipelineCacheBytes(std::span<const std::byte>(CacheBytes)))
			{
				std::fprintf(stderr,
					"%s WARNING: '%s' was REJECTED by IRHI::LoadPipelineCacheBytes (stale container, another "
					"GPU, or a truncated file); the run starts with a cold PSO cache\n",
					KHostTag, ToUtf8(CachePath).c_str());
			}
			else
			{
				bPipelineCacheLoaded  = true;
				PipelineCacheFileSize = CacheBytes.size();
				Maho::FRHIPipelineCacheStats CacheStats;
				RHI->GetPipelineCacheStats(CacheStats);
				std::printf("%s pipelineCache=%s fileBytes=%zu acceptedPayloadBytes=%u device=%04x:%04x\n",
					KHostTag, ToUtf8(CachePath).c_str(), PipelineCacheFileSize,
					static_cast<unsigned int>(CacheStats.LoadedPayloadBytes),
					static_cast<unsigned int>(CacheStats.VendorId),
					static_cast<unsigned int>(CacheStats.DeviceId));
			}
		}
	}

	if (!Render->Initialize(*Pool, FramesInFlight) || !Kit->Initialize() || !Asset->Initialize())
	{
		std::fprintf(stderr, "%s FATAL: renderer / render kit / asset service initialization failed\n",
			KHostTag);
		RHI->ShutdownDevice();
		Runtime.Shutdown();
		return 1;
	}
	// The typed material system is OPTIONAL (it is reached anonymously), but once the module is installed
	// its GPU half has to be brought up: `Initialize` only BINDS the live RHI / Render services, which is
	// why it happens after the device and the renderer exist. Its `MaterialParamSSBO` ring is then owned
	// by the service and released by `Material->Shutdown()` in the teardown below.
	if (Material != nullptr)
	{
		(void)Material->Initialize();
	}
	std::printf("%s device=%s framesInFlight=%zu material=%d\n", KHostTag,
		Maho::ToString(RHI->GetFeatureLevel()), FramesInFlight,
		(Material != nullptr && Material->IsGpuReady()) ? 1 : 0);

	// ── 5. The world: an imported project bundle, the game's OFPA content, or the demo scene ────────
	(void)World->RegisterComponent<Maho::FTransformComponent>();
	(void)World->RegisterComponent<Maho::FVelocityComponent>();
	(void)World->RegisterComponent<Maho::FMeshRenderComponent>();
	(void)World->RegisterComponent<Maho::FCameraComponent>();

	// The staging directory is unique per process AND lives under the executable's own `Saved/` tree, so
	// two concurrent runs can never stage into each other and nothing is ever written next to the game's
	// read-only content. It hosts BOTH the project bundle's payload and the OFPA documents (never at the
	// same time: the two world paths are mutually exclusive, and the OFPA restore owns the directory for
	// exactly one call).
	const auto                  UniqueStamp = static_cast<unsigned long long>(
		std::chrono::steady_clock::now().time_since_epoch().count());
	const std::filesystem::path StagingRoot =
		ExecutableDir / "Saved" / "MahoGamePlayer" / ("world_" + std::to_string(UniqueStamp));

	// `ImportedProject` is DECLARED HERE, in `main`'s scope, and not inside the branch: the importer keeps
	// a borrowed pointer to it and writes the LIVE local-light statistics into it on every
	// `RefreshEnvironmentLights`, so it has to outlive the last refresh AND `ReleaseWorld`.
	Maho::IProjectImporter* const Importer         = Maho::GetProjectImporter();
	Maho::FProjectImportResult    ImportedProject;
	bool                          bProjectImported = false;

	FWorldRestoreResult WorldResult;
	if (bContentMounted)
	{
		// An EMPTY manifest path is the M-F4 package: it goes straight to the OFPA restore below, byte
		// for byte the pre-M-F5-A behaviour.
		if (!ProjectManifestVirtualPath.empty())
		{
			if (Importer == nullptr)
			{
				std::fprintf(stderr,
					"%s WARNING: '%s' is packaged but ProjectImporter.dll is not installed; falling back to "
					"the OFPA world restore\n",
					KHostTag, ProjectManifestVirtualPath.c_str());
			}
			else if (const FProjectStagingResult Staged =
					StageProjectContent(*Vfs, StagingRoot, ProjectManifestVirtualPath, ProjectAssetPaths);
				!Staged.bOk)
			{
				++Failures;
				std::fprintf(stderr, "%s FAIL: project staging failed: %s\n", KHostTag,
					Staged.ErrorText.c_str());
			}
			else
			{
				// The importer resolves every manifest path against `ProjectDir` (NOT against the
				// manifest's own directory), and the JSON never says which one it is -- so the decision is
				// made from the manifest's OWN declared paths. See `ResolveStagedProjectDir`.
				const std::string           ManifestRelative = NormalizeContentRelativePath(
					std::string_view(ProjectManifestVirtualPath).substr(KContentMountPoint.size()));
				const std::filesystem::path ManifestStaged = StagingRoot / PathFromUtf8(ManifestRelative);
				const std::filesystem::path ProjectDir =
					ResolveStagedProjectDir(StagingRoot, ManifestStaged.parent_path(), ProjectAssetPaths);
				std::printf("%s project: staged %zu file(s), projectDir='%s'\n", KHostTag, Staged.FileCount,
					ToUtf8(ProjectDir).c_str());

				Maho::FProjectImportConfig ImportConfig;
				ImportConfig.ProjectDir       = ProjectDir;
				ImportConfig.bPlayMode        = true;  // bake the walkable world (collision + play framing)
				ImportConfig.bBuildPhysics    = true;  // REAL triangle-mesh collision, baked from the .glb CPU data
				ImportConfig.bMountStreaming  = false; // one frame, full load: no streaming pop-in on the first frame
				// A6: an explicit `0` states the policy -- every map is uploaded at its AUTHORED extent.
				// The old `1024` here was a second copy of the importer constant, i.e. a resolution ceiling
				// that silently halved every authored 2K map before it ever reached the GPU.
				ImportConfig.MaxTextureEdge   = Maho::ProjectImport::KDefaultTextureEdgeBudget;

				std::string ImportError;
				if (Importer->ImportWorld(ImportConfig, ImportedProject, &ImportError))
				{
					bProjectImported = true;
					const Maho::FProjectImportStats& Stats = ImportedProject.Stats;
					std::printf("%s projectImported=1 meshes=%u textures=%u materials=%u instances=%u "
								"lights=%u physicsTriangles=%llu\n",
						KHostTag, static_cast<unsigned int>(Stats.MeshAssetCount),
						static_cast<unsigned int>(Stats.TextureCount),
						static_cast<unsigned int>(Stats.MaterialCount),
						static_cast<unsigned int>(Stats.InstanceCount),
						static_cast<unsigned int>(Stats.LightCount),
						static_cast<unsigned long long>(Stats.PhysicsTriangleCount));
					if (Stats.InstanceCount == 0u)
					{
						std::fprintf(stderr,
							"%s WARNING: the imported bundle declared no spawnable instance; the frame will "
							"show the environment only\n",
							KHostTag);
					}
					std::printf("%s world: worldName='%s' sourceEngine='%s' hdr=%d\n", KHostTag,
						ImportedProject.Manifest.WorldName.c_str(),
						ImportedProject.Manifest.SourceEngine.c_str(), Stats.bHdrEnabled ? 1 : 0);
				}
				else
				{
					++Failures;
					std::fprintf(stderr, "%s FAIL: ProjectImporter rejected '%s': %s\n", KHostTag,
						ToUtf8(ProjectDir).c_str(), ImportError.c_str());
					// The failing rows are the importer's own, and they are the only place the real reason
					// (a missing texture, an unreadable `.glb`) is stated instead of "it failed".
					for (const Maho::FProjectCheck& Check : ImportedProject.Checks)
					{
						if (!Check.bPassed)
						{
							std::fprintf(stderr, "%s   - %s\n", KHostTag, Check.Label.c_str());
						}
					}
				}
			}
		}

		if (!bProjectImported)
		{
			// Either no project bundle at all (the M-F4 path) or a bundle the importer refused: the OFPA
			// restore is still the fallback, and a package that carries neither leaves
			// `SpawnedEntities == 0`, which is exactly what selects the demo scene below.
			WorldResult = RestoreWorldFromContent(*Vfs, *World, StagingRoot);
			if (!WorldResult.ErrorText.empty())
			{
				++Failures;
				std::fprintf(stderr, "%s WARNING: world restore failed: %s\n", KHostTag,
					WorldResult.ErrorText.c_str());
			}
		}
	}

	FDemoSpinSystem DemoSpin;
	bool             bDemoScene = false;
	if (!bProjectImported && WorldResult.SpawnedEntities == 0)
	{
		bDemoScene = true;
		BuildDemoScene(*World, Asset, *Kit);
		(void)World->RegisterSystem(&DemoSpin);
		std::printf("%s world: no packaged world content -> the demo scene was built (entities=%llu)\n",
			KHostTag, static_cast<unsigned long long>(World->GetEntityCount()));
	}

	// ── 6. The primary camera: the content's own, or a framing of what the content actually contains ──
	FGameManifest Manifest;
	{
		std::string ManifestText;
		if (bContentMounted && ReadContentText(*Vfs, "/Game/game_manifest.json", ManifestText))
		{
			Manifest = ParseGameManifest(ManifestText);
			std::printf("%s manifest: scripts=%zu authoredCamera=%d\n", KHostTag,
				Manifest.ScriptPaths.size(), Manifest.bHasCamera ? 1 : 0);
		}
	}

	if (!HasPrimaryCamera(*World))
	{
		// The DEMO scene is authored HERE, so it gets the documented `(14, 3, 14) -> (0, 1, 0)` eye: its
		// ground plane is deliberately 80 m wide, and framing THAT bounding box would push the camera 52 m
		// out and shrink the nine objects to specks. Real packaged content gets the measured framing
		// instead, because a converted level's coordinates are usually nowhere near the origin and its
		// bounds are the only honest answer to "where is the picture?". An IMPORTED bundle goes one better:
		// it authored where the player stands, so the shot starts at that start's eye looking down its own
		// yaw -- guaranteed to be inside the level and pointing at the geometry that matters.
		const FSceneBounds Bounds = ComputeSceneBounds(*World);
		bool               bFixedPose = bDemoScene || Manifest.bHasCamera;
		Maho::FVec3        FixedPosition = Manifest.bHasCamera ? Manifest.CameraPosition
			: Maho::FVec3{ 14.0f, 3.0f, 14.0f };
		Maho::FVec3        FixedTarget = Manifest.bHasCamera ? Manifest.CameraTarget
			: Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		if (!bFixedPose && bProjectImported && !ImportedProject.Manifest.PlayerStarts.empty())
		{
			const Maho::FProjectPlayerStartDesc& Start = ImportedProject.Manifest.PlayerStarts.front();
			bFixedPose    = true;
			FixedPosition = Start.Position + Maho::FVec3{ 0.0f, 1.7f, 0.0f };
			FixedTarget   = FixedPosition
				+ Maho::FVec3{ -std::sin(Start.YawRadians) * 40.0f, 0.0f,
					  -std::cos(Start.YawRadians) * 40.0f };
		}
		(void)CreatePrimaryCamera(*World, Bounds, bFixedPose, FixedPosition, FixedTarget);
	}
	else
	{
		std::printf("%s camera=content-provided (a primary camera already exists)\n", KHostTag);
	}

	// ── 7. The game's Lua systems ─────────────────────────────────────────────────────────────────
	//
	// Order is the manifest's, because a game's modules routinely depend on the ones loaded before them
	// (`Movement` before `Beacon`, `Beacon` before `Mission`). Without a manifest every `.lua` under
	// `/Game/Scripts/` runs in LEXICOGRAPHIC path order -- deterministic, and therefore reproducible
	// between a packaged run and a loose one.
	std::size_t LoadedScripts = 0;
	if (bContentMounted)
	{
		(void)Script->Initialize("/Game/Scripts");

		// The host's own reader, published so the pure-Lua `require` searcher below can see the mount.
		// It is `MahoVfs`-namespaced on purpose: the game's own `World.*` / `Input.*` surface belongs to
		// `ScriptBindings.dll` and this host never adds a second opinion to it.
		(void)Script->RegisterNativeFunction("MahoVfs", "ReadText",
			[Vfs](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (Args.empty() || Args[0].Type != Maho::EScriptValueType::String)
				{
					return Maho::FScriptValue::MakeNil();
				}
				std::string Text;
				if (!ReadContentText(*Vfs, Args[0].StringValue, Text))
				{
					return Maho::FScriptValue::MakeNil();
				}
				return Maho::FScriptValue::MakeString(Text);
			});

		if (!Script->ExecuteString(KVfsRequireShim, "@MahoGamePlayer/require_shim.lua").bSucceeded)
		{
			// Not fatal: a game that uses no `require` runs identically without the searcher. It is
			// reported because it is the difference between "modules load" and "modules silently miss".
			std::fprintf(stderr,
				"%s WARNING: the VFS `require` searcher could not be installed; `require` will only see "
				"physical scripts\n",
				KHostTag);
		}

		std::vector<std::string> ScriptPaths = Manifest.ScriptPaths;
		if (ScriptPaths.empty())
		{
			std::vector<Maho::FVFSFileInfo> ScriptFiles;
			Vfs->EnumerateFiles("/Game/Scripts", true, ScriptFiles);
			for (const Maho::FVFSFileInfo& File : ScriptFiles)
			{
				if (!EndsWith(File.VirtualPath, ".lua"))
				{
					continue;
				}
				ScriptPaths.push_back(NormalizeContentRelativePath(
					std::string_view(File.VirtualPath).substr(KContentMountPoint.size())));
			}
			// `EnumerateFiles` already sorts by virtual path; the sort re-states the contract for the
			// no-manifest fallback. A manifest-supplied list is order-sensitive BY DESIGN and never sorted.
			std::sort(ScriptPaths.begin(), ScriptPaths.end());
		}

		for (const std::string& ScriptPath : ScriptPaths)
		{
			const std::string VirtualPath = ToContentVirtualPath(ScriptPath);
			std::string       Source;
			if (!ReadContentText(*Vfs, VirtualPath, Source))
			{
				++Failures;
				std::fprintf(stderr, "%s FAIL: script '%s' is declared but unreadable in the content mount\n",
					KHostTag, VirtualPath.c_str());
				continue;
			}

			const Maho::FScriptCallResult Result = Script->ExecuteString(Source, VirtualPath);
			if (!Result.bSucceeded)
			{
				++Failures;
				std::fprintf(stderr, "%s FAIL: script '%s' failed: %s\n", KHostTag, VirtualPath.c_str(),
					Result.ErrorMessage.c_str());
				continue;
			}
			++LoadedScripts;
			std::printf("%s script: loaded '%s'\n", KHostTag, VirtualPath.c_str());
		}
	}
	std::printf("%s scripts=%zu\n", KHostTag, LoadedScripts);

	// ── 7b. The PSO prewarm drain (F5r) -- the boot-time safe point ─────────────────────────────────
	//
	// The two halves of a prewarm meet here, and they come from different places by contract:
	//   * the DEMAND is the `PSOKeySet` the container carried. `LoadPipelineCacheBytes` filed it when it
	//     accepted the blob above, and arming SNAPSHOTS it (which is why arming must follow the load);
	//   * the SUPPLY is the catalog the CONTENT registers (`RegisterPrewarm*Pipelines`: descriptor + the
	//     SPIR-V to build it with). A key with no catalogued descriptor is `SkippedCount` -- never guessed
	//     at, because inventing a descriptor from a hash is precisely the "bypass the real mechanism"
	//     failure the engine's red lines forbid.
	//
	// The drain runs HERE -- after the world, the renderer and the game's scripts exist and before the
	// first frame -- because `RunPipelinePrewarmBatch` is a SAFE-POINT call that performs real driver
	// compilations: a load screen is exactly where that cost belongs. It is bounded twice over (batch size
	// and batch count) so a container baked for a different game can never stall startup; whatever is left
	// is reported and simply stays demanded for the next arming.
	//
	// An empty catalog is legal and prints as `skipped == demand`: that is the honest answer for a build
	// whose content registers no precache descriptors, and it is far more useful than hiding the pass.
	if (bPipelineCacheLoaded)
	{
		Maho::FRHIPipelinePrewarmConfig PrewarmConfig;
		PrewarmConfig.BatchSize = KPipelinePrewarmBatchSize;
		if (!RHI->EnablePipelinePrewarm(PrewarmConfig))
		{
			std::fprintf(stderr,
				"%s WARNING: IRHI::EnablePipelinePrewarm refused (no device); the %zu-byte PSO container is "
				"merged but nothing was prewarmed\n",
				KHostTag, PipelineCacheFileSize);
		}
		else
		{
			std::uint32_t ProcessedKeys = 0;
			std::uint32_t Batches       = 0;
			for (std::uint32_t BatchIndex = 0; BatchIndex < KPipelinePrewarmMaxBatches; ++BatchIndex)
			{
				// The return value counts BUILT pipelines, and a batch of skipped keys builds none -- so
				// progress is measured on `ProcessedKeyCount` instead. A batch that moves nothing is the
				// "demand exhausted / pass disarmed" case and ends the drain.
				(void)RHI->RunPipelinePrewarmBatch();
				++Batches;
				Maho::FRHIPipelinePrewarmStats Progress;
				RHI->GetPipelinePrewarmStats(Progress);
				if (Progress.bComplete || Progress.ProcessedKeyCount == ProcessedKeys)
				{
					break;
				}
				ProcessedKeys = Progress.ProcessedKeyCount;
			}

			Maho::FRHIPipelinePrewarmStats PrewarmStats;
			RHI->GetPipelinePrewarmStats(PrewarmStats);
			std::printf("%s pipelinePrewarm demand=%u catalog=%u processed=%u built=%u failed=%u skipped=%u "
						"remaining=%u batches=%u\n",
				KHostTag, static_cast<unsigned int>(PrewarmStats.DemandKeyCount),
				static_cast<unsigned int>(PrewarmStats.CatalogRecordCount),
				static_cast<unsigned int>(PrewarmStats.ProcessedKeyCount),
				static_cast<unsigned int>(PrewarmStats.BuiltCount),
				static_cast<unsigned int>(PrewarmStats.FailedCount),
				static_cast<unsigned int>(PrewarmStats.SkippedCount),
				static_cast<unsigned int>(PrewarmStats.RemainingKeyCount),
				static_cast<unsigned int>(Batches));
			if (PrewarmStats.FailedCount > 0u)
			{
				// A demanded PSO the catalog could not rebuild is a WARM-START miss, not a correctness
				// failure: the real creation path still builds the pipeline (and reports its own error if it
				// cannot). Turning it into a non-zero exit here would make one stale cache entry an
				// unlaunchable game, which is the wrong trade -- so it is loud, and it is not fatal.
				std::fprintf(stderr,
					"%s WARNING: %u demanded PSO(s) could not be rebuilt from the registered catalog (the "
					"container and the content disagree); they will be compiled on first use instead\n",
					KHostTag, static_cast<unsigned int>(PrewarmStats.FailedCount));
			}
			// The pass stays ARMED after a complete drain: the `VkPipelineCache` entries it built survive,
			// the catalog it read is still the content's, and a later level load re-arms (which re-snapshots
			// the demand) without paying for the keys it already built.
		}
	}

	// ── 8. The frame loop ─────────────────────────────────────────────────────────────────────────
	const std::uint64_t MaxFrames = Runtime.GetMaxFrames();
	// The capture lands on the SECOND-TO-LAST frame of a bounded run: by then every system has ticked at
	// least once and the 3D + UI passes have both been recorded, so the PNG is a real presented frame and
	// not the first, partially-initialized one. An UNBOUNDED windowed run has no second-to-last frame, so
	// the capture there happens a couple of frames in.
	const std::uint64_t CaptureFrame = (MaxFrames > 2) ? (MaxFrames - 1) : ((MaxFrames > 0) ? MaxFrames : 2);

	std::filesystem::path CaptureDestination;
	bool                  bCaptured = false;
	if (!CaptureArg.empty())
	{
		CaptureDestination = ResolveAgainstExecutableDir(ExecutableDir, CaptureArg);
		std::printf("%s capture -> %s (frame %llu)\n", KHostTag, ToUtf8(CaptureDestination).c_str(),
			static_cast<unsigned long long>(CaptureFrame));
	}

	std::uint64_t InputCursor     = 0;
	std::uint64_t FrameCount      = 0;
	std::uint64_t AutoplayTicks   = 0;
	bool          bAutoplayDone   = false;

	std::vector<Maho::FInputFrame> InputFrames;
	Maho::FInputFrame              Snapshot;

	// ── M-F5-A: the windowed mouse contract ───────────────────────────────────────────────────────
	//
	// A game that ships a first/third-person camera owns the mouse while it has a window: the cursor is
	// locked (raw relative deltas reach `Input.GetMouseDeltaX/Y`), `Tab` RELEASES it so the player can
	// use the desktop, and a click inside the view locks it again -- which is exactly what the game's own
	// Lua `Input.SetCursorLocked(true)` does, so the two never fight. A headless run, and a run that
	// loaded no project bundle, never touch the cursor at all.
	const bool bCursorOwned = !bHeadless && bProjectImported;
	if (bCursorOwned)
	{
		Platform->SetCursorLocked(true);
	}
	// The per-frame eye: the imported world's local-light table is ranked around it (see
	// `RefreshEnvironmentLights`), so a 200 m level is always lit by the lamps nearest the CAMERA.
	FCameraFocusProbe CameraFocus;
	float             LastMouseX = 0.0f;
	float             LastMouseY = 0.0f;

	while (!Runtime.IsExitRequested())
	{
		Clock->Tick();
		const std::uint64_t       Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv   = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// ── Input: ESC exits, everything else is published to the game's `Input.*` surface ─────────
		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);

		Snapshot                       = Maho::FInputFrame{};
		Snapshot.FrameNumber           = Frame;
		Snapshot.WindowWidth           = Platform->GetWidth();
		Snapshot.WindowHeight          = Platform->GetHeight();
		for (const Maho::FInputFrame& InputFrame : InputFrames)
		{
			Snapshot.MouseX += InputFrame.MouseX;
			Snapshot.MouseY += InputFrame.MouseY;
			Snapshot.MouseDeltaX += InputFrame.MouseDeltaX;
			Snapshot.MouseDeltaY += InputFrame.MouseDeltaY;
			Snapshot.Events.insert(Snapshot.Events.end(), InputFrame.Events.begin(), InputFrame.Events.end());
		}
		if (!InputFrames.empty())
		{
			// Several OS frames coalesced into one simulation frame: the pointer POSITION is the last word,
			// while the deltas above are already accumulated.
			Snapshot.MouseX = InputFrames.back().MouseX;
			Snapshot.MouseY = InputFrames.back().MouseY;
			LastMouseX      = Snapshot.MouseX;
			LastMouseY      = Snapshot.MouseY;
		}
		else
		{
			// A frame with no OS input keeps the LAST pointer position (`Input.GetMouseX/Y` is a position,
			// not a delta) while `MouseDeltaX/Y` correctly stays zero.
			Snapshot.MouseX = LastMouseX;
			Snapshot.MouseY = LastMouseY;
		}
		// The lock state is a live platform fact, not a per-frame accumulation: an FPS camera has to know
		// whether THIS frame is running with raw relative deltas or with a visible cursor.
		Snapshot.bCursorLocked = Platform->IsCursorLocked();

		for (const Maho::FInputEvent& Event : Snapshot.Events)
		{
			if (Event.Type == Maho::EInputEventType::KeyDown && Event.KeyCode == KVkEscape)
			{
				Runtime.RequestExit();
			}
			if (!bCursorOwned)
			{
				continue;
			}
			if (Event.Type == Maho::EInputEventType::KeyDown && Event.KeyCode == KVkTab)
			{
				Platform->SetCursorLocked(false);
				std::printf("%s cursor=unlocked (Tab) -- click the view to re-lock it\n", KHostTag);
			}
			else if (Event.Type == Maho::EInputEventType::MouseButtonDown)
			{
				Platform->SetCursorLocked(true);
				std::printf("%s cursor=locked (click)\n", KHostTag);
			}
		}
		if (Bindings != nullptr)
		{
			Bindings->UpdateInputSnapshot(Snapshot);
		}

		const double DeltaSeconds = (std::max)(0.0, Clock->GetDeltaTime());

		// ── Lua: the autoplay tick, then the play tick ─────────────────────────────────────────────
		//
		// Both are OPTIONAL conventions: `CallGlobal` answers "not defined" without logging, so a game that
		// defines neither costs one failed lookup per frame and nothing else -- while a game that defines
		// them gets exactly one call per rendered frame, before `BuildFrame`, so whatever it moves or
		// spawns is consumed by THIS frame's systems.
		if (bAutoplay)
		{
			const std::array<Maho::FScriptValue, 2> AutoplayArgs{
				Maho::FScriptValue::MakeDouble(DeltaSeconds),
				Maho::FScriptValue::MakeInt(static_cast<std::int64_t>(FrameCount))
			};
			if (Script->CallGlobal("OnAutoplayTick", AutoplayArgs).bSucceeded)
			{
				++AutoplayTicks;
			}
		}
		{
			const std::array<Maho::FScriptValue, 1> PlayTickArgs{
				Maho::FScriptValue::MakeDouble(DeltaSeconds)
			};
			(void)Script->CallGlobal("OnPlayTick", PlayTickArgs);
		}

		// ── M-F5-A: the local industrial light table follows the eye, every frame ────────────────
		//
		// The importer's table is the `KMaxEnvironmentLights` NEAREST local lights to a focus point. A
		// converted factory holds hundreds of lamps over 200 m, so a table ranked once at spawn would
		// light every hall with whatever stood next to the door. Re-ranking around the MAIN CAMERA's
		// current position (which the game's own Lua moves) is what makes the hall the player walks into
		// light itself -- and it happens BEFORE `BuildFrame`, so this frame already consumes it.
		if (bProjectImported && Importer != nullptr)
		{
			Importer->RefreshEnvironmentLights(CameraFocus.Resolve(*World));
		}

		World->BuildFrame(*Tasks, Adv, DeltaSeconds);
		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());
		++FrameCount;

		// ── The capture: a real presented frame, read back through the kit's own eye ────────────────
		if (!CaptureArg.empty() && !bCaptured && Frame == CaptureFrame)
		{
			bCaptured = true;
			std::error_code ErrorCode;
			if (!CaptureDestination.parent_path().empty())
			{
				std::filesystem::create_directories(CaptureDestination.parent_path(), ErrorCode);
			}
			const std::size_t Slot = static_cast<std::size_t>(
				Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
			if (Kit->CaptureFrameToPng(Slot, ToUtf8(CaptureDestination)))
			{
				const auto Bytes = std::filesystem::file_size(CaptureDestination, ErrorCode);
				if (!ErrorCode && Bytes > 0)
				{
					std::printf("%s captured frame %llu -> %s (%llu bytes)\n", KHostTag,
						static_cast<unsigned long long>(Frame), ToUtf8(CaptureDestination).c_str(),
						static_cast<unsigned long long>(Bytes));
				}
				else
				{
					++Failures;
					std::fprintf(stderr, "%s FAIL: the capture file '%s' is empty or unreadable\n", KHostTag,
						ToUtf8(CaptureDestination).c_str());
					bCaptured = false;
				}
			}
			else
			{
				++Failures;
				std::fprintf(stderr, "%s FAIL: IRenderKitService::CaptureFrameToPng could not write '%s'\n",
					KHostTag, ToUtf8(CaptureDestination).c_str());
				bCaptured = false;
			}
		}

		if (MaxFrames > 0 && Frame >= MaxFrames)
		{
			Runtime.RequestExit();
		}
	}

	// ── 9. The final autoplay verdict (queried while the VM is still alive) ─────────────────────────
	if (bAutoplay)
	{
		const Maho::FScriptCallResult Probe =
			Script->ExecuteString(KAutoplayResultProbe, "@MahoGamePlayer/autoplay_result.lua");
		if (Probe.bSucceeded)
		{
			bAutoplayDone = IsCompletedState(Probe.ReturnValue);
		}
		else
		{
			// A game whose autoplay state probe itself fails is a real defect in the game's Lua, not a
			// hosting problem, but it must not be swallowed.
			++Failures;
			std::fprintf(stderr, "%s FAIL: the autoplay result probe failed: %s\n", KHostTag,
				Probe.ErrorMessage.c_str());
		}
		std::printf("%s autoplayTicks=%llu completed=%d\n", KHostTag,
			static_cast<unsigned long long>(AutoplayTicks), bAutoplayDone ? 1 : 0);
	}

	// ── 10. Teardown, in the ONE order that is legal ───────────────────────────────────────────────
	//
	// Script owned state first (the bindings are the last owner of native functions that close over
	// module code), then the renderer, then the device, then the modules -- exactly the order this host's
	// header documents. The validation counters are read BEFORE the device goes away, so the summary line
	// reports what the run really produced instead of whatever survives a torn-down RHI.
	Tasks->Wait();
	// Snapshot everything the summary reports BEFORE a single module is uninstalled: reading it through a
	// service pointer after `Runtime.Shutdown()` would dereference an unmapped DLL.
	const std::size_t   FinalEntityCount = World->GetEntityCount();
	const std::uint64_t ValidationErrors = RHI->GetValidationErrorCount();

	if (bDemoScene)
	{
		(void)World->UnregisterSystem(&DemoSpin);
	}
	(void)Script->UnregisterNativeModule("MahoVfs");
	if (Bindings != nullptr)
	{
		Bindings->UnbindAll();
	}

	// ── M-F5-A release, in the ONE place it is legal ─────────────────────────────────────────────
	//
	// The imported world's GPU textures / entity containers / physics bodies belong to OTHER modules, so
	// they may only be handed back while the renderer, the kit and the device are all still alive -- i.e.
	// HERE, after the task system has quiesced and before `IRenderService::Shutdown()` /
	// `IRHI::ShutdownDevice()`. Releasing only from the importer's own module shutdown (which runs AFTER
	// `Runtime.Shutdown()`) would leave every uploaded texture to be reclaimed as a leaked handle.
	//
	// The staged bundle exists for exactly one import: the importer has already read everything it needs
	// during `ImportWorld`, so the entire temporary tree is deleted here and a shipped game never leaves
	// an unpacked copy of its own `Content.mpak` behind.
	if (bProjectImported && Importer != nullptr)
	{
		Importer->ReleaseWorld();
		std::printf("%s project: imported world released (GPU textures returned to the render kit)\n",
			KHostTag);
	}
	std::error_code CleanupError;
	std::filesystem::remove_all(StagingRoot, CleanupError);
	if (std::filesystem::exists(StagingRoot, CleanupError))
	{
		++Failures;
		std::fprintf(stderr, "%s FAIL: the staging directory '%s' could not be removed (%s)\n", KHostTag,
			ToUtf8(StagingRoot).c_str(), CleanupError.message().c_str());
	}

	if (Material != nullptr)
	{
		// The material ring is the service's own GPU state: releasing it here (renderer still up, device
		// still alive) is what keeps `RHI::ShutdownDevice()` from reclaiming it as a leaked handle.
		Material->Shutdown();
	}
	Asset->Shutdown();
	Kit->Shutdown();
	Render->Shutdown();
	RHI->WaitIdle();
	RHI->ShutdownDevice();
	Runtime.Shutdown();

	// ── 11. The one-line summary (stdout, machine-readable, always printed) ─────────────────────────
	std::printf(
		"%s pakMounted=%s entities=%llu scripts=%zu frames=%llu captured=%s autoplayCompleted=%s "
		"validationErrors=%llu failures=%d\n",
		KHostTag, bPakMounted ? "true" : "false", static_cast<unsigned long long>(FinalEntityCount),
		LoadedScripts, static_cast<unsigned long long>(FrameCount), bCaptured ? "true" : "false",
		bAutoplayDone ? "true" : "false", static_cast<unsigned long long>(ValidationErrors), Failures);

	return (Failures == 0) ? 0 : 1;
}