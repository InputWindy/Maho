/// @file
/// @brief `MahoAgentHost`: the LIGHTWEIGHT AI-native host of the Maho engine (M1 of the MCP route).
///
/// What it is: the executable an AGENT drives. It runs a real 3D scene through the whole engine chain
/// (`ECS` + `GameWorld` -> `SceneMirror` -> `Render` RDG -> `MeshFeature` + `UIFeature` -> RHI) with the
/// declarative game UI HUD on top, Lua scripted behaviour, the Assimp `.gltf` import pipeline, `.mscene`
/// scene serialization, play mode, and the AI EYE: `RenderKit::CaptureFrameToPng` writes a real PNG that
/// a human or a multimodal model can look at.
///
/// What it is NOT: an editor. M1 deleted `EditorCore` / `EditorViewport` / `EditorInspector` /
/// `EditorConsole` / `EditorPlugins` and the `Samples/EditorApp` shell that hosted them. There is no
/// docking, no menu bar, no panel framework and no second GUI context anywhere in this process -- the
/// UI stack here is a single-context game renderer (`Scene3DColor` -> `GameCompositeColor`).
///
/// Automated switches (every one of them works headless AND on a real window, Desktop and HighEnd alike):
///   - `--test-assets`: writes a REAL `.png` / `.obj` / `.gltf` / `.tga` into `<exe>/Saved/AgentHostTest/`,
///     round-trips the first two through the asset plugin, hands the `.gltf` + `.tga` to
///     `IAssimpImporterService` (which produces `T_*` / `M_*` / `SM_*` / `PF_*` `.masset` files), indexes
///     that content root, pulls the WHOLE prefab closure with ONE `RequestLoadAsync`, uploads the GPU
///     mirrors, and instantiates the hierarchy through `GameWorld->SpawnPrefabByGuid`;
///   - `--test-capture`: `RenderKit->CaptureFrameToPng(lastSlot, ...)` on BOTH feature levels, then decodes
///     the file back through `StandardAssets->DecodeImageBytes` and asserts HARD pixel properties -- the
///     decoded extent equals the render extent, the image is neither all-black nor a single flat colour
///     (more than 100 distinct colours AND a pixel that differs from the background), and the same frame
///     can also be written to a VFS `"/..."` path;
///   - `--test-scene`: saves the LIVE 3D scene (including the Assimp-imported entities) to a `.mscene`
///     JSON, clears the world, loads it back and asserts the second save is BYTE-IDENTICAL; the frame loop
///     keeps rendering the restored scene;
///   - `--test-playmode`: `EnterPlayMode` clones the edit state into an isolated `"PlayWorld"`, gameplay
///     moves / creates / destroys entities there, and `ExitPlayMode` restores the edit state exactly;
///   - `--test-hotreload`: uninstalls / reinstalls `MeshFeature.dll` while the frame loop runs;
///   - `--test-resize`: `Resize(0,0)` keeps rendering into the retained targets, then `Resize(1280,720)`
///     makes every kit target follow the live swapchain extent;
///   - `--dump-trace=<path>`: exports a Chrome Trace and asserts both the presence of every pipeline node
///     AND the per-frame submission order (`MeshFeature.DrawMeshes` strictly before `UIFeature.DrawUI`,
///     because the UI composite SAMPLES the image the mesh pass wrote);
///   - `--frames=N` runs N frames and then asserts 0 validation errors / 0 failures (0 = interactive);
///   - `--headless`, `--feature-level=desktop|highend`.
///
/// M3 of the AI-Native MCP route turned this host into the REAL transport endpoint of the route:
///   - `--mcp-stdio` mounts the engine as an MCP CHILD PROCESS. `MAHO_LOG_STDERR=1` is exported BEFORE
///     `Runtime.Initialize` (so `Log.dll` never writes its first line to `stdout`), every diagnostic of
///     this file goes to `stderr`, and `stdout` carries **nothing but** newline-delimited JSON-RPC 2.0.
///     Closing `stdin` (or calling `engine.shutdown`) ends the process, so it never lingers as an orphan.
///   - `--mcp-port=<N>` serves the same protocol over `127.0.0.1:<N>` (`0` = OS-assigned). The bound port
///     is announced on `stderr` as `[AgentHost] MCP_TCP_READY port=<P>` so a script can connect instantly.
///   - `--empty-scene` skips the built-in 48-object demo: the world is one primary camera + one ground
///     plane, i.e. a blank canvas for an agent to build from zero.
///   - The real preview window is freely navigable: right-drag orbits, the wheel zooms, `W/A/S/D` pans and
///     `Q/E` lift, `ESC` quits. `inspect.capture_frame` can ask for ONE extra frame to be rendered at any
///     camera pose (`FrameControl.RenderOneFrameFn`), so the picture an agent gets back is that viewpoint.
///
/// Lua scripting is always on: the host registers three ordinary C++ callables through
/// `IScriptService::RegisterNativeFunction` (zero `<lua.h>`, zero `<sol/sol.hpp>`), loads a REAL `.lua`
/// behaviour script from a non-ASCII directory and calls `Actor:OnUpdate(dt)` once per rendered frame.

#include <Archive/IArchive.h>
#include <Asset/AssetContainer.h>
#include <Asset/IAsset.h>
#include <AssimpImporter/IAssimpImporter.h>
#include <Components/StandardComponents.h>
#include <Config/IConfig.h>
#include <Core/MahoCore.h>
#include <ECS/EntityQuery.h>
#include <FileWatch/IFileWatch.h>
#include <GameWorld/IGameWorld.h>
// The DEFAULT 3D pipeline (header-only includes): `GPUDriven` owns the cull + multi-draw, `NanoMesh`
// cooks the Cluster-LOD assets. Both services are resolved through `Maho::GetService<T>()` at run time,
// so neither `.lib` is ever linked into this executable.
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <MahoMCP/IMCP.h>
#include <Math/IMath.h>
#include <NanoMesh/INanoMesh.h>
#include <Paths/IPaths.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <StandardAssets/StandardAssets.h>
#include <Transaction/ITransaction.h>
#include <UI/IUI.h>
#include <VFS/IVFS.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
// `winsock2.h` MUST be included before anything that could pull in `windows.h` (winsock 1): this is
// the host's own real TCP client for `--test-mcp`.
#	ifndef WIN32_LEAN_AND_MEAN
#		define WIN32_LEAN_AND_MEAN
#	endif
#	ifndef NOMINMAX
#		define NOMINMAX
#	endif
#	include <winsock2.h>
#	include <ws2tcpip.h>
// `windows.h` (pulled in by winsock2) defines `CreateWindow` as a macro, which would rewrite the
// engine's own `IPlatform::CreateWindow(desc)` call. Undef the handful that can collide with an
// engine member name -- this file is a HOST, it never calls the Win32 originals.
#	undef CreateWindow
#	undef CreateWindowEx
#	undef GetObject
#	undef DeleteFile
#	undef CreateEvent
#	undef DrawText
#	undef LoadImage
#	undef GetMessage
#	undef SendMessage
#	undef PostMessage
#	undef GetCurrentTime
#	undef FindWindow
#	undef GetClassName
#	undef RegisterClass
#	undef UpdateWindow
#endif

namespace
{

/// @brief Win32 virtual key code of ESC (the Platform plugin publishes raw `VK_*` values).
constexpr std::uint32_t KVkEscape = 0x1Bu;

/// @brief The preview camera's movement keys (raw Win32 virtual key codes, published by `Platform`).
constexpr std::uint32_t KVkA = 0x41u;
constexpr std::uint32_t KVkD = 0x44u;
constexpr std::uint32_t KVkE = 0x45u;
constexpr std::uint32_t KVkQ = 0x51u;
constexpr std::uint32_t KVkS = 0x53u;
constexpr std::uint32_t KVkW = 0x57u;

/// @brief Default number of rotating objects in the preview scene.
constexpr int KDefaultObjectCount = 48;

/// @brief The declarative HUD view id.
constexpr const char* KGameHudViewId = "Game.Hud";

/// @brief Camera movement speed of the free-fly camera (world units per second).
constexpr float KCameraMoveSpeed = 9.0f;

/// @brief Frames the host keeps serving after `engine.shutdown` before it leaves the loop.
///
/// The answer to that request is written by the transport thread, so the loop gives it a couple of frames
/// (plus `FTcpTransport::Stop()`'s flush) and only then asks the runtime to exit -- a client that hangs up
/// on the reply must still SEE the reply.
constexpr std::uint64_t KMcpExitGraceFrames = 2;

// ── Scripted regression timeline (one frame number per step) ──────────────────────────────────
//
// `KFrameCapture` sits at 11 on purpose: the capture step needs the asset entities (created at frame 6)
// already drawn, and the whole `--test-assets --test-capture` acceptance run is 12 frames -- a later frame
// would silently never execute the block, which is exactly the kind of "passing" test this host avoids.
constexpr std::uint64_t KFrameAssetQueueCheck   = 2;
constexpr std::uint64_t KFrameAssetWait         = 6;
constexpr std::uint64_t KFrameHotUnplugMesh     = 10;
constexpr std::uint64_t KFrameHotReplugMesh     = 15;
constexpr std::uint64_t KFrameSceneSave         = 18;
constexpr std::uint64_t KFrameSceneLoaded       = 19;
constexpr std::uint64_t KFramePlayEnter         = 20;
constexpr std::uint64_t KFramePlayMutated       = 21;
constexpr std::uint64_t KFramePlayExit          = 22;
constexpr std::uint64_t KFramePlayVerified      = 23;
constexpr std::uint64_t KFrameCapture           = 11;
constexpr std::uint64_t KFrameScriptActorCheck  = 8;
constexpr std::uint64_t KFrameResizeMinimize    = 26;
constexpr std::uint64_t KFrameResizeMinimized   = 27;
constexpr std::uint64_t KFrameResizeRestore     = 28;
constexpr std::uint64_t KFrameResizeRestored    = 29;

/// @brief Minimal check tracker: one counter, one failure counter, one stderr line per failure.
struct FCheckTracker
{
	int Checks   = 0;
	int Failures = 0;

	void Expect(bool bCondition, const char* Label)
	{
		++Checks;
		if (!bCondition)
		{
			++Failures;
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	}
};

/// @brief The host's ONE console sink for human-facing diagnostics.
///
/// Under `--mcp-stdio` the process `stdout` is the JSON-RPC 2.0 wire an MCP client parses line by line, so
/// not a single byte of prose may land there: every summary/banner of this file therefore goes through
/// this helper, which switches to `stderr` exactly when `stdout` became protocol.
void PrintHostDiagnostic(bool bStdoutIsProtocol, const char* Format, ...)
{
	std::va_list Arguments;
	va_start(Arguments, Format);
	std::vfprintf(bStdoutIsProtocol ? stderr : stdout, Format, Arguments);
	va_end(Arguments);
}

/// @brief One frame of free-roam input, already reduced from the raw `FInputEvent` list.
struct FPreviewCameraInput
{
	float        OrbitYaw      = 0.0f;  ///< accumulated horizontal orbit travel (pixels)
	float        OrbitPitch    = 0.0f;  ///< accumulated vertical orbit travel (pixels)
	float        ZoomSteps     = 0.0f;  ///< accumulated wheel notches (positive == closer)
	Maho::FVec3  PanDelta{};            ///< world-space pan for this frame (already scaled by dt)
};

/// @brief The real preview window's free camera: right-drag ORBIT + wheel ZOOM + `WASD`/`QE` PAN.
///
/// It owns NO engine object and never caches a pose: every activation re-reads the primary camera entity's
/// LIVE transform, applies the delta and writes it back. That is what keeps the human's controls from
/// fighting an agent: `scene.patch_component` (or `inspect.capture_frame`'s temporary re-pose) is respected
/// until the moment a human actually touches the camera, and the orbit state is re-derived from whatever
/// pose is there at that moment.
struct FPreviewCamera
{
	/// @brief Radians of orbit per pixel of right-drag.
	static constexpr float KOrbitRadiansPerPixel = 0.006f;
	/// @brief Multiplicative distance factor per wheel notch.
	static constexpr float KZoomPerStep          = 0.12f;
	static constexpr float KMinDistance          = 0.75f;
	static constexpr float KMaxDistance          = 400.0f;
	/// @brief Orbit pitch stops just short of the poles (the up vector stays well defined).
	static constexpr float KMaxPitch             = 1.45f;

	bool  bOrbiting  = false;
	float LastMouseX = 0.0f;
	float LastMouseY = 0.0f;
	float Yaw        = 0.0f;
	float Pitch      = 0.0f;
	float Distance   = 16.0f;

	/// @brief Re-derives yaw / pitch / distance from a live `(Position, Target)` pair.
	void SyncFrom(const Maho::FVec3& Position, const Maho::FVec3& Target) noexcept
	{
		const Maho::FVec3 Delta = Position - Target;
		Distance = (std::max)(Delta.Length(), KMinDistance);
		Yaw      = std::atan2(Delta.X, Delta.Z);
		const float Ratio = std::clamp(Delta.Y / Distance, -1.0f, 1.0f);
		Pitch = std::clamp(std::asin(Ratio), -KMaxPitch, KMaxPitch);
	}

	/// @brief The camera offset from its target for the current yaw / pitch / distance.
	[[nodiscard]] Maho::FVec3 Offset() const noexcept
	{
		const float CosPitch = std::cos(Pitch);
		return Maho::FVec3{ Distance * CosPitch * std::sin(Yaw), Distance * std::sin(Pitch),
			Distance * CosPitch * std::cos(Yaw) };
	}

	/// @brief Applies one frame of input to the live camera entity.
	/// @return `true` when the pose was written (i.e. the human actually drove the camera this frame).
	[[nodiscard]] bool Apply(Maho::IGameWorld& World, Maho::FEntity CameraEntity,
		const FPreviewCameraInput& Input) noexcept
	{
		Maho::FTransformComponent* Transform = World.GetComponent<Maho::FTransformComponent>(CameraEntity);
		Maho::FCameraComponent*    Lens      = World.GetComponent<Maho::FCameraComponent>(CameraEntity);
		if (Transform == nullptr || Lens == nullptr)
		{
			return false;
		}

		const bool bOrbit = (Input.OrbitYaw != 0.0f) || (Input.OrbitPitch != 0.0f);
		const bool bPan   = Input.PanDelta.LengthSq() > 0.0f;
		if (!bOrbit && !bPan && Input.ZoomSteps == 0.0f)
		{
			return false;
		}

		SyncFrom(Transform->Position, Lens->Target);
		Yaw += Input.OrbitYaw * KOrbitRadiansPerPixel;
		Pitch = std::clamp(Pitch - Input.OrbitPitch * KOrbitRadiansPerPixel, -KMaxPitch, KMaxPitch);
		if (Input.ZoomSteps != 0.0f)
		{
			const float Scale = std::pow(1.0f - KZoomPerStep, Input.ZoomSteps);
			Distance = std::clamp(Distance * Scale, KMinDistance, KMaxDistance);
		}

		Maho::FVec3 Target   = Lens->Target + Input.PanDelta;
		Maho::FVec3 Position = Target + Offset();
		if (Position.Y < -50.0f)
		{
			Position.Y = -50.0f;
		}

		Transform->Position = Position;
		Lens->Target        = Target;
		return true;
	}
};

// ── The MCP "render exactly one frame right now" hook (`inspect.capture_frame` with a camera pose) ────

/// @brief Everything one synchronous extra frame needs; the address of this struct is the hook's user data.
struct FRenderOneFrameContext
{
	Maho::FTaskSystem*      Tasks    = nullptr;
	Maho::FFrameClock*      Clock    = nullptr;
	Maho::IGameWorld*       World    = nullptr;
	Maho::IRenderService*   Render   = nullptr;
	Maho::FMCPFrameControl* Control  = nullptr;
	std::uint64_t*          Rendered = nullptr;
};

/// @brief Renders ONE frame on the calling (frame) thread and publishes the slot it landed in.
///
/// It is a plain function pointer installed in `FMCPFrameControl`, which is what keeps that struct a
/// trivially copyable value: no `std::function`, no allocation, nothing to own across the DLL boundary.
/// Running it advances the clock and the task system by exactly one frame, so the ring slot it fills is
/// fresh and `CaptureFrameToPng` reads pixels that belong to the pose the caller just asked for.
bool RenderOneFrameForCapture(void* UserData)
{
	auto* Context = static_cast<FRenderOneFrameContext*>(UserData);
	if (Context == nullptr || Context->Tasks == nullptr || Context->Clock == nullptr
		|| Context->World == nullptr || Context->Render == nullptr || Context->Control == nullptr)
	{
		return false;
	}

	Context->Clock->Tick();
	const std::uint64_t           Frame = Context->Clock->GetFrameNumber();
	const Maho::FFrameAdvance     Adv   = Context->Tasks->Advance(Frame);
	Context->World->BuildFrame(*Context->Tasks, Adv, Context->Clock->GetDeltaTime());
	Context->Render->BuildFrame(*Context->Tasks, Adv);
	Context->Tasks->Wait(Context->Render->GetLastSubmitTaskHandle());

	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Context->Render->GetFramesInFlight());
	Context->Control->LastRenderedSlot = static_cast<std::size_t>(Adv.Slot % FramesInFlight);
	if (Context->Rendered != nullptr)
	{
		++(*Context->Rendered);
	}
	return true;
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

[[nodiscard]] Maho::ERHIFeatureLevel ParseFeatureLevel(std::string_view Text) noexcept
{
	if (EqualsIgnoreCase(Text, "desktop"))
	{
		return Maho::ERHIFeatureLevel::Desktop;
	}
	return Maho::ERHIFeatureLevel::HighEnd;
}

/// @brief Resolves `K` from the `Config` plugin's read-only `r.FramesInFlight` CVar at startup.
[[nodiscard]] std::size_t ResolveFramesInFlightFromCVars()
{
	constexpr std::size_t KFallback = 2;

	Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry();
	if (CVars == nullptr)
	{
		return KFallback;
	}

	Maho::IConsoleVariable* Var = CVars->Find("r.FramesInFlight");
	if (Var == nullptr)
	{
		Var = CVars->RegisterInt("r.FramesInFlight", static_cast<int>(KFallback),
			"Maximum number of frames allowed in flight simultaneously.",
			Maho::ECVarFlags::ReadOnly | Maho::ECVarFlags::Shipping);
	}
	if (Var != nullptr)
	{
		const int Value = Var->GetInt();
		if (Value > 0)
		{
			return static_cast<std::size_t>(Value);
		}
	}
	return KFallback;
}

[[nodiscard]] std::string ToUtf8(const std::filesystem::path& Path)
{
	const std::u8string Utf8 = Path.u8string();
	return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
}

/// @brief Converts a path string into a native `std::filesystem::path`, WITHOUT ever throwing.
///
/// Two spellings reach this function and both must work:
///   - UTF-8 (anything the engine built, e.g. `Paths->GetExecutableDir() / "Saved"`), for which
///     `path(std::string)` would decode the bytes in the ANSI code page and produce a mojibake path;
///   - the process's own narrow encoding (a `--dump-trace=<path>` handed in through `argv`, possibly
///     containing `.../中文目录/...`), which is NOT valid UTF-8.
/// So the UTF-8 constructor is tried first and a malformed sequence (which makes MSVC's `u8string`
/// overload throw `system_error`) falls back to the narrow one. A diagnostic path must never abort a run.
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

[[nodiscard]] std::string ReadTextFile(const std::string& Path)
{
	std::ifstream File(PathFromUtf8(Path), std::ios::binary);
	if (!File.is_open())
	{
		return {};
	}
	std::ostringstream Buffer;
	Buffer << File.rdbuf();
	return Buffer.str();
}

[[nodiscard]] Maho::FVec4 MakeRainbowColor(float HueDegrees, float Saturation, float Value) noexcept
{
	const float Hue      = std::fmod(HueDegrees, 360.0f) / 60.0f;
	const int   Sector   = static_cast<int>(Hue) % 6;
	const float Fraction = Hue - std::floor(Hue);

	const float P = Value * (1.0f - Saturation);
	const float Q = Value * (1.0f - Saturation * Fraction);
	const float T = Value * (1.0f - Saturation * (1.0f - Fraction));

	Maho::FVec3 Rgb{ Value, Value, Value };
	switch (Sector)
	{
	case 0:  Rgb = Maho::FVec3{ Value, T, P }; break;
	case 1:  Rgb = Maho::FVec3{ Q, Value, P }; break;
	case 2:  Rgb = Maho::FVec3{ P, Value, T }; break;
	case 3:  Rgb = Maho::FVec3{ P, Q, Value }; break;
	case 4:  Rgb = Maho::FVec3{ T, P, Value }; break;
	default: Rgb = Maho::FVec3{ Value, P, Q }; break;
	}
	return Maho::FVec4{ Rgb, 1.0f };
}

// ── The two entity <-> script value conversions (a packed int64, the ONLY value ABI the bridge uses) ──

[[nodiscard]] std::int64_t PackEntity(Maho::FEntity Entity) noexcept
{
	return (static_cast<std::int64_t>(Entity.Generation) << 32) | static_cast<std::int64_t>(Entity.Index);
}

[[nodiscard]] Maho::FEntity UnpackEntity(std::int64_t Packed) noexcept
{
	return Maho::FEntity{ static_cast<std::uint32_t>(Packed & 0xFFFFFFFFll),
		static_cast<std::uint32_t>((Packed >> 32) & 0xFFFFFFFFll) };
}

/// @brief RFC 4648 base64: what a glTF `data:` URI uses for its buffer and its embedded image.
[[nodiscard]] std::string EncodeBase64(std::span<const std::byte> Bytes)
{
	static constexpr char KAlphabet[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

	std::string Text;
	Text.reserve(((Bytes.size() + 2u) / 3u) * 4u);

	std::size_t Index = 0;
	while (Index + 3u <= Bytes.size())
	{
		const std::uint32_t Triple = (static_cast<std::uint32_t>(Bytes[Index]) << 16)
			| (static_cast<std::uint32_t>(Bytes[Index + 1]) << 8)
			| static_cast<std::uint32_t>(Bytes[Index + 2]);
		Text.push_back(KAlphabet[(Triple >> 18) & 0x3Fu]);
		Text.push_back(KAlphabet[(Triple >> 12) & 0x3Fu]);
		Text.push_back(KAlphabet[(Triple >> 6) & 0x3Fu]);
		Text.push_back(KAlphabet[Triple & 0x3Fu]);
		Index += 3;
	}

	const std::size_t Remaining = Bytes.size() - Index;
	if (Remaining == 1u)
	{
		const std::uint32_t Triple = static_cast<std::uint32_t>(Bytes[Index]) << 16;
		Text.push_back(KAlphabet[(Triple >> 18) & 0x3Fu]);
		Text.push_back(KAlphabet[(Triple >> 12) & 0x3Fu]);
		Text.append("==");
	}
	else if (Remaining == 2u)
	{
		const std::uint32_t Triple = (static_cast<std::uint32_t>(Bytes[Index]) << 16)
			| (static_cast<std::uint32_t>(Bytes[Index + 1]) << 8);
		Text.push_back(KAlphabet[(Triple >> 18) & 0x3Fu]);
		Text.push_back(KAlphabet[(Triple >> 12) & 0x3Fu]);
		Text.push_back(KAlphabet[(Triple >> 6) & 0x3Fu]);
		Text.push_back('=');
	}
	return Text;
}

/// @brief Writes a REAL, self-contained glTF 2.0 document for the Assimp import regression.
///
/// Every piece the acceptance asks for is present and genuinely spec-conformant: ONE embedded binary
/// buffer (`data:application/octet-stream;base64,`), ONE embedded PNG (`data:image/png;base64,`), TWO
/// nodes in a real parent/child hierarchy (which is what produces `SM_*` x 2 and a 2-node `PF_*`), and a
/// PBR `pbrMetallicRoughness` material so `M_*` carries real values instead of defaults.
[[nodiscard]] bool WriteTestGltf(const std::filesystem::path& Destination,
	std::span<const std::byte> EmbeddedPng)
{
	struct FVertex
	{
		float Px, Py, Pz;
		float Nx, Ny, Nz;
		float U, V;
	};

	const FVertex Quad[4] = {
		{ -0.75f, 0.0f, -0.75f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f },
		{ 0.75f, 0.0f, -0.75f, 0.0f, 1.0f, 0.0f, 1.0f, 0.0f },
		{ 0.75f, 0.0f, 0.75f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f },
		{ -0.75f, 0.0f, 0.75f, 0.0f, 1.0f, 0.0f, 0.0f, 1.0f },
	};
	const std::uint32_t QuadIndices[6] = { 0, 1, 2, 0, 2, 3 };

	const FVertex Tri[3] = {
		{ 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f },
		{ 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 0.0f },
		{ 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 1.0f },
	};
	const std::uint32_t TriIndices[3] = { 0, 1, 2 };

	std::vector<std::byte> Buffer;
	Buffer.reserve(260);
	const auto AppendBytes = [&Buffer](const void* Data, std::size_t Size)
	{
		const std::byte* Bytes = static_cast<const std::byte*>(Data);
		Buffer.insert(Buffer.end(), Bytes, Bytes + Size);
	};
	AppendBytes(Quad, sizeof(Quad));
	AppendBytes(QuadIndices, sizeof(QuadIndices));
	AppendBytes(Tri, sizeof(Tri));
	AppendBytes(TriIndices, sizeof(TriIndices));

	const std::string BufferUri = "data:application/octet-stream;base64," + EncodeBase64(Buffer);
	const std::string ImageUri  = "data:image/png;base64," + EncodeBase64(EmbeddedPng);

	std::string Json;
	Json.reserve(4096);
	Json += "{\n";
	Json += "  \"asset\": { \"version\": \"2.0\", \"generator\": \"Maho M6 M1 AgentHost\" },\n";
	Json += "  \"scene\": 0,\n";
	Json += "  \"scenes\": [ { \"nodes\": [0] } ],\n";
	Json += "  \"nodes\": [\n";
	Json += "    { \"name\": \"BodyRoot\", \"mesh\": 0, \"children\": [1], \"translation\": [0, 0, 0] },\n";
	Json += "    { \"name\": \"BodyChild\", \"mesh\": 1, \"translation\": [0, 1.2, 0], "
			"\"scale\": [0.5, 0.5, 0.5] }\n";
	Json += "  ],\n";
	Json += "  \"meshes\": [\n";
	Json += "    { \"name\": \"BodyQuad\", \"primitives\": [ { "
			"\"attributes\": { \"POSITION\": 0, \"NORMAL\": 1, \"TEXCOORD_0\": 2 }, "
			"\"indices\": 3, \"material\": 0 } ] },\n";
	Json += "    { \"name\": \"BodyTri\", \"primitives\": [ { "
			"\"attributes\": { \"POSITION\": 4, \"NORMAL\": 5, \"TEXCOORD_0\": 6 }, "
			"\"indices\": 7, \"material\": 0 } ] }\n";
	Json += "  ],\n";
	Json += "  \"materials\": [ {\n";
	Json += "    \"name\": \"M_BodyPBR\",\n";
	Json += "    \"doubleSided\": true,\n";
	Json += "    \"pbrMetallicRoughness\": {\n";
	Json += "      \"baseColorFactor\": [0.85, 0.45, 0.25, 1.0],\n";
	Json += "      \"metallicFactor\": 0.65,\n";
	Json += "      \"roughnessFactor\": 0.3,\n";
	Json += "      \"baseColorTexture\": { \"index\": 0 }\n";
	Json += "    }\n";
	Json += "  } ],\n";
	Json += "  \"textures\": [ { \"sampler\": 0, \"source\": 0 } ],\n";
	Json += "  \"samplers\": [ { \"magFilter\": 9729, \"minFilter\": 9987, "
			"\"wrapS\": 10497, \"wrapT\": 10497 } ],\n";
	Json += "  \"images\": [ { \"uri\": \"" + ImageUri + "\" } ],\n";
	Json += "  \"buffers\": [ { \"byteLength\": " + std::to_string(Buffer.size()) + ", \"uri\": \""
		+ BufferUri + "\" } ],\n";
	Json += "  \"bufferViews\": [\n";
	Json += "    { \"buffer\": 0, \"byteOffset\": 0,   \"byteLength\": 128, \"byteStride\": 32, "
			"\"target\": 34962 },\n";
	Json += "    { \"buffer\": 0, \"byteOffset\": 128, \"byteLength\": 24,  \"target\": 34963 },\n";
	Json += "    { \"buffer\": 0, \"byteOffset\": 152, \"byteLength\": 96,  \"byteStride\": 32, "
			"\"target\": 34962 },\n";
	Json += "    { \"buffer\": 0, \"byteOffset\": 248, \"byteLength\": 12,  \"target\": 34963 }\n";
	Json += "  ],\n";
	Json += "  \"accessors\": [\n";
	Json += "    { \"bufferView\": 0, \"byteOffset\": 0,  \"componentType\": 5126, \"count\": 4, "
			"\"type\": \"VEC3\", \"min\": [-0.75, 0.0, -0.75], \"max\": [0.75, 0.0, 0.75] },\n";
	Json += "    { \"bufferView\": 0, \"byteOffset\": 12, \"componentType\": 5126, \"count\": 4, "
			"\"type\": \"VEC3\" },\n";
	Json += "    { \"bufferView\": 0, \"byteOffset\": 24, \"componentType\": 5126, \"count\": 4, "
			"\"type\": \"VEC2\" },\n";
	Json += "    { \"bufferView\": 1, \"byteOffset\": 0,  \"componentType\": 5125, \"count\": 6, "
			"\"type\": \"SCALAR\" },\n";
	Json += "    { \"bufferView\": 2, \"byteOffset\": 0,  \"componentType\": 5126, \"count\": 3, "
			"\"type\": \"VEC3\", \"min\": [0.0, 0.0, 0.0], \"max\": [1.0, 1.0, 0.0] },\n";
	Json += "    { \"bufferView\": 2, \"byteOffset\": 12, \"componentType\": 5126, \"count\": 3, "
			"\"type\": \"VEC3\" },\n";
	Json += "    { \"bufferView\": 2, \"byteOffset\": 24, \"componentType\": 5126, \"count\": 3, "
			"\"type\": \"VEC2\" },\n";
	Json += "    { \"bufferView\": 3, \"byteOffset\": 0,  \"componentType\": 5125, \"count\": 3, "
			"\"type\": \"SCALAR\" }\n";
	Json += "  ]\n";
	Json += "}\n";

	std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		return false;
	}
	File.write(Json.data(), static_cast<std::streamsize>(Json.size()));
	return !File.fail();
}

/// @brief Writes an uncompressed 24-bit TGA (top-left origin) from an RGBA8 texture.
[[nodiscard]] bool WriteTestTga(const std::filesystem::path& Destination,
	const Maho::FTexture2DAsset& Texture)
{
	if (!Texture.IsValid())
	{
		return false;
	}

	std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		return false;
	}

	std::array<std::uint8_t, 18> Header{};
	Header[2]  = 2; // image type: uncompressed true colour
	Header[12] = static_cast<std::uint8_t>(Texture.Width & 0xFFu);
	Header[13] = static_cast<std::uint8_t>((Texture.Width >> 8) & 0xFFu);
	Header[14] = static_cast<std::uint8_t>(Texture.Height & 0xFFu);
	Header[15] = static_cast<std::uint8_t>((Texture.Height >> 8) & 0xFFu);
	Header[16] = 24;   // bits per pixel
	Header[17] = 0x20; // bit 5: rows are stored top-to-bottom
	File.write(reinterpret_cast<const char*>(Header.data()), 18);

	std::vector<std::uint8_t> Row(static_cast<std::size_t>(Texture.Width) * 3u);
	for (std::uint32_t Y = 0; Y < Texture.Height; ++Y)
	{
		for (std::uint32_t X = 0; X < Texture.Width; ++X)
		{
			const std::size_t Texel = (static_cast<std::size_t>(Y) * Texture.Width + X) * 4u;
			Row[X * 3u + 0u] = static_cast<std::uint8_t>(Texture.Rgba8[Texel + 2]);
			Row[X * 3u + 1u] = static_cast<std::uint8_t>(Texture.Rgba8[Texel + 1]);
			Row[X * 3u + 2u] = static_cast<std::uint8_t>(Texture.Rgba8[Texel + 0]);
		}
		File.write(reinterpret_cast<const char*>(Row.data()), static_cast<std::streamsize>(Row.size()));
	}
	return !File.fail();
}

// ── The capture pixel analysis (the AI eye's own acceptance) ──────────────────────────────────

/// @brief What a captured RGBA8 image actually contains: the numbers the capture assertions use.
struct FCaptureStats
{
	std::size_t DistinctColors = 0; ///< exact RGB triples seen (alpha ignored)
	std::size_t NonBlackPixels = 0; ///< pixels with any channel above 8
	std::size_t NonBackgroundPixels = 0; ///< pixels differing from the top-left corner by > 16
	std::uint32_t MaxLuminance = 0; ///< brightest `max(r,g,b)` in the image
	std::uint32_t CornerColor   = 0; ///< the RGB triple of pixel (0,0): the backdrop
};

[[nodiscard]] FCaptureStats AnalyzeCapture(std::span<const std::byte> Rgba8, std::uint32_t Width,
	std::uint32_t Height)
{
	FCaptureStats Stats;
	if (Width == 0 || Height == 0
		|| Rgba8.size() < static_cast<std::size_t>(Width) * Height * 4u)
	{
		return Stats;
	}

	const auto Pack = [](std::uint8_t R, std::uint8_t G, std::uint8_t B) -> std::uint32_t
	{
		return (static_cast<std::uint32_t>(R) << 16) | (static_cast<std::uint32_t>(G) << 8)
			| static_cast<std::uint32_t>(B);
	};
	const auto At = [&Rgba8](std::size_t Index) -> std::uint8_t
	{
		return std::to_integer<std::uint8_t>(Rgba8[Index]);
	};

	Stats.CornerColor = Pack(At(0), At(1), At(2));

	std::unordered_set<std::uint32_t> Colors;
	const std::size_t                 PixelCount = static_cast<std::size_t>(Width) * Height;
	Colors.reserve((std::min)(PixelCount, static_cast<std::size_t>(4096)));

	for (std::size_t Pixel = 0; Pixel < PixelCount; ++Pixel)
	{
		const std::size_t Offset = Pixel * 4u;
		const std::uint8_t R = At(Offset + 0u);
		const std::uint8_t G = At(Offset + 1u);
		const std::uint8_t B = At(Offset + 2u);

		const std::uint32_t Color = Pack(R, G, B);
		if (Colors.size() <= 4096u)
		{
			Colors.insert(Color);
		}

		const std::uint32_t Brightest = (std::max)({ static_cast<std::uint32_t>(R),
			static_cast<std::uint32_t>(G), static_cast<std::uint32_t>(B) });
		Stats.MaxLuminance = (std::max)(Stats.MaxLuminance, Brightest);
		if (Brightest > 8u)
		{
			++Stats.NonBlackPixels;
		}

		const auto CornerR = static_cast<std::uint8_t>((Stats.CornerColor >> 16) & 0xFFu);
		const auto CornerG = static_cast<std::uint8_t>((Stats.CornerColor >> 8) & 0xFFu);
		const auto CornerB = static_cast<std::uint8_t>(Stats.CornerColor & 0xFFu);
		const int  Delta   = (std::max)({ std::abs(static_cast<int>(R) - static_cast<int>(CornerR)),
			 std::abs(static_cast<int>(G) - static_cast<int>(CornerG)),
			 std::abs(static_cast<int>(B) - static_cast<int>(CornerB)) });
		if (Delta > 16)
		{
			++Stats.NonBackgroundPixels;
		}
	}

	Stats.DistinctColors = Colors.size();
	return Stats;
}

// ── Trace order verification (the anti-regression half of `--dump-trace`) ─────────────────────
//
// "The node names are all present" is a WEAK assertion: a UI feature that contributes its passes before
// the 3D feature still emits every node name -- the composite merely samples an undrawn (clear-only) 3D
// target. So the exported trace is streamed once and the ORDER of the two passes is asserted.
//
// A Chrome trace writes one span object per line, in the order the spans CLOSED, which for a strictly
// serial pass chain is also the order they started. The analyser therefore needs no timestamps and no
// allocation at all: it walks the document once, tracks whether a 3D span closed since the last UI span,
// and counts a violation whenever a UI span arrives without one.

/// @brief `true` when this run is expected to use the `NanoMesh + GPUDriven` pipeline (the default).
///
/// Mirrors `MeshFeature`'s own precedence — `MAHO_GPU_DRIVEN` first (`0` selects the classic path), then
/// the `r.GPUDriven.Instances` CVar (default `true`) — so the host's assertions verify WHICHEVER renderer
/// the operator asked for, instead of turning the documented A/B switch into a test failure.
[[nodiscard]] bool ExpectGPUDrivenPipeline()
{
	char*  Value  = nullptr;
	size_t Length = 0;
	if (_dupenv_s(&Value, &Length, "MAHO_GPU_DRIVEN") == 0 && Value != nullptr)
	{
		const bool bDisabled = (Value[0] == '0' && Value[1] == '\0');
		free(Value);
		return !bDisabled;
	}

	const Maho::ICVarRegistry*    CVars = Maho::GetCVarRegistry();
	const Maho::IConsoleVariable* Var =
		(CVars != nullptr) ? CVars->Find("r.GPUDriven.Instances") : nullptr;
	return (Var == nullptr) || Var->GetBool();
}

/// @brief What one streamed pass over the exported trace found out about the 3D -> UI ordering.
struct FSpanOrderResult
{
	std::size_t MeshSpans  = 0; ///< 3D pass events seen (`GPUDriven.Draw.0` or `MeshFeature.DrawMeshes`)
	std::size_t UiSpans    = 0; ///< `UIFeature.DrawUI` events seen
	std::size_t Violations = 0; ///< UI spans NOT preceded by a 3D span since the previous UI span
};

[[nodiscard]] FSpanOrderResult AnalyzeSpanOrder(const std::string& Json)
{
	// The 3D pass has TWO legal identities and which one runs is a property of the configured pipeline:
	// `GPUDriven.Draw.0` on the default NanoMesh + multi-draw path, `MeshFeature.DrawMeshes` on the
	// classic per-object fallback. Both count, because the invariant being tested is the ORDER against
	// the UI composite, not which renderer produced the 3D image.
	constexpr std::string_view KMeshNames[]  = { "GPUDriven.Draw.0", "MeshFeature.DrawMeshes" };
	constexpr std::string_view KUiName   = "UIFeature.DrawUI";
	constexpr std::string_view KNameKey  = "\"name\":\"";

	FSpanOrderResult Result;
	bool             bMeshSinceLastUi = false;

	// The FIRST frames are a legitimate exception, not a regression: the 3D pipeline pair is built on
	// the first frame that has an uploaded mesh, so frame 1 records the UI pass against a target whose
	// mesh pass has not run yet. The invariant an editor could actually violate is therefore "once the
	// 3D pass has run at all, every UI pass follows one" -- so violations are only counted after the
	// first mesh span of the whole document.
	bool bAnyMeshSeen = false;

	std::size_t Cursor = 0;
	while (true)
	{
		const std::size_t KeyAt = Json.find(KNameKey, Cursor);
		if (KeyAt == std::string::npos)
		{
			break;
		}

		const std::size_t NameBegin = KeyAt + KNameKey.size();
		const std::size_t NameEnd   = Json.find('"', NameBegin);
		if (NameEnd == std::string::npos || NameEnd <= NameBegin)
		{
			break; // a truncated document: stop instead of reading past the end
		}
		Cursor = NameEnd + 1u;

		const std::string_view Name(Json.data() + NameBegin, NameEnd - NameBegin);
		bool bIs3DPass = false;
		for (const std::string_view Candidate : KMeshNames)
		{
			if (Name == Candidate)
			{
				bIs3DPass = true;
				break;
			}
		}
		if (bIs3DPass)
		{
			++Result.MeshSpans;
			bMeshSinceLastUi = true;
			bAnyMeshSeen     = true;
		}
		else if (Name == KUiName)
		{
			++Result.UiSpans;
			if (bAnyMeshSeen && !bMeshSinceLastUi)
			{
				++Result.Violations;
			}
			bMeshSinceLastUi = false;
		}
	}

	return Result;
}

/// @brief The host scene's only gameplay system: integrates every object's velocity through the fluent
///        ECS query.
///
/// The recorded task name is `Motion.Integrate` on purpose: it is one of the spans the `--dump-trace`
/// assertion looks for, so the exported Chrome Trace proves the ECS node of the host's own frame (not
/// only the renderer's).
class FSpinSystem final : public Maho::IGameWorldSystem
{
public:
	[[nodiscard]] std::string_view GetName() const noexcept override { return "AgentHost.Spin"; }

	void RegisterTasks(Maho::FTaskSystem& Tasks, Maho::IGameWorld& World,
		const Maho::FFrameAdvance& Adv, double Dt) override
	{
		(void)Adv;
		const float Delta = static_cast<float>(Dt);
		(void)World.Query().WithAll<Maho::FTransformComponent, Maho::FVelocityComponent>()
			.ScheduleParallel(Tasks, "Motion.Integrate",
				[Delta](Maho::FTransformComponent& Transform, const Maho::FVelocityComponent& Velocity)
				{
					Transform.RotationEuler += Velocity.AngularVelocity * Delta;
				});
	}
};

// ═══ M2: the MCP end-to-end client (a REAL 127.0.0.1 socket, never an in-process shortcut) ═══════
//
// The host deliberately does NOT include the server's private `MiniJson.h`: an MCP client is supposed
// to be a foreign process that only understands JSON-RPC on the wire, so this client reads replies with
// a handful of targeted scanners (find a key, cut its raw value, decode a JSON string). That is also
// what keeps the test honest -- nothing here can reach into the server's C++ structures.

/// @brief Cuts the raw JSON value that starts at `Begin` (a string INCLUDING its quotes, an object /
///        array INCLUDING its brackets, or a bare scalar).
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
			}
			else if (Character == '}' || Character == ']')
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
	while (End > Begin && (Text[End - 1] == ' ' || Text[End - 1] == '\n' || Text[End - 1] == '\r'))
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

/// @brief Decodes a quoted JSON string (`RawQuoted` includes the surrounding quotes).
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

[[nodiscard]] std::string JsonStringField(std::string_view Object, std::string_view Key)
{
	return JsonDecodeString(JsonFindRaw(Object, Key));
}

/// @brief Escapes one string for embedding in a JSON-RPC frame.
///
/// A Windows path is FULL of backslashes (`C:\Users\...`), and an unescaped `\U` is an ILLEGAL JSON
/// escape -- the server would (correctly) answer `-32700`, which is exactly the kind of mistake a
/// wire-level test exists to catch. Every path that goes into a frame passes through here.
[[nodiscard]] std::string JsonEscape(std::string_view Text)
{
	std::string Out;
	Out.reserve(Text.size() + 8);
	for (const char Character : Text)
	{
		switch (Character)
		{
		case '"':  Out += "\\\""; break;
		case '\\': Out += "\\\\"; break;
		case '\n': Out += "\\n"; break;
		case '\r': Out += "\\r"; break;
		case '\t': Out += "\\t"; break;
		default:   Out.push_back(Character); break;
		}
	}
	return Out;
}

[[nodiscard]] std::int64_t JsonIntField(std::string_view Object, std::string_view Key,
	std::int64_t Default = 0)
{
	const std::string_view Raw = JsonFindRaw(Object, Key);
	if (Raw.empty())
	{
		return Default;
	}
	const std::string Text(Raw);
	return static_cast<std::int64_t>(std::strtoll(Text.c_str(), nullptr, 10));
}

[[nodiscard]] double JsonDoubleField(std::string_view Object, std::string_view Key,
	double Default = 0.0)
{
	const std::string_view Raw = JsonFindRaw(Object, Key);
	if (Raw.empty())
	{
		return Default;
	}
	const std::string Text(Raw);
	return std::strtod(Text.c_str(), nullptr);
}

[[nodiscard]] bool JsonBoolField(std::string_view Object, std::string_view Key, bool Default = false)
{
	const std::string_view Raw = JsonFindRaw(Object, Key);
	if (Raw == "true")
	{
		return true;
	}
	if (Raw == "false")
	{
		return false;
	}
	return Default;
}

/// @brief The FIRST item of a raw JSON array (`{}` for an empty / non-array value).
[[nodiscard]] std::string_view JsonFirstArrayItem(std::string_view Array)
{
	if (Array.size() < 2 || Array.front() != '[')
	{
		return {};
	}
	std::size_t Cursor = 1;
	while (Cursor < Array.size() && (Array[Cursor] == ' ' || Array[Cursor] == '\n'
			|| Array[Cursor] == '\r' || Array[Cursor] == '\t'))
	{
		++Cursor;
	}
	if (Cursor >= Array.size() || Array[Cursor] == ']')
	{
		return {};
	}
	return JsonScanValue(Array, Cursor);
}

/// @brief How many items a raw JSON array holds (`0` for anything that is not an array).
[[nodiscard]] std::size_t JsonArrayItemCount(std::string_view Array)
{
	if (Array.size() < 2 || Array.front() != '[')
	{
		return 0;
	}
	std::size_t Cursor = 1;
	std::size_t Count  = 0;
	while (Cursor < Array.size())
	{
		while (Cursor < Array.size() && (Array[Cursor] == ' ' || Array[Cursor] == '\n'
				|| Array[Cursor] == '\r' || Array[Cursor] == '\t' || Array[Cursor] == ','))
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
		++Count;
		Cursor += Item.size();
	}
	return Count;
}

/// @brief The three numbers of a raw JSON `[x, y, z]` array (`false` when it is not one).
[[nodiscard]] bool JsonVec3(std::string_view Raw, double& OutX, double& OutY, double& OutZ)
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

/// @brief Where the MCP matrix writes its fixtures (the host creates them, the CLIENT only names them).
struct FMcpTestPaths
{
	std::string GltfPath;
	std::string PngPath;
	std::string LuaPath;
	std::string ContentDir;
	std::string ScenePath;
	std::string CapturePath;
};

/// @brief What the client thread observed (its OWN check tracker: the client thread and the frame
///        thread never share a counter while both are running).
struct FMcpTestReport
{
	std::atomic<bool> bFinished{ false };
	FCheckTracker    ClientChecks;
	std::size_t      ToolCount     = 0;
	std::size_t      ResourceCount = 0;
	int              RequestsSent  = 0;
};

/// @brief A blocking, newline-framed JSON-RPC 2.0 TCP client (the test's only transport).
class FMCPTcpClient
{
public:
	[[nodiscard]] bool Connect(std::uint16_t Port, std::string& OutError)
	{
		WSADATA WsaData{};
		if (::WSAStartup(MAKEWORD(2, 2), &WsaData) != 0)
		{
			OutError = "WSAStartup failed";
			return false;
		}
		bWsaStarted = true;

		Socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (Socket == INVALID_SOCKET)
		{
			OutError = "socket() failed";
			return false;
		}

		sockaddr_in Address{};
		Address.sin_family      = AF_INET;
		Address.sin_port        = ::htons(Port);
		Address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
		if (::connect(Socket, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) != 0)
		{
			OutError = "connect(127.0.0.1:" + std::to_string(Port) + ") failed";
			return false;
		}

		const DWORD TimeoutMs = 5000;
		(void)::setsockopt(Socket, SOL_SOCKET, SO_RCVTIMEO,
			reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));
		return true;
	}

	void Close()
	{
		if (Socket != INVALID_SOCKET)
		{
			(void)::shutdown(Socket, SD_BOTH);
			(void)::closesocket(Socket);
			Socket = INVALID_SOCKET;
		}
		if (bWsaStarted)
		{
			(void)::WSACleanup();
			bWsaStarted = false;
		}
	}

	~FMCPTcpClient() { Close(); }

	FMCPTcpClient(const FMCPTcpClient&)            = delete;
	FMCPTcpClient& operator=(const FMCPTcpClient&) = delete;
	FMCPTcpClient()                                = default;

	/// @brief Sends one frame (the trailing `\n` is the MCP stdio/TCP delimiter).
	[[nodiscard]] bool SendLine(std::string_view Frame, std::string& OutError)
	{
		std::string Line(Frame);
		Line.push_back('\n');
		std::size_t Sent = 0;
		while (Sent < Line.size())
		{
			const int Written = ::send(Socket, Line.data() + Sent,
				static_cast<int>(Line.size() - Sent), 0);
			if (Written <= 0)
			{
				OutError = "send() failed";
				return false;
			}
			Sent += static_cast<std::size_t>(Written);
		}
		++RequestsSent;
		return true;
	}

	/// @brief Reads one complete line (blocking up to the socket receive timeout).
	[[nodiscard]] bool ReadLine(std::string& OutLine, std::string& OutError)
	{
		for (;;)
		{
			const std::size_t Newline = Pending.find('\n');
			if (Newline != std::string::npos)
			{
				OutLine = Pending.substr(0, Newline);
				Pending.erase(0, Newline + 1);
				if (!OutLine.empty() && OutLine.back() == '\r')
				{
					OutLine.pop_back();
				}
				return true;
			}

			char      Chunk[8192];
			const int Received = ::recv(Socket, Chunk, static_cast<int>(sizeof(Chunk)), 0);
			if (Received <= 0)
			{
				const int Error = ::WSAGetLastError();
				OutError = (Error == WSAETIMEDOUT) ? "recv() timed out waiting for the MCP answer"
												   : "the MCP connection was closed";
				return false;
			}
			Pending.append(Chunk, static_cast<std::size_t>(Received));
		}
	}

	[[nodiscard]] int GetRequestsSent() const noexcept { return RequestsSent; }

private:
	SOCKET      Socket      = INVALID_SOCKET;
	std::string Pending;
	bool        bWsaStarted = false;
	int         RequestsSent = 0;
};

/// @brief Runs the WHOLE M2 acceptance matrix over the live socket.
///
/// Every step is an ordinary JSON-RPC 2.0 request; nothing is imported from the server's headers, so a
/// green run proves the WIRE, the protocol dispatch, the frame-safe pump and the tools -- not a shared
/// C++ object.
void RunMcpTcpMatrix(std::uint16_t Port, const FMcpTestPaths& Paths, FCheckTracker& Checks,
	FMcpTestReport& Report, const std::atomic<bool>& Abort)
{
	std::string Error;
	FMCPTcpClient Client;
	if (!Client.Connect(Port, Error))
	{
		Checks.Expect(false, "MCP/TCP: the client connected to the loopback port");
		Report.bFinished.store(true);
		return;
	}
	Checks.Expect(true, "MCP/TCP: a REAL socket connected to 127.0.0.1");

	std::int64_t NextId = 0;
	const auto   SendRequest = [&](std::string_view Method, std::string_view ParamsJson,
								 std::string& OutResponse) -> bool
	{
		if (Abort.load())
		{
			return false;
		}
		const std::int64_t Id = ++NextId;
		std::string        Frame = "{\"jsonrpc\":\"2.0\",\"id\":" + std::to_string(Id)
			+ ",\"method\":\"" + std::string(Method) + "\"";
		if (!ParamsJson.empty())
		{
			Frame += ",\"params\":";
			Frame += ParamsJson;
		}
		Frame += "}";

		if (!Client.SendLine(Frame, Error))
		{
			return false;
		}
		if (!Client.ReadLine(OutResponse, Error))
		{
			return false;
		}
		return JsonIntField(OutResponse, "id") == Id;
	};

	const auto SendNotification = [&](std::string_view Method, std::string_view ParamsJson) -> bool
	{
		std::string Frame = "{\"jsonrpc\":\"2.0\",\"method\":\"" + std::string(Method) + "\"";
		if (!ParamsJson.empty())
		{
			Frame += ",\"params\":";
			Frame += ParamsJson;
		}
		Frame += "}";
		return Client.SendLine(Frame, Error);
	};

	/// The tool payload: `result.content[0].text` decoded back into a JSON document.
	const auto ToolPayload = [](std::string_view Response)
	{
		const std::string_view Result  = JsonFindRaw(Response, "result");
		const std::string_view Content = JsonFindRaw(Result, "content");
		const std::string_view First   = JsonFirstArrayItem(Content);
		return JsonStringField(First, "text");
	};

	const auto CallTool = [&](std::string_view Tool, std::string_view Arguments,
							  std::string& OutPayload) -> bool
	{
		std::string Response;
		const std::string Params = "{\"name\":\"" + std::string(Tool) + "\",\"arguments\":"
			+ std::string(Arguments.empty() ? std::string_view("{}") : Arguments) + "}";
		if (!SendRequest("tools/call", Params, Response))
		{
			return false;
		}
		OutPayload = ToolPayload(Response);
		return !OutPayload.empty();
	};

	// ── 1) The standard MCP handshake ────────────────────────────────────────────────────────────
	std::string Response;
	Checks.Expect(SendRequest("initialize",
					 R"({"protocolVersion":"2024-11-05","capabilities":{},"clientInfo":{"name":"MahoAgentHost","version":"1.0.0"}})",
					 Response),
		"MCP: 'initialize' answered on the real socket");
	Checks.Expect(JsonStringField(Response, "protocolVersion") == "2024-11-05",
		"MCP: initialize negotiated protocolVersion 2024-11-05");
	Checks.Expect(JsonStringField(Response, "name") == "Maho-MCP",
		"MCP: serverInfo.name is Maho-MCP");
	Checks.Expect(JsonStringField(Response, "version") == "1.0.0", "MCP: serverInfo.version is 1.0.0");
	Checks.Expect(JsonFindRaw(Response, "tools").empty() == false
			|| Response.find("\"capabilities\"") != std::string::npos,
		"MCP: initialize reported its capabilities");

	Checks.Expect(SendNotification("notifications/initialized", "{}"),
		"MCP: 'notifications/initialized' was sent (a notification carries no id and is never answered)");

	Checks.Expect(SendRequest("ping", "", Response) && JsonFindRaw(Response, "result") == "{}",
		"MCP: 'ping' answered an empty object");

	// ── 2) tools/list: every tool, with a real JSON Schema ───────────────────────────────────────
	Checks.Expect(SendRequest("tools/list", "", Response), "MCP: 'tools/list' answered");
	{
		const std::string_view Tools = JsonFindRaw(Response, "tools");
		Report.ToolCount            = JsonArrayItemCount(Tools);
		Checks.Expect(Report.ToolCount >= 26,
			"MCP: tools/list advertises all 26 tools (6 groups)");
		for (const char* Name : { "scene.list_entities", "scene.get_entity", "scene.create_entity",
				 "scene.patch_component", "scene.destroy_entity", "scene.spawn_prefab", "scene.save",
				 "scene.load", "asset.import_dcc", "asset.import_image", "asset.scan_content",
				 "asset.list_registry", "asset.reload", "script.exec_lua", "script.reload_file",
				 "sim.enter_play", "sim.exit_play", "sim.step_frames", "inspect.capture_frame",
				 "inspect.gpu_timings", "inspect.memory_snapshot", "inspect.recent_logs", "inspect.gpu_driven",
				 "history.undo", "history.redo", "history.list", "engine.shutdown" })
		{
			const std::string Needle = std::string("\"name\":\"") + Name + "\"";
			Checks.Expect(Tools.find(Needle) != std::string_view::npos,
				(std::string("MCP: tools/list contains ") + Name).c_str());
		}
		Checks.Expect(Tools.find("\"inputSchema\":{\"type\":\"object\"") != std::string_view::npos,
			"MCP: every tool carries a JSON Schema inputSchema");
	}

	// ── 3) resources/list + resources/read for ALL six resources ────────────────────────────────
	Checks.Expect(SendRequest("resources/list", "", Response), "MCP: 'resources/list' answered");
	{
		const std::string_view Resources = JsonFindRaw(Response, "resources");
		Report.ResourceCount             = JsonArrayItemCount(Resources);
		Checks.Expect(Report.ResourceCount == 6, "MCP: exactly six read-only resources are exposed");
		for (const char* Uri : { "maho://scene/summary", "maho://scene/document",
				 "maho://assets/registry", "maho://profiler/gpu_timings", "maho://memory/snapshot",
				 "maho://history/transactions" })
		{
			const std::string Needle = std::string("\"uri\":\"") + Uri + "\"";
			Checks.Expect(Resources.find(Needle) != std::string_view::npos,
				(std::string("MCP: resources/list contains ") + Uri).c_str());
		}
	}

	for (const char* Uri : { "maho://scene/summary", "maho://scene/document", "maho://assets/registry",
			 "maho://profiler/gpu_timings", "maho://memory/snapshot", "maho://history/transactions" })
	{
		std::string Params = "{\"uri\":\"";
		Params += Uri;
		Params += "\"}";
		if (!SendRequest("resources/read", Params, Response))
		{
			Checks.Expect(false, (std::string("MCP: resources/read ") + Uri + " answered").c_str());
			continue;
		}
		const std::string_view Contents = JsonFindRaw(Response, "contents");
		const std::string_view First    = JsonFirstArrayItem(Contents);
		const std::string      Text     = JsonStringField(First, "text");
		Checks.Expect(!Text.empty() && Text.find('{') != std::string::npos,
			(std::string("MCP: resources/read ") + Uri + " returned a JSON document").c_str());
		if (std::string_view(Uri) == "maho://scene/summary")
		{
			Checks.Expect(Text.find("\"entityCount\"") != std::string::npos,
				"MCP: maho://scene/summary carries entityCount + playMode + the entity id list");
		}
		else if (std::string_view(Uri) == "maho://scene/document")
		{
			Checks.Expect(Text.find("\"$type\"") != std::string::npos
					|| Text.find("FSceneDocument") != std::string::npos,
				"MCP: maho://scene/document is a real .mscene document");
		}
		else if (std::string_view(Uri) == "maho://profiler/gpu_timings")
		{
			Checks.Expect(Text.find("\"passes\"") != std::string::npos,
				"MCP: maho://profiler/gpu_timings carries the per-pass table");
		}
		else if (std::string_view(Uri) == "maho://memory/snapshot")
		{
			Checks.Expect(Text.find("\"tags\"") != std::string::npos,
				"MCP: maho://memory/snapshot carries the per-tag memory table");
		}
		else if (std::string_view(Uri) == "maho://history/transactions")
		{
			Checks.Expect(Text.find("\"undoStack\"") != std::string::npos,
				"MCP: maho://history/transactions carries the undo/redo audit trail");
		}
	}

	// ── 4) Group 1: scene / ECS (create -> patch -> undo -> redo -> destroy -> undo -> redo) ─────
	std::string Payload;
	Checks.Expect(CallTool("scene.list_entities", "{}", Payload),
		"MCP: scene.list_entities answered a JSON payload");
	const std::int64_t EntitiesBefore = JsonIntField(Payload, "entityCount");
	Checks.Expect(EntitiesBefore > 0, "MCP: the live 3D scene already holds entities");

	Checks.Expect(CallTool("scene.create_entity",
					 R"({"position":[1,2,3],"meshId":0,"color":[1,0,0,1],"visible":true})", Payload),
		"MCP: scene.create_entity created an entity");
	Checks.Expect(JsonBoolField(Payload, "ok"), "MCP: scene.create_entity reported ok");
	Checks.Expect(JsonBoolField(Payload, "recorded"),
		"MCP: scene.create_entity was recorded in the Transaction stack (Undo enabled)");
	const std::int64_t CreatedIndex      = JsonIntField(Payload, "index");
	const std::int64_t CreatedGeneration = JsonIntField(Payload, "generation");

	Checks.Expect(CallTool("scene.list_entities", "{}", Payload)
			&& JsonIntField(Payload, "entityCount") == EntitiesBefore + 1,
		"MCP: the entity count grew by exactly one");

	{
		const std::string Args = "{\"index\":" + std::to_string(CreatedIndex) + ",\"generation\":"
			+ std::to_string(CreatedGeneration) + "}";
		Checks.Expect(CallTool("scene.get_entity", Args, Payload), "MCP: scene.get_entity answered");
		const std::string_view Components = JsonFindRaw(Payload, "components");
		const std::string_view Transform  = JsonFindRaw(Components, "Transform");
		double                 X          = 0.0;
		double                 Y          = 0.0;
		double                 Z          = 0.0;
		Checks.Expect(JsonVec3(JsonFindRaw(Transform, "Position"), X, Y, Z) && std::fabs(X - 1.0) < 1e-4
				&& std::fabs(Y - 2.0) < 1e-4 && std::fabs(Z - 3.0) < 1e-4,
			"MCP: the created entity's Transform.Position is exactly (1,2,3)");
	}

	{
		const std::string Args = "{\"index\":" + std::to_string(CreatedIndex) + ",\"generation\":"
			+ std::to_string(CreatedGeneration)
			+ ",\"component\":\"Transform\",\"patch\":{\"Position\":[7,8,9]}}";
		Checks.Expect(CallTool("scene.patch_component", Args, Payload),
			"MCP: scene.patch_component applied a reflected field patch");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: the patch was recorded as a reflected Transaction diff");
	}

	const auto ReadPosition = [&](double& OutX, double& OutY, double& OutZ) -> bool
	{
		const std::string Args = "{\"index\":" + std::to_string(CreatedIndex) + ",\"generation\":"
			+ std::to_string(CreatedGeneration) + "}";
		std::string Local;
		if (!CallTool("scene.get_entity", Args, Local))
		{
			return false;
		}
		const std::string_view Components = JsonFindRaw(Local, "components");
		const std::string_view Transform  = JsonFindRaw(Components, "Transform");
		return JsonVec3(JsonFindRaw(Transform, "Position"), OutX, OutY, OutZ);
	};

	{
		double X = 0.0;
		double Y = 0.0;
		double Z = 0.0;
		Checks.Expect(ReadPosition(X, Y, Z) && std::fabs(X - 7.0) < 1e-4 && std::fabs(Y - 8.0) < 1e-4
				&& std::fabs(Z - 9.0) < 1e-4,
			"MCP: scene.get_entity sees the patched position (7,8,9)");
	}

	Checks.Expect(CallTool("history.undo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.undo reverted the patch");
	{
		double X = 0.0;
		double Y = 0.0;
		double Z = 0.0;
		Checks.Expect(ReadPosition(X, Y, Z) && std::fabs(X - 1.0) < 1e-4 && std::fabs(Y - 2.0) < 1e-4
				&& std::fabs(Z - 3.0) < 1e-4,
			"MCP: HARD: Undo restored the position EXACTLY to (1,2,3)");
	}

	Checks.Expect(CallTool("history.redo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.redo re-applied the patch");
	{
		double X = 0.0;
		double Y = 0.0;
		double Z = 0.0;
		Checks.Expect(ReadPosition(X, Y, Z) && std::fabs(X - 7.0) < 1e-4 && std::fabs(Y - 8.0) < 1e-4
				&& std::fabs(Z - 9.0) < 1e-4,
			"MCP: HARD: Redo restored the patched position EXACTLY to (7,8,9)");
	}

	{
		const std::string Args = "{\"index\":" + std::to_string(CreatedIndex) + ",\"generation\":"
			+ std::to_string(CreatedGeneration) + "}";
		Checks.Expect(CallTool("scene.destroy_entity", Args, Payload)
				&& JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: scene.destroy_entity destroyed the entity inside a Transaction");
		Checks.Expect(CallTool("scene.list_entities", "{}", Payload)
				&& JsonIntField(Payload, "entityCount") == EntitiesBefore,
			"MCP: the entity count returned to its baseline after the destroy");
	}
	Checks.Expect(CallTool("history.undo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.undo re-created the destroyed entity");
	Checks.Expect(CallTool("scene.list_entities", "{}", Payload)
			&& JsonIntField(Payload, "entityCount") == EntitiesBefore + 1,
		"MCP: HARD: the destroyed entity came back (count == baseline + 1)");
	Checks.Expect(CallTool("history.redo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.redo destroyed it again");
	Checks.Expect(CallTool("scene.list_entities", "{}", Payload)
			&& JsonIntField(Payload, "entityCount") == EntitiesBefore,
		"MCP: the redo left the scene at its baseline entity count");

	// ── 5) Group 2: assets (import -> scan -> registry -> spawn prefab -> reload) ────────────────
	std::string PrefabGuidText;
	{
		const std::string Args = "{\"sourcePath\":\"" + JsonEscape(Paths.GltfPath) + "\",\"outputDir\":\""
			+ JsonEscape(Paths.ContentDir) + "\",\"uniformScale\":1.0,\"flipUVs\":true}";
		Checks.Expect(CallTool("asset.import_dcc", Args, Payload), "MCP: asset.import_dcc answered");
		Checks.Expect(JsonBoolField(Payload, "succeeded"),
			"MCP: asset.import_dcc decomposed the .gltf into engine-native .masset assets");
		PrefabGuidText = JsonStringField(Payload, "prefabGuid");
		Checks.Expect(PrefabGuidText.size() == 32, "MCP: asset.import_dcc returned a prefab guid");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(Payload, "meshGuids")) >= 1,
			"MCP: asset.import_dcc produced at least one SM_*.masset");
	}
	{
		const std::string Args = "{\"sourcePath\":\"" + JsonEscape(Paths.PngPath) + "\",\"outputDir\":\""
			+ JsonEscape(Paths.ContentDir) + "\"}";
		Checks.Expect(CallTool("asset.import_image", Args, Payload), "MCP: asset.import_image answered");
		Checks.Expect(JsonBoolField(Payload, "succeeded"),
			"MCP: asset.import_image decoded the .png into a T_*.masset");
	}
	{
		const std::string Args = "{\"dir\":\"" + JsonEscape(Paths.ContentDir) + "\"}";
		Checks.Expect(CallTool("asset.scan_content", Args, Payload), "MCP: asset.scan_content answered");
		Checks.Expect(JsonIntField(Payload, "scanned") >= 3,
			"MCP: asset.scan_content indexed every .masset of the content root");
	}
	Checks.Expect(CallTool("asset.list_registry", "{}", Payload)
			&& JsonIntField(Payload, "count") >= 3,
		"MCP: asset.list_registry listed the indexed identities");
	Checks.Expect(CallTool("scene.spawn_prefab",
					 "{\"guid\":\"" + PrefabGuidText + "\",\"position\":[0,0,0]}", Payload),
		"MCP: scene.spawn_prefab streamed + instantiated the prefab");
	Checks.Expect(JsonBoolField(Payload, "ok") && JsonIntField(Payload, "spawnedCount") >= 1
			&& JsonBoolField(Payload, "recorded"),
		"MCP: the prefab became entities and was recorded as one Transaction");
	Checks.Expect(CallTool("asset.reload", "{\"guid\":\"" + PrefabGuidText + "\"}", Payload)
			&& JsonBoolField(Payload, "ok"),
		"MCP: asset.reload re-imported the resident guid");

	// ── 6) Group 3: scripting + simulation ──────────────────────────────────────────────────────
	Checks.Expect(CallTool("script.exec_lua", "{\"code\":\"return 6 * 7\"}", Payload),
		"MCP: script.exec_lua executed a real Lua chunk");
	Checks.Expect(JsonStringField(Payload, "type") == "int" && JsonIntField(Payload, "value") == 42,
		"MCP: script.exec_lua returned the exact arithmetic result 42");
	Checks.Expect(CallTool("script.exec_lua", "{\"code\":\"return Game.GetEntityCount()\"}", Payload)
			&& JsonStringField(Payload, "type") == "int" && JsonIntField(Payload, "value") > 0,
		"MCP: script.exec_lua called the HOST-registered Game.GetEntityCount bridge");
	Checks.Expect(CallTool("script.reload_file", "{\"path\":\"" + JsonEscape(Paths.LuaPath) + "\"}", Payload)
			&& JsonBoolField(Payload, "succeeded"),
		"MCP: script.reload_file executed a real .lua file through the script service");

	Checks.Expect(CallTool("sim.enter_play", "{}", Payload) && JsonBoolField(Payload, "playMode"),
		"MCP: sim.enter_play switched to the isolated PlayWorld");
	const std::int64_t PlayEntityCount = JsonIntField(Payload, "entityCount");
	Checks.Expect(CallTool("scene.list_entities", "{}", Payload) && JsonBoolField(Payload, "playMode")
			&& JsonIntField(Payload, "entityCount") == PlayEntityCount,
		"MCP: the play world is the ACTIVE container and its clone holds the same entities");
	Checks.Expect(CallTool("sim.exit_play", "{}", Payload) && !JsonBoolField(Payload, "playMode", true)
			&& JsonIntField(Payload, "entityCount") == PlayEntityCount,
		"MCP: HARD: sim.exit_play restored the edit state untouched");

	// GPU-Driven observability: the tool must answer with the counters the pipeline publishes, and with the
	// service absent it must say so instead of failing (that is the contract every `inspect.*` tool keeps).
	Checks.Expect(CallTool("inspect.gpu_driven", "{}", Payload),
		"MCP: inspect.gpu_driven answered");
	Checks.Expect(JsonBoolField(Payload, "available") || Payload.find("\"reason\"") != std::string::npos,
		"MCP: inspect.gpu_driven reports either live counters or a clean reason");
	Checks.Expect(Payload.find("\"drawCalls\"") != std::string::npos
			|| Payload.find("\"reason\"") != std::string::npos,
		"MCP: inspect.gpu_driven carries the draw-call count (or the reason it cannot)");

	Checks.Expect(CallTool("sim.step_frames", "{\"frames\":3,\"dt\":0.016}", Payload)
			&& JsonBoolField(Payload, "accepted") && JsonIntField(Payload, "pendingStepFrames") == 3,
		"MCP: sim.step_frames armed the host's frame control");

	// ── 7) Group 4: the AI eye + profiler + memory + logs ───────────────────────────────────────
	{
		const std::string Args = "{\"outputPath\":\"" + JsonEscape(Paths.CapturePath) + "\"}";
		Checks.Expect(CallTool("inspect.capture_frame", Args, Payload),
			"MCP: inspect.capture_frame answered");
		Checks.Expect(JsonBoolField(Payload, "ok"),
			"MCP: inspect.capture_frame wrote a REAL PNG (IHDR verified)");
		Checks.Expect(JsonIntField(Payload, "width") > 0 && JsonIntField(Payload, "height") > 0,
			"MCP: the captured PNG reports a non-zero extent");
		Checks.Expect(JsonIntField(Payload, "bytes") > 1000,
			"MCP: the captured PNG is a real image file (not an empty stub)");

		// The client verifies the FILE itself: a server that only CLAIMS to have written pixels fails.
		std::error_code            FileError;
		const std::filesystem::path CapturePath = PathFromUtf8(Paths.CapturePath);
		const auto                 CaptureBytes = std::filesystem::exists(CapturePath, FileError)
			? std::filesystem::file_size(CapturePath, FileError)
			: 0ull;
		Checks.Expect(!FileError && CaptureBytes > 1000ull,
			"MCP: the PNG the client names exists on disk and is non-trivial");
	}

	// ── 7b) M3: TWO different camera poses, each re-rendered on demand ───────────────────────────
	//
	// This is the property the whole `RenderOneFrameFn` exists for: the second picture must be a frame
	// that did not exist before the call, taken from the pose the caller named -- not the previous frame
	// wearing a new filename.
	{
		const std::filesystem::path FrontPath = PathFromUtf8(Paths.CapturePath + ".front.png");
		const std::filesystem::path TopPath   = PathFromUtf8(Paths.CapturePath + ".top.png");

		const std::string FrontArgs = "{\"outputPath\":\"" + JsonEscape(ToUtf8(FrontPath))
			+ "\",\"cameraPosition\":[0,4,14],\"cameraTarget\":[0,0,0]}";
		Checks.Expect(CallTool("inspect.capture_frame", FrontArgs, Payload),
			"MCP: inspect.capture_frame(cameraPosition: front) answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "renderedNow"),
			"MCP: HARD: the front pose was RENDERED on demand (renderedNow == true)");

		const std::string TopArgs = "{\"outputPath\":\"" + JsonEscape(ToUtf8(TopPath))
			+ "\",\"cameraPosition\":[0,26,0.01],\"cameraTarget\":[0,0,0]}";
		Checks.Expect(CallTool("inspect.capture_frame", TopArgs, Payload),
			"MCP: inspect.capture_frame(cameraPosition: top) answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "renderedNow"),
			"MCP: HARD: the top pose was RENDERED on demand (renderedNow == true)");

		// The ring `slot` is deliberately NOT asserted: the ring is `K` slots wide, so two shots that are
		// `K` frames apart legitimately land on the same slot. What proves a fresh frame is that the two
		// files carry DIFFERENT pixels (and that the host's own `captureFrames` counter went up).
		const std::string FrontBytes = ReadTextFile(ToUtf8(FrontPath));
		const std::string TopBytes   = ReadTextFile(ToUtf8(TopPath));
		Checks.Expect(FrontBytes.size() > 1000 && TopBytes.size() > 1000,
			"MCP: both viewpoint PNGs exist on disk and are non-trivial");
		Checks.Expect(!FrontBytes.empty() && FrontBytes != TopBytes,
			"MCP: HARD: the two viewpoints produced DIFFERENT pixels (the camera pose took effect)");
		std::error_code ViewError;
		(void)std::filesystem::remove(FrontPath, ViewError);
		(void)std::filesystem::remove(TopPath, ViewError);
	}
	Checks.Expect(CallTool("inspect.gpu_timings", "{}", Payload) && JsonBoolField(Payload, "available")
			&& JsonIntField(Payload, "passCount") > 0,
		"MCP: inspect.gpu_timings returned the per-pass GPU milliseconds");
	Checks.Expect(CallTool("inspect.memory_snapshot", "{}", Payload)
			&& JsonArrayItemCount(JsonFindRaw(Payload, "tags")) > 0,
		"MCP: inspect.memory_snapshot returned the per-tag FMemory table");
	Checks.Expect(CallTool("inspect.recent_logs", "{\"maxCount\":20}", Payload)
			&& JsonIntField(Payload, "count") > 0,
		"MCP: inspect.recent_logs returned the newest log entries");
	Checks.Expect(CallTool("history.list", "{}", Payload) && JsonIntField(Payload, "undoCount") >= 1
			&& JsonFindRaw(Payload, "history").find("\"undoStack\"") != std::string_view::npos,
		"MCP: history.list returned both stacks and the audit JSON");

	// ── 8) Error codes: -32700 / -32601 / -32602, and the server survives all of them ───────────
	{
		// Invalid JSON (a broken frame) -> -32700 Parse error.
		std::string Broken;
		Checks.Expect(Client.SendLine("{ this is not json", Error) && Client.ReadLine(Broken, Error),
			"MCP/errors: a malformed frame was answered (no crash)");
		Checks.Expect(JsonIntField(JsonFindRaw(Broken, "error"), "code") == -32700,
			"MCP/errors: malformed JSON returned -32700 (Parse error)");

		// Unknown method -> -32601.
		std::string Unknown;
		Checks.Expect(SendRequest("tools/does_not_exist", "{}", Unknown), "MCP/errors: unknown method");
		Checks.Expect(JsonIntField(JsonFindRaw(Unknown, "error"), "code") == -32601,
			"MCP/errors: an unknown method returned -32601 (Method not found)");

		// tools/call without a name -> -32602.
		std::string MissingName;
		Checks.Expect(SendRequest("tools/call", "{\"arguments\":{}}", MissingName),
			"MCP/errors: tools/call without 'name'");
		Checks.Expect(JsonIntField(JsonFindRaw(MissingName, "error"), "code") == -32602,
			"MCP/errors: tools/call without 'name' returned -32602 (Invalid params)");

		// An unknown component name -> -32602 (the tool rejects its arguments).
		std::string BadComponent;
		Checks.Expect(SendRequest("tools/call",
						 "{\"name\":\"scene.patch_component\",\"arguments\":{\"index\":0,\"component\":\"Bogus\",\"patch\":{}}}",
						 BadComponent),
			"MCP/errors: an unknown component name was answered");
		Checks.Expect(JsonIntField(JsonFindRaw(BadComponent, "error"), "code") == -32602,
			"MCP/errors: an unknown component name returned -32602");

		// An unknown tool -> -32602.
		std::string UnknownTool;
		Checks.Expect(SendRequest("tools/call", "{\"name\":\"scene.nope\",\"arguments\":{}}", UnknownTool),
			"MCP/errors: an unknown tool name was answered");
		Checks.Expect(JsonIntField(JsonFindRaw(UnknownTool, "error"), "code") == -32602,
			"MCP/errors: an unknown tool returned -32602");

		// ... and the server still answers a valid request after all of that.
		std::string Alive;
		Checks.Expect(SendRequest("ping", "", Alive) && JsonFindRaw(Alive, "result") == "{}",
			"MCP/errors: the server still answers 'ping' after every error path");
	}

	// ── 9) A `.mscene` round trip through the wire, LAST (a load replaces the container) ────────
	{
		const std::string SaveArgs = "{\"path\":\"" + JsonEscape(Paths.ScenePath) + "\"}";
		Checks.Expect(CallTool("scene.save", SaveArgs, Payload), "MCP: scene.save answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonIntField(Payload, "bytes") > 0,
			"MCP: scene.save wrote a real .mscene file");
		const std::int64_t SavedCount = JsonIntField(Payload, "entityCount");

		const std::string LoadArgs = "{\"path\":\"" + JsonEscape(Paths.ScenePath)
			+ "\",\"clearFirst\":true}";
		Checks.Expect(CallTool("scene.load", LoadArgs, Payload), "MCP: scene.load answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonIntField(Payload, "entityCount") == SavedCount,
			"MCP: HARD: scene.save -> scene.load round-tripped the whole scene");
	}

	Report.RequestsSent = Client.GetRequestsSent();
	Report.bFinished.store(true);
	Checks.Expect(true, "MCP: the full TCP matrix completed");
}

} // namespace

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);
	const bool        bHeadless      = Preview.GetBool("headless", false);
	const bool        bTestAssets    = Preview.GetBool("test-assets", false);
	const bool        bTestCapture   = Preview.GetBool("test-capture", false);
	const bool        bTestScene     = Preview.GetBool("test-scene", false);
	const bool        bTestPlayMode  = Preview.GetBool("test-playmode", false);
	const bool        bTestHotReload = Preview.GetBool("test-hotreload", false);
	const bool        bTestResize    = Preview.GetBool("test-resize", false);
	const bool        bTestMcp       = Preview.GetBool("test-mcp", false);
	const bool        bMcpStdio      = Preview.GetBool("mcp-stdio", false);
	const bool        bEmptyScene    = Preview.GetBool("empty-scene", false);
	const int         RequestedMcpPort = Preview.GetInt("mcp-port", -1);
	const bool        bMcpTcp        = RequestedMcpPort >= 0;
	const std::string TracePath      = Preview.Get("dump-trace", "");
	const std::string FeatureText    = Preview.Get("feature-level", "highend");
	const int         RequestedObjects = Preview.GetInt("objects", KDefaultObjectCount);
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	/// `true` when `stdout` belongs to the JSON-RPC wire instead of to this host's prose.
	const bool bStdoutIsProtocol = bMcpStdio;

	// ── `--mcp-stdio`: `stdout` must be pure protocol from the FIRST MILLISECOND ────────────────────
	//
	// `Log.dll` reads `MAHO_LOG_STDERR` in its own constructor (i.e. during `InstallBatch`), so exporting
	// it BEFORE `Runtime.Initialize` is what makes "not one byte of log output ever reached `stdout`" a
	// property of the process rather than a promise the host makes once it has a service pointer. The
	// bare `SetConsoleStream(Stderr)` below is the second half (it also covers a runtime flip).
	if (bMcpStdio)
	{
#if defined(_WIN32)
		(void)_putenv_s("MAHO_LOG_STDERR", "1");
#else
		(void)::setenv("MAHO_LOG_STDERR", "1", 1);
#endif
	}

	Maho::FEngineConfig Config;
	// TWENTY-SEVEN anonymous plugins, deliberately scrambled: `InstallBatch` must resolve
	// `UIFeature -> Render + RenderKit + UI + Platform`, the whole project chain
	// (`StandardAssets -> Asset`, `RenderKit -> Render + Asset + StandardAssets`,
	// `MeshFeature -> Render + SceneMirror`, `GameWorld -> ECS + Asset + StandardAssets`,
	// `SceneMirror -> GameWorld`, `Render -> RHI + Platform`), the DEFAULT 3D pipeline
	// (`GPUDriven -> Render + RHI`, and `NanoMesh`, which depends on nothing), the DCC importer
	// (`AssimpImporter -> Asset + StandardAssets + Paths + Log`), the script pair
	// (`LuaScript -> Script -> Log`, listed with the backend BEFORE its host on purpose), the
	// foundation trio (`Archive -> Reflect -> Log`, `VFS -> Log`) and the B5/M2 trio
	// (`Transaction` / `FileWatch` / `MahoMCP -> ...`) that makes every MCP tool live.
	Config.StartupModules = { "Reflect", "Archive", "VFS", "LuaScript", "Script", "AssimpImporter",
		"UIFeature", "UI", "MeshFeature", "RenderKit", "StandardAssets", "Asset", "Render", "RHI",
		"SceneMirror", "GameWorld", "ECS", "Platform", "Log", "Config", "Name", "Paths", "Transaction",
		"FileWatch", "NanoMesh", "GPUDriven", "MahoMCP" };
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames             = 0;    // `--frames=N` is parsed by FEngineRuntime itself
	Config.bEnableShadowCopy     = true; // keeps the plugin DLLs unlocked so a live uninstall/reload works

	Maho::FEngineRuntime Runtime;
	if (!Runtime.Initialize(Argc, Argv, Config))
	{
		std::fprintf(stderr, "[FAIL] FEngineRuntime initialization failed\n");
		return 1;
	}

	Maho::IPlatform*             Platform   = Maho::GetPlatform();
	Maho::IConfig*               ConfigFile = Maho::GetConfig();
	Maho::ICVarRegistry*         CVars      = Maho::GetCVarRegistry();
	Maho::IRHI*                  RHI        = Maho::GetRHI();
	Maho::IGameWorld*            World      = Maho::GetGameWorld();
	Maho::ISceneMirror*          Mirror     = Maho::GetSceneMirror();
	Maho::IRenderService*        Render     = Maho::GetRenderService();
	Maho::IRenderKitService*     Kit        = Maho::GetRenderKit();
	Maho::IAssetService*         Asset      = Maho::GetAssetService();
	Maho::IUIService*            UI         = Maho::GetUIService();
	Maho::IUIFeatureService*     UIFeature  = Maho::GetUIFeatureService();
	Maho::IAssimpImporterService* Importer  = Maho::GetAssimpImporter();
	Maho::IScriptService*        Script     = Maho::GetScriptService();
	Maho::IVirtualFileSystem*    Vfs        = Maho::GetVFS();
	Maho::ITransactionService*   Transaction = Maho::GetTransactionService();
	Maho::IFileWatchService*     FileWatch   = Maho::GetFileWatchService();
	Maho::IMCPService*           Mcp         = Maho::GetMCPService();
	Maho::IGPUDrivenService*     GPUDrivenService = Maho::GetGPUDriven();
	Maho::INanoMeshService*      Nano        = Maho::GetNanoMesh();
	Maho::ILog*                  Log         = Maho::GetLog();
	Maho::FTaskSystem*           Tasks      = Runtime.GetTaskSystem();
	Maho::FWorkerPool*           Pool       = Runtime.GetWorkerPool();
	Maho::FFrameClock*           Clock      = &Runtime.GetClock();

	Checks.Expect(Platform != nullptr, "IPlatform service resolved anonymously");
	Checks.Expect(ConfigFile != nullptr, "IConfig service resolved anonymously");
	Checks.Expect(CVars != nullptr, "ICVarRegistry resolved anonymously");
	Checks.Expect(RHI != nullptr, "IRHI service resolved anonymously");
	Checks.Expect(World != nullptr, "IGameWorld service resolved anonymously (ECS + GameWorld)");
	Checks.Expect(Mirror != nullptr, "ISceneMirror service resolved anonymously");
	Checks.Expect(Render != nullptr, "IRenderService resolved anonymously");
	Checks.Expect(Kit != nullptr, "IRenderKitService resolved anonymously (RenderKit.dll)");
	Checks.Expect(Asset != nullptr, "IAssetService resolved anonymously");
	Checks.Expect(UI != nullptr, "IUIService resolved anonymously");
	Checks.Expect(UIFeature != nullptr, "IUIFeatureService resolved anonymously");
	Checks.Expect(Importer != nullptr, "IAssimpImporterService resolved anonymously (AssimpImporter.dll)");
	Checks.Expect(Script != nullptr, "IScriptService resolved anonymously (with the Lua backend)");
	Checks.Expect(Vfs != nullptr, "IVirtualFileSystem service resolved anonymously");
	Checks.Expect(Transaction != nullptr,
		"ITransactionService resolved anonymously (Transaction.dll: the MCP undo stack)");
	Checks.Expect(FileWatch != nullptr, "IFileWatchService resolved anonymously (FileWatch.dll)");
	Checks.Expect(Mcp != nullptr, "IMCPService resolved anonymously (MahoMCP.dll, TYPE Editor)");
	Checks.Expect(Log != nullptr, "ILog service resolved anonymously (the console stream owner)");
	Checks.Expect(GPUDrivenService != nullptr,
		"IGPUDrivenService resolved anonymously (GPUDriven.dll)");
	Checks.Expect(Nano != nullptr, "INanoMeshService resolved anonymously (NanoMesh.dll)");
	// Resolved AFTER `Runtime.Initialize`: `MeshFeature::Startup` registers `r.GPUDriven.Instances` during
	// the install batch, so the expectation exists from here on.
	const bool bExpectGPUDriven = ExpectGPUDrivenPipeline();
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (Platform == nullptr || ConfigFile == nullptr || CVars == nullptr || RHI == nullptr
		|| World == nullptr || Mirror == nullptr || Render == nullptr || Kit == nullptr || Asset == nullptr
		|| UI == nullptr || UIFeature == nullptr || Importer == nullptr || Script == nullptr
		|| Vfs == nullptr || Transaction == nullptr || FileWatch == nullptr || Mcp == nullptr
		|| Log == nullptr || GPUDrivenService == nullptr || Nano == nullptr || Tasks == nullptr
		|| Pool == nullptr)
	{
		PrintHostDiagnostic(bStdoutIsProtocol, "[AgentHost] bootstrap failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	// ── M3: the console stream of a `stdio` MCP host is `stderr`, for the rest of the process ──────
	//
	// `MAHO_LOG_STDERR=1` already covered `InstallBatch` (the plugin read it before its first line); this
	// call is what pins the choice to the service, and it is asserted so a regression is a FAILURE, not a
	// mysteriously broken protocol stream on the client side.
	if (bMcpStdio)
	{
		Log->SetConsoleStream(Maho::ELogConsoleStreamType::Stderr);
		Checks.Expect(Log->GetConsoleStream() == Maho::ELogConsoleStreamType::Stderr,
			"--mcp-stdio: ILog::SetConsoleStream(Stderr) took effect (stdout stays pure JSON-RPC 2.0)");
	}

	Checks.Expect(Runtime.GetModules().InstalledCount() == 27,
		"all twenty-seven anonymous plugins are installed (NanoMesh + GPUDriven added: the default 3D "
		"pipeline is part of the host's own plugin set)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Reflect")
			&& Runtime.GetModules().IsInstalled("Archive"),
		"Reflect.dll + Archive.dll installed by the same scrambled batch (the .mscene codecs)");
	Checks.Expect(Runtime.GetModules().IsInstalled("AssimpImporter"),
		"AssimpImporter.dll (TYPE Editor) installed by the same scrambled batch");
	Checks.Expect(Runtime.GetModules().IsInstalled("Script")
			&& Runtime.GetModules().IsInstalled("LuaScript"),
		"Script.dll AND LuaScript.dll installed by the same scrambled batch");
	Checks.Expect(Runtime.GetModules().IsInstalled("Transaction")
			&& Runtime.GetModules().IsInstalled("FileWatch"),
		"Transaction.dll + FileWatch.dll installed (the MCP history + the hot-reload surface)");
	Checks.Expect(Runtime.GetModules().IsInstalled("MahoMCP"),
		"MahoMCP.dll (TYPE Editor) installed: the standard MCP server is live in this process");

	// ── Window (its own `Config/AgentHost.ini`, never the shared DefaultEngine.ini) ────────────────
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title  = "Maho Agent Host";
	WindowDesc.Width  = 640;
	WindowDesc.Height = 360;

	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		const std::filesystem::path AppIni = Paths->GetExecutableDir() / "Config" / "AgentHost.ini";
		std::error_code             ErrorCode;
		if (std::filesystem::exists(AppIni, ErrorCode) && !ErrorCode)
		{
			Checks.Expect(ConfigFile->LoadFile(AppIni), "Config/AgentHost.ini loaded");
		}
	}

	WindowDesc.Title  = ConfigFile->GetString("Window", "Title", WindowDesc.Title);
	WindowDesc.Width  = static_cast<std::uint32_t>(
		(std::max)(1, ConfigFile->GetInt("Window", "Width", static_cast<int>(WindowDesc.Width))));
	WindowDesc.Height = static_cast<std::uint32_t>(
		(std::max)(1, ConfigFile->GetInt("Window", "Height", static_cast<int>(WindowDesc.Height))));
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	Checks.Expect(Platform->CreateWindow(WindowDesc), "Platform window created (640x360 by default)");

	// `--feature-level` must be in effect BEFORE the device is created.
	if (Maho::IConsoleVariable* LevelVariable = CVars->Find("r.RHI.MaxFeatureLevel"))
	{
		Checks.Expect(LevelVariable->SetString(FeatureText),
			"r.RHI.MaxFeatureLevel accepted the CLI value");
	}
	else
	{
		Checks.Expect(false, "r.RHI.MaxFeatureLevel CVar registered by the RHI plugin");
	}

	// ── Device + renderer + the project kit ───────────────────────────────────────────────────────
	const std::size_t FramesInFlight = Tasks->FramesInFlight();
	const std::size_t WorkerSlots    = Pool->GetParallelSlotCount();
	Checks.Expect(FramesInFlight >= 1 && FramesInFlight <= 16,
		"single-sourced K (r.FramesInFlight) is in range");
	Checks.Expect(RHI->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"IRHI::InitializeForPlatform succeeded");
	if (!RHI->IsInitialized())
	{
		PrintHostDiagnostic(bStdoutIsProtocol, "[AgentHost] device initialization failure; aborting\n");
		Runtime.Shutdown();
		return 1;
	}

	const Maho::ERHIFeatureLevel EffectiveLevel = RHI->GetFeatureLevel();
	Checks.Expect(EffectiveLevel == RequestedLevel,
		"effective feature level equals the requested ceiling");

	Checks.Expect(Render->Initialize(*Pool, FramesInFlight), "IRenderService::Initialize succeeded");
	Checks.Expect(Kit->Initialize(), "IRenderKitService::Initialize succeeded");
	Checks.Expect(Render->GetFeatureCount() == 4,
		"MeshFeature, UIFeature AND GPUDriven registered before Initialize, then RenderKit added the Setup stage");
	Checks.Expect(Render->GetCachedPipelineCount() == 1,
		"the UI pipeline exists before frame 1; the 3D pair is built by the first frame");

	// ── Assets: the checkerboard the ground plane samples every frame ─────────────────────────────
	Checks.Expect(Asset->Initialize(), "IAssetService::Initialize started the AssetIO thread");
	const Maho::FAssetHandle CheckerAsset = Asset->RegisterAsset("procedural://AgentChecker",
		Maho::MakeCheckerTextureAsset(128, 128, 16));
	Checks.Expect(CheckerAsset.IsValid()
			&& Asset->GetState(CheckerAsset) == Maho::EAssetLoadState::Ready,
		"procedural checkerboard registered synchronously (Ready, no IO thread involved)");
	const Maho::FRHITextureHandle CheckerTexture = Kit->ResolveTextureAsset(CheckerAsset);
	Checks.Expect(CheckerTexture.IsValid(),
		"RenderKit::ResolveTextureAsset uploaded the checkerboard GPU mirror");
	Checks.Expect(Asset->Get<Maho::FTexture2DAsset>(CheckerAsset) == nullptr,
		"the checkerboard's CPU payload was released once the GPU mirror existed");

	// ── Scene: camera + checkerboard ground + N rotating objects ──────────────────────────────────
	(void)World->RegisterComponent<Maho::FTransformComponent>();
	(void)World->RegisterComponent<Maho::FMeshRenderComponent>();
	(void)World->RegisterComponent<Maho::FVelocityComponent>();
	(void)World->RegisterComponent<Maho::FCameraComponent>();

	Maho::FTransformComponent CameraPose;
	CameraPose.Position = Maho::FVec3{ 0.0f, 7.0f, 16.0f };
	Maho::FCameraComponent CameraLens;
	CameraLens.Target      = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	CameraLens.Up          = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	CameraLens.NearZ       = 0.1f;
	CameraLens.FarZ        = 500.0f;
	CameraLens.bPrimary    = true;
	const Maho::FEntity CameraEntity =
		World->CreateEntity<Maho::FTransformComponent, Maho::FCameraComponent>(CameraPose, CameraLens);
	Checks.Expect(CameraEntity.IsValid(), "the host camera entity (0,7,16)->(0,0,0) was created");

	Maho::FTransformComponent GroundPose;
	GroundPose.Position = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
	GroundPose.Scale    = Maho::FVec3{ 30.0f, 1.0f, 30.0f };
	Maho::FMeshRenderComponent GroundMesh;
	GroundMesh.MeshId        = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Plane);
	GroundMesh.BaseColor     = Maho::FVec4{ 0.30f, 0.32f, 0.36f, 1.0f };
	GroundMesh.AlbedoTexture = CheckerTexture;
	GroundMesh.bVisible      = true;
	const Maho::FEntity GroundEntity = World->CreateEntity<Maho::FTransformComponent,
		Maho::FMeshRenderComponent>(GroundPose, GroundMesh);
	Checks.Expect(GroundEntity.IsValid(), "the checkerboard ground plane was created");

	// `--empty-scene`: NO demo objects. The world is exactly one primary camera + one ground plane, which
	// is the blank canvas an agent builds from zero with `scene.create_entity` / `scene.patch_component`.
	const int ObjectCount = bEmptyScene ? 0 : (std::max)(1, (std::min)(RequestedObjects, 4096));
	Maho::FEntity FirstObjectEntity{};
	bool          bObjectsCreated = true;
	for (int Index = 0; Index < ObjectCount; ++Index)
	{
		constexpr int Columns = 8;
		const int     Column  = Index % Columns;
		const int     Row     = Index / Columns;

		Maho::FTransformComponent Transform;
		Transform.Position = Maho::FVec3{
			(static_cast<float>(Column) - 0.5f * static_cast<float>(Columns - 1)) * 2.4f,
			0.6f,
			(static_cast<float>(Row) - 2.5f) * 2.4f,
		};
		Transform.RotationEuler = Maho::FVec3{ 0.0f, static_cast<float>(Index) * 0.31f, 0.0f };

		Maho::FVelocityComponent Velocity;
		Velocity.AngularVelocity = Maho::FVec3{ 0.20f * static_cast<float>((Index % 3) + 1),
			0.45f + 0.05f * static_cast<float>(Index % 5),
			0.15f * static_cast<float>((Index % 4) + 1) };

		Maho::FMeshRenderComponent Mesh;
		Mesh.MeshId = static_cast<std::uint32_t>((Index % 3 == 0) ? Maho::EBuiltinMesh::Sphere
																 : Maho::EBuiltinMesh::Cube);
		Mesh.BaseColor = MakeRainbowColor(static_cast<float>(Index) * 6.1f, 0.70f, 0.95f);
		Mesh.bVisible  = true;
		// Half of the objects sample the checkerboard; the other half keep the invalid handle, which is
		// exactly the "1x1 white fallback" compatibility path of the renderer.
		if (Index % 2 == 0)
		{
			Mesh.AlbedoTexture = CheckerTexture;
		}

		const Maho::FEntity Entity = World->CreateEntity<Maho::FTransformComponent,
			Maho::FVelocityComponent, Maho::FMeshRenderComponent>(Transform, Velocity, Mesh);
		bObjectsCreated = bObjectsCreated && Entity.IsValid();
		if (Index == 0)
		{
			FirstObjectEntity = Entity;
		}
	}

	Checks.Expect(bObjectsCreated
			&& World->GetEntityCount() == static_cast<std::size_t>(ObjectCount) + 2u,
		bEmptyScene ? "--empty-scene: the world holds exactly the primary camera + the ground plane"
					: "the default scene holds camera + checkerboard ground + the rotating objects");
	Checks.Expect(FirstObjectEntity.IsValid() || bEmptyScene,
		bEmptyScene ? "--empty-scene: no demo object was created (the agent owns the scene graph)"
					: "the first rotating object exists (it becomes the script actor)");

	// ── The language-agnostic scripting bridge + a REAL Lua behaviour script ──────────────────────
	//
	// `#include <lua.h>` appears NOWHERE in this file: the host exposes three ordinary C++ callables
	// through `IScriptService::RegisterNativeFunction` and the Lua backend wraps them into the VM itself.
	Checks.Expect(Script->GetLanguageCount() == 1 && Script->GetLanguage("Lua") != nullptr,
		"the 'Lua' language backend registered itself while LuaScript.dll started");
	Checks.Expect(Script->GetActiveLanguage() != nullptr && Script->GetActiveLanguage()->IsInitialized(),
		"the Lua backend is the active language and its VM is live");

	Checks.Expect(Script->RegisterNativeFunction("Game", "GetEntityCount",
			[World](std::span<const Maho::FScriptValue>) -> Maho::FScriptValue
			{
				return Maho::FScriptValue::MakeInt(static_cast<std::int64_t>(World->GetEntityCount()));
			}),
		"script bridge: Game.GetEntityCount -> IGameWorld::GetEntityCount");
	Checks.Expect(Script->RegisterNativeFunction("Game", "GetPositionY",
			[World](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (Args.empty())
				{
					return Maho::FScriptValue::MakeNil();
				}
				const Maho::FEntity Entity = UnpackEntity(Args[0].AsInt());
				const Maho::FTransformComponent* Transform =
					World->GetComponent<Maho::FTransformComponent>(Entity);
				return Transform != nullptr ? Maho::FScriptValue::MakeDouble(Transform->Position.Y)
											: Maho::FScriptValue::MakeNil();
			}),
		"script bridge: Game.GetPositionY(entity) -> live ECS transform read");
	Checks.Expect(Script->RegisterNativeFunction("Game", "SetPositionY",
			[World](std::span<const Maho::FScriptValue> Args) -> Maho::FScriptValue
			{
				if (Args.size() < 2)
				{
					return Maho::FScriptValue::MakeNil();
				}
				const Maho::FEntity Entity = UnpackEntity(Args[0].AsInt());
				Maho::FTransformComponent* Transform =
					World->GetComponent<Maho::FTransformComponent>(Entity);
				if (Transform == nullptr)
				{
					return Maho::FScriptValue::MakeNil();
				}
				Transform->Position.Y = static_cast<float>(Args[1].AsNumber());
				return Maho::FScriptValue::MakeDouble(Transform->Position.Y);
			}),
		"script bridge: Game.SetPositionY(entity, y) -> live ECS transform WRITE");
	Checks.Expect(Script->GetNativeFunctionCount() == 3,
		"the service caches exactly the three bridge functions");

	std::error_code       ScriptErrorCode;
	std::filesystem::path ScriptRoot = std::filesystem::path(".") / "Saved" / "AgentHostTest";
	if (Maho::IPaths* Paths = Maho::GetPaths())
	{
		ScriptRoot = Paths->GetExecutableDir() / "Saved" / "AgentHostTest";
	}
	// The directory name is built from UTF-8 BYTES: `path("中文目录")` would decode them in the ANSI code page
	// and create a mojibake directory instead of the Chinese one this test exists to prove.
	const std::filesystem::path ScriptDir =
		ScriptRoot / std::filesystem::path(std::u8string(u8"中文目录"));

	// `--empty-scene` keeps the world empty, so the behaviour actor (which needs a demo entity to drive)
	// is not created either. The three bridge functions above stay registered: an agent reaches them from
	// its own Lua through `script.exec_lua` regardless of the scene contents.
	const bool bScriptEnabled = !bEmptyScene;
	if (bScriptEnabled)
	{
		std::filesystem::create_directories(ScriptDir, ScriptErrorCode);
	}

	const std::filesystem::path ScriptPath = ScriptDir / "behavior_actor.lua";

	constexpr const char* KAgentActorScript = R"LUA(-- Maho M6 M1 agent-host behaviour script.
-- The host calls `Actor:OnStart(EntityId)` once and `Actor:OnUpdate(Dt)` once per rendered frame.
-- `Game.*` is a C++ bridge registered through IScriptService::RegisterNativeFunction: this file knows
-- nothing about its embedder beyond those three functions, and the host knows nothing about Lua.
local Actor = {}

Actor.Time   = 0.0
Actor.BaseY  = 0.6
Actor.Entity = 0

function Actor:OnStart(EntityId)
    self.Entity = EntityId
    self.BaseY  = Game.GetPositionY(EntityId) or self.BaseY
    return Game.GetEntityCount()
end

function Actor:OnUpdate(Dt)
    self.Time = self.Time + Dt
    local Y = self.BaseY + 1.2 * math.sin(self.Time * 2.5)
    Game.SetPositionY(self.Entity, Y)
    return Y
end

return Actor
)LUA";

	{
		if (bScriptEnabled)
		{
			std::ofstream ScriptFile(ScriptPath, std::ios::binary | std::ios::trunc);
			ScriptFile << KAgentActorScript;
		}
	}
	Checks.Expect(!bScriptEnabled
			|| (!ScriptErrorCode && std::filesystem::exists(ScriptPath, ScriptErrorCode)),
		"--script: the behaviour script was written into Saved/AgentHostTest/中文目录/");

	std::string ScriptLoadError;
	const Maho::FScriptHandle ActorScript = bScriptEnabled
		? Script->LoadModule(ToUtf8(ScriptPath), &ScriptLoadError)
		: Maho::FScriptHandle{};
	if (bScriptEnabled && !ActorScript.IsValid())
	{
		std::fprintf(stderr, "[AgentHost] Lua LoadModule failed: %s\n", ScriptLoadError.c_str());
	}
	Checks.Expect(ActorScript.IsValid() || !bScriptEnabled,
		"the Lua behaviour script loaded through the language-agnostic API (UTF-8 path)");

	const Maho::FEntity ScriptActor = FirstObjectEntity;
	const float         ScriptActorBaseY =
		World->GetComponent<Maho::FTransformComponent>(ScriptActor) != nullptr
		? World->GetComponent<Maho::FTransformComponent>(ScriptActor)->Position.Y
		: 0.6f;

	const std::array<Maho::FScriptValue, 1> ScriptStartArgs{
		Maho::FScriptValue::MakeInt(PackEntity(ScriptActor))
	};
	const Maho::FScriptCallResult ScriptStarted =
		Script->CallMethod(ActorScript, "OnStart", ScriptStartArgs);
	Checks.Expect(!bScriptEnabled
			|| (ScriptStarted.bSucceeded
				&& ScriptStarted.ReturnValue.AsInt() == static_cast<std::int64_t>(World->GetEntityCount())),
		"Lua Actor:OnStart() observed the live ECS through the Game.GetEntityCount bridge");

	// ── The declarative GAME HUD ───────────────────────────────────────────────────────────────────
	//
	// M3: a compact Game UI HUD -- FPS, live entity count and the MCP surface (mode + served request count),
	// so a human director can watch an agent work without any editor panel existing in this process.
	auto PublishGameHud = [UI, World](double Fps, const char* Phase, const char* McpMode,
							  std::uint64_t McpRequests) -> bool
	{
		char Line[96] = {};
		if (Fps > 0.0)
		{
			std::snprintf(Line, sizeof(Line), "FPS %.1f  %s", Fps, Phase);
		}
		else
		{
			std::snprintf(Line, sizeof(Line), "FPS --  %s", Phase);
		}

		char McpLine[128] = {};
		std::snprintf(McpLine, sizeof(McpLine), "MCP %s  reqs %llu", McpMode,
			static_cast<unsigned long long>(McpRequests));

		std::vector<Maho::FUINode> HudNodes;
		Maho::FUIBuilder           HudBuilder(HudNodes);
		HudBuilder.ColoredText("Maho Agent Host", Maho::FVec4{ 0.55f, 0.95f, 0.65f, 1.0f });
		HudBuilder.ColoredText(Line, Maho::FVec4{ 1.0f, 0.9f, 0.4f, 1.0f });
		HudBuilder.Text("entities: " + std::to_string(World->GetEntityCount()));
		HudBuilder.ColoredText(McpLine, Maho::FVec4{ 0.45f, 0.80f, 1.0f, 1.0f });
		HudBuilder.Separator();
		Maho::FUINode& Stats = HudBuilder.AddCollapsingHeader("Stats", "Camera", true);
		Maho::FUIBuilder(Stats.Children).Text("RMB orbit  wheel zoom  WASD pan  QE lift  ESC quit");
		Maho::FUIBuilder(Stats.Children).Text("ECS -> SceneMirror -> Render RDG -> RHI");
		return UI->UpdateViewTree(KGameHudViewId, std::move(HudNodes));
	};
	{
		Maho::FUIViewDesc HudDesc;
		HudDesc.Id            = KGameHudViewId;
		HudDesc.Title         = "Game HUD";
		HudDesc.RenderScope   = "Game";
		HudDesc.Ownership     = Maho::EUIOwnership::SameThread;
		HudDesc.bVisible      = true;
		HudDesc.bOverlay      = true; // borderless translucent HUD over the 3D picture
		HudDesc.bClosable     = false;
		HudDesc.DefaultPosX   = 8.0f;
		HudDesc.DefaultPosY   = 8.0f;
		HudDesc.DefaultWidth  = 300.0f;
		HudDesc.DefaultHeight = 132.0f;
		Checks.Expect(UI->RegisterView(HudDesc),
			"UI: the 'Game.Hud' overlay view (scope 'Game') was registered");
		Checks.Expect(PublishGameHud(0.0, "boot", "off", 0),
			"UI: the 'Game.Hud' tree was published through FUIBuilder");
	}
	Checks.Expect(UI->GetViewCount() == 1, "UI: exactly one view is registered (the game HUD)");
	UIFeature->SetRenderScope("Game");
	Checks.Expect(UIFeature->GetRenderScope() == "Game",
		"IUIFeatureService: the render scope was applied verbatim");
	Checks.Expect(UIFeature->GetTheme() == Maho::EUIThemeType::Default,
		"IUIFeatureService: a game process keeps the neutral (stock dark) palette");

	// ── `--test-assets`: a REAL `.png` + `.obj` round trip, then the whole `.gltf` import chain ─────
	std::filesystem::path TempPng;
	std::filesystem::path TempObj;
	Maho::FAssetHandle    PngAsset{};
	Maho::FAssetHandle    MeshAsset{};
	Maho::FRHITextureHandle LoadedTexture{};
	std::uint32_t           LoadedMeshId = Maho::KInvalidMeshId;
	Maho::FEntity           AssetEntity{};
	Maho::FTexture2DAsset   SourceTexture{};
	Maho::FStaticMeshAsset  SourceMesh{};
	bool                    bAssetLoadsVerified = false;
	bool                    bAssetEntityCreated = false;
	bool                    bAssetDrawnSeen     = false;

	std::filesystem::path                    TestRoot;
	std::filesystem::path                    ContentDir;
	std::filesystem::path                    TempGltf;
	std::filesystem::path                    TempTga;
	Maho::FAssimpImportResult                ModelImport;
	Maho::FAssimpImportResult                ImageImport;
	std::size_t                              ScannedMassetCount = 0;
	Maho::FAssetRequestHandle                PrefabRequest{};
	std::vector<Maho::FAssetGuid>            PrefabMeshGuids;
	std::vector<Maho::FAssetGuid>            PrefabMaterialGuids;
	std::vector<Maho::FAssetGuid>            PrefabTextureGuids;
	std::vector<std::uint32_t>               PrefabMeshIds;
	std::vector<Maho::FRHITextureHandle>     PrefabTextureHandles;
	bool                                     bPrefabResolved        = false;
	bool                                     bPrefabEntitiesCreated = false;
	bool                                     bPrefabDrawnSeen       = false;
	std::size_t                              PrefabEntityCount      = 0;

	{
		std::error_code ErrorCode;
		TestRoot = std::filesystem::path(".") / "Saved" / "AgentHostTest";
		if (Maho::IPaths* Paths = Maho::GetPaths())
		{
			TestRoot = Paths->GetExecutableDir() / "Saved" / "AgentHostTest";
		}
		std::filesystem::create_directories(TestRoot, ErrorCode);
		Checks.Expect(!ErrorCode && std::filesystem::is_directory(TestRoot, ErrorCode),
			"the host's temporary directory (Saved/AgentHostTest) exists");
	}

	if (bTestAssets)
	{
		TempPng = TestRoot / "Maho_M1_AgentTest.png";
		TempObj = TestRoot / "Maho_M1_AgentTest.obj";

		// Pure CPU source values; the ASSET PLUGIN writes both files (`ExportAsync<T>` -> PNG / OBJ).
		SourceTexture = Maho::MakeGradientTextureAsset(64, 64);
		SourceMesh    = Maho::MakePyramidMeshAsset();

		const Maho::FAssetExportHandle PngExport =
			Asset->ExportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng), SourceTexture);
		const Maho::FAssetExportHandle ObjExport =
			Asset->ExportAsync<Maho::FStaticMeshAsset>(ToUtf8(TempObj), SourceMesh);
		Checks.Expect(PngExport.IsValid() && ObjExport.IsValid(),
			"ExportAsync<FTexture2DAsset> / ExportAsync<FStaticMeshAsset> queued both files");
		Asset->WaitForAll();
		Checks.Expect(Asset->GetExportState(PngExport) == Maho::EAssetExportState::Succeeded
				&& Asset->GetExportState(ObjExport) == Maho::EAssetExportState::Succeeded,
			"both exports finished (a real PNG, a real OBJ)");
		Checks.Expect(std::filesystem::exists(TempPng) && std::filesystem::exists(TempObj),
			"both exported files exist on disk");

		PngAsset  = Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng));
		MeshAsset = Asset->ImportAsync<Maho::FStaticMeshAsset>(ToUtf8(TempObj));
		Checks.Expect(PngAsset.IsValid() && MeshAsset.IsValid(),
			"ImportAsync<T> returned live handles for both files");
		Checks.Expect(Asset->ImportAsync<Maho::FTexture2DAsset>(ToUtf8(TempPng)) == PngAsset,
			"ImportAsync<T> is idempotent per resolved (path, type) pair");

		Asset->WaitForAll();
		Checks.Expect(Asset->GetState(PngAsset) == Maho::EAssetLoadState::Ready
				&& Asset->GetState(MeshAsset) == Maho::EAssetLoadState::Ready,
			"both imports finished decoding on the AssetIO thread (Ready)");
		{
			const std::shared_ptr<const Maho::FTexture2DAsset> ImportedPixels =
				Asset->Get<Maho::FTexture2DAsset>(PngAsset);
			Checks.Expect(ImportedPixels != nullptr && ImportedPixels->Width == SourceTexture.Width
					&& ImportedPixels->Height == SourceTexture.Height
					&& ImportedPixels->Rgba8 == SourceTexture.Rgba8,
				"the imported PNG is PIXEL-IDENTICAL to the exported texture");
			const std::shared_ptr<const Maho::FStaticMeshAsset> ImportedMesh =
				Asset->Get<Maho::FStaticMeshAsset>(MeshAsset);
			Checks.Expect(ImportedMesh != nullptr
					&& ImportedMesh->Positions.size() == SourceMesh.Positions.size()
					&& ImportedMesh->Indices == SourceMesh.Indices,
				"the imported OBJ reproduces the exported mesh's SoA streams and topology");
		}

		// ── A REAL `.gltf` + a REAL `.tga` -> AssimpImporter -> engine-native `.masset` ──────────
		ContentDir = TestRoot / "Content";
		std::error_code ErrorCode;
		std::filesystem::create_directories(ContentDir, ErrorCode);
		Checks.Expect(!ErrorCode && std::filesystem::is_directory(ContentDir, ErrorCode),
			"--test-assets: the temporary Content root was created");

		TempGltf = TestRoot / "Maho_M1_Body.gltf";
		TempTga  = TestRoot / "Maho_M1_Atlas.tga";

		const Maho::FTexture2DAsset AtlasTexture = Maho::MakeCheckerTextureAsset(32, 32, 8);
		std::vector<std::byte>      AtlasPng;
		Checks.Expect(Maho::GetStandardAssetCodecs()->EncodePngBytes(AtlasTexture.Width,
				AtlasTexture.Height, AtlasTexture.Rgba8, AtlasPng)
				&& AtlasPng.size() > 8u,
			"--test-assets: the glTF's embedded PNG atlas was encoded by stb_image_write");
		Checks.Expect(WriteTestGltf(TempGltf, AtlasPng),
			"--test-assets: a REAL glTF 2.0 was written (embedded base64 buffer + PNG + 2 nodes + PBR)");
		Checks.Expect(WriteTestTga(TempTga, AtlasTexture),
			"--test-assets: a REAL uncompressed .tga was written");

		ModelImport = Importer->ImportModelToContent(ToUtf8(TempGltf), ToUtf8(ContentDir));
		if (!ModelImport.bSucceeded)
		{
			std::fprintf(stderr, "[AgentHost] glTF import failed: %s\n",
				ModelImport.ErrorMessage.c_str());
		}
		Checks.Expect(ModelImport.bSucceeded,
			"--test-assets: AssimpImporter decomposed the .gltf into engine-native .masset assets");
		Checks.Expect(ModelImport.TextureGuids.size() == 1u && ModelImport.MaterialGuids.size() >= 1u
				&& ModelImport.MeshGuids.size() == 2u && ModelImport.PrefabGuid.IsValid(),
			"--test-assets: 1 texture + >=1 material + 2 meshes + 1 prefab were produced");

		ImageImport = Importer->ImportImageToContent(ToUtf8(TempTga), ToUtf8(ContentDir));
		Checks.Expect(ImageImport.bSucceeded && ImageImport.TextureGuids.size() == 1u,
			"--test-assets: the .tga was decoded by stb_image and written as a T_*.masset");

		ScannedMassetCount = Asset->ScanContentRoot(ToUtf8(ContentDir));
		Checks.Expect(ScannedMassetCount == 5u + ModelImport.MaterialGuids.size(),
			"--test-assets: ScanContentRoot indexed every .masset asset (header-only reads)");

		// ── ONE streaming request pulls the whole `.masset` dependency closure ──────────────────
		PrefabRequest = Asset->RequestLoadAsync(ModelImport.PrefabGuid);
		Checks.Expect(PrefabRequest.IsValid(),
			"--test-assets: ONE Asset->RequestLoadAsync(PrefabGuid) opened the streaming package");
		Asset->WaitForAll();

		const Maho::FAssetRequestProgress PrefabProgress = Asset->GetRequestProgress(PrefabRequest);
		Checks.Expect(PrefabProgress.TotalCount >= 4u
				&& PrefabProgress.ReadyCount == PrefabProgress.TotalCount
				&& PrefabProgress.FailedCount == 0u && PrefabProgress.bComplete
				&& PrefabProgress.bSucceeded,
			"--test-assets: the closure (prefab + 2 meshes + materials + textures) is entirely Ready");

		PrefabMeshGuids     = ModelImport.MeshGuids;
		PrefabMaterialGuids = ModelImport.MaterialGuids;
		PrefabTextureGuids  = ModelImport.TextureGuids;
		for (const Maho::FAssetGuid& TextureGuid : ImageImport.TextureGuids)
		{
			PrefabTextureGuids.push_back(TextureGuid);
			(void)Asset->ImportByGuidAsync<Maho::FTexture2DAsset>(TextureGuid);
		}
		Asset->WaitForAll();

		// ── The GPU mirrors of the imported closure (uploaded once, CPU bulk dropped) ────────────
		PrefabMeshIds.clear();
		for (const Maho::FAssetGuid& MeshGuid : PrefabMeshGuids)
		{
			const std::uint32_t MeshId =
				Kit->ResolveMeshAsset(Asset->ResolveGuidHandle(MeshGuid));
			PrefabMeshIds.push_back(MeshId);
			Checks.Expect(MeshId != Maho::KInvalidMeshId && MeshId > 2u,
				"--test-assets: RenderKit::ResolveMeshAsset uploaded the .masset mesh as a real GPU mesh");
		}
		PrefabTextureHandles.clear();
		for (const Maho::FAssetGuid& TextureGuid : PrefabTextureGuids)
		{
			const Maho::FRHITextureHandle Texture =
				Kit->ResolveTextureAsset(Asset->ResolveGuidHandle(TextureGuid));
			PrefabTextureHandles.push_back(Texture);
			Checks.Expect(Texture.IsValid(),
				"--test-assets: RenderKit::ResolveTextureAsset uploaded the .masset texture");
		}

		bPrefabResolved = PrefabMeshIds.size() == 2u && !PrefabTextureHandles.empty()
			&& PrefabMeshIds[0] != Maho::KInvalidMeshId && PrefabMeshIds[1] != Maho::KInvalidMeshId;
		Checks.Expect(bPrefabResolved,
			"--test-assets: the whole prefab dependency graph is Ready and GPU-resident");
	}

	// ── B4: per-pass GPU timing accumulators ──────────────────────────────────────────────────────
	std::size_t GpuTimingFrames       = 0;
	std::size_t GpuTimingPasses       = 0;
	bool        bGpuTimingsWellFormed = true;
	bool        bSawMeshPassTiming    = false;
	bool        bSawGPUDrawPassTiming = false;
	bool        bSawClassicMeshPassTiming = false;
	bool        bSawUiPassTiming      = false;
	double      GpuTimingsTotalMs     = 0.0;
	double      GpuTimingsWorstPassMs = 0.0;

	// ── The scene / play-mode / capture accumulators ──────────────────────────────────────────────
	std::string PrePlayJson;
	std::string SavedScenePath;
	bool        bSceneVerified        = false;
	bool        bPlayEntered          = false;
	bool        bPlayMutated          = false;
	bool        bPlayVerified         = false;
	bool        bCaptureVerified      = false;
	bool        bCaptureVfsVerified   = false;
	std::uint32_t CaptureWidth        = 0;
	std::uint32_t CaptureHeight       = 0;
	std::size_t   CaptureDistinct     = 0;
	std::size_t   CaptureNonBlack     = 0;
	std::size_t   CaptureNonBackdrop  = 0;
	std::string   CapturePath;
	Maho::FVFSMountHandle CaptureMount{};

	// ── Frame loop ────────────────────────────────────────────────────────────────────────────────
	FSpinSystem SpinSystem;
	Checks.Expect(World->RegisterSystem(&SpinSystem) && World->GetSystemCount() == 2,
		"the host's spin system registered next to SceneMirror's PostSimulation publish system");

	const std::uint64_t MaxFrames = Runtime.GetMaxFrames();

#if MAHO_WITH_TRACE
	if (!TracePath.empty())
	{
		Maho::GetTaskTrace().SetEnabled(true);
	}
#endif

	std::uint64_t FrameCount         = 0;
	std::uint64_t ReloadCount        = 0;
	std::uint64_t ScriptTickCount    = 0;
	std::uint64_t SnapshotPrimitives = 0;
	bool          bResizeVerified    = false;
	bool          bMinimizedVerified = false;
	bool          bHotReloadVerified = false;
	bool          bExtentInvariant   = false;
	bool          bWindowResizeSeen  = false;
	bool          bUnpluggedMesh     = false;
	bool          bRepluggedMesh     = false;
	bool          bScriptActorVerified = false;
	float         ScriptMaxDeviation = 0.0f;
	float         ScriptLastValue    = 0.0f;
	float         ScriptElapsed      = 0.0f;

	std::uint64_t                  InputCursor = 0;
	std::vector<Maho::FInputFrame> InputFrames;
	std::uint32_t                  PendingResizeWidth  = 0;
	std::uint32_t                  PendingResizeHeight = 0;

	// ── M2: the MCP server + the REAL TCP client's state ────────────────────────────────────────
	//
	// The client is a genuinely foreign process-shaped peer: its own thread, its own socket, its own
	// JSON-RPC frames. It only ever talks to the wire, while THIS thread pumps requests at the frame
	// safety point -- which is exactly the concurrency shape the MCP server is designed for.
	Maho::FMCPFrameControl        McpControl;
	FMcpTestReport                McpReport;
	FMcpTestPaths                 McpPaths;
	std::thread                   McpClientThread;
	std::atomic<bool>             bMcpAbort{ false };
	std::uint16_t                 McpPort    = 0;
	bool                          bMcpStarted = false;
	bool                          bMcpContentPrepared = false;
	bool                          bMcpFinished = false;
	std::uint64_t                 McpPumped = 0;
	double                        McpStopServerMs = 0.0;
	constexpr std::uint64_t       KFrameMcpStart = 60; // after every legacy scripted check (scene/play/capture)

	// ── M3: the live MCP transports of this host (`--mcp-stdio` / `--mcp-port=N`) ────────────────
	//
	// They are started only now -- after the window, the device, the renderer, the kit and the scene are
	// up -- so the very first request a client sends is answered by a host that can already render.
	bool          bMcpStdioStarted = false;
	bool          bMcpTcpStarted   = false;
	std::uint16_t McpTcpBoundPort  = 0;
	if (bMcpStdio)
	{
		bMcpStdioStarted = Mcp->StartStdio();
		Checks.Expect(bMcpStdioStarted,
			"--mcp-stdio: IMCPService::StartStdio() started the stdin/stdout JSON-RPC transport");
		Checks.Expect(Mcp->GetTransportType() == Maho::EMCPTransportType::Stdio,
			"--mcp-stdio: the active transport reports EMCPTransportType::Stdio");
		if (bMcpStdioStarted)
		{
			std::fprintf(stderr, "[AgentHost] MCP_STDIO_READY\n");
			std::fflush(stderr);
		}
	}
	if (bMcpTcp)
	{
		const std::uint16_t RequestedPort =
			static_cast<std::uint16_t>((std::max)(0, (std::min)(RequestedMcpPort, 65535)));
		bMcpTcpStarted = Mcp->StartTcp(RequestedPort);
		Checks.Expect(bMcpTcpStarted,
			"--mcp-port: IMCPService::StartTcp() started the 127.0.0.1 JSON-RPC listener");
		McpTcpBoundPort = Mcp->GetBoundTcpPort();
		Checks.Expect(McpTcpBoundPort != 0, "--mcp-port: the listener reports a non-zero bound port");
		Checks.Expect(Mcp->GetTransportType() == Maho::EMCPTransportType::Tcp,
			"--mcp-port: the active transport reports EMCPTransportType::Tcp");
		if (McpTcpBoundPort != 0)
		{
			// THE handshake line: an external script parses exactly this to find the auto-assigned port.
			std::fprintf(stderr, "[AgentHost] MCP_TCP_READY port=%u\n",
				static_cast<unsigned>(McpTcpBoundPort));
			std::fflush(stderr);
		}
	}

	// The "render exactly one frame right now" hook `inspect.capture_frame` uses for arbitrary viewpoints.
	std::uint64_t        CaptureFramesRendered = 0;
	FRenderOneFrameContext RenderContext;
	RenderContext.Tasks    = Tasks;
	RenderContext.Clock    = Clock;
	RenderContext.World    = World;
	RenderContext.Render   = Render;
	RenderContext.Control  = &McpControl;
	RenderContext.Rendered = &CaptureFramesRendered;
	McpControl.RenderOneFrameFn        = &RenderOneFrameForCapture;
	McpControl.RenderOneFrameUserData  = &RenderContext;

	const bool bMcpAnyTransport = bMcpStdioStarted || bMcpTcpStarted;
	const char* const McpModeText =
		bMcpStdioStarted ? "stdio" : (bMcpTcpStarted ? "tcp" : "off");

	// A live transport answers requests; the internal `--test-mcp` matrix drives its own socket.
	const bool bMcpServing = bMcpAnyTransport || bTestMcp;

	// ── M3: the free-roam preview camera (real window only) ──────────────────────────────────────
	FPreviewCamera  PreviewCamera;
	std::array<bool, 256> PreviewKeyHeld{};
	std::uint32_t   PreviewMouseButtons = 0; // bit 0 = left, bit 1 = right, bit 2 = middle
	bool            bMcpExitArmed      = false;
	std::uint64_t   McpExitArmedFrame  = 0;

	while (!Runtime.IsExitRequested())
	{
		Clock->Tick();
		const std::uint64_t    Frame = Clock->GetFrameNumber();
		const Maho::FFrameAdvance Adv = Tasks->Advance(Frame);

		Platform->PollEvents(Frame);
		if (Platform->ShouldClose())
		{
			break;
		}

		// ── Input: ESC exits; a window resize is COALESCED into at most one swapchain rebuild; the
		//           real window's free camera consumes the rest (orbit / zoom / pan) ──────────────
		InputFrames.clear();
		Platform->ReadInputFrames(InputCursor, InputFrames);

		std::uint32_t LatestResizeWidth  = 0;
		std::uint32_t LatestResizeHeight = 0;
		bool          bResizeEventSeen   = false;
		bool          bOrbitDragMoved    = false;
		float         OrbitDeltaX        = 0.0f;
		float         OrbitDeltaY        = 0.0f;
		float         WheelSteps         = 0.0f;

		for (const Maho::FInputFrame& InputFrame : InputFrames)
		{
			for (const Maho::FInputEvent& Event : InputFrame.Events)
			{
				switch (Event.Type)
				{
				case Maho::EInputEventType::KeyDown:
					if (Event.KeyCode == KVkEscape)
					{
						Runtime.RequestExit();
					}
					if (Event.KeyCode < PreviewKeyHeld.size())
					{
						PreviewKeyHeld[Event.KeyCode] = true;
					}
					break;
				case Maho::EInputEventType::KeyUp:
					if (Event.KeyCode < PreviewKeyHeld.size())
					{
						PreviewKeyHeld[Event.KeyCode] = false;
					}
					break;
				case Maho::EInputEventType::MouseButtonDown:
					if (Event.Button < 32u)
					{
						PreviewMouseButtons |= (1u << Event.Button);
					}
					if (Event.Button == 1u) // right button: orbit drag begins
					{
						PreviewCamera.bOrbiting  = true;
						PreviewCamera.LastMouseX = Event.X;
						PreviewCamera.LastMouseY = Event.Y;
					}
					break;
				case Maho::EInputEventType::MouseButtonUp:
					if (Event.Button < 32u)
					{
						PreviewMouseButtons &= ~(1u << Event.Button);
					}
					if (Event.Button == 1u)
					{
						PreviewCamera.bOrbiting = false;
					}
					break;
				case Maho::EInputEventType::MouseMove:
					if (PreviewCamera.bOrbiting && (PreviewMouseButtons & (1u << 1u)) != 0u)
					{
						OrbitDeltaX += Event.X - PreviewCamera.LastMouseX;
						OrbitDeltaY += Event.Y - PreviewCamera.LastMouseY;
						if (Event.X != PreviewCamera.LastMouseX || Event.Y != PreviewCamera.LastMouseY)
						{
							bOrbitDragMoved = true;
						}
						PreviewCamera.LastMouseX = Event.X;
						PreviewCamera.LastMouseY = Event.Y;
					}
					break;
				case Maho::EInputEventType::MouseWheel:
					WheelSteps += Event.WheelDelta;
					break;
				case Maho::EInputEventType::WindowResize:
					bResizeEventSeen   = true;
					LatestResizeWidth  = static_cast<std::uint32_t>((std::max)(0.0f, Event.X));
					LatestResizeHeight = static_cast<std::uint32_t>((std::max)(0.0f, Event.Y));
					break;
				default:
					break;
				}
			}
		}

		// ── The free-roam preview camera: right-drag orbit + wheel zoom + WASD/QE pan ─────────────
		if (!bHeadless && CameraEntity.IsValid())
		{
			const float DeltaSeconds = static_cast<float>((std::max)(0.0, Clock->GetDeltaTime()));
			FPreviewCameraInput CameraInput;
			CameraInput.OrbitYaw   = bOrbitDragMoved ? OrbitDeltaX : 0.0f;
			CameraInput.OrbitPitch = bOrbitDragMoved ? OrbitDeltaY : 0.0f;
			CameraInput.ZoomSteps  = WheelSteps;

			// The pan basis is the camera's own look direction, so "W" always means "into the picture".
			const Maho::FTransformComponent* LivePose =
				World->GetComponent<Maho::FTransformComponent>(CameraEntity);
			const Maho::FCameraComponent* LiveLens =
				World->GetComponent<Maho::FCameraComponent>(CameraEntity);
			if (LivePose != nullptr && LiveLens != nullptr)
			{
				const auto Held = [&PreviewKeyHeld](std::uint32_t Key)
				{
					return PreviewKeyHeld[Key] ? 1.0f : 0.0f;
				};
				const float ForwardAxis = Held(KVkW) - Held(KVkS);
				const float RightAxis   = Held(KVkD) - Held(KVkA);
				const float UpAxis      = Held(KVkE) - Held(KVkQ);
				if (ForwardAxis != 0.0f || RightAxis != 0.0f || UpAxis != 0.0f)
				{
					const Maho::FVec3 Forward = (LiveLens->Target - LivePose->Position).Normalized();
					const Maho::FVec3 Right   = Forward.Cross(Maho::FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
					const Maho::FVec3 Up{ 0.0f, 1.0f, 0.0f };
					const Maho::FVec3 Move = Forward * ForwardAxis + Right * RightAxis + Up * UpAxis;
					if (Move.LengthSq() > 0.0f)
					{
						CameraInput.PanDelta = Move.Normalized() * (KCameraMoveSpeed * DeltaSeconds);
					}
				}
			}
			(void)PreviewCamera.Apply(*World, CameraEntity, CameraInput);
		}

		if (!RHI->IsHeadless() && bResizeEventSeen)
		{
			if (LatestResizeWidth != 0 && LatestResizeHeight != 0)
			{
				bWindowResizeSeen   = true;
				PendingResizeWidth  = LatestResizeWidth;
				PendingResizeHeight = LatestResizeHeight;
			}
			const Maho::FRHIExtent2D Current = RHI->GetSwapchainExtent();
			if (Current.Width != LatestResizeWidth || Current.Height != LatestResizeHeight)
			{
				(void)RHI->Resize(LatestResizeWidth, LatestResizeHeight);
			}
		}

		// ── The HUD is RE-DECLARED every frame (a declaration, not a draw call) ──────────────────
		if (Frame >= 2)
		{
			const double Delta = Clock->GetDeltaTime();
			(void)PublishGameHud(Delta > 0.0 ? 1.0 / Delta : 0.0,
				bPlayEntered && !bPlayVerified ? "PLAY" : "EDIT", McpModeText,
				Mcp->GetProcessedRequestCount());
		}

		// ── Scripted lifecycle: feature hot swap ────────────────────────────────────────────────
		if (bTestHotReload)
		{
			if (Frame == KFrameHotUnplugMesh && !bUnpluggedMesh)
			{
				bUnpluggedMesh = true;
				Tasks->Wait();
				Checks.Expect(Render->GetFeatureCount() == 4,
					"frame 10: RenderKit + MeshFeature + UIFeature + GPUDriven are registered");
				Checks.Expect(Runtime.GetModules().Uninstall("MeshFeature"),
					"frame 10: MeshFeature.dll uninstalled at runtime");
				Checks.Expect(!Runtime.GetModules().IsInstalled("MeshFeature"),
					"frame 10: the mesh feature module is gone from the module table");
				Checks.Expect(Render->GetFeatureCount() == 3,
					"frame 10: the renderer dropped the mesh feature immediately (RenderKit + UIFeature + "
					"GPUDriven stay)");
				// The GPU-Driven half of the hot-unplug contract: the `Gather` hook went with the DLL and
				// the plugin's instance table was cleared, so no ghost geometry keeps being drawn.
				Checks.Expect(GPUDrivenService != nullptr && GPUDrivenService->GetInstanceCount() == 0,
					"frame 10: GPUDriven's instance table was cleared by the unplugged feature");
				++ReloadCount;
			}
			else if (Frame == KFrameHotReplugMesh && bUnpluggedMesh && !bRepluggedMesh)
			{
				bRepluggedMesh = true;
				Tasks->Wait();
				Checks.Expect(Runtime.GetModules().Install("MeshFeature"),
					"frame 15: MeshFeature.dll reinstalled at runtime");
				Checks.Expect(Render->GetFeatureCount() == 4,
					"frame 15: the renderer re-adopted the mesh feature immediately");
				Checks.Expect(Render->GetCachedPipelineCount() >= 1,
					"frame 15: the 3D pipeline survived the reload (PSO cache hit)");
				bHotReloadVerified = true;
				++ReloadCount;
			}
		}

		// ── Real frame: ECS + snapshot + flat RDG + GPU submit ─────────────────────────────────
		Asset->PumpCompleted();

		if (bTestAssets && Frame == KFrameAssetQueueCheck)
		{
			Checks.Expect(Asset->GetState(PngAsset) != Maho::EAssetLoadState::Invalid,
				"frame 2: the PNG asset slot is live (queued or already decoded)");
		}
		else if (bTestAssets && Frame == KFrameAssetWait && !bAssetLoadsVerified)
		{
			bAssetLoadsVerified = true;
			Asset->WaitForAll();

			LoadedTexture = Kit->ResolveTextureAsset(PngAsset);
			LoadedMeshId  = Kit->ResolveMeshAsset(MeshAsset);
			Checks.Expect(LoadedTexture.IsValid(),
				"frame 6: RenderKit::ResolveTextureAsset produced the PNG's GPU mirror");
			Checks.Expect(LoadedMeshId != Maho::KInvalidMeshId && LoadedMeshId > 2u,
				"frame 6: RenderKit::ResolveMeshAsset produced a real MeshId (past the built-ins)");
			Checks.Expect(Asset->Get<Maho::FTexture2DAsset>(PngAsset) == nullptr
					&& Asset->Get<Maho::FStaticMeshAsset>(MeshAsset) == nullptr,
				"frame 6: both CPU payloads were RELEASED by the GPU upload");

			// ── `SpawnPrefabByGuid`: the streamed prefab becomes ECS entities ───────────────────
			if (bPrefabResolved && !bPrefabEntitiesCreated)
			{
				bPrefabEntitiesCreated = true;
				std::vector<Maho::FEntity> Spawned;
				const bool bSpawned = World->SpawnPrefabByGuid(ModelImport.PrefabGuid,
					Maho::FVec3{ 0.0f, 0.0f, 0.0f }, &Spawned);

				PrefabEntityCount = Spawned.size();
				Checks.Expect(bSpawned && PrefabEntityCount == 2u,
					"--test-assets: GameWorld->SpawnPrefabByGuid instantiated two ECS entities");
				if (PrefabEntityCount == 2u)
				{
					const Maho::FTransformComponent* ChildPose =
						World->GetComponent<Maho::FTransformComponent>(Spawned[1]);
					const Maho::FMeshRenderComponent* ChildMesh =
						World->GetComponent<Maho::FMeshRenderComponent>(Spawned[1]);
					Checks.Expect(ChildPose != nullptr
							&& std::fabs(ChildPose->Position.Y - 1.2f) <= 1e-3f
							&& std::fabs(ChildPose->Scale.X - 0.5f) <= 1e-3f,
						"--test-assets: SpawnPrefab composed the parent chain into a WORLD transform");
					Checks.Expect(ChildMesh != nullptr && ChildMesh->MeshId != Maho::KInvalidMeshId
							&& ChildMesh->AlbedoTexture.IsValid()
							&& ChildMesh->MeshAssetGuid.IsValid()
							&& ChildMesh->AlbedoAssetGuid.IsValid(),
						"--test-assets: SpawnPrefab resolved the .masset mesh + albedo GPU handles AND "
						"recorded the persistent asset guids a .mscene needs");
				}
			}
		}

		// ── The Lua behaviour script drives an ECS entity INSIDE the render loop ────────────────
		if (ActorScript.IsValid())
		{
			const std::array<Maho::FScriptValue, 1> ScriptArgs{
				Maho::FScriptValue::MakeDouble(Clock->GetDeltaTime())
			};
			const Maho::FScriptCallResult Driven = Script->CallMethod(ActorScript, "OnUpdate", ScriptArgs);
			if (Driven.bSucceeded)
			{
				++ScriptTickCount;
				ScriptLastValue = static_cast<float>(Driven.ReturnValue.AsNumber());
				ScriptElapsed += static_cast<float>(Clock->GetDeltaTime());
				const float ExpectedScriptY = ScriptActorBaseY + 1.2f * std::sin(2.5f * ScriptElapsed);

				const Maho::FTransformComponent* Transform =
					World->GetComponent<Maho::FTransformComponent>(ScriptActor);
				if (Transform != nullptr)
				{
					ScriptMaxDeviation =
						(std::max)(ScriptMaxDeviation, std::fabs(Transform->Position.Y - ScriptActorBaseY));
					if (!bScriptActorVerified && Frame >= KFrameScriptActorCheck
						&& !World->IsInPlayMode())
					{
						bScriptActorVerified = true;
						Checks.Expect(std::fabs(Transform->Position.Y - ScriptLastValue) < 1.0e-3f,
							"the scripted entity's Y equals the value the Lua chunk returned");
						Checks.Expect(std::fabs(Transform->Position.Y - ExpectedScriptY) < 2.0e-3f,
							"the scripted entity followed the sine of the ACCUMULATED script time");
					}
				}
			}
			else if (ScriptTickCount == 0)
			{
				std::fprintf(stderr, "[AgentHost] Lua Actor:OnUpdate failed: %s\n",
					Driven.ErrorMessage.c_str());
			}
		}

		// ── The frame's simulation delta: an armed `sim.step_frames` request pins it to `FixedStepDt` ─
		//
		// That is what makes a remote "step 3 frames at exactly 16 ms" request deterministic instead of
		// "whatever the wall clock happened to be" -- the host honours the control the tool wrote.
		const double SimulationDelta =
			(McpControl.PendingStepFrames > 0 && McpControl.FixedStepDt > 0.0) ? McpControl.FixedStepDt
																			  : Clock->GetDeltaTime();

		World->BuildFrame(*Tasks, Adv, SimulationDelta);
		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;

		// ── M2: the MCP FRAME SAFETY POINT ─────────────────────────────────────────────────────
		//
		// The task system has been waited, so this frame's ECS mutations and GPU submit are DONE: a
		// tool body may now create / destroy entities, enter play mode, load a `.mscene` or read the
		// frame back without racing anything. `LastRenderedSlot` is what `inspect.capture_frame` reads.
		McpControl.LastRenderedSlot = static_cast<std::size_t>(
			Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));

		if (bTestMcp)
		{
			if (!bMcpStarted && Frame >= KFrameMcpStart)
			{
				bMcpStarted = true;

				// The client's fixtures (a real .gltf + a real .png + a real .lua) are written HERE, on
				// the frame thread, because they go through the asset codecs like any other host work.
				const std::filesystem::path McpRoot        = TestRoot / "Mcp";
				const std::filesystem::path McpContentRoot = McpRoot / "Content";
				std::error_code             ContentError;
				std::filesystem::create_directories(McpContentRoot, ContentError);
				Checks.Expect(!ContentError && std::filesystem::is_directory(McpContentRoot, ContentError),
					"MCP: the client's content root (Saved/AgentHostTest/Mcp/Content) exists");

				const Maho::FTexture2DAsset Atlas = Maho::MakeCheckerTextureAsset(32, 32, 8);
				std::vector<std::byte>      AtlasPng;
				bMcpContentPrepared = Maho::GetStandardAssetCodecs()->EncodePngBytes(Atlas.Width,
						Atlas.Height, Atlas.Rgba8, AtlasPng)
					&& WriteTestGltf(McpRoot / "MahoMCP_Body.gltf", AtlasPng);
				if (bMcpContentPrepared)
				{
					std::ofstream PngFile(McpRoot / "MahoMCP_Atlas.png", std::ios::binary | std::ios::trunc);
					PngFile.write(reinterpret_cast<const char*>(AtlasPng.data()),
						static_cast<std::streamsize>(AtlasPng.size()));
					PngFile.close();
					std::ofstream LuaFile(McpRoot / "MahoMCP_probe.lua",
						std::ios::binary | std::ios::trunc);
					LuaFile << "-- M2 MCP probe: executed through script.reload_file\nreturn 21 * 2\n";
					LuaFile.close();
				}
				Checks.Expect(bMcpContentPrepared,
					"MCP: the client's .gltf / .png / .lua fixtures were written on the host side");

				McpPaths.GltfPath    = ToUtf8(McpRoot / "MahoMCP_Body.gltf");
				McpPaths.PngPath     = ToUtf8(McpRoot / "MahoMCP_Atlas.png");
				McpPaths.LuaPath     = ToUtf8(McpRoot / "MahoMCP_probe.lua");
				McpPaths.ContentDir  = ToUtf8(McpContentRoot);
				McpPaths.ScenePath   = ToUtf8(McpRoot / "MahoMCP_RoundTrip.mscene");
				McpPaths.CapturePath = ToUtf8(McpRoot / "MahoMCP_Capture.png");

				Checks.Expect(Mcp->StartTcp(0),
					"MCP: StartTcp(0) started the loopback server on an OS-assigned free port");
				McpPort = Mcp->GetBoundTcpPort();
				Checks.Expect(McpPort != 0, "MCP: the OS assigned a non-zero TCP port");
				Checks.Expect(Mcp->GetTransportType() == Maho::EMCPTransportType::Tcp,
					"MCP: the active transport reports EMCPTransportType::Tcp");
				Checks.Expect(Mcp->IsRunning(), "MCP: IMCPService::IsRunning() is true");

				McpClientThread = std::thread([McpPort, &McpPaths, &McpReport, &bMcpAbort]()
					{
						RunMcpTcpMatrix(McpPort, McpPaths, McpReport.ClientChecks, McpReport, bMcpAbort);
					});
			}

			if (bMcpStarted)
			{
				bMcpFinished = McpReport.bFinished.load();
			}
		}

		// A live `--mcp-stdio` / `--mcp-port` transport (or the internal matrix) is served EVERY frame.
		if (bMcpServing)
		{
			McpPumped += Mcp->PumpRequests(McpControl);
			if (McpControl.PendingStepFrames > 0)
			{
				--McpControl.PendingStepFrames;
			}
		}

		// `engine.shutdown` (either transport) or the `stdio` peer closing `stdin` asks for an exit. The
		// answer to that request is written by the transport thread, so the loop keeps running for a
		// couple of frames first: a client must always be able to READ the reply it just caused.
		if (McpControl.bExitRequested)
		{
			if (!bMcpExitArmed)
			{
				bMcpExitArmed     = true;
				McpExitArmedFrame = Frame;
			}
			else if (Frame >= McpExitArmedFrame + KMcpExitGraceFrames)
			{
				Runtime.RequestExit();
			}
		}

		// ── B4: real per-pass GPU milliseconds (a pure CPU copy of the previous round) ──────────
		{
			std::vector<Maho::FRDGPassGpuTiming> FrameTimings;
			if (Render->GetLastFrameGpuTimings(FrameTimings))
			{
				++GpuTimingFrames;
				double FrameTotalMs = 0.0;
				for (const Maho::FRDGPassGpuTiming& Timing : FrameTimings)
				{
					++GpuTimingPasses;
					if (Timing.PassName.empty() || !std::isfinite(Timing.DurationMs)
						|| Timing.DurationMs < 0.0)
					{
						bGpuTimingsWellFormed = false;
					}
					FrameTotalMs += Timing.DurationMs;
					GpuTimingsWorstPassMs = (std::max)(GpuTimingsWorstPassMs, Timing.DurationMs);
					if (Timing.PassName == "MeshFeature.DrawMeshes")
					{
						bSawMeshPassTiming        = true;
						bSawClassicMeshPassTiming = true;
					}
					else if (Timing.PassName == "GPUDriven.Draw.0")
					{
						// The DEFAULT pipeline: the 3D scene is drawn by the plugin's multi-draw, so the
						// classic per-object pass legitimately does not exist. Both names count as
						// "the frame's 3D pass" for the B4 ordering assertions below.
						bSawMeshPassTiming    = true;
						bSawGPUDrawPassTiming = true;
					}
					else if (Timing.PassName == "UIFeature.DrawUI")
					{
						bSawUiPassTiming = true;
					}
				}
				GpuTimingsTotalMs += FrameTotalMs;
			}
		}

		// The target-follow invariant on any normal windowed frame.
		if (!RHI->IsHeadless() && !bExtentInvariant && !bResizeEventSeen)
		{
			const Maho::FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
			if (SwapchainExtent.Width > 0 && SwapchainExtent.Height > 0)
			{
				bExtentInvariant = true;
				Checks.Expect(Kit->GetRenderExtent().Width == SwapchainExtent.Width
						&& Kit->GetRenderExtent().Height == SwapchainExtent.Height,
					"render targets match the live swapchain extent on a normal frame");
			}
		}

		if (PendingResizeWidth != 0 && PendingResizeHeight != 0)
		{
			const Maho::FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
			if (SwapchainExtent.Width == PendingResizeWidth
				&& SwapchainExtent.Height == PendingResizeHeight)
			{
				PendingResizeWidth  = 0;
				PendingResizeHeight = 0;
				Checks.Expect(Kit->GetRenderExtent().Width == SwapchainExtent.Width
						&& Kit->GetRenderExtent().Height == SwapchainExtent.Height,
					"an interactive window resize reached the RHI: the SCENE targets followed the new "
					"swapchain extent");
			}
		}

		// ── The async OBJ becomes a real entity once, at a frame boundary ──────────────────────
		if (bAssetLoadsVerified && !bAssetEntityCreated && LoadedTexture.IsValid()
			&& LoadedMeshId != Maho::KInvalidMeshId)
		{
			bAssetEntityCreated = true;

			Maho::FTransformComponent Transform;
			Transform.Position = Maho::FVec3{ 0.0f, 2.6f, 0.0f };
			Transform.Scale    = Maho::FVec3{ 1.6f, 1.6f, 1.6f };

			Maho::FMeshRenderComponent Mesh;
			Mesh.MeshId        = LoadedMeshId;
			Mesh.BaseColor     = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
			Mesh.AlbedoTexture = LoadedTexture; // the REAL PNG, sampled through the same Set 0 slot
			Mesh.bVisible      = true;

			AssetEntity = World->CreateEntity<Maho::FTransformComponent,
				Maho::FMeshRenderComponent>(Transform, Mesh);
			Checks.Expect(AssetEntity.IsValid(),
				"the .obj mesh became a live ECS entity (textured with the decoded PNG)");
		}

		if (bAssetEntityCreated && !bAssetDrawnSeen)
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			if (Snapshot)
			{
				for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
				{
					if (Primitive.MeshId == LoadedMeshId && Primitive.AlbedoTexture.IsValid())
					{
						bAssetDrawnSeen = true;
						Checks.Expect(Primitive.AlbedoTexture == LoadedTexture,
							"the decoded PNG reached the renderer through the SceneMirror snapshot");
						break;
					}
				}
			}
		}

		if (!bPrefabDrawnSeen && bPrefabEntitiesCreated && !PrefabMeshIds.empty())
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			if (Snapshot)
			{
				std::size_t DrawnPrefabPrimitives = 0;
				for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
				{
					for (const std::uint32_t PrefabMeshId : PrefabMeshIds)
					{
						if (Primitive.MeshId == PrefabMeshId)
						{
							++DrawnPrefabPrimitives;
							Checks.Expect(Primitive.AlbedoTexture.IsValid(),
								"a prefab primitive reached the renderer textured by its .masset material");
							break;
						}
					}
				}
				if (DrawnPrefabPrimitives >= 2u)
				{
					bPrefabDrawnSeen = true;
					Checks.Expect(DrawnPrefabPrimitives == 2u,
						"both prefab nodes are published as textured render primitives");
				}
			}
		}

		if (Frame == 4)
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			if (Snapshot)
			{
				SnapshotPrimitives = Snapshot->Primitives.size();
			}
			Checks.Expect(SnapshotPrimitives
				>= static_cast<std::uint64_t>(bEmptyScene ? 1 : RequestedObjects),
			"ISceneMirror published the host scene's primitives to the renderer");
		}

		// ── `--test-scene`: save the LIVE scene -> clear -> load -> byte-identical ──────────────
		if (bTestScene && Frame == KFrameSceneSave && !bSceneVerified)
		{
			SavedScenePath = ToUtf8(TestRoot / "AgentHostLive.mscene");

			std::string LiveJson;
			Checks.Expect(World->SaveSceneToString(LiveJson),
				"--test-scene: the LIVE 3D scene serialized to a `.mscene` document");
			Checks.Expect(LiveJson.find("FSceneDocument") != std::string::npos
					&& LiveJson.find("MeshAssetGuid") != std::string::npos,
				"--test-scene: the document names its schema and carries the persistent asset guids");
			Checks.Expect(LiveJson.find("AlbedoTexture") == std::string::npos,
				"--test-scene: no runtime device handle reached the file");
			Checks.Expect(World->SaveSceneFile(SavedScenePath)
					&& std::filesystem::exists(PathFromUtf8(SavedScenePath)),
				"--test-scene: the document was written to a physical `.mscene` file");

			const std::size_t LiveCount = World->GetEntityCount();
			World->Clear();
			Checks.Expect(World->GetEntityCount() == 0u, "--test-scene: the world was cleared");

			Checks.Expect(World->LoadSceneFile(SavedScenePath),
				"--test-scene: the `.mscene` file was read back and applied");
			Checks.Expect(World->GetEntityCount() == LiveCount,
				"--test-scene: every entity of the running 3D scene came back");

			std::string RestoredJson;
			Checks.Expect(World->SaveSceneToString(RestoredJson) && RestoredJson == LiveJson,
				"--test-scene: HARD: the restored scene serializes BIT-IDENTICALLY to the saved one");
			bSceneVerified = true;
		}
		if (bTestScene && Frame == KFrameSceneLoaded && bSceneVerified)
		{
			const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
				Mirror->AcquireLatestSnapshot();
			Checks.Expect(Snapshot != nullptr && !Snapshot->Primitives.empty(),
				"--test-scene: the RESTORED scene is being published to the renderer again");
		}

		// ── `--test-playmode`: clone, mutate, roll back ────────────────────────────────────────
		if (bTestPlayMode && Frame == KFramePlayEnter && !bPlayEntered)
		{
			bPlayEntered = true;
			Checks.Expect(World->SaveSceneToString(PrePlayJson),
				"--test-playmode: the edit state was serialized before play mode");

			Checks.Expect(World->EnterPlayMode() && World->IsInPlayMode(),
				"--test-playmode: EnterPlayMode switched to the isolated 'PlayWorld'");
			Checks.Expect(Runtime.GetModules().IsInstalled("ECS") && World->GetRegistry() != nullptr
					&& World->GetRegistry()->GetName() == "PlayWorld",
				"--test-playmode: 'PlayWorld' is the active container");
		}
		else if (bTestPlayMode && Frame == KFramePlayMutated && bPlayEntered && !bPlayMutated)
		{
			bPlayMutated = true;
			std::size_t Moved = 0;
			(void)World->Query().WithAll<Maho::FTransformComponent>().ForEach(
				[&Moved](Maho::FEntity Entity, Maho::FTransformComponent& Transform)
				{
					(void)Entity;
					Transform.Position.Y += 50.0f;
					++Moved;
				});
			Checks.Expect(Moved > 0u, "--test-playmode: gameplay moved the play world's entities");

			for (int Index = 0; Index < 4; ++Index)
			{
				Maho::FTransformComponent Spawned;
				Spawned.Position = Maho::FVec3{ static_cast<float>(Index) * 2.0f, 9.0f, 0.0f };
				(void)World->CreateEntity<Maho::FTransformComponent>(Spawned);
			}
			Checks.Expect(World->GetEntityCount() > 0u && World->IsInPlayMode(),
				"--test-playmode: gameplay spawned entities in the play world");
		}
		else if (bTestPlayMode && Frame == KFramePlayExit && bPlayMutated && !bPlayVerified)
		{
			bPlayVerified = true;
			Checks.Expect(World->ExitPlayMode() && !World->IsInPlayMode(),
				"--test-playmode: ExitPlayMode left play mode");
			Checks.Expect(World->GetRegistry() == World->GetDefaultRegistry(),
				"--test-playmode: the active container is the edit state again");

			std::string AfterPlayJson;
			Checks.Expect(World->SaveSceneToString(AfterPlayJson),
				"--test-playmode: the edit state still serializes after play mode");
			Checks.Expect(AfterPlayJson == PrePlayJson,
				"--test-playmode: HARD: every entity and component value is BIT-IDENTICAL to the "
				"pre-play scene (play mode wrote nothing back)");
		}

		// ── `--test-capture`: the AI EYE ───────────────────────────────────────────────────────
		//
		// The capture frame is `KFrameCapture` UNLESS the hot-reload script is also enabled: that script
		// unplugs `MeshFeature` at frame 10 and replugs it at 15, so frame 11 would capture a frame with no
		// mesh feature registered at all (a flat backdrop, which is exactly what the assertions below
		// reject). It therefore waits one frame past the replug, so both scripts keep their own contract.
		const std::uint64_t CaptureFrame = bTestHotReload ? (KFrameHotReplugMesh + 1u) : KFrameCapture;
		if (bTestCapture && Frame == CaptureFrame && !bCaptureVerified)
		{
			bCaptureVerified = true;
			const std::size_t CaptureSlot =
				static_cast<std::size_t>(Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));

			CapturePath = ToUtf8(TestRoot / "AgentHostCapture.png");
			std::error_code ErrorCode;
			(void)std::filesystem::remove(PathFromUtf8(CapturePath), ErrorCode);

			Checks.Expect(Kit->CaptureFrameToPng(CaptureSlot, CapturePath),
				"--test-capture: RenderKit::CaptureFrameToPng wrote a PNG");
			const auto CaptureBytes = std::filesystem::exists(PathFromUtf8(CapturePath), ErrorCode)
				? std::filesystem::file_size(PathFromUtf8(CapturePath), ErrorCode)
				: 0ull;
			Checks.Expect(!ErrorCode && CaptureBytes > 1000ull,
				"--test-capture: the PNG file exists and is a real image (not an empty stub)");

			// Decode it back: a capture that only CLAIMS to have written pixels is worthless to an agent.
			const std::string      PngText = ReadTextFile(CapturePath);
			std::vector<std::byte> PngBytes(PngText.size());
			if (!PngBytes.empty())
			{
				std::memcpy(PngBytes.data(), PngText.data(), PngText.size());
			}

			std::uint32_t          DecodedWidth  = 0;
			std::uint32_t          DecodedHeight = 0;
			std::vector<std::byte> DecodedRgba;
			Checks.Expect(Maho::GetStandardAssetCodecs()->DecodeImageBytes(PngBytes, DecodedWidth,
					DecodedHeight, DecodedRgba),
				"--test-capture: StandardAssets->DecodeImageBytes read the PNG back");
			Checks.Expect(DecodedWidth > 0 && DecodedHeight > 0
					&& DecodedRgba.size() == static_cast<std::size_t>(DecodedWidth) * DecodedHeight * 4u,
				"--test-capture: the decoded image is a tightly packed RGBA8 buffer");

			const Maho::FRHIExtent2D RenderExtent = Kit->GetRenderExtent();
			Checks.Expect(DecodedWidth == RenderExtent.Width && DecodedHeight == RenderExtent.Height,
				"--test-capture: the PNG's extent is exactly the render target's extent");

			const FCaptureStats Stats = AnalyzeCapture(DecodedRgba, DecodedWidth, DecodedHeight);
			CaptureWidth       = DecodedWidth;
			CaptureHeight      = DecodedHeight;
			CaptureDistinct    = Stats.DistinctColors;
			CaptureNonBlack    = Stats.NonBlackPixels;
			CaptureNonBackdrop = Stats.NonBackgroundPixels;

			Checks.Expect(Stats.DistinctColors > 100u,
				"--test-capture: HARD: the captured frame has more than 100 distinct colours "
				"(it is a rendered scene, not a flat fill)");
			Checks.Expect(Stats.MaxLuminance > 16u,
				"--test-capture: HARD: the captured frame is not all black");
			Checks.Expect(Stats.NonBackgroundPixels > 1000u,
				"--test-capture: HARD: the frame contains geometry over the backdrop (a non-background "
				"pixel count in the thousands)");

			// The VFS branch of the same call: a `"/..."` destination goes through `IVirtualFileSystem`.
			if (Maho::IPaths* Paths = Maho::GetPaths())
			{
				const Maho::FVFSMountHandle Mount =
					Vfs->MountPhysical("/", ToUtf8(Paths->GetExecutableDir()), 0, false);
				CaptureMount = Mount;
				if (Mount.IsValid())
				{
					const bool bVfsWritten =
						Kit->CaptureFrameToPng(CaptureSlot, "/Saved/AgentHostTest/AgentHostCaptureVfs.png");
					bCaptureVfsVerified = bVfsWritten
						&& Vfs->Exists("/Saved/AgentHostTest/AgentHostCaptureVfs.png");
					Checks.Expect(bCaptureVfsVerified,
						"--test-capture: the same frame was also written through a VFS '/...' path");
					(void)Vfs->Unmount(Mount);
					CaptureMount = {};
				}
			}
		}

		// ── Scripted window lifecycle: minimize keeps rendering, restore follows the swapchain ──
		if (bTestResize && !RHI->IsHeadless())
		{
			if (Frame == KFrameResizeMinimize)
			{
				Checks.Expect(RHI->Resize(0, 0), "Resize(0,0) released the swapchain (minimized)");
				Checks.Expect(RHI->GetSwapchainExtent().Width == 0
						&& RHI->GetSwapchainExtent().Height == 0,
					"minimized swapchain reports a 0x0 extent");
			}
			else if (Frame == KFrameResizeMinimized && !bMinimizedVerified)
			{
				bMinimizedVerified = true;
				Checks.Expect(Kit->GetRenderExtent().Width > 0 && Kit->GetRenderExtent().Height > 0,
					"a minimized window keeps rendering into the retained off-screen targets");
			}
			else if (Frame == KFrameResizeRestore)
			{
				Checks.Expect(RHI->Resize(1280, 720), "Resize(1280,720) rebuilt the swapchain");
			}
			else if (Frame == KFrameResizeRestored && !bResizeVerified)
			{
				bResizeVerified = true;
				const Maho::FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
				const Maho::FRHIExtent2D SceneExtent     = Kit->GetRenderExtent();
				Checks.Expect(SceneExtent.Width == SwapchainExtent.Width
						&& SceneExtent.Height == SwapchainExtent.Height,
					"the SCENE targets follow the live swapchain extent after the restore");
			}
		}

		// The `--frames=N` budget is a BUDGET, not a hard wall for `--test-mcp`: the client's round trips
// are frame-paced, so the loop keeps going while the matrix is still running -- bounded by a hard
// grace window, so a wedged client can never hang the process.
		const bool bMcpStillRunning = bTestMcp && bMcpStarted && !bMcpFinished;
		if (Runtime.IsExitRequested())
		{
			break;
		}
		if (MaxFrames > 0 && Frame >= MaxFrames + 3000)
		{
			break; // the 3000-frame grace expired: never hang, even if the client is wedged
		}
		if (MaxFrames > 0 && Frame >= MaxFrames && !bMcpStillRunning)
		{
			break;
		}
	}

	// ── M2/M3: join the MCP client, then serve the LAST answer and measure StopServer() ──────────
	//
	// The client thread keeps its OWN check tracker, so the two threads never increment one counter
	// concurrently; the merge below happens strictly after the join.
	if (McpClientThread.joinable())
	{
		bMcpAbort.store(true);
		McpClientThread.join();
	}

	// An interactive session (`--mcp-stdio` / `--mcp-port`) ends here: the reply to `engine.shutdown` (or
	// the last answer before an EOF) is still sitting in the transport, so `StopServer()` is what flushes
	// it to the socket and then joins the threads -- the client always sees the reply it caused.
	if (bMcpAnyTransport && Mcp != nullptr)
	{
		const auto InteractiveStopBegin = std::chrono::steady_clock::now();
		Mcp->StopServer();
		const auto InteractiveStopEnd = std::chrono::steady_clock::now();
		McpStopServerMs =
			std::chrono::duration<double, std::milli>(InteractiveStopEnd - InteractiveStopBegin).count();
		Checks.Expect(!Mcp->IsRunning(), "MCP: the live transport stopped on exit (no orphan thread)");
		Checks.Expect(Mcp->GetTransportType() == Maho::EMCPTransportType::None,
			"MCP: the transport type is None after the final StopServer()");
		Checks.Expect(McpStopServerMs < 100.0,
			"MCP: StopServer() of the live transport returned in < 100 ms");
	}

	if (bTestMcp && Mcp != nullptr)
	{
		Checks.Checks   += McpReport.ClientChecks.Checks;
		Checks.Failures += McpReport.ClientChecks.Failures;

		Checks.Expect(McpReport.bFinished.load(),
			"MCP: the whole TCP client matrix ran to completion");
		Checks.Expect(McpReport.ToolCount >= 26,
			"MCP: tools/list advertised all 26 tools over the wire");
		Checks.Expect(McpReport.ResourceCount == 6,
			"MCP: resources/list advertised exactly six resources");
		Checks.Expect(McpReport.RequestsSent >= 40,
			"MCP: the client sent the full matrix (40+ JSON-RPC frames) over the real socket");
		Checks.Expect(McpPumped >= 40,
			"MCP: PumpRequests() executed every request at the frame safety point");
		Checks.Expect(Mcp->GetProcessedRequestCount() >= 40,
			"MCP: GetProcessedRequestCount() counts the whole matrix");

		const auto StopBegin = std::chrono::steady_clock::now();
		Mcp->StopServer();
		const auto StopEnd = std::chrono::steady_clock::now();
		McpStopServerMs =
			std::chrono::duration<double, std::milli>(StopEnd - StopBegin).count();

		Checks.Expect(McpStopServerMs < 100.0,
			"MCP: StopServer() closed the listener + the client socket and joined its threads in < 100 ms");
		Checks.Expect(!Mcp->IsRunning(), "MCP: IsRunning() is false after StopServer()");
		Checks.Expect(Mcp->GetTransportType() == Maho::EMCPTransportType::None,
			"MCP: the transport type is None after StopServer()");
		Checks.Expect(Mcp->GetBoundTcpPort() == 0, "MCP: the bound port was released");

		// The THIRD transport form: `ProcessJsonRpc` (in-process, zero socket). A notification has no
		// id and must answer nothing; a request must answer exactly like the wire path does.
		Maho::FMCPFrameControl DirectControl;
		const std::string      NotificationResponse = Mcp->ProcessJsonRpc(
			R"({"jsonrpc":"2.0","method":"notifications/initialized"})", DirectControl);
		Checks.Expect(NotificationResponse.empty(),
			"MCP/direct: ProcessJsonRpc answers NOTHING for a notification");

		const std::string DirectInit = Mcp->ProcessJsonRpc(
			R"({"jsonrpc":"2.0","id":4242,"method":"initialize","params":{}})", DirectControl);
		Checks.Expect(DirectInit.find("\"id\":4242") != std::string::npos
				&& DirectInit.find("2024-11-05") != std::string::npos,
			"MCP/direct: ProcessJsonRpc served 'initialize' in-process (the third transport)");

		const std::string DirectTools = Mcp->ProcessJsonRpc(
			R"({"jsonrpc":"2.0","id":4243,"method":"tools/list","params":{}})", DirectControl);
		Checks.Expect(DirectTools.find("\"name\":\"history.undo\"") != std::string::npos,
			"MCP/direct: ProcessJsonRpc served 'tools/list' in-process");

		const std::string DirectParseError = Mcp->ProcessJsonRpc("{ broken", DirectControl);
		Checks.Expect(DirectParseError.find("-32700") != std::string::npos,
			"MCP/direct: a malformed frame is answered with -32700 in-process too");

		// The 26th tool: `engine.shutdown` writes the HOST's exit flag and nothing else. Exercised on a
		// THROWAWAY control here, so the process keeps running (the external smoke test is what ends a
		// real session with it).
		Maho::FMCPFrameControl ShutdownControl;
		const std::string      ShutdownResponse = Mcp->ProcessJsonRpc(
			R"({"jsonrpc":"2.0","id":4244,"method":"tools/call","params":{"name":"engine.shutdown","arguments":{}}})",
			ShutdownControl);
		Checks.Expect(ShutdownResponse.find("shuttingDown") != std::string::npos
				&& ShutdownResponse.find("isError") != std::string::npos,
			"MCP/direct: engine.shutdown answered { shuttingDown: true }");
		Checks.Expect(ShutdownControl.bExitRequested,
			"MCP/direct: HARD: engine.shutdown armed FMCPFrameControl::bExitRequested");
		Checks.Expect(!DirectControl.bExitRequested,
			"MCP/direct: no earlier request had armed an exit (the flag belongs to engine.shutdown)");

		const auto SecondStopBegin = std::chrono::steady_clock::now();
		Mcp->StopServer();
		const auto SecondStopEnd = std::chrono::steady_clock::now();
		Checks.Expect(std::chrono::duration<double, std::milli>(SecondStopEnd - SecondStopBegin).count()
				< 100.0,
			"MCP: a second StopServer() is instantaneous (idempotent)");
	}

	// ── Trace export (before any teardown so every node of the run is present) ────────────────────
	std::size_t TraceEventCount = 0;
	[[maybe_unused]] std::size_t TraceEdgeCount = 0;

#if MAHO_WITH_TRACE
	{
		Maho::FTaskTrace& Trace = Maho::GetTaskTrace();
		Trace.SetEnabled(false);
		TraceEventCount = Trace.RecordedEventCount();
		TraceEdgeCount  = Trace.RecordedEdgeCount();

		if (!TracePath.empty())
		{
			Checks.Expect(TraceEventCount > 0, "FTaskTrace recorded execution spans");
			Checks.Expect(TraceEdgeCount > 0, "FTaskTrace recorded dependency edges");
			Checks.Expect(Trace.WriteChromeTraceFile(TracePath), "Chrome Trace JSON written");

			const std::string Json = ReadTextFile(TracePath);
			Checks.Expect(!Json.empty(), "exported trace file is non-empty");
			Checks.Expect(Json.find("\"traceEvents\"") != std::string::npos,
				"exported trace is a Chrome Trace JSON document");
			Checks.Expect(Json.find("Motion.Integrate") != std::string::npos,
				"trace contains the ECS fluent-query node (Motion.Integrate)");
			Checks.Expect(Json.find("SceneMirror.PublishSnapshot") != std::string::npos,
				"trace contains the snapshot publish node (SceneMirror.PublishSnapshot)");
			Checks.Expect(Json.find("Render.SceneClearPass") != std::string::npos,
				"trace contains the scene clear node (Render.SceneClearPass)");
			// Exactly one of the two legal 3D identities must be present: the plugin's multi-draw on the
			// default pipeline, or the classic per-object pass on the fallback. Which one is expected is a
			// property of the configuration, not of the frame.
			const bool bGPUDrawnTrace = Json.find("GPUDriven.Draw.0") != std::string::npos;
			const bool bClassicTrace  = Json.find("MeshFeature.DrawMeshes") != std::string::npos;
			Checks.Expect(bExpectGPUDriven ? bGPUDrawnTrace : bClassicTrace,
				bExpectGPUDriven
					? "trace contains the RDG 3D node GPUDriven.Draw.0 (the default NanoMesh + multi-draw "
					  "pipeline)"
					: "trace contains the RDG 3D node MeshFeature.DrawMeshes (the classic fallback)");
			Checks.Expect(Json.find("UIFeature.DrawUI") != std::string::npos,
				"trace contains the game UI pass (UIFeature.DrawUI -> GameCompositeColor)");
			Checks.Expect(Json.find("Render.PresentPass") != std::string::npos,
				"trace contains the RDG present node (Render.PresentPass)");
			Checks.Expect(Json.find("Render.SubmitFrame") != std::string::npos,
				"trace contains the RHI submit node (Render.SubmitFrame)");

			// ── HARD ORDER ASSERTION (anti-regression) ────────────────────────────────────────────
			// The names above can ALL be present while the frame is drawn in the wrong order -- that is
			// exactly the bug this guards: `UIFeature` registered before the 3D pass, so its composite
			// sampled a 3D target that had only been CLEARED. The exported events are emitted in the
			// order the spans CLOSED, so a single pass over them is enough: every `UIFeature.DrawUI`
			// must be preceded by at least one 3D span (`GPUDriven.Draw.0` on the default pipeline,
			// `MeshFeature.DrawMeshes` on the fallback) since the previous UI span.
			const FSpanOrderResult Order = AnalyzeSpanOrder(Json);
			Checks.Expect(Order.MeshSpans > 0 && Order.UiSpans > 0,
				"HARD ORDER: both the 3D pass and the UI pass were recorded");
			Checks.Expect(static_cast<std::uint64_t>(Order.UiSpans) * 2u >= FrameCount,
				"HARD ORDER: at least half of the run's frames carry both passes (order observable)");

			// A UI span with NO preceding 3D span is only ever legitimate when the 3D pass did not exist
			// that frame at all -- which is exactly what `--test-hotreload` creates while `MeshFeature`
			// is unplugged. Every other case is a REORDERING, i.e. the regression this guards.
			const std::size_t MissingMeshPasses =
				(Order.UiSpans > Order.MeshSpans) ? (Order.UiSpans - Order.MeshSpans) : 0;
			if (bTestHotReload)
			{
				Checks.Expect(Order.Violations == MissingMeshPasses,
					"HARD ORDER: every UI pass without a preceding 3D pass is a frame where the 3D "
					"renderer was unplugged -- never a reordering");
			}
			else
			{
				Checks.Expect(Order.MeshSpans >= Order.UiSpans && Order.Violations == 0,
					"HARD ORDER: the 3D pass (GPUDriven.Draw.0 / MeshFeature.DrawMeshes) starts strictly "
					"BEFORE UIFeature.DrawUI in every frame (the UI composite samples an already-drawn 3D "
					"target)");
			}
		}
	}
#else
	(void)TracePath;
	if (!TracePath.empty())
	{
		PrintHostDiagnostic(bStdoutIsProtocol,
			"[AgentHost] --dump-trace ignored: MAHO_WITH_TRACE == 0 in this build\n");
	}
#endif

	// ── Frame-loop assertions ─────────────────────────────────────────────────────────────────────
	Checks.Expect(FrameCount > 0, "the frame loop executed at least one frame");
	Checks.Expect(UI->GetViewCount() == 1, "UI: the Game.Hud view survived the whole run");
	if (bScriptEnabled)
	{
		Checks.Expect(ScriptTickCount >= 3, "--script: the Lua Actor:OnUpdate was driven once per frame");
		Checks.Expect(ScriptMaxDeviation > 0.05f,
			"--script: the scripted ECS entity really left its spawn height");
		Checks.Expect(ScriptLastValue > ScriptActorBaseY - 1.25f
				&& ScriptLastValue < ScriptActorBaseY + 1.25f,
			"--script: the last Lua position stayed inside the declared sine amplitude");
		if (FrameCount > KFrameScriptActorCheck)
		{
			Checks.Expect(bScriptActorVerified,
				"--script: the mid-run assertion fired (the ECS Y equaled the Lua return value)");
		}
		Checks.Expect(Script->GetLoadedModuleCount() == 1,
			"--script: exactly one module handle is live at the end of the run");
	}
	else
	{
		Checks.Expect(Script->GetLoadedModuleCount() == 0,
			"--empty-scene: no behaviour script was loaded (the agent owns the whole scene graph)");
		Checks.Expect(ObjectCount == 0 && World->GetEntityCount() > 0u,
			"--empty-scene: the demo object loop never ran (the scene is whatever the agent built)");
	}

	Checks.Expect(GpuTimingFrames > 0 && GpuTimingPasses >= GpuTimingFrames,
		"B4: GetLastFrameGpuTimings returned a non-empty per-frame pass list");
	Checks.Expect(bGpuTimingsWellFormed,
		"B4: every pass timing has a name and a finite, non-negative duration");
	// The frame's 3D pass now has TWO legal identities and exactly one of them runs: `GPUDriven.Draw.0` on
	// the DEFAULT `NanoMesh + GPUDriven` pipeline, and `MeshFeature.DrawMeshes` on the classic fallback
	// (`r.GPUDriven.Instances = 0` / `MAHO_GPU_DRIVEN=0`, or no `GPUDriven.dll`). Asserting only the
	// classic name is what this host used to do, which made "the plugin owns the frame" a silent pass.
	Checks.Expect(bSawMeshPassTiming,
		"B4: the timings contain the frame's 3D pass (GPUDriven.Draw.0 by default, or "
		"MeshFeature.DrawMeshes on the classic fallback)");
	Checks.Expect(bSawUiPassTiming, "B4: the timings contain UIFeature.DrawUI");
	Checks.Expect(std::isfinite(GpuTimingsTotalMs) && GpuTimingsWorstPassMs < 1000.0,
		"B4: the accumulated GPU time is finite and a single pass stayed below one second");

	// ── POSITIVE: NanoMesh + GPUDriven really took the 3D pipeline ──────────────────────────────────
	//
	// No environment variable, no CVar: this run uses the DEFAULT. The two services are installed, the
	// plugin published a non-empty instance table (so the scene is genuinely drawn by the multi-draw), and
	// it holds at least three CLUSTER RANGES -- one range per cluster, so three ranges cannot come from a
	// single hard-coded cube: the server really cooked several different meshes through `NanoMesh`.
	if (ObjectCount > 0)
	{
		if (bExpectGPUDriven)
		{
			Checks.Expect(bSawGPUDrawPassTiming,
				"B4/POSITIVE: the 3D pass IS GPUDriven.Draw.0 -- the default pipeline took the frame (no "
				"environment variable, no CVar override)");
			Checks.Expect(!bSawClassicMeshPassTiming,
				"B4/POSITIVE: the classic per-object pass did NOT run alongside the multi-draw");
			Checks.Expect(GPUDrivenService->IsInitialized(),
				"POSITIVE: GPUDriven is initialized and owns the resident GPU scene");
			Checks.Expect(GPUDrivenService->GetLastFrameStats().Instances > 0,
				"POSITIVE: GPUDriven published instances -- the scene is drawn by the multi-draw, not "
				"dropped");
			Checks.Expect(GPUDrivenService->GetMeshRangeCount() >= 3,
				"POSITIVE: GPUDriven holds >= 3 cluster ranges -- several REAL meshes were cooked and "
				"registered through NanoMesh (no hard-coded cube)");
			Checks.Expect(Nano != nullptr, "POSITIVE: NanoMesh.dll is installed (the Cluster-LOD cook)");
			if (Nano != nullptr && Kit != nullptr)
			{
				const std::shared_ptr<const Maho::FNanoMeshAsset> CubeAsset = Kit->GetMeshNanoAsset(0);
				const std::shared_ptr<const Maho::FNanoMeshAsset> PlaneAsset = Kit->GetMeshNanoAsset(1);
				Checks.Expect(CubeAsset != nullptr && CubeAsset->IsValid(),
					"POSITIVE: RenderKit::GetMeshNanoAsset(0) answered the Cube's Cluster-LOD asset");
				Checks.Expect(PlaneAsset != nullptr && PlaneAsset->IsValid(),
					"POSITIVE: RenderKit::GetMeshNanoAsset(1) answered the Plane's Cluster-LOD asset (the "
					"checkerboard ground is a real mesh, not the fallback cube)");
			}
		}
		else
		{
			// `MAHO_GPU_DRIVEN=0`: the classic path owns the frame, so the mirror image is asserted.
			Checks.Expect(!bSawGPUDrawPassTiming && GPUDrivenService->GetInstanceCount() == 0,
				"A/B fallback: the plugin drew nothing and was handed no instance -- MeshFeature's own "
				"pass owns the frame");
			Checks.Expect(Kit != nullptr && Kit->GetMeshNanoAsset(0) != nullptr,
				"A/B fallback: the Cluster-LOD assets are still cooked (the switch changes the DRAW, not "
				"the asset chain)");
		}
	}

	if (bTestHotReload)
	{
		Checks.Expect(bHotReloadVerified && ReloadCount >= 2,
			"--test-hotreload unplugged and re-plugged MeshFeature live");
		Checks.Expect(Render->GetFeatureCount() == 4,
			"RenderKit, MeshFeature and UIFeature are all registered after the hot reload");
	}
	if (bTestResize && !RHI->IsHeadless())
	{
		Checks.Expect(bResizeVerified && bMinimizedVerified,
			"--test-resize verified the scene target rebuild (minimize + restore)");
	}
	if (bTestAssets)
	{
		Checks.Expect(bAssetLoadsVerified && bAssetEntityCreated,
			"--test-assets completed the async PNG + OBJ round trip and drew the result");
		Checks.Expect(bAssetDrawnSeen,
			"--test-assets: the .obj entity with the decoded PNG albedo was published and drawn");
		Checks.Expect(ModelImport.bSucceeded && ImageImport.bSucceeded
				&& ScannedMassetCount == 5u + ModelImport.MaterialGuids.size(),
			"--test-assets: the .gltf + .tga became a fully indexed .masset asset group");
		Checks.Expect(PrefabRequest.IsValid() && bPrefabResolved && bPrefabEntitiesCreated
				&& PrefabEntityCount == 2u,
			"--test-assets: the streamed prefab was instantiated as two entities by GUID");
		Checks.Expect(bPrefabDrawnSeen,
			"--test-assets: both prefab entities reached the renderer with their .masset texture");
	}
	if (bTestScene)
	{
		Checks.Expect(bSceneVerified,
			"--test-scene: save -> clear -> load restored the live 3D scene byte for byte");
	}
	if (bTestPlayMode)
	{
		Checks.Expect(bPlayEntered && bPlayMutated && bPlayVerified,
			"--test-playmode: EnterPlayMode -> mutate -> ExitPlayMode completed");
		Checks.Expect(!World->IsInPlayMode(),
			"--test-playmode: the run ended OUT of play mode");
	}
	if (bTestCapture)
	{
		Checks.Expect(bCaptureVerified && CaptureDistinct > 100u && CaptureNonBlack > 0u
				&& CaptureNonBackdrop > 1000u,
			"--test-capture: the captured PNG is a real, non-black, non-flat rendered frame");
		Checks.Expect(bCaptureVfsVerified,
			"--test-capture: the VFS '/...' destination branch also produced a file");
	}

	// ── Teardown (assets -> renderer -> device -> plugins) ────────────────────────────────────────
	Tasks->Wait();

	const std::size_t FinalFeatureCount = Render->GetFeatureCount();
	const std::size_t FinalAssetCount   = Asset->GetAssetCount();

	// Every extent is snapshotted BEFORE the modules are unloaded: reading it through `Kit` / `RHI` /
	// `Platform` after `Runtime.Shutdown()` would dereference an unmapped DLL.
	const Maho::FRHIExtent2D FinalWindowExtent{ Platform->GetWidth(), Platform->GetHeight() };
	const Maho::FRHIExtent2D FinalSwapchainExtent = RHI->GetSwapchainExtent();
	const Maho::FRHIExtent2D FinalRenderExtent    = Kit->GetRenderExtent();
	(void)FinalAssetCount;

	Checks.Expect(UI->UnregisterView(KGameHudViewId), "the host unregistered its Game HUD view");
	Checks.Expect(UI->GetViewCount() == 0, "the UI registry is empty at shutdown");

	const std::size_t MirrorsBeforeShutdown = Kit->GetMirroredAssetCount();
	Asset->Shutdown();
	Checks.Expect(Asset->GetAssetCount() == 0,
		"IAssetService::Shutdown released every payload and every slot (no GPU object involved)");
	Checks.Expect(Kit->GetMirroredAssetCount() == MirrorsBeforeShutdown,
		"the GPU mirrors outlive the CPU payloads they were built from (Asset -> RenderKit direction)");
	(void)FinalAssetCount;

	Kit->Shutdown();
	Checks.Expect(!Kit->IsInitialized(), "render kit shut down");
	Checks.Expect(Kit->GetMirroredAssetCount() == 0,
		"RenderKit::Shutdown destroyed every asset GPU mirror it owned");

	Render->Shutdown();
	Checks.Expect(!Render->IsInitialized(), "renderer shut down");

	RHI->WaitIdle();
	RHI->ShutdownDevice();

	// The script-owned state is dropped BEFORE the modules whose code it can reach.
	if (bScriptEnabled)
	{
		Checks.Expect(Script->ReleaseModule(ActorScript),
			"the Lua behaviour module was released before the backend unloaded");
	}
	Script->UnregisterNativeModule("Game");
	Checks.Expect(Script->GetNativeFunctionCount() == 0,
		"the Game bridge was unregistered (no callable outlives GameWorld.dll)");

	const std::uint64_t ValidationErrors   = RHI->GetValidationErrorCount();
	const std::uint64_t ValidationWarnings = RHI->GetValidationWarningCount();
	Checks.Expect(ValidationErrors == 0, "Vulkan validation reported 0 errors");
#if MAHO_DO_CHECK
	Checks.Expect(ValidationWarnings == 0, "Vulkan validation reported 0 warnings");
#endif

	Runtime.Shutdown();
	Checks.Expect(Runtime.GetModules().InstalledCount() == 0,
		"every plugin uninstalled cleanly (InstalledCount == 0)");
	Checks.Expect(Maho::GetRenderService() == nullptr && Maho::GetGameWorld() == nullptr
			&& Maho::GetECSService() == nullptr && Maho::GetUIService() == nullptr
			&& Maho::GetAssetService() == nullptr && Maho::GetScriptService() == nullptr
			&& Maho::GetArchiveService() == nullptr,
		"renderer, world + ECS factory, asset, UI, script and archive services are all gone");

	// ── Clean up every temporary artefact this run produced ──────────────────────────────────
	{
		std::error_code ErrorCode;
		(void)std::filesystem::remove(TempPng, ErrorCode);
		(void)std::filesystem::remove(TempObj, ErrorCode);
		(void)std::filesystem::remove(TempGltf, ErrorCode);
		(void)std::filesystem::remove(TempTga, ErrorCode);
		if (!ContentDir.empty())
		{
			(void)std::filesystem::remove_all(ContentDir, ErrorCode);
		}
		if (!CapturePath.empty())
		{
			(void)std::filesystem::remove(PathFromUtf8(CapturePath), ErrorCode);
		}
		if (!TestRoot.empty())
		{
			(void)std::filesystem::remove_all(TestRoot, ErrorCode);
		}
		Checks.Expect(TestRoot.empty() || !std::filesystem::exists(TestRoot, ErrorCode),
			"the whole Saved/AgentHostTest tree (PNG, OBJ, glTF, TGA, .mscene, capture) was removed");
	}

	PrintHostDiagnostic(bStdoutIsProtocol,
		"[AgentHost] level=%s mode=%s frames=%llu objects=%d features=%zu "
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d reloads=%llu "
				"primitives=%llu traceEvents=%zu scriptTicks=%llu scriptY=%.3f scriptMaxDev=%.3f "
				"capture=%ux%u captureColors=%zu captureNonBlack=%zu captureOverBackdrop=%zu "
				"mcpTools=%zu mcpResources=%zu mcpRequests=%d mcpPumped=%llu mcpStopMs=%.3f "
				"mcpMode=%s mcpPort=%u captureFrames=%llu emptyScene=%d "
				"window=%ux%u swapchain=%ux%u renderTarget=%ux%u\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		static_cast<unsigned long long>(FrameCount), ObjectCount, FinalFeatureCount,
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		static_cast<unsigned long long>(ReloadCount),
		static_cast<unsigned long long>(SnapshotPrimitives), TraceEventCount,
		static_cast<unsigned long long>(ScriptTickCount), static_cast<double>(ScriptLastValue),
		static_cast<double>(ScriptMaxDeviation), CaptureWidth, CaptureHeight, CaptureDistinct,
		CaptureNonBlack, CaptureNonBackdrop, McpReport.ToolCount, McpReport.ResourceCount,
		McpReport.RequestsSent, static_cast<unsigned long long>(McpPumped), McpStopServerMs,
		McpModeText, static_cast<unsigned>(McpTcpBoundPort),
		static_cast<unsigned long long>(CaptureFramesRendered), bEmptyScene ? 1 : 0,
		FinalWindowExtent.Width, FinalWindowExtent.Height,
		FinalSwapchainExtent.Width, FinalSwapchainExtent.Height, FinalRenderExtent.Width,
		FinalRenderExtent.Height);
	return (Checks.Failures == 0) ? 0 : 1;
}