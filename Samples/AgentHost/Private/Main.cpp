/// @file
/// @brief `MahoAgentHost`: the LIGHTWEIGHT AI-native host of the Maho engine (M1 of the MCP route).
///
/// What it is: the executable an AGENT drives. It runs a real 3D scene through the whole engine chain
/// (`ECS` + `GameWorld` -> `SceneMirror` -> `Render` RDG -> `SceneRenderer` + `UIFeature` -> RHI) with the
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
///   - `--test-hotreload`: uninstalls / reinstalls `SceneRenderer.dll` while the frame loop runs;
///   - `--test-resize`: `Resize(0,0)` keeps rendering into the retained targets, then `Resize(1280,720)`
///     makes every kit target follow the live swapchain extent;
///   - `--dump-trace=<path>`: exports a Chrome Trace and asserts both the presence of every pipeline node
///     AND the per-frame submission order (`SceneRenderer.DrawMeshes` strictly before `UIFeature.DrawUI`,
///     because the UI composite SAMPLES the image the mesh pass wrote);
///   - `--frames=N` runs N frames and then asserts 0 validation errors / 0 failures (0 = interactive);
///   - `--headless`, `--feature-level=desktop|highend`.
///
/// Wave A + Wave B (the converted-world surface: the IMPORT itself is `ProjectImporter.dll`, the demo /
/// gameplay half is the host-private `WorldPlayMode.h`):
///   - `--load-world=<dir>`: imports a converted Maho project directory (the plugin finds and parses its
///     manifest), arms the 3A HDR pipeline, uploads every referenced `.glb` /
///     `.png`, spawns every static instance, publishes the physical environment (sun / sky / height
///     fog / ACES / local lights) and registers the world with the spatial partition. The camera starts
///     at the level's own `PlayerStart`. The window defaults to 1280x720 in this mode;
///   - `--play-world=<dir>`: the same load PLUS the playable character -- a `StepCharacterMovement`
///     capsule on a triangle-mesh BVH baked from the imported geometry, a third-person spring arm with
///     a raycast anti-clip (`V` toggles first person, `Tab` hands the view back to the free camera,
///     `WASD` / `Shift` / `Space` / right-drag drive it), relic beacons on reachable ground, `[E]`
///     interaction and the gameplay HUD (world / mode / position / ground state / partition cells /
///     physics triangles / `Beacons: X / N` / the interaction prompt / the control legend);
///   - `--capture-benchmarks=<outDir>`: renders EVERY `benchmarkCameras[]` pose plus one gameplay
///     third-person view at 1280x720, writes the PNGs and a `benchmark_report.json` that carries each
///     image's mean RGB / luma / non-black ratio / distinct colours AND the same statistics for the UE
///     reference shot the converter paired with that camera (plus the luma / colour deltas);
///   - `--test-play-world`: the automated end-to-end acceptance (settle -> walk -> jump -> interact ->
///     HUD progress -> 0 fall-through -> 0 validation error), run against `--play-world=<dir>`;
///   - `--width=<W> --height=<H>`: overrides the window / target extent of any mode.
///
/// The DECAL A/B is NOT a switch. `--capture-out` renders the reference view twice inside this process
/// (once with the deferred decal composite, once with `FRenderSceneEnvironment::Decals` emptied between
/// the two) and reports the pixel difference it measured -- see `FDecalABReport`.
///
/// A run started with NONE of the world switches keeps the frozen default surface (32 modules, four
/// render features, 109 checks), which is what makes every pre-existing matrix zero-regression.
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
// W0.2 / M10-G1: the SurfaceCache contract the `--test-surface-cache-gi` gate grades. HEADER-ONLY, so the
// host resolves `Maho::GetSurfaceCache()` at run time and never links `SurfaceCache.dll` (the plugin is
// installed ONLY by that gate, which is why every other run keeps its exact module list).
#include <SurfaceCache/ISurfaceCache.h>
// Wave 2A / S1..S7: the virtual-shadow-map contract the `--test-vsm` gate grades. HEADER-ONLY, so the host
// resolves `Maho::GetVirtualShadowMap()` at run time and never links `VirtualShadowMap.dll` (the plugin is
// installed ONLY by that gate, which is why every other run keeps its exact module list and its CSM path).
#include <VirtualShadowMap/IVirtualShadowMap.h>
// 3A: the `IPostProcessService` probe the definitive `[QUALITY]` summary makes. HEADER-ONLY, so
// `Maho::GetPostProcess()` is resolved at run time and `PostProcess.dll` is never linked into this host.
#include <PostProcess/IPostProcess.h>
#include <Log/ILog.h>
#include <MahoAgentBus/IAgentBus.h>
#include <MahoMCP/IMCP.h>
#include <Material/IMaterial.h>
#include <Math/IMath.h>
#include <NanoMesh/INanoMesh.h>
// W0.3: the `.masset` codec (`EncodePayloadV3` / `DecodeV3`) the `--test-nanomesh-v3` gate cooks with.
// Header-only (`Asset.Interfaces` is an include path), so `NanoMesh.lib` / `Asset.lib` stay unlinked.
#include <NanoMesh/NanoMeshCodec.h>
#include <Paths/IPaths.h>
#include <PCGScatter/IPCGScatter.h>
// Wave C1 (§12.2): the capsule solver `ISkeletalWorldBridge::Tick`'s Phase 0 calls, and the VALUE types
// (`FCharacterMovementState` / `FCharacterMovementConfig` / `FCharacterMoveInput`) the `--test-character`
// gate asserts against. Header-only: `Physics.dll` is installed from `Config.StartupModules` and resolved
// through `Maho::GetPhysicsService()`, so no physics `.lib` is linked into this executable.
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
// Wave B2b-2: the skeletal producer (`ISkeletalRuntime::EvaluateSkinnedVertices`) and the ECS-side world
// bridge (`ISkeletalWorldBridge::Tick` / `FindInstance`) the `--test-skeletal` gate drives. BOTH are
// HEADER-ONLY include paths: the host resolves `Maho::GetSkeletalRuntime()` /
// `Maho::GetSkeletalWorldBridge()` at run time, so `SkeletalRuntime.dll` (and `Animation.dll` under it) are
// installed from `Config.StartupModules` and never linked into this executable.
#include <SkeletalRuntime/ISkeletalRuntime.h>
#include <SkeletalRuntime/ISkeletalWorldBridge.h>
#include <StandardAssets/SkeletalAssets.h>
#include <StandardAssets/StandardAssets.h>
#include <Terrain/ITerrain.h>
#include <Transaction/ITransaction.h>
#include <UI/IUI.h>
#include <VFS/IVFS.h>

// M7 Phase 3: the asynchronous multi-viewport "AI eyes" + the big-world terrain render feature.
// A host-private header (never part of any plugin's public surface), so this executable keeps linking
// zero engine `.lib` beyond the header-only interface targets.
#include "AsyncCapturePool.h"

// Wave A + Wave B: the converted-world loader (`.glb` -> GPU mesh + triangle-mesh physics, `.png` ->
// GPU texture, manifest -> ECS scene + physical environment), the playable character, the relic-beacon
// game loop, the in-game HUD and the multi-viewpoint benchmark capture. Also host-private: two headers
// (plus their tiny JSON reader) that link nothing.
#include "WorldPlayMode.h"

// Wave B2b-2 / C1 / C2a / C2b: THE FOUR SKELETAL / CHARACTER ACCEPTANCE GATES, in their own header.
// The constants they grade (`KFrameSkeletal*` / `KCharacter*` / `KFactory*`), the code-built 2-bone
// character fixture (`BuildSkeletalTestFixture`), the three-entity assembly (`BuildCharacterAssembly`),
// the pixel / screen-rectangle measurements they assert on (`FRgbaFrame` / `MeasureSkeletalPixelDiff` ...)
// and the P0 route-A helpers (`FSkeletalUploadGate`, `KTaaHistoryResetsPerSteadyStateRun`) live there, so
// this file keeps only the switch parsing and the glue calls. Host-private and link-free, exactly like
// `WorldPlayMode.h` above.
#include "SkeletalTestGates.h"

// The gates' names are used unqualified throughout `main()` (they were declared in this file's anonymous
// namespace before the extraction); the header's namespace is what keeps them out of a global scope that
// a plugin header could collide with.
using namespace MahoSkeletalTestGates;

#include <algorithm>
#include <array>
#include <atomic>
#include <barrier>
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
#include <optional>
#include <sstream>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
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

/// @brief The play-mode keys the world module reads on top of `W/A/S/D` (`V` view, `Tab` free cam,
///        `Space` jump, `Shift` sprint; `E` is shared with the free camera's "lift").
constexpr std::uint32_t KVkSpace = 0x20u;
constexpr std::uint32_t KVkShift = 0x10u;
constexpr std::uint32_t KVkTab   = 0x09u;
constexpr std::uint32_t KVkV     = 0x56u;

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

// ── The DECAL A/B: a measurement inside ONE process, on two consecutive frames ────────────────
//
// "The decals are in the frame" and "the level contains decal boxes" are the SAME PICTURE in a single
// capture, and a composite that draws nothing throws no error, writes no validation message and keeps its
// draw call in the log. The only measurement that separates the two renders the SAME view twice, once with
// `FRenderSceneEnvironment::Decals` emptied. This host used to expose that as a CLI switch which rewrote
// the scene mirror on EVERY frame of the shipping frame loop: a defect-reproduction switch with a per-frame
// side effect on the production pipeline. The measurement now lives in the reference-capture path only
// (`--capture-out`, whose run is headless and whose camera does not move), so the two frames below differ
// in exactly one datum, the decal list -- and there is no switch for it any more.
//
// WHY THE DECAL-FREE FRAME COMES *AFTER* THE REFERENCE FRAME. The post chain is temporal: TAA resolves
// each frame against the previous one (`HistoryWeightMax = 0.95` for a static camera,
// `PostProcess/IPostProcess.h:162`), so a frame rendered immediately after the decal list was emptied
// still carries one frame of decal history. Rendering the pair BEFORE the capture frame would therefore
// leave the delivered reference picture with a decal-free history, i.e. it would corrupt the very image
// the measurement is about. The reference frame is captured FIRST (converged history, decals intact) and
// the decal-free frame is the one frame after it, which is why a `--capture-out` run that has decal boxes
// spends exactly one extra frame on the measurement.

/// @brief Where the two-frame decal A/B stands. See `Main.cpp`'s frame loop for the transitions.
enum class EDecalABPhase : std::uint8_t
{
	/// No A/B is running: no reference capture has happened, or the measurement already finished.
	Idle,
	/// The reference frame was read back; the NEXT frame renders with the decal list emptied.
	CaptureDecalFreeFrame,
};

/// @brief One read-back frame of the A/B: tightly packed RGBA8 plus the extent it was taken at.
struct FDecalABCapture
{
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Rgba8;
};

/// @brief What the two frames of the A/B really differ by.
///
/// There is deliberately NO coverage threshold here. The expectation is derived from the frame's OWN
/// decal-box count (`FDecalABReport::BoxCount`): a frame that carries boxes must change at least one
/// pixel when they are removed, and a frame that carries none must not be graded at all. A percentage
/// floor would be a number tuned on one camera of one level, which is exactly what this repo forbids.
///
/// The measured magnitude is the composite's FIRST-ORDER contribution: because the post chain is
/// temporal, the decal-free frame keeps one frame of decal history (see the note above), so
/// `PeakLevel` / `MeanLevel` are lower bounds on what the pass really contributes. That is sound for
/// the statement being graded -- "the pass reaches the screen" is falsified by 0 changed pixels -- and
/// it is why the numbers are reported rather than compared against a threshold.
struct FDecalABReport
{
	std::size_t   BoxCount       = 0; ///< `FRenderSceneEnvironment::Decals.size()` on the reference frame
	std::uint64_t ComparedPixels = 0; ///< pixels the two readbacks share (0 => the pair is not comparable)
	std::uint64_t ChangedPixels  = 0; ///< pixels whose colour changed at all (alpha ignored)
	std::uint32_t PeakLevel      = 0; ///< the largest single-channel difference, in 8-bit levels
	double        MeanLevel      = 0.0; ///< mean absolute channel difference over every compared channel
};

/// @brief Compares the two readbacks of one A/B (colour channels only; alpha is not part of the frame).
[[nodiscard]] FDecalABReport MeasureDecalAB(const FDecalABCapture& WithDecals,
	const FDecalABCapture& WithoutDecals, std::size_t BoxCount) noexcept
{
	FDecalABReport Report;
	Report.BoxCount = BoxCount;
	if (WithDecals.Width == 0 || WithDecals.Width != WithoutDecals.Width
		|| WithDecals.Height != WithoutDecals.Height)
	{
		return Report;
	}
	const std::size_t Pixels = static_cast<std::size_t>(WithDecals.Width) * WithDecals.Height;
	if (Pixels == 0 || WithDecals.Rgba8.size() < Pixels * 4u || WithoutDecals.Rgba8.size() < Pixels * 4u)
	{
		return Report;
	}
	Report.ComparedPixels = Pixels;
	std::uint64_t SumLevels = 0;
	for (std::size_t Pixel = 0; Pixel < Pixels; ++Pixel)
	{
		std::uint32_t WorstChannel = 0;
		for (std::size_t Channel = 0; Channel < 3u; ++Channel)
		{
			const std::size_t Offset = Pixel * 4u + Channel;
			const int On  = std::to_integer<int>(WithDecals.Rgba8[Offset]);
			const int Off = std::to_integer<int>(WithoutDecals.Rgba8[Offset]);
			WorstChannel = (std::max)(WorstChannel, static_cast<std::uint32_t>(std::abs(On - Off)));
		}
		Report.PeakLevel = (std::max)(Report.PeakLevel, WorstChannel);
		SumLevels += WorstChannel;
		if (WorstChannel > 0u)
		{
			++Report.ChangedPixels;
		}
	}
	Report.MeanLevel = static_cast<double>(SumLevels) / static_cast<double>(Pixels * 3u);
	return Report;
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
/// Mirrors `SceneRenderer`'s own precedence -?`MAHO_GPU_DRIVEN` first (`0` selects the classic path), then
/// the `r.GPUDriven.Instances` CVar (default `true`) -?so the host's assertions verify WHICHEVER renderer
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
	std::size_t MeshSpans  = 0; ///< 3D pass events seen (`GPUDriven.Draw.0` or `SceneRenderer.DrawMeshes`)
	std::size_t UiSpans    = 0; ///< `UIFeature.DrawUI` events seen
	std::size_t Violations = 0; ///< UI spans NOT preceded by a 3D span since the previous UI span
};

[[nodiscard]] FSpanOrderResult AnalyzeSpanOrder(const std::string& Json)
{
	// The 3D pass has TWO legal identities and which one runs is a property of the configured pipeline:
	// `GPUDriven.Draw.0` on the default NanoMesh + multi-draw path, `SceneRenderer.DrawMeshes` on the
	// classic per-object fallback. Both count, because the invariant being tested is the ORDER against
	// the UI composite, not which renderer produced the 3D image.
	constexpr std::string_view KMeshNames[]  = { "GPUDriven.Draw.0", "SceneRenderer.DrawMeshes" };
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M2: the MCP end-to-end client (a REAL 127.0.0.1 socket, never an in-process shortcut)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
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
/// A Windows path is FULL of backslashes (`<DRIVE>\work\Assets\...`), and an unescaped `\U` is an ILLEGAL JSON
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
		Checks.Expect(Report.ToolCount == 38,
			"MCP: tools/list advertises EXACTLY 38 tools (8 groups, the perf.* window group included)");
		for (const char* Name : { "scene.list_entities", "scene.get_entity", "scene.create_entity",
				 "scene.patch_component", "scene.destroy_entity", "scene.spawn_prefab", "scene.save",
				 "scene.load", "asset.import_dcc", "asset.import_image", "asset.scan_content",
				 "asset.list_registry", "asset.reload", "script.exec_lua", "script.reload_file",
				 "sim.enter_play", "sim.exit_play", "sim.step_frames", "inspect.capture_frame",
				 "inspect.gpu_timings", "inspect.memory_snapshot", "inspect.recent_logs", "inspect.gpu_driven",
				 "inspect.diag_snapshot", "perf.capture_window", "perf.get_report", "perf.reset",
				 "history.undo", "history.redo", "history.list", "engine.shutdown",
				 "material.list_shading_models", "material.create", "material.update",
				 "material.compile_check", "material.create_instance", "material.patch_instance",
				 "material.assign_slot" })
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
		Checks.Expect(Report.ResourceCount == 8,
			"MCP: exactly eight read-only resources are exposed (the diag + perf_report pair included)");
		for (const char* Uri : { "maho://scene/summary", "maho://scene/document",
				 "maho://assets/registry", "maho://profiler/gpu_timings", "maho://memory/snapshot",
				 "maho://history/transactions", "maho://diag/counters", "maho://profiler/perf_report" })
		{
			const std::string Needle = std::string("\"uri\":\"") + Uri + "\"";
			Checks.Expect(Resources.find(Needle) != std::string_view::npos,
				(std::string("MCP: resources/list contains ") + Uri).c_str());
		}
	}

	for (const char* Uri : { "maho://scene/summary", "maho://scene/document", "maho://assets/registry",
			 "maho://profiler/gpu_timings", "maho://memory/snapshot", "maho://history/transactions",
			 "maho://diag/counters", "maho://profiler/perf_report" })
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
		else if (std::string_view(Uri) == "maho://diag/counters")
		{
			Checks.Expect(Text.find("\"subsystems\"") != std::string::npos
					&& Text.find("\"UploadedBytes\"") != std::string::npos,
				"MCP: maho://diag/counters carries the per-subsystem counter table");
		}
		else if (std::string_view(Uri) == "maho://profiler/perf_report")
		{
			Checks.Expect(Text.find("\"summary\"") != std::string::npos
					&& Text.find("\"bottleneck\"") != std::string::npos,
				"MCP: maho://profiler/perf_report carries the structured hotspot summary");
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

	// ── 6d) M-F3: the diag snapshot + the performance-window group, over the REAL socket ─────────
	//
	// `renderFramesNow=true` is the shape a single-shot agent uses: ONE request drives
	// `warmupFrames + frames` frames through `FMCPFrameControl::RenderOneFrameFn` and answers the complete
	// hotspot report -- CPU trace, GPU passes, diag deltas, GPU-Driven stats and the memory delta -- with
	// no second round trip and no blocking of any other thread.

	Checks.Expect(CallTool("inspect.diag_snapshot", "{}", Payload)
			&& Payload.find("\"subsystems\"") != std::string::npos
			&& Payload.find("\"totals\"") != std::string::npos
			&& Payload.find("\"UploadedBytes\"") != std::string::npos,
		"MCP: inspect.diag_snapshot returned the per-subsystem IDiag counter table");

	Checks.Expect(CallTool("perf.reset", "{}", Payload) && JsonBoolField(Payload, "ok")
			&& Payload.find("\"status\":\"idle\"") != std::string::npos,
		"MCP: perf.reset returned the window to idle");
	{
		// The ASYNC form: the call registers a bounded window and returns immediately. The host's own frame
		// loop feeds it through `IMCPService::PumpRequests`, and the window closes itself after its budget.
		// (The synchronous `renderFramesNow=true` form is exercised at the very END of the matrix, so the
		// extra frames it renders can never influence an earlier assertion.)
		const std::filesystem::path BundlePath =
			PathFromUtf8(Paths.CapturePath).parent_path() / "MahoMCP_perf_bundle.json";
		const std::string BundleArgs = "{\"frames\":3,\"warmupFrames\":1,\"topK\":5,"
			"\"outputPath\":\"" + JsonEscape(ToUtf8(BundlePath)) + "\"}";


		Checks.Expect(CallTool("perf.capture_window", BundleArgs, Payload),
			"MCP: perf.capture_window started a non-blocking window");
		Checks.Expect(Payload.find("\"status\":\"capturing\"") != std::string::npos
				&& JsonIntField(Payload, "targetFrames") == 3,
			"MCP: HARD: the async window answered { status: capturing, targetFrames: 3 } immediately");
		Checks.Expect(JsonBoolField(Payload, "ok"),
			"MCP: the async window was accepted (no BusyBackpressure)");

		// The window is fed by the frame loop; a couple of round trips are more than enough frames for a
		// 3-frame budget, so `perf.get_report` now sees the completed capture.

		(void)CallTool("inspect.gpu_timings", "{}", Payload);

		Checks.Expect(CallTool("perf.get_report",
						 "{\"topK\":5,\"includeFrames\":true,\"exportBundlePath\":\""
							 + JsonEscape(ToUtf8(BundlePath)) + "\"}",
						 Payload),
			"MCP: perf.get_report answered after the window had run");
		Checks.Expect(JsonIntField(Payload, "capturedFrames") >= 1,
			"MCP: the async window really sampled the frames the host ran");
		Checks.Expect(Payload.find("\"summary\"") != std::string::npos
				&& Payload.find("\"bottleneck\"") != std::string::npos
				&& Payload.find("\"frameStats\"") != std::string::npos
				&& Payload.find("\"cpuHotspots\"") != std::string::npos
				&& Payload.find("\"gpuHotspots\"") != std::string::npos
				&& Payload.find("\"criticalPath\"") != std::string::npos
				&& Payload.find("\"waitGapUs\"") != std::string::npos
				&& Payload.find("\"parallelism\"") != std::string::npos
				&& Payload.find("\"diagAnomalies\"") != std::string::npos
				&& Payload.find("\"gpuDrivenSummary\"") != std::string::npos
				&& Payload.find("\"memoryDelta\"") != std::string::npos,
			"MCP: HARD: perf.get_report returned the FULL structured hotspot summary (bottleneck, "
			"frameStats, hotspots, criticalPath+waitGapUs, parallelism, diag, gpuDriven, memory)");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(Payload, "frames")) >= 1,
			"MCP: includeFrames=true returned the per-frame correlation table");
		Checks.Expect(JsonBoolField(Payload, "bundleExported"),
			"MCP: perf.get_report exported exportBundlePath");

		std::error_code BundleError;
		const bool      bBundleExists = std::filesystem::exists(BundlePath, BundleError);
		Checks.Expect(bBundleExists, "MCP: the perf bundle exists on disk");
		if (bBundleExists)
		{
			const std::string Bundle = ReadTextFile(ToUtf8(BundlePath));
			Checks.Expect(Bundle.find("\"schemaVersion\":1") != std::string::npos
					&& Bundle.find("\"gpuFrames\"") != std::string::npos
					&& Bundle.find("\"diagDeltas\"") != std::string::npos
					&& Bundle.find("\"gpuDriven\"") != std::string::npos
					&& Bundle.find("\"memory\"") != std::string::npos
					&& Bundle.find("\"analysis\"") != std::string::npos
					&& Bundle.find("\"spans\"") != std::string::npos,
				"MCP: HARD: the exported bundle carries the CPU trace + every per-frame table + the analysis");
			(void)std::filesystem::remove(BundlePath, BundleError);
		}
	}

	// ── 7c) Group 7: material (Stage 4's typed Material IR control plane) ────────────────────────
	//
	// This is the whole 3A material authoring loop, driven over the wire exactly like an external agent
	// would: enumerate the vocabulary, create a Master Material, prove an ILLEGAL body is rejected with
	// the EXACT line, prove a LEGAL one compiles all the way to SPIR-V, derive a zero-recompile
	// instance, patch it, bind it to an ECS material slot -- and undo / redo every write.
	{
		Checks.Expect(CallTool("material.list_shading_models", "{}", Payload),
			"MCP: material.list_shading_models answered");
		Checks.Expect(JsonBoolField(Payload, "available"),
			"MCP: the Material plugin is installed and reports itself available");
		Checks.Expect(JsonIntField(Payload, "count") == 7,
			"MCP: HARD: material.list_shading_models exposes all 7 built-in shading models");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(Payload, "shadingModels")) == 7,
			"MCP: the shadingModels array really holds 7 entries");
		Checks.Expect(Payload.find("\"name\":\"StylizedToon\"") != std::string::npos
				&& Payload.find("\"name\":\"CustomLighting\"") != std::string::npos,
			"MCP: the model list names StylizedToon and CustomLighting");
		Checks.Expect(JsonIntField(Payload, "blendModeCount") == 5,
			"MCP: HARD: material.list_shading_models exposes all 5 blend modes");
		Checks.Expect(Payload.find("\"name\":\"Translucent\"") != std::string::npos
				&& Payload.find("\"name\":\"PremultipliedAlpha\"") != std::string::npos,
			"MCP: the blend-mode list names Translucent and PremultipliedAlpha");
		Checks.Expect(JsonIntField(Payload, "materialSlotCount") == 4,
			"MCP: the tool reports the 4 material slots of FMeshRenderComponent");
	}

	// A LEGAL author body (the sandbox forbids only layout(/void main/#version/#extension/
	// gl_FragColor/discard, so a plain surface assignment is legal GLSL).
	const std::string LegalSurfaceCode =
		"surf.BaseColor = vec3(0.8, 0.2, 0.1); surf.Roughness = 0.35;";

	std::int64_t MaterialIndex      = 0;
	std::int64_t MaterialGeneration = 0;
	std::string  MaterialGuidText;
	{
		const std::string Args =
			"{\"name\":\"MCP_Toon_Brick\",\"shadingModel\":\"StylizedToon\",\"blendMode\":\"Opaque\","
			"\"surfaceCode\":\"" + JsonEscape(LegalSurfaceCode) + "\","
			"\"outline\":{\"enabled\":true,\"widthMeters\":0.02,\"color\":[0,0,0,1]},"
			"\"usageFlags\":[\"LocalMesh\",\"GpuDrivenCluster\"],"
			"\"params\":{\"Roughness\":0.4,\"BaseColor\":[0.8,0.2,0.1,1.0],\"bUseRim\":true}}";
		Checks.Expect(CallTool("material.create", Args, Payload), "MCP: material.create answered");
		Checks.Expect(JsonBoolField(Payload, "ok"),
			"MCP: HARD: material.create registered the Master Material");
		Checks.Expect(JsonBoolField(Payload, "recorded"),
			"MCP: material.create was recorded in the Transaction stack (Undo unregisters it)");
		Checks.Expect(JsonBoolField(JsonFindRaw(Payload, "compile"), "success"),
			"MCP: the Master Material's compile diagnostics report success");
		MaterialGuidText = JsonStringField(Payload, "guid");
		Checks.Expect(MaterialGuidText.size() == 32,
			"MCP: material.create returned a 32-hex content identity");
		const std::string_view Handle = JsonFindRaw(Payload, "handle");
		MaterialIndex                 = JsonIntField(Handle, "index");
		MaterialGeneration            = JsonIntField(Handle, "generation");
		Checks.Expect(MaterialGeneration > 0,
			"MCP: the returned handle carries a non-zero generation (a live registration)");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(JsonFindRaw(Payload, "layout"), "slots")) == 3,
			"MCP: the frozen layout holds the 3 declared parameters");
	}

	// The compile_check REPAIR LOOP: an illegal block must come back with the exact author line, and a
	// legal one must pass all the way to real SPIR-V.
	{
		const std::string BadCode = "surf.BaseColor = vec3(1.0);\r\nsurf.Roughness = 0.5;\r\ndiscard;";
		const std::string Args    = "{\"name\":\"MCP_Illegal\",\"surfaceCode\":\""
			+ JsonEscape(BadCode) + "\"}";
		Checks.Expect(CallTool("material.compile_check", Args, Payload),
			"MCP: material.compile_check answered for the ILLEGAL body");
		Checks.Expect(!JsonBoolField(Payload, "success", true),
			"MCP: HARD: the illegal body was REJECTED (compile_check success == false)");
		Checks.Expect(JsonStringField(Payload, "section") == "SurfaceCode",
			"MCP: HARD: the rejection names the SurfaceCode block");
		Checks.Expect(JsonIntField(Payload, "line", -1) == 3,
			"MCP: HARD: the rejection points at author line 3 (the 'discard' line)");
		Checks.Expect(!JsonStringField(Payload, "message").empty(),
			"MCP: the rejection carries a human message the agent can act on");
	}
	{
		const std::string Args = "{\"name\":\"MCP_Legal\",\"shadingModel\":\"DefaultLit\","
			"\"surfaceCode\":\"" + JsonEscape(LegalSurfaceCode) + "\"}";
		Checks.Expect(CallTool("material.compile_check", Args, Payload),
			"MCP: material.compile_check answered for the LEGAL body");
		Checks.Expect(JsonBoolField(Payload, "success"),
			"MCP: HARD: the legal body passed the sandbox + generator + SPIR-V compile");
		Checks.Expect(JsonBoolField(Payload, "spirvChecked"),
			"MCP: HARD: the LEGAL body went through the real GLSL -> SPIR-V bridge");
		Checks.Expect(JsonIntField(Payload, "spirvWords") > 0,
			"MCP: HARD: shaderc produced non-empty SPIR-V for the tile-binned compute pass");
		Checks.Expect(JsonFindRaw(Payload, "analysis").find("\"usesWpo\"") != std::string_view::npos,
			"MCP: compile_check returned the static-analysis product");
	}

	std::int64_t InstanceHandleIndex      = 0;
	std::int64_t InstanceHandleGeneration = 0;
	std::string  InstanceGuidText;
	{
		const std::string Args = "{\"index\":" + std::to_string(MaterialIndex) + ",\"generation\":"
			+ std::to_string(MaterialGeneration) + ",\"name\":\"MI_MCP_Toon_Brick\"}";
		Checks.Expect(CallTool("material.create_instance", Args, Payload),
			"MCP: material.create_instance answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: HARD: the Material Instance was created AND recorded (Undo destroys it)");
		Checks.Expect(JsonIntField(Payload, "instanceId") >= 0,
			"MCP: the instance reports its MaterialParamSSBO instance id");
		InstanceGuidText = JsonStringField(Payload, "guid");
		Checks.Expect(InstanceGuidText.size() == 32,
			"MCP: the Material Instance carries its own 32-hex .mmatinst identity");
		const std::string_view Handle = JsonFindRaw(Payload, "handle");
		InstanceHandleIndex           = JsonIntField(Handle, "index");
		InstanceHandleGeneration      = JsonIntField(Handle, "generation");
		Checks.Expect(InstanceHandleGeneration > 0,
			"MCP: the instance handle carries a non-zero generation");
	}
	{
		const std::string Args = "{\"index\":" + std::to_string(InstanceHandleIndex)
			+ ",\"generation\":" + std::to_string(InstanceHandleGeneration)
			+ ",\"scalars\":{\"Roughness\":0.15},\"vectors\":{\"BaseColor\":[0.1,0.9,0.2,1.0]},"
			  "\"bools\":{\"bUseRim\":false}}";
		Checks.Expect(CallTool("material.patch_instance", Args, Payload),
			"MCP: material.patch_instance answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: HARD: the instance values were written AND recorded for Undo");
		Checks.Expect(!JsonBoolField(Payload, "compiled", true),
			"MCP: HARD: an L2 value patch reported compiled == false (zero recompiles)");
		Checks.Expect(Payload.find("\"written\"") != std::string::npos
				&& Payload.find("Roughness") != std::string::npos,
			"MCP: the patch reports the parameter names it wrote");
	}
	Checks.Expect(CallTool("history.undo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.undo reverted the instance patch");
	Checks.Expect(CallTool("history.redo", "{}", Payload) && JsonBoolField(Payload, "ok"),
		"MCP: history.redo re-applied the instance patch");

	// `material.assign_slot`: bind the instance's guid to slot 1 of a REAL entity and read it back
	// through the reflection codec (which is also what proves the `.mscene` persistence).
	{
		Checks.Expect(CallTool("scene.create_entity",
						 "{\"position\":[5,0.5,5],\"meshId\":0,\"visible\":true}", Payload),
			"MCP: a drawable entity exists for material.assign_slot");
		const std::int64_t SlotEntityIndex      = JsonIntField(Payload, "index");
		const std::int64_t SlotEntityGeneration = JsonIntField(Payload, "generation");

		const std::string Args = "{\"index\":" + std::to_string(SlotEntityIndex)
			+ ",\"generation\":" + std::to_string(SlotEntityGeneration)
			+ ",\"slot\":1,\"materialGuid\":\"" + InstanceGuidText + "\"}";
		Checks.Expect(CallTool("material.assign_slot", Args, Payload),
			"MCP: material.assign_slot answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: HARD: the slot binding was written AND recorded as a reflected Transaction diff");
		Checks.Expect(JsonIntField(Payload, "materialSlotCount") == 2,
			"MCP: HARD: slot 1 extended MaterialSlotCount to 2");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(Payload, "materialSlotGuids")) == 4,
			"MCP: the component reports all 4 material slots");

		const std::string EntityArgs = "{\"index\":" + std::to_string(SlotEntityIndex)
			+ ",\"generation\":" + std::to_string(SlotEntityGeneration) + "}";
		Checks.Expect(CallTool("scene.get_entity", EntityArgs, Payload)
				&& JsonFindRaw(JsonFindRaw(Payload, "components"), "MeshRender")
					   .find(InstanceGuidText)
					!= std::string_view::npos,
			"MCP: HARD: scene.get_entity reads the bound MaterialSlotGuids back (persistent identity)");

		Checks.Expect(CallTool("history.undo", "{}", Payload) && JsonBoolField(Payload, "ok"),
			"MCP: history.undo reverted the slot binding");
		Checks.Expect(CallTool("scene.get_entity", EntityArgs, Payload)
				&& JsonFindRaw(JsonFindRaw(Payload, "components"), "MeshRender")
					   .find(InstanceGuidText)
					== std::string_view::npos,
			"MCP: HARD: Undo removed the guid from the component");
		Checks.Expect(CallTool("history.redo", "{}", Payload) && JsonBoolField(Payload, "ok"),
			"MCP: history.redo restored the slot binding");
		Checks.Expect(CallTool("scene.get_entity", EntityArgs, Payload)
				&& JsonFindRaw(JsonFindRaw(Payload, "components"), "MeshRender")
					   .find(InstanceGuidText)
					!= std::string_view::npos,
			"MCP: HARD: Redo restored the exact same guid");
	}

	// `material.update`: a live schema edit, undone as ONE step.
	{
		const std::string Args = "{\"index\":" + std::to_string(MaterialIndex) + ",\"generation\":"
			+ std::to_string(MaterialGeneration)
			+ ",\"blendMode\":\"Masked\",\"alphaClipValue\":0.25}";
		Checks.Expect(CallTool("material.update", Args, Payload), "MCP: material.update answered");
		Checks.Expect(JsonBoolField(Payload, "ok") && JsonBoolField(Payload, "recorded"),
			"MCP: HARD: material.update re-compiled the Master AND recorded the before/after");
		Checks.Expect(JsonStringField(JsonFindRaw(Payload, "material"), "blendMode") == "Masked",
			"MCP: the updated Master reports its new blend mode");
		Checks.Expect(CallTool("history.undo", "{}", Payload) && JsonBoolField(Payload, "ok"),
			"MCP: history.undo reverted the Master Material update");
	}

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

	// ── 10) M-F3: the SYNCHRONOUS window (`renderFramesNow=true`), LAST on purpose ──────────────
	//
	// One request drives `warmupFrames + frames` frames through `FMCPFrameControl::RenderOneFrameFn` and
	// answers the COMPLETE hotspot report in that single round trip -- the shape a one-shot agent / CLI
	// capture wants. It sits at the very end because those extra frames advance the host's clock inside
	// the pump, which must not be able to influence any earlier assertion of this matrix.
	{
		const std::filesystem::path ReportDir = PathFromUtf8(Paths.CapturePath).parent_path();
		const std::filesystem::path BundlePath = ReportDir / "MahoMCP_perf_sync_bundle.json";
		const std::filesystem::path TracePath  = ReportDir / "MahoMCP_perf_sync_trace.json";

		const std::string SyncArgs = "{\"frames\":3,\"warmupFrames\":1,\"topK\":5,"
			"\"renderFramesNow\":true,\"includeRawTrace\":true,\"outputPath\":\""
			+ JsonEscape(ToUtf8(BundlePath)) + "\",\"exportChromeTracePath\":\""
			+ JsonEscape(ToUtf8(TracePath)) + "\"}";


		Checks.Expect(CallTool("perf.capture_window", SyncArgs, Payload),
			"MCP: perf.capture_window(renderFramesNow=true) answered in ONE round trip");
		Checks.Expect(JsonBoolField(Payload, "renderedNow") && JsonIntField(Payload, "renderedFrames") >= 4,
			"MCP: HARD: the synchronous window drove warmupFrames + frames = 4 frames itself");
		Checks.Expect(JsonIntField(Payload, "capturedFrames") >= 1,
			"MCP: the synchronous window really sampled the frames it rendered");
		Checks.Expect(Payload.find("\"summary\"") != std::string::npos
				&& Payload.find("\"bottleneck\"") != std::string::npos
				&& Payload.find("\"criticalPath\"") != std::string::npos
				&& Payload.find("\"parallelism\"") != std::string::npos,
			"MCP: the synchronous capture answered the structured hotspot summary");
		Checks.Expect(JsonArrayItemCount(JsonFindRaw(Payload, "frames")) >= 1,
			"MCP: the synchronous capture returned the per-frame correlation table");

		std::error_code ExportError;
		Checks.Expect(JsonBoolField(Payload, "bundleWritten"),
			"MCP: the synchronous capture wrote its outputPath perf_bundle.json");
		Checks.Expect(JsonBoolField(Payload, "chromeTraceExported"),
			"MCP: the synchronous capture exported exportChromeTracePath");
		const std::string TraceText = ReadTextFile(ToUtf8(TracePath));
		Checks.Expect(TraceText.find("\"traceEvents\"") != std::string::npos,
			"MCP: the exported Chrome trace is a real traceEvents document");
		(void)std::filesystem::remove(BundlePath, ExportError);
		(void)std::filesystem::remove(TracePath, ExportError);
	}

	Report.RequestsSent = Client.GetRequestsSent();
	Report.bFinished.store(true);
	Checks.Expect(true, "MCP: the full TCP matrix completed");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M7 Phase 2 -- `--test-agent-bus`: the 100-concurrent-long-connection MASP/1 acceptance matrix
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// ──────────────────────────────────────────────────────────────────────────────────────────────────
// What this exercises, and why each piece is a REAL end-to-end test rather than a unit test:
//   - 100 genuine Winsock2 TCP connections, each held open for the whole run, speaking the real
//     `MASP/1` binary framing through the real IOCP server (`MahoAgentBus.dll`);
//   - the spatial lease / OCC conflict paths (a conflicting acquire, a conflicting brush, and two
//     concurrent overwrites carrying the SAME stale revision -- exactly one may win);
//   - 2,000 non-overlapping additive brushes (100 agents x 20) PLUS 200 intentionally overlapping
//     `+1.0f` brushes onto one shared 32x32 rect, where the FINAL height must be exactly
//     `baseline + 200.0f` (a lost update would show up immediately);
//   - 1,600 entity creations over the same connections;
//   - per-agent undo isolation: 10 agents rewind their OWN last brush and the other 90 agents' texels
//     must not move by a single ULP.

/// @brief How many concurrent long-lived agents the acceptance matrix opens.
constexpr int KAgentBusAgentCount = 100;

/// @brief The exclusive agent regions are a 16 x 7 grid of 32-texel cells (112 slots for 100 agents).
constexpr std::uint32_t KAgentBusGridColumns = 16;

/// @brief Texels per agent region (`8 x 8`), small enough to sit fully inside one 32-texel cell.
constexpr std::uint32_t KAgentBusRegionTexels = 8;

/// @brief Additive brushes each agent sends into its OWN disjoint region.
constexpr std::uint32_t KAgentBusBrushCount = 20;

/// @brief Overlapping `+1.0f` brushes each of the first 20 agents sends into the shared centre rect.
constexpr std::uint32_t KAgentBusCenterBrushCount = 10;

/// @brief How many agents participate in the overlapping reduction.
constexpr std::uint32_t KAgentBusCenterAgents = 20;

/// @brief Lock-free sample requests each agent pipelines.
constexpr std::uint32_t KAgentBusSampleCount = 15;

/// @brief `SceneSummaryReq` / `LeaseQueryRequest` / `PingRequest` counts per agent.
constexpr std::uint32_t KAgentBusSummaryCount    = 5;
constexpr std::uint32_t KAgentBusLeaseQueryCount = 2;
constexpr std::uint32_t KAgentBusPingCount       = 3;

/// @brief `EntityBatchCreateReq` batches per agent, and entities per batch (100 x 2 x 8 == 1,600).
constexpr std::uint32_t KAgentBusCreateBatches     = 2;
constexpr std::uint32_t KAgentBusEntitiesPerBatch  = 8;

/// @brief The shared centre rect every overlapped brush lands on (32 x 32 texels at 240,240).
constexpr std::uint32_t KAgentBusCenterOffset  = 240;
constexpr std::uint32_t KAgentBusCenterTexels  = 32;

/// @brief Value the centre rect is flattened to BEFORE the overlapped brushes (20 + 200 == 220).
constexpr float KAgentBusCenterBaseline = 20.0f;

/// @brief The terrain the matrix sculpts: 513 x 513 texels over 2048 m, heights in `[0, 300]`.
constexpr std::uint32_t KAgentBusTerrainResolution = 513;
constexpr float         KAgentBusTerrainWorldSize  = 2048.0f;
constexpr float         KAgentBusTerrainHeightScale = 300.0f;

/// @brief The per-agent undo requests are sent by agents `1..10` (never by agent 0).
constexpr int KAgentBusUndoFirstAgent = 1;
constexpr int KAgentBusUndoLastAgent  = 10;

/// @brief One MASP/1 reply, keyed by the `RequestId` the client chose.
struct FAgentBusClientReply
{
	Maho::AgentBus::FMaspGenericResponse Response;
	std::size_t                          BodyBytes = 0;
};

/// @brief The observable outcome of the whole matrix (written by the client thread, read by `main`).
struct FAgentBusTestReport
{
	std::atomic<bool>          bFinished{ false };
	std::atomic<std::uint32_t> Checks{ 0 };
	std::atomic<std::uint32_t> Failures{ 0 };
	std::atomic<std::uint64_t> RequestsSent{ 0 };
	std::atomic<std::uint64_t> RequestsReceived{ 0 };
	std::atomic<std::uint64_t> CompletedOps{ 0 };
	std::atomic<std::uint32_t> UniqueSessions{ 0 };
	std::atomic<std::uint32_t> NotFoundSessions{ 0 };
	std::atomic<std::uint32_t> ConflictReplies{ 0 };

	std::uint64_t TotalRequests       = 0;
	double        ClientElapsedMs     = 0.0;
	double        ThroughputOpsPerSec = 0.0;

	// ── The STEADY-STATE 100-way streaming window ────────────────────────────────────────────────
	//
	// The whole matrix is frame-paced (every phase needs at least one host frame, and Debug builds
	// compile a PSO on frame 1), so the headline number is measured over the ONE window that is purely
	// "100 concurrent long connections pipelining requests": the first load byte out to the last load
	// reply in. That is the throughput the plan's >= 10,000 ops/s target refers to.
	std::atomic<std::uint64_t> LoadFirstSendNs{ ~static_cast<std::uint64_t>(0) };
	std::atomic<std::uint64_t> LoadLastRecvNs{ 0 };
	std::atomic<std::uint64_t> LoadRequests{ 0 };
	double                     LoadWindowMs   = 0.0;
	double                     LoadOpsPerSec  = 0.0;

	float CenterHeightBefore = 0.0f;
	float CenterHeightAfter  = 0.0f;
	float FlattenedHeight    = 0.0f;
	float OccValueAfter      = 0.0f;

	std::uint32_t LeaseConflictCount = 0;
	std::uint32_t OccOkCount         = 0;
	std::uint32_t OccConflictCount   = 0;
	std::uint32_t RejectedBrushCount = 0;

	std::uint32_t SessionIds[KAgentBusAgentCount]    = {};
	float         BeforeHeights[KAgentBusAgentCount] = {};
	float         AfterHeights[KAgentBusAgentCount]  = {};
	std::uint32_t CreatedEntities[KAgentBusAgentCount] = {};

	bool bAllResponsesMatched = false;
	bool bUndoIsolated        = false;
	bool bThroughputOk        = false;
};

/// @brief Shared, thread-safe scratch the 100 agent threads read and publish into.
struct FAgentBusClientContext
{
	std::uint16_t        Port        = 0;
	std::uint32_t        Resolution  = KAgentBusTerrainResolution;
	std::uint32_t        CellTexels  = 32;
	float                WorldSizeX  = KAgentBusTerrainWorldSize;
	float                WorldSizeZ  = KAgentBusTerrainWorldSize;
	FAgentBusTestReport* Report      = nullptr;
	/// @brief Released once all 100 client threads EXIST, so the connections (and therefore the load
	///        burst) really are simultaneous. Creating 100 OS threads is not instantaneous -- on a loaded
	///        box the last one can appear ~0.6 s after the first -- and without this rendezvous the
	///        "100 agents loaded at the same time" fixture is paced by thread-creation order instead.
	std::barrier<>*      StartBarrier = nullptr;
	std::barrier<>*      LoadBarrier = nullptr;
	std::barrier<>*      UndoBarrier = nullptr;
};

/// @brief One blocking `MASP/1` TCP client connection (its own thread owns it exclusively).
class FAgentBusClientSocket
{
public:
	FAgentBusClientSocket() = default;
	~FAgentBusClientSocket() { Close(); }

	FAgentBusClientSocket(const FAgentBusClientSocket&)            = delete;
	FAgentBusClientSocket& operator=(const FAgentBusClientSocket&) = delete;

	[[nodiscard]] bool Connect(std::uint16_t Port, std::string& OutError)
	{
		Sock = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
		if (Sock == INVALID_SOCKET)
		{
			OutError = "socket() failed";
			return false;
		}
		// A deep send buffer lets a client pipeline its whole batch without ever blocking on the
		// server's read side (the overlapped-brush batches are ~40 KB each).
		const int SendBuffer = 1024 * 1024;
		(void)::setsockopt(Sock, SOL_SOCKET, SO_SNDBUF,
			reinterpret_cast<const char*>(&SendBuffer), sizeof(SendBuffer));
		const DWORD TimeoutMs = 20000;
		(void)::setsockopt(Sock, SOL_SOCKET, SO_RCVTIMEO,
			reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));
		(void)::setsockopt(Sock, SOL_SOCKET, SO_SNDTIMEO,
			reinterpret_cast<const char*>(&TimeoutMs), sizeof(TimeoutMs));

		sockaddr_in Address{};
		Address.sin_family      = AF_INET;
		Address.sin_port        = ::htons(Port);
		Address.sin_addr.s_addr = ::htonl(INADDR_LOOPBACK);
		if (::connect(Sock, reinterpret_cast<const sockaddr*>(&Address), sizeof(Address)) == SOCKET_ERROR)
		{
			OutError = "connect(127.0.0.1:" + std::to_string(Port) + ") failed: "
				+ std::to_string(::WSAGetLastError());
			Close();
			return false;
		}
		return true;
	}

	void Close()
	{
		if (Sock != INVALID_SOCKET)
		{
			(void)::shutdown(Sock, SD_BOTH);
			(void)::closesocket(Sock);
			Sock = INVALID_SOCKET;
		}
		Accum.clear();
	}

	[[nodiscard]] bool SendAll(std::span<const std::byte> Bytes)
	{
		std::size_t Sent = 0;
		while (Sent < Bytes.size())
		{
			const int Written = ::send(Sock, reinterpret_cast<const char*>(Bytes.data() + Sent),
				static_cast<int>(Bytes.size() - Sent), 0);
			if (Written <= 0)
			{
				return false;
			}
			Sent += static_cast<std::size_t>(Written);
		}
		return true;
	}

	/// @brief Reads exactly one complete frame, reassembling across arbitrary TCP splits.
	[[nodiscard]] bool ReceiveFrame(Maho::AgentBus::FMaspFrameHeader& OutHeader,
		std::vector<std::byte>& OutPayload)
	{
		using namespace Maho::AgentBus;
		for (;;)
		{
			if (Accum.size() >= KMaspHeaderBytes)
			{
				OutHeader = MaspDecodeHeader(Accum.data());
				if (OutHeader.Magic != KMaspMagic || OutHeader.PayloadBytes > KMaspMaxPayloadBytes)
				{
					return false;
				}
				const std::size_t FrameBytes =
					KMaspHeaderBytes + static_cast<std::size_t>(OutHeader.PayloadBytes);
				if (Accum.size() >= FrameBytes)
				{
					OutPayload.assign(Accum.begin() + KMaspHeaderBytes, Accum.begin() + FrameBytes);
					Accum.erase(Accum.begin(), Accum.begin() + static_cast<std::ptrdiff_t>(FrameBytes));
					return true;
				}
			}
			std::array<char, 16384> Chunk{};
			const int Received = ::recv(Sock, Chunk.data(), static_cast<int>(Chunk.size()), 0);
			if (Received <= 0)
			{
				return false;
			}
			const auto* Bytes = reinterpret_cast<const std::byte*>(Chunk.data());
			Accum.insert(Accum.end(), Bytes, Bytes + Received);
		}
	}

private:
	SOCKET                 Sock = INVALID_SOCKET;
	std::vector<std::byte> Accum;
};

/// @brief Converts one terrain texel to the WORLD position of that texel's CENTRE.
///
/// The terrain maps `worldX -> uv = worldX / WorldSizeX + 0.5` and samples with `uv * Resolution - 0.5`,
/// so texel `x`'s centre is at `uv = (x + 0.5) / Resolution` -- sampling there returns exactly that
/// texel with zero interpolation weight, which is what makes the undo assertions exact.
[[nodiscard]] float AgentBusTexelToWorld(std::uint32_t Texel, std::uint32_t Resolution, float WorldSize)
{
	if (Resolution < 2u)
	{
		return 0.0f;
	}
	const float Uv = (static_cast<float>(Texel) + 0.5f) / static_cast<float>(Resolution);
	return (Uv - 0.5f) * WorldSize;
}

/// @brief Sends one request and returns the `RequestId` it used (the caller pipelines freely).
[[nodiscard]] std::uint64_t AgentBusSendRequest(FAgentBusClientSocket& Socket,
	Maho::AgentBus::EMaspMessageType Type, std::uint64_t& NextRequestId,
	std::span<const std::byte> Payload)
{
	const std::uint64_t          RequestId = NextRequestId++;
	const std::vector<std::byte> Frame =
		Maho::AgentBus::MaspEncodeFrame(Type, RequestId, 0, Payload);
	(void)Socket.SendAll(Frame);
	return RequestId;
}

/// @brief Reads `Expected` replies and indexes them by `RequestId`.
[[nodiscard]] bool AgentBusCollectReplies(FAgentBusClientSocket& Socket, std::size_t Expected,
	std::unordered_map<std::uint64_t, FAgentBusClientReply>& OutReplies, std::string& OutError)
{
	for (std::size_t Index = 0; Index < Expected; ++Index)
	{
		Maho::AgentBus::FMaspFrameHeader Header;
		std::vector<std::byte>           Payload;
		if (!Socket.ReceiveFrame(Header, Payload))
		{
			OutError = "recv failed / connection closed";
			return false;
		}
		FAgentBusClientReply Reply;
		if (!Maho::AgentBus::MaspDecodeGenericResponse(Payload, Reply.Response))
		{
			OutError = "malformed GenericResponse payload";
			return false;
		}
		Reply.BodyBytes                = Reply.Response.Body.size();
		OutReplies[Header.RequestId]   = std::move(Reply);
	}
	return true;
}

/// @brief `HelloRequest` -> `HelloResponse`, returning the server-assigned session id.
[[nodiscard]] bool AgentBusHandshake(FAgentBusClientSocket& Socket, std::string_view AgentName,
	std::uint32_t& OutSessionId, Maho::AgentBus::FMaspHelloResponse& OutHello, std::string& OutError)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::MaspEncodeHelloRequest(AgentName, std::string_view{}, Payload);
	const std::vector<std::byte> Frame =
		Maho::AgentBus::MaspEncodeFrame(Maho::AgentBus::EMaspMessageType::HelloRequest, 1, 0, Payload);
	if (!Socket.SendAll(Frame))
	{
		OutError = "hello send failed";
		return false;
	}
	Maho::AgentBus::FMaspFrameHeader Header;
	std::vector<std::byte>           ReplyPayload;
	if (!Socket.ReceiveFrame(Header, ReplyPayload))
	{
		OutError = "hello reply not received";
		return false;
	}
	if (Header.MessageType != Maho::AgentBus::EMaspMessageType::HelloResponse
		|| Header.RequestId != 1u)
	{
		OutError = "unexpected hello reply frame";
		return false;
	}
	if (!Maho::AgentBus::MaspDecodeHelloResponse(ReplyPayload, OutHello))
	{
		OutError = "malformed HelloResponse";
		return false;
	}
	if (OutHello.Status != Maho::AgentBus::EMaspStatusType::Ok || OutHello.SessionId == 0u)
	{
		OutError = std::string("hello rejected: ") + Maho::AgentBus::ToString(OutHello.Status);
		return false;
	}
	OutSessionId = OutHello.SessionId;
	return true;
}

/// @brief Builds a uniform additive brush payload (`hasSplat == 0`).
[[nodiscard]] std::vector<std::byte> AgentBusMakeBrush(std::uint32_t OffsetX, std::uint32_t OffsetZ,
	std::uint32_t Width, std::uint32_t Height, float Delta)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.U32(OffsetX);
	Writer.U32(OffsetZ);
	Writer.U32(Width);
	Writer.U32(Height);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	for (std::uint32_t Index = 0; Index < Width * Height; ++Index)
	{
		Writer.F32(Delta);
	}
	return Payload;
}

/// @brief Builds a `TerrainSetHeightReq` payload that fills the rect with one constant height.
[[nodiscard]] std::vector<std::byte> AgentBusMakeSetHeight(std::uint64_t ExpectedRev,
	std::uint32_t OffsetX, std::uint32_t OffsetZ, std::uint32_t Width, std::uint32_t Height, float Value)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.U64(ExpectedRev);
	Writer.U32(OffsetX);
	Writer.U32(OffsetZ);
	Writer.U32(Width);
	Writer.U32(Height);
	for (std::uint32_t Index = 0; Index < Width * Height; ++Index)
	{
		Writer.F32(Value);
	}
	return Payload;
}

/// @brief Builds a one-point `TerrainSampleReq` payload.
[[nodiscard]] std::vector<std::byte> AgentBusMakeSample(float WorldX, float WorldZ)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.U32(1u);
	Writer.F32(WorldX);
	Writer.F32(WorldZ);
	return Payload;
}

/// @brief Builds the `EntityBatchCreateReq` payload for `Count` small cubes around a world position.
[[nodiscard]] std::vector<std::byte> AgentBusMakeCreate(std::uint32_t Count, float BaseX, float BaseZ)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.U32(Count);
	for (std::uint32_t Index = 0; Index < Count; ++Index)
	{
		Maho::AgentBus::FMaspEntityCreateRecord Record;
		Record.Position[0] = BaseX + static_cast<float>(Index) * 0.75f;
		Record.Position[1] = 1.0f;
		Record.Position[2] = BaseZ;
		Record.Rotation[1] = static_cast<float>(Index) * 0.25f;
		Record.Scale[0]    = 1.0f;
		Record.Scale[1]    = 1.0f;
		Record.Scale[2]    = 1.0f;
		Record.MeshId      = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Cube);
		Record.Color[0]    = 0.85f;
		Record.Color[1]    = 0.55f;
		Record.Color[2]    = 0.25f;
		Record.Color[3]    = 1.0f;
		Maho::AgentBus::MaspWriteEntityCreateRecord(Writer, Record);
	}
	return Payload;
}

/// @brief Builds a `PcgScatterCellReq` payload for one cell.
[[nodiscard]] std::vector<std::byte> AgentBusMakeScatter(std::int32_t CellX, std::int32_t CellZ,
	std::uint32_t Seed)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.U32(static_cast<std::uint32_t>(CellX));
	Writer.U32(static_cast<std::uint32_t>(CellZ));
	Writer.U32(Seed);
	Writer.F32(8.0f);   // MinSpacing (metres)
	Writer.F32(0.8f);   // Density
	Writer.F32(0.0f);   // MinHeight
	Writer.F32(300.0f); // MaxHeight
	Writer.F32(60.0f);  // MaxSlopeDeg
	Writer.U8(0u);      // SpawnEntities
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	return Payload;
}

/// @brief Lock-free monotonic min / max on an atomic `uint64_t` (never a plain read-modify-write).
void AgentBusAtomicMax(std::atomic<std::uint64_t>& Target, std::uint64_t Value)
{
	std::uint64_t Current = Target.load(std::memory_order_relaxed);
	while (Value > Current
		&& !Target.compare_exchange_weak(Current, Value, std::memory_order_acq_rel))
	{
	}
}

void AgentBusAtomicMin(std::atomic<std::uint64_t>& Target, std::uint64_t Value)
{
	std::uint64_t Current = Target.load(std::memory_order_relaxed);
	while (Value < Current
		&& !Target.compare_exchange_weak(Current, Value, std::memory_order_acq_rel))
	{
	}
}

/// @brief Reads the height a `TerrainSampleReq` reply carries.
[[nodiscard]] float AgentBusSampleHeight(const FAgentBusClientReply& Reply, bool& bOutOk)
{
	Maho::AgentBus::FMaspReader Reader(Reply.Response.Body);
	float                       Height = 0.0f;
	float                       Nx     = 0.0f;
	float                       Ny     = 0.0f;
	float                       Nz     = 0.0f;
	bOutOk = Reader.F32(Height) && Reader.F32(Nx) && Reader.F32(Ny) && Reader.F32(Nz);
	return Height;
}

/// @brief The per-connection script: handshake, the pipelined load, the undo (10 agents), two probes.
void RunAgentBusAgentConnection(int Index, FAgentBusClientContext& Context)
{
	using namespace Maho::AgentBus;

	// Every agent waits here until all 100 threads exist, so the connects below happen together. That is
	// what makes the Phase B load window a measurement of the BUS: creating 100 OS threads is not
	// instantaneous (the last one can appear ~0.6 s after the first on a loaded box), and without this
	// rendezvous the "100 agents loaded at the same time" fixture would be paced by thread creation.
	if (Context.StartBarrier != nullptr)
	{
		Context.StartBarrier->arrive_and_wait();
	}

	FAgentBusTestReport& Report = *Context.Report;
	const auto Expect = [&Report, Index](bool bCondition, const char* Label)
	{
		Report.Checks.fetch_add(1, std::memory_order_relaxed);
		if (!bCondition)
		{
			Report.Failures.fetch_add(1, std::memory_order_relaxed);
			std::fprintf(stderr, "[FAIL] agentbus[%d] %s\n", Index, Label);
		}
	};

	const std::uint32_t RegionX = static_cast<std::uint32_t>(static_cast<std::uint32_t>(Index)
								 % KAgentBusGridColumns)
		* Context.CellTexels;
	const std::uint32_t RegionZ = static_cast<std::uint32_t>(static_cast<std::uint32_t>(Index)
								 / KAgentBusGridColumns)
		* Context.CellTexels;
	const float RegionCenterX =
		AgentBusTexelToWorld(RegionX + KAgentBusRegionTexels / 2u, Context.Resolution, Context.WorldSizeX);
	const float RegionCenterZ =
		AgentBusTexelToWorld(RegionZ + KAgentBusRegionTexels / 2u, Context.Resolution, Context.WorldSizeZ);

	bool           bReady = false;
	FAgentBusClientSocket Socket;
	{
		std::string Error;
		if (!Socket.Connect(Context.Port, Error))
		{
			Expect(false, "agent connection established");
			std::fprintf(stderr, "[AgentHost] agentbus[%d] connect: %s\n", Index, Error.c_str());
		}
		else
		{
			std::uint32_t SessionId = 0;
			FMaspHelloResponse Hello;
			if (!AgentBusHandshake(Socket, "agent-" + std::to_string(Index), SessionId, Hello, Error))
			{
				Expect(false, "agent handshake answered with a session id");
				std::fprintf(stderr, "[AgentHost] agentbus[%d] hello: %s\n", Index, Error.c_str());
			}
			else
			{
				bReady                       = true;
				Report.SessionIds[Index]     = SessionId;
				Expect(Hello.TerrainResolution == Context.Resolution,
					"HelloResponse published the live terrain resolution");
				Expect(Hello.CellTexels == Context.CellTexels,
					"HelloResponse published the spatial cell size");
				Expect(std::fabs(Hello.WorldSizeX - Context.WorldSizeX) < 0.5f,
					"HelloResponse published the world extent");
				Expect(std::fabs(Hello.HeightScale - KAgentBusTerrainHeightScale) < 0.5f,
					"HelloResponse published the terrain height scale");
			}
		}
	}

	// ── The pipelined load: every request below goes out WITHOUT waiting for an answer, so the server
	//    sees 100 genuinely multiplexed streams. The per-agent order matters for the undo test: the
	//    LAST edit of every agent must be one of its own-region brushes.

	std::vector<std::uint64_t>                SentIds;
	std::unordered_map<std::uint64_t, FAgentBusClientReply> Replies;
	std::uint64_t                             NextRequestId = 2; // 1 was the hello
	std::uint32_t                             CreatedHere   = 0;

	if (bReady)
	{
		const std::string Error;
		(void)Error;

		// 1) Two batch creates (8 + 8 entities).
		for (std::uint32_t Batch = 0; Batch < KAgentBusCreateBatches; ++Batch)
		{
			const std::vector<std::byte> Payload = AgentBusMakeCreate(KAgentBusEntitiesPerBatch,
				RegionCenterX + static_cast<float>(Batch) * 2.0f, RegionCenterZ);
			SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::EntityBatchCreateReq,
				NextRequestId, Payload));
		}
		// 2) One blue-noise scatter over this agent's own cell.
		SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::PcgScatterCellReq, NextRequestId,
			AgentBusMakeScatter(static_cast<std::int32_t>(Index % static_cast<int>(KAgentBusGridColumns)),
				static_cast<std::int32_t>(Index / static_cast<int>(KAgentBusGridColumns)),
				static_cast<std::uint32_t>(Index) + 1u)));
		// 3) The OVERLAPPING centre brushes (first 20 agents only).
		if (Index < static_cast<int>(KAgentBusCenterAgents))
		{
			for (std::uint32_t Brush = 0; Brush < KAgentBusCenterBrushCount; ++Brush)
			{
				SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::TerrainBrushDeltaReq,
					NextRequestId,
					AgentBusMakeBrush(KAgentBusCenterOffset, KAgentBusCenterOffset, KAgentBusCenterTexels,
						KAgentBusCenterTexels, 1.0f)));
			}
		}
		// 4) The agent's OWN 20 brushes -- the last one is what the undo test rewinds.
		for (std::uint32_t Brush = 0; Brush < KAgentBusBrushCount; ++Brush)
		{
			SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::TerrainBrushDeltaReq,
				NextRequestId,
				AgentBusMakeBrush(RegionX, RegionZ, KAgentBusRegionTexels, KAgentBusRegionTexels, 1.0f)));
		}
		// 5) Read-only traffic on the same connection.
		for (std::uint32_t Sample = 0; Sample < KAgentBusSampleCount; ++Sample)
		{
			SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::TerrainSampleReq,
				NextRequestId, AgentBusMakeSample(RegionCenterX, RegionCenterZ)));
		}
		for (std::uint32_t Summary = 0; Summary < KAgentBusSummaryCount; ++Summary)
		{
			SentIds.push_back(
				AgentBusSendRequest(Socket, EMaspMessageType::SceneSummaryReq, NextRequestId, {}));
		}
		for (std::uint32_t Query = 0; Query < KAgentBusLeaseQueryCount; ++Query)
		{
			SentIds.push_back(
				AgentBusSendRequest(Socket, EMaspMessageType::LeaseQueryRequest, NextRequestId, {}));
		}
		for (std::uint32_t Ping = 0; Ping < KAgentBusPingCount; ++Ping)
		{
			const std::array<std::byte, 8> Token{ std::byte{ 0xA5 }, std::byte{ 0x5A }, std::byte{ 0 },
				std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 },
				std::byte{ static_cast<unsigned char>(Index & 0xFF) } };
			SentIds.push_back(AgentBusSendRequest(Socket, EMaspMessageType::PingRequest, NextRequestId,
				std::span<const std::byte>(Token.data(), Token.size())));
		}

		Report.RequestsSent.fetch_add(SentIds.size(), std::memory_order_relaxed);
		const auto LoadSendBegin = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		AgentBusAtomicMin(Report.LoadFirstSendNs, LoadSendBegin);
		Report.LoadRequests.fetch_add(SentIds.size(), std::memory_order_relaxed);
		std::string CollectError;
		if (!AgentBusCollectReplies(Socket, SentIds.size(), Replies, CollectError))
		{
			Expect(false, "every pipelined request was answered");
			std::fprintf(stderr, "[AgentHost] agentbus[%d] collect: %s\n", Index, CollectError.c_str());
			bReady = false;
		}
		const auto LoadRecvEnd = static_cast<std::uint64_t>(
			std::chrono::duration_cast<std::chrono::nanoseconds>(
				std::chrono::steady_clock::now().time_since_epoch()).count());
		AgentBusAtomicMax(Report.LoadLastRecvNs, LoadRecvEnd);
	}

	// ── Verify the load round: every RequestId came back exactly once, and every op is `Ok`.
	if (bReady)
	{
		Expect(Replies.size() == SentIds.size(),
			"one reply per pipelined request (zero lost, zero duplicated)");
		std::size_t OkCount = 0;
		for (const std::uint64_t RequestId : SentIds)
		{
			const auto It = Replies.find(RequestId);
			Expect(It != Replies.end(), "every RequestId was echoed back verbatim");
			if (It != Replies.end() && It->second.Response.Status == EMaspStatusType::Ok)
			{
				++OkCount;
			}
		}
		Report.RequestsReceived.fetch_add(Replies.size(), std::memory_order_relaxed);
		Report.CompletedOps.fetch_add(OkCount, std::memory_order_relaxed);

		// The two batch creates answered with the entity handles they produced.
		std::size_t CreateReplies = 0;
		for (const std::uint64_t RequestId : SentIds)
		{
			const auto It = Replies.find(RequestId);
			if (It == Replies.end())
			{
				continue;
			}
			const FMaspGenericResponse& Response = It->second.Response;
			if (Response.OpType != EMaspMessageType::EntityBatchCreateReq
				|| Response.Status != EMaspStatusType::Ok)
			{
				continue;
			}
			++CreateReplies;
			FMaspReader Reader(Response.Body);
			std::uint32_t Count = 0;
			if (Reader.U32(Count))
			{
				CreatedHere += Count;
			}
		}
		Expect(CreateReplies == KAgentBusCreateBatches,
			"both EntityBatchCreateReq batches answered");
		Expect(CreatedHere == KAgentBusCreateBatches * KAgentBusEntitiesPerBatch,
			"every requested entity was created");
	}

	Report.CreatedEntities[Index] = CreatedHere;

	// ── Barrier 1: every agent's load round is fully committed.
	Context.LoadBarrier->arrive_and_wait();

	// ── Probe 1: the height of this agent's region AFTER its 20 brushes (and before the undo).
	float BeforeHeight = 0.0f;
	if (bReady)
	{
		std::uint64_t                                   ProbeId   = NextRequestId++;
		std::unordered_map<std::uint64_t, FAgentBusClientReply> ProbeReplies;
		(void)AgentBusSendRequest(Socket, EMaspMessageType::TerrainSampleReq, ProbeId,
			AgentBusMakeSample(RegionCenterX, RegionCenterZ));
		// `AgentBusSendRequest` already bumped `NextRequestId`, so recompute the id it used.
		ProbeId = NextRequestId - 1u;
		std::string ProbeError;
		if (AgentBusCollectReplies(Socket, 1, ProbeReplies, ProbeError))
		{
			const auto It = ProbeReplies.find(ProbeId);
			if (It != ProbeReplies.end())
			{
				bool bHeightOk = false;
				BeforeHeight   = AgentBusSampleHeight(It->second, bHeightOk);
				Expect(bHeightOk, "the region probe answered a full height + normal triplet");
			}
			Report.RequestsReceived.fetch_add(1, std::memory_order_relaxed);
			Report.CompletedOps.fetch_add(1, std::memory_order_relaxed);
		}
		Report.RequestsSent.fetch_add(1, std::memory_order_relaxed);
	}
	Report.BeforeHeights[Index] = BeforeHeight;

	// ── The undo: only agents 1..10 rewind, and only their OWN last brush.
	if (bReady && Index >= KAgentBusUndoFirstAgent && Index <= KAgentBusUndoLastAgent)
	{
		const std::array<std::byte, 1> Force{ std::byte{ 0 } };
		const std::uint64_t            UndoId = AgentBusSendRequest(
            Socket, EMaspMessageType::AgentUndoReq, NextRequestId,
            std::span<const std::byte>(Force.data(), Force.size()));
		std::unordered_map<std::uint64_t, FAgentBusClientReply> UndoReplies;
		std::string                                              UndoError;
		if (!AgentBusCollectReplies(Socket, 1, UndoReplies, UndoError))
		{
			Expect(false, "AgentUndoReq was answered");
		}
		else
		{
			const auto It = UndoReplies.find(UndoId);
			Expect(It != UndoReplies.end(), "AgentUndoReq echoed its RequestId");
			if (It != UndoReplies.end())
			{
				Expect(It->second.Response.Status == EMaspStatusType::Ok,
					"AgentUndoReq rewound this agent's last edit");
				Report.CompletedOps.fetch_add(1, std::memory_order_relaxed);
			}
			Report.RequestsReceived.fetch_add(1, std::memory_order_relaxed);
		}
		Report.RequestsSent.fetch_add(1, std::memory_order_relaxed);
	}

	// ── Barrier 2: the undo storm is over; now measure the rollback and the isolation.
	Context.UndoBarrier->arrive_and_wait();

	float AfterHeight = 0.0f;
	if (bReady)
	{
		const std::uint64_t ProbeId = AgentBusSendRequest(Socket, EMaspMessageType::TerrainSampleReq,
			NextRequestId, AgentBusMakeSample(RegionCenterX, RegionCenterZ));
		std::unordered_map<std::uint64_t, FAgentBusClientReply> ProbeReplies;
		std::string                                              ProbeError;
		if (AgentBusCollectReplies(Socket, 1, ProbeReplies, ProbeError))
		{
			const auto It = ProbeReplies.find(ProbeId);
			if (It != ProbeReplies.end())
			{
				bool bHeightOk = false;
				AfterHeight    = AgentBusSampleHeight(It->second, bHeightOk);
				(void)bHeightOk;
			}
		}
		Report.RequestsSent.fetch_add(1, std::memory_order_relaxed);
		Report.RequestsReceived.fetch_add(1, std::memory_order_relaxed);
		Report.CompletedOps.fetch_add(1, std::memory_order_relaxed);
	}
	Report.AfterHeights[Index] = AfterHeight;

	Socket.Close();
}

/// @brief One request/response round trip on a control connection (used by the conflict phase).
[[nodiscard]] bool AgentBusRoundTrip(FAgentBusClientSocket& Socket, std::uint64_t& NextRequestId,
	Maho::AgentBus::EMaspMessageType Type, std::span<const std::byte> Payload,
	FAgentBusClientReply& OutReply)
{
	const std::uint64_t RequestId = AgentBusSendRequest(Socket, Type, NextRequestId, Payload);
	std::unordered_map<std::uint64_t, FAgentBusClientReply> Replies;
	std::string                                              Error;
	if (!AgentBusCollectReplies(Socket, 1, Replies, Error))
	{
		return false;
	}
	const auto It = Replies.find(RequestId);
	if (It == Replies.end())
	{
		return false;
	}
	OutReply = It->second;
	return true;
}

/// @brief The whole `--test-agent-bus` matrix, executed on its own client thread.
///
/// Running it off the frame thread is the point: the 100 connections are REAL foreign peers hammering
/// the IOCP server while `main` keeps pumping `PumpFrame` at its frame safety point.
void RunAgentBusMatrix(std::uint16_t Port, FAgentBusTestReport& Report,
	std::atomic<bool>& bAbort)
{
	using namespace Maho::AgentBus;
	const auto MatrixBegin = std::chrono::steady_clock::now();

	FAgentBusClientContext Context;
	Context.Port     = Port;
	Context.Report   = &Report;
	Context.CellTexels = 32;
	Context.Resolution = KAgentBusTerrainResolution;
	Context.WorldSizeX = KAgentBusTerrainWorldSize;
	Context.WorldSizeZ = KAgentBusTerrainWorldSize;

	const auto Expect = [&Report](bool bCondition, const char* Label)
	{
		Report.Checks.fetch_add(1, std::memory_order_relaxed);
		if (!bCondition)
		{
			Report.Failures.fetch_add(1, std::memory_order_relaxed);
			std::fprintf(stderr, "[FAIL] agentbus: %s\n", Label);
		}
	};

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase A -- the protocol / conflict matrix on two control connections.
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		FAgentBusClientSocket Owner;
		FAgentBusClientSocket Rival;
		std::string           Error;
		const bool            bOwnerOk = Owner.Connect(Port, Error);
		Expect(bOwnerOk, "control connection 1 established");
		const bool bRivalOk = Rival.Connect(Port, Error);
		Expect(bRivalOk, "control connection 2 established");

		std::uint32_t      OwnerSession = 0;
		std::uint32_t      RivalSession = 0;
		FMaspHelloResponse Hello;
		if (bOwnerOk)
		{
			Expect(AgentBusHandshake(Owner, "control-owner", OwnerSession, Hello, Error),
				"control connection 1 completed the hello handshake");
			Expect(Hello.TerrainResolution == KAgentBusTerrainResolution,
				"the handshake carries the 513-texel terrain resolution");
		}
		if (bRivalOk)
		{
			Expect(AgentBusHandshake(Rival, "control-rival", RivalSession, Hello, Error),
				"control connection 2 completed the hello handshake");
		}
		Expect(OwnerSession != 0u && RivalSession != 0u && OwnerSession != RivalSession,
			"the two control sessions received DISTINCT session ids");

		std::uint64_t OwnerRequestId = 2;
		std::uint64_t RivalRequestId = 2;
		FAgentBusClientReply Reply;

		// ── 1) Flatten the shared centre rect to a known baseline, so `baseline + 200` cannot clamp.
		if (bOwnerOk)
		{
			const bool bFlattened = AgentBusRoundTrip(Owner, OwnerRequestId,
				EMaspMessageType::TerrainSetHeightReq,
				AgentBusMakeSetHeight(0u, KAgentBusCenterOffset, KAgentBusCenterOffset,
					KAgentBusCenterTexels, KAgentBusCenterTexels, KAgentBusCenterBaseline),
				Reply);
			Expect(bFlattened && Reply.Response.Status == EMaspStatusType::Ok,
				"the centre rect was flattened to the baseline (ExpectedRevision == 0 == force)");

			const std::vector<std::byte> Sample = AgentBusMakeSample(
				AgentBusTexelToWorld(KAgentBusCenterOffset + KAgentBusCenterTexels / 2u,
					KAgentBusTerrainResolution, KAgentBusTerrainWorldSize),
				AgentBusTexelToWorld(KAgentBusCenterOffset + KAgentBusCenterTexels / 2u,
					KAgentBusTerrainResolution, KAgentBusTerrainWorldSize));
			bool bSampleOk = AgentBusRoundTrip(Owner, OwnerRequestId,
				EMaspMessageType::TerrainSampleReq, Sample, Reply);
			if (bSampleOk)
			{
				bool       bHeightOk = false;
				const float Height   = AgentBusSampleHeight(Reply, bHeightOk);
				Report.FlattenedHeight = Height;
				Expect(bHeightOk && std::fabs(Height - KAgentBusCenterBaseline) < 1.0e-3f,
					"the flattened centre samples back at exactly the baseline height");
			}
			else
			{
				Expect(false, "the post-flatten centre sample was answered");
			}
		}

		// ── 2) Spatial lease: Exclusive on cell (0,0) -> the rival gets `Conflict`, and so does its
		//       brush; then the owner releases and the rival acquires the same cell successfully.
		if (bOwnerOk && bRivalOk)
		{
			const auto MakeLease = [](EMaspLeaseModeType Mode, std::int32_t CellX, std::int32_t CellZ)
			{
				std::vector<std::byte> Payload;
				FMaspWriter            Writer(Payload);
				Writer.U8(static_cast<std::uint8_t>(Mode));
				Writer.U8(0u);
				Writer.U16(1u);
				Writer.U32(30000u);
				Writer.U32(static_cast<std::uint32_t>(CellX));
				Writer.U32(static_cast<std::uint32_t>(CellZ));
				return Payload;
			};
			const auto MakeRelease = [](std::int32_t CellX, std::int32_t CellZ)
			{
				std::vector<std::byte> Payload;
				FMaspWriter            Writer(Payload);
				Writer.U16(1u);
				Writer.U16(0u);
				Writer.U32(static_cast<std::uint32_t>(CellX));
				Writer.U32(static_cast<std::uint32_t>(CellZ));
				return Payload;
			};

			const std::vector<std::byte> Acquire = MakeLease(EMaspLeaseModeType::Exclusive, 0, 0);
			Expect(AgentBusRoundTrip(Owner, OwnerRequestId, EMaspMessageType::LeaseAcquireRequest, Acquire,
					   Reply)
					&& Reply.Response.Status == EMaspStatusType::Ok,
				"session A acquired an EXCLUSIVE lease on cell (0,0)");

			Expect(AgentBusRoundTrip(Rival, RivalRequestId, EMaspMessageType::LeaseAcquireRequest, Acquire,
					   Reply)
					&& Reply.Response.Status == EMaspStatusType::Conflict,
				"session B was refused the SAME exclusive cell with Conflict");
			if (Reply.Response.Status == EMaspStatusType::Conflict)
			{
				++Report.LeaseConflictCount;
				// The body names the current holder, which is what lets an agent back off politely.
				FMaspReader  Reader(Reply.Response.Body);
				std::uint32_t Holder = 0;
				Expect(Reader.U32(Holder) && Holder == OwnerSession,
					"the Conflict body named the session that holds the cell");
			}

			// A brush into a cell another session holds exclusively is refused too (a 4x4 rect inside
			// cell (0,0), i.e. texels [0,4) x [0,4)).
			Expect(AgentBusRoundTrip(Rival, RivalRequestId, EMaspMessageType::TerrainBrushDeltaReq,
					   AgentBusMakeBrush(0u, 0u, 4u, 4u, 1.0f), Reply)
					&& Reply.Response.Status == EMaspStatusType::Conflict,
				"session B's brush into session A's exclusive cell was refused with Conflict");
			++Report.RejectedBrushCount;

			Expect(AgentBusRoundTrip(Owner, OwnerRequestId, EMaspMessageType::LeaseReleaseRequest,
					   MakeRelease(0, 0), Reply)
					&& Reply.Response.Status == EMaspStatusType::Ok,
				"session A released its exclusive lease");

			Expect(AgentBusRoundTrip(Rival, RivalRequestId, EMaspMessageType::LeaseAcquireRequest, Acquire,
					   Reply)
					&& Reply.Response.Status == EMaspStatusType::Ok,
				"session B acquired the cell once session A released it");
			(void)AgentBusRoundTrip(Rival, RivalRequestId, EMaspMessageType::LeaseReleaseRequest,
				MakeRelease(0, 0), Reply);
		}

		// ── 3) OCC: TWO agents fire an overwrite carrying the SAME stale revision. Exactly one may
		//       commit; the other must be told Conflict with the live revision.
		if (bOwnerOk && bRivalOk)
		{
			constexpr std::uint32_t OccOffsetX = 500u;
			constexpr std::uint32_t OccOffsetZ = 500u;
			constexpr std::uint32_t OccTexels  = 8u;

			FAgentBusClientReply Initial;
			Expect(AgentBusRoundTrip(Owner, OwnerRequestId, EMaspMessageType::TerrainSetHeightReq,
					   AgentBusMakeSetHeight(0u, OccOffsetX, OccOffsetZ, OccTexels, OccTexels, 42.0f),
					   Initial)
					&& Initial.Response.Status == EMaspStatusType::Ok,
				"the OCC rect was seeded with one forced overwrite");
			const std::uint64_t SeedRevision = Initial.Response.CellOrEntityRev;
			Expect(SeedRevision != 0u, "the seeded overwrite answered a non-zero cell revision");

			// Both requests go out BEFORE either answer is read: genuinely concurrent on the wire.
			const std::vector<std::byte> OwnerPayload = AgentBusMakeSetHeight(SeedRevision, OccOffsetX,
				OccOffsetZ, OccTexels, OccTexels, 60.0f);
			const std::vector<std::byte> RivalPayload = AgentBusMakeSetHeight(SeedRevision, OccOffsetX,
				OccOffsetZ, OccTexels, OccTexels, 70.0f);
			const std::uint64_t OwnerId = AgentBusSendRequest(Owner,
				EMaspMessageType::TerrainSetHeightReq, OwnerRequestId, OwnerPayload);
			const std::uint64_t RivalId = AgentBusSendRequest(Rival,
				EMaspMessageType::TerrainSetHeightReq, RivalRequestId, RivalPayload);

			std::unordered_map<std::uint64_t, FAgentBusClientReply> OwnerReplies;
			std::unordered_map<std::uint64_t, FAgentBusClientReply> RivalReplies;
			std::string                                              OccError;
			const bool bOwnerCollected = AgentBusCollectReplies(Owner, 1, OwnerReplies, OccError);
			const bool bRivalCollected = AgentBusCollectReplies(Rival, 1, RivalReplies, OccError);
			Expect(bOwnerCollected && bRivalCollected, "both concurrent overwrites were answered");

			EMaspStatusType OwnerStatus = EMaspStatusType::InternalError;
			EMaspStatusType RivalStatus = EMaspStatusType::InternalError;
			if (const auto It = OwnerReplies.find(OwnerId); It != OwnerReplies.end())
			{
				OwnerStatus = It->second.Response.Status;
			}
			if (const auto It = RivalReplies.find(RivalId); It != RivalReplies.end())
			{
				RivalStatus = It->second.Response.Status;
			}
			Report.OccOkCount = ((OwnerStatus == EMaspStatusType::Ok) ? 1u : 0u)
				+ ((RivalStatus == EMaspStatusType::Ok) ? 1u : 0u);
			Report.OccConflictCount = ((OwnerStatus == EMaspStatusType::Conflict) ? 1u : 0u)
				+ ((RivalStatus == EMaspStatusType::Conflict) ? 1u : 0u);
			Expect(Report.OccOkCount == 1u && Report.OccConflictCount == 1u,
				"exactly ONE of two concurrent same-revision overwrites committed, the other got Conflict");
			Expect(OwnerStatus != RivalStatus,
				"the two concurrent overwrites produced DIFFERENT statuses (no silent clobber)");

			// The live revision must have advanced by exactly one, and the surviving value is the
			// winner's (never a blend of both).
			const Maho::AgentBus::FMaspGenericResponse& Winner =
				(OwnerStatus == EMaspStatusType::Ok) ? OwnerReplies[OwnerId].Response
													 : RivalReplies[RivalId].Response;
			Expect(Winner.CellOrEntityRev == SeedRevision + 1u,
				"the committed overwrite advanced the cell revision by exactly one");
			Report.OccValueAfter = (OwnerStatus == EMaspStatusType::Ok) ? 60.0f : 70.0f;

			const std::vector<std::byte> OccSample = AgentBusMakeSample(
				AgentBusTexelToWorld(OccOffsetX + OccTexels / 2u, KAgentBusTerrainResolution,
					KAgentBusTerrainWorldSize),
				AgentBusTexelToWorld(OccOffsetZ + OccTexels / 2u, KAgentBusTerrainResolution,
					KAgentBusTerrainWorldSize));
			FAgentBusClientReply OccRead;
			if (AgentBusRoundTrip(Owner, OwnerRequestId, EMaspMessageType::TerrainSampleReq, OccSample,
					OccRead))
			{
				bool bHeightOk = false;
				const float Height = AgentBusSampleHeight(OccRead, bHeightOk);
				Expect(bHeightOk && std::fabs(Height - Report.OccValueAfter) < 1.0e-2f,
					"the committed overwrite's value is exactly what the rect samples back");
			}
		}

		Owner.Close();
		Rival.Close();
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase B -- 100 concurrent long-lived connections, all loaded at the same time.
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	std::barrier<> StartBarrier(KAgentBusAgentCount);
	std::barrier LoadBarrier(KAgentBusAgentCount);
	std::barrier UndoBarrier(KAgentBusAgentCount);
	Context.StartBarrier = &StartBarrier;
	Context.LoadBarrier = &LoadBarrier;
	Context.UndoBarrier = &UndoBarrier;

	{
		std::vector<std::thread> Agents;
		Agents.reserve(KAgentBusAgentCount);
		for (int Index = 0; Index < KAgentBusAgentCount; ++Index)
		{
			Agents.emplace_back([Index, &Context]() { RunAgentBusAgentConnection(Index, Context); });
		}
		for (std::thread& Agent : Agents)
		{
			Agent.join();
		}
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase C -- the global assertions: reduction exactness, undo isolation, throughput.
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	{
		// Every agent got a UNIQUE session id.
		std::unordered_set<std::uint32_t> Unique;
		for (const std::uint32_t SessionId : Report.SessionIds)
		{
			if (SessionId != 0u)
			{
				Unique.insert(SessionId);
			}
			else
			{
				Report.NotFoundSessions.fetch_add(1, std::memory_order_relaxed);
			}
		}
		Report.UniqueSessions.store(static_cast<std::uint32_t>(Unique.size()));
		Expect(Unique.size() == static_cast<std::size_t>(KAgentBusAgentCount),
			"HARD: 100 concurrent connections received 100 UNIQUE session ids");

		// ── The overlapping reduction: 20 agents x 10 brushes x +1.0f must sum to exactly +200.
		FAgentBusClientSocket Verifier;
		std::string           Error;
		std::uint32_t         VerifierSession = 0;
		FMaspHelloResponse    Hello;
		if (Verifier.Connect(Port, Error)
			&& AgentBusHandshake(Verifier, "verifier", VerifierSession, Hello, Error))
		{
			std::uint64_t VerifierRequestId = 2;
			FAgentBusClientReply Reply;
			const std::vector<std::byte> CenterSample = AgentBusMakeSample(
				AgentBusTexelToWorld(KAgentBusCenterOffset + KAgentBusCenterTexels / 2u,
					KAgentBusTerrainResolution, KAgentBusTerrainWorldSize),
				AgentBusTexelToWorld(KAgentBusCenterOffset + KAgentBusCenterTexels / 2u,
					KAgentBusTerrainResolution, KAgentBusTerrainWorldSize));
			if (AgentBusRoundTrip(Verifier, VerifierRequestId, EMaspMessageType::TerrainSampleReq,
					CenterSample, Reply))
			{
				bool       bHeightOk = false;
				const float Height   = AgentBusSampleHeight(Reply, bHeightOk);
				Report.CenterHeightAfter = Height;
				Expect(bHeightOk, "the centre probe answered a height after the reduction");
				Expect(std::fabs(Height - (KAgentBusCenterBaseline
									   + static_cast<float>(KAgentBusCenterAgents
										   * KAgentBusCenterBrushCount)))
						< 1.0e-3f,
					"HARD: 200 overlapping +1.0f brushes reduced to EXACTLY baseline + 200.0f "
					"(zero lost updates)");
			}
			else
			{
				Expect(false, "the post-reduction centre probe was answered");
			}
			Verifier.Close();
		}
		else
		{
			Expect(false, "the verification connection was established");
		}

		// ── Per-agent undo isolation.
		bool bIsolated = true;
		for (int Index = 0; Index < KAgentBusAgentCount; ++Index)
		{
			const bool bUndid = (Index >= KAgentBusUndoFirstAgent && Index <= KAgentBusUndoLastAgent);
			const float Delta = Report.AfterHeights[Index] - Report.BeforeHeights[Index];
			if (bUndid)
			{
				// Its own last brush was +1.0f and is the ONLY thing that may have moved.
				if (std::fabs(Delta + 1.0f) > 1.0e-3f)
				{
					bIsolated = false;
					std::fprintf(stderr,
						"[FAIL] agentbus: agent %d undo moved its region by %.6f, expected -1.0\n",
						Index, static_cast<double>(Delta));
				}
			}
			else if (std::fabs(Delta) > 0.0f)
			{
				bIsolated = false;
				std::fprintf(stderr,
					"[FAIL] agentbus: agent %d region moved by %.6f although it never undid\n", Index,
					static_cast<double>(Delta));
			}
		}
		Report.bUndoIsolated = bIsolated;
		Expect(bIsolated,
			"HARD: the 10 undos rewound exactly their own region by 1.0 and touched NOTHING else");

		// ── Every request matched, and the workload really ran.
		const std::uint64_t Sent     = Report.RequestsSent.load();
		const std::uint64_t Received = Report.RequestsReceived.load();
		Report.bAllResponsesMatched  = (Sent == Received);
		Expect(Sent == Received, "HARD: every request sent received exactly one matching reply");
		Expect(Sent >= 5000u, "HARD: the matrix completed at least 5,000 requests");
		Report.TotalRequests = Sent;
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Phase D -- M-F3: `InspectDiagReq (0x0067)` and the ASYNCHRONOUS `PerfCaptureWindowReq (0x0066)`.
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// The window request is the whole point of the phase: it is answered ONCE, several frames later, by
	// `PumpPerfCapture` -- exactly like a capture sequence -- so this block proves the request itself is
	// non-blocking (it returns nothing immediately) and that the reply still carries the complete
	// structured report. Its `Report` counters stay untouched on purpose: the global
	// "sent == received" assertion above belongs to the 100-agent matrix, not to this probe.
	{
		FAgentBusClientSocket Probe;
		std::uint32_t         ProbeSession = 0;
		Maho::AgentBus::FMaspHelloResponse ProbeHello;
		std::string           ProbeError;
		if (Probe.Connect(Port, ProbeError)
			&& AgentBusHandshake(Probe, "perf-probe", ProbeSession, ProbeHello, ProbeError))
		{
			std::uint64_t ProbeRequestId = 2;

			// ── 1) the synchronous diag table ───────────────────────────────────────────────────────
			FAgentBusClientReply DiagReply;
			const bool bDiagAnswered = AgentBusRoundTrip(Probe, ProbeRequestId,
				EMaspMessageType::InspectDiagReq, {}, DiagReply);
			Expect(bDiagAnswered && DiagReply.Response.Status == EMaspStatusType::Ok,
				"agentbus: InspectDiagReq (0x0067) was answered Ok");
			if (bDiagAnswered)
			{
				Maho::AgentBus::FMaspReader Reader(
					std::span<const std::byte>(DiagReply.Response.Body.data(), DiagReply.Response.Body.size()));
				std::string DiagJson;
				Expect(Maho::AgentBus::MaspReadJsonReply(Reader, DiagJson),
					"agentbus: InspectDiagReq answered a [u32 len][json] body");
				Expect(DiagJson.find("\"subsystems\"") != std::string::npos
						&& DiagJson.find("\"subsystemCount\"") != std::string::npos,
					"agentbus: InspectDiagReq carries the per-subsystem IDiag counter table");
			}

			// ── 2) the asynchronous bounded window ───────────────────────────────────────────────────
			// A workspace-relative ASCII path: the capture runs inside the engine's own process, and a
			// directory outside the working tree may not be writable there (the same reason the MCP
			// bundle lives under `Saved/`).
			const std::filesystem::path BusBundlePath =
				std::filesystem::path("Saved") / "AgentHostTest" / "agentbus_perf_bundle.json";
			Maho::AgentBus::FMaspPerfCaptureRequest PerfRequest;
			PerfRequest.Frames       = 4;
			PerfRequest.WarmupFrames = 1;
			PerfRequest.TopK         = 5;
			PerfRequest.OutputPath   = ToUtf8(BusBundlePath);

			std::vector<std::byte> PerfPayload;
			Maho::AgentBus::MaspEncodePerfCaptureRequest(PerfRequest, PerfPayload);
			const std::uint64_t PerfId = AgentBusSendRequest(Probe,
				EMaspMessageType::PerfCaptureWindowReq, ProbeRequestId, PerfPayload);

			// The reply arrives only after the host pumped `warmupFrames + frames` frames; the socket's
			// 20 s receive timeout is the bound (a stalled host answers on its own 30 s timeout instead).
			std::unordered_map<std::uint64_t, FAgentBusClientReply> PerfReplies;
			std::string                                              PerfError;
			const bool bPerfAnswered = AgentBusCollectReplies(Probe, 1, PerfReplies, PerfError);
			Expect(bPerfAnswered, "agentbus: PerfCaptureWindowReq (0x0066) received its async reply");
			if (bPerfAnswered)
			{
				const auto It = PerfReplies.find(PerfId);
				Expect(It != PerfReplies.end(),
					"agentbus: the async perf reply echoed the ORIGINAL RequestId");
				if (It != PerfReplies.end())
				{
					Expect(It->second.Response.Status == EMaspStatusType::Ok,
						"agentbus: PerfCaptureWindowReq completed Ok (no BusyBackpressure)");
					Maho::AgentBus::FMaspReader Reader(std::span<const std::byte>(
						It->second.Response.Body.data(), It->second.Response.Body.size()));
					std::string PerfJson;
					Expect(Maho::AgentBus::MaspReadJsonReply(Reader, PerfJson),
						"agentbus: the async reply carried a [u32 len][json] document");
					Expect(PerfJson.find("\"summary\"") != std::string::npos
							&& PerfJson.find("\"bottleneck\"") != std::string::npos
							&& PerfJson.find("\"frameStats\"") != std::string::npos
							&& PerfJson.find("\"cpuHotspots\"") != std::string::npos
							&& PerfJson.find("\"gpuHotspots\"") != std::string::npos
							&& PerfJson.find("\"criticalPath\"") != std::string::npos
							&& PerfJson.find("\"parallelism\"") != std::string::npos
							&& PerfJson.find("\"diagAnomalies\"") != std::string::npos
							&& PerfJson.find("\"gpuDrivenSummary\"") != std::string::npos
							&& PerfJson.find("\"memoryDelta\"") != std::string::npos,
						"agentbus: HARD: the async window answered the FULL structured hotspot summary");
					Expect(PerfJson.find("\"capturedFrames\":4") != std::string::npos
							|| PerfJson.find("\"capturedFrames\":3") != std::string::npos,
						"agentbus: the window sampled the frames it was asked for");
					Expect(PerfJson.find("\"frames\":[") != std::string::npos
							&& PerfJson.find("\"gpuTimings\"") != std::string::npos,
						"agentbus: the reply carried the per-frame correlation table");

					std::error_code BundleError;
					const bool      bBundleWritten = std::filesystem::exists(BusBundlePath, BundleError);
					Expect(bBundleWritten,
						"agentbus: PerfCaptureWindowReq wrote its outputPath perf_bundle.json");
					if (bBundleWritten)
					{
						const std::string Bundle = ReadTextFile(ToUtf8(BusBundlePath));
						Expect(Bundle.find("\"schemaVersion\":1") != std::string::npos
								&& Bundle.find("\"spans\"") != std::string::npos
								&& Bundle.find("\"gpuFrames\"") != std::string::npos
								&& Bundle.find("\"analysis\"") != std::string::npos,
							"agentbus: the written bundle carries the CPU trace + per-frame tables + analysis");
						(void)std::filesystem::remove(BusBundlePath, BundleError);
					}
				}
			}
			Probe.Close();
		}
		else
		{
			Expect(false, "agentbus: the M-F3 probe connection was established");
		}
	}

	const auto MatrixEnd = std::chrono::steady_clock::now();
	Report.ClientElapsedMs =
		std::chrono::duration<double, std::milli>(MatrixEnd - MatrixBegin).count();
	Report.ThroughputOpsPerSec = (Report.ClientElapsedMs > 1.0e-6)
		? (static_cast<double>(Report.TotalRequests) * 1000.0 / Report.ClientElapsedMs)
		: 0.0;

	// The headline number: the pure 100-way pipelined window (first load byte out -> last reply in).
	const std::uint64_t LoadFirst = Report.LoadFirstSendNs.load();
	const std::uint64_t LoadLast  = Report.LoadLastRecvNs.load();
	if (LoadFirst != ~static_cast<std::uint64_t>(0) && LoadLast > LoadFirst)
	{
		Report.LoadWindowMs  = static_cast<double>(LoadLast - LoadFirst) / 1.0e6;
		Report.LoadOpsPerSec = (Report.LoadWindowMs > 1.0e-6)
			? (static_cast<double>(Report.LoadRequests.load()) * 1000.0 / Report.LoadWindowMs)
			: 0.0;
	}
	Report.bThroughputOk = (Report.LoadOpsPerSec >= 10000.0);

	Report.bFinished.store(true);
	(void)bAbort;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// M7 Phase 3 -- `--test-swarm`: 100 concurrent agents + the asynchronous multi-viewport capture pool
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// ──────────────────────────────────────────────────────────────────────────────────────────────────
// The difference to `--test-agent-bus` is the point of the whole phase: this matrix does not only WRITE
// the world, it LOOKS at it. 32 of the 100 agents ask for two real offscreen renders of their own plot
// of terrain (64 PNGs in total), each from a DIFFERENT camera pose, and every single one of them has to
// come back as a valid, non-black PNG while the same 100 agents keep sculpting:
//   - the pool records the copies into the frame's own command list, so nobody ever waits for the GPU;
//   - `IsFrameEpochComplete` is the only completion gate (never `WaitIdle`, never `ReadbackTexture`);
//   - the 64 encodes run on the host's worker pool and are replied out of order.
// The gate at the end of the run asserts the steady-state invariants the plan calls "zero stalls":
// `GetBlockingUploadCount()` and `GetReadbackCount()` must not have moved by even one.

/// @brief How many concurrent long-lived agents the Phase 3 swarm opens.
constexpr int KSwarmAgentCount = 100;

/// @brief How many of them also ask for offscreen captures.
constexpr int KSwarmCaptureAgents = 32;

/// @brief Captures each of those agents requests (32 x 2 == the plan's 64 asynchronous PNGs).
constexpr int KSwarmCapturesPerAgent = 2;

/// @brief The capture resolution the matrix asks for (inside the pool's 512 x 288 budget).
constexpr std::uint32_t KSwarmCaptureWidth  = 320;
constexpr std::uint32_t KSwarmCaptureHeight = 180;

/// @brief The per-agent plot: 8 x 8 texels on a 16-column grid (112 slots for 100 agents).
constexpr std::uint32_t KSwarmRegionTexels  = 8;
constexpr std::uint32_t KSwarmGridColumns   = 16;
constexpr std::uint32_t KSwarmRegionStride  = 16;
constexpr std::uint32_t KSwarmRegionOrigin  = 32;

/// @brief One decoded capture reply, kept until the main thread validates it.
struct FSwarmCaptureArtifact
{
	int                    AgentIndex = 0;
	std::uint32_t          Width      = 0;
	std::uint32_t          Height     = 0;
	std::vector<std::byte> Data;
};

/// @brief The observable outcome of the whole swarm (written by the client threads, read by `main`).
struct FSwarmTestReport
{
	std::atomic<bool>          bFinished{ false };
	std::atomic<std::uint32_t> Checks{ 0 };
	std::atomic<std::uint32_t> Failures{ 0 };
	std::atomic<std::uint64_t> RequestsSent{ 0 };
	std::atomic<std::uint64_t> RepliesReceived{ 0 };
	std::atomic<std::uint32_t> UniqueSessions{ 0 };
	std::atomic<std::uint32_t> CaptureReplies{ 0 };
	std::atomic<std::uint32_t> TerrainReplies{ 0 };
	std::atomic<std::uint32_t> EntityReplies{ 0 };
	std::atomic<std::uint32_t> CaptureFailures{ 0 };

	std::mutex                         CaptureMutex;
	std::vector<FSwarmCaptureArtifact> Captures;

	std::uint32_t SessionIds[KSwarmAgentCount] = {};

	bool bAllRepliesMatched = false;
	bool bUndoIsolated      = false;
	bool bThroughputOk      = false;
};

/// @brief Shared, thread-safe scratch the 100 swarm threads read.
struct FSwarmClientContext
{
	std::uint16_t        Port       = 0;
	std::uint32_t        Resolution = 513;
	float                WorldSize  = KAgentBusTerrainWorldSize;
	FSwarmTestReport*    Report     = nullptr;
	std::barrier<>*      LaunchBarrier = nullptr;
};

/// @brief Builds one `CaptureViewReq` payload (the exact 36-byte POD `MaspProtocol.h` documents).
[[nodiscard]] std::vector<std::byte> SwarmMakeCapture(float EyeX, float EyeY, float EyeZ, float AtX,
	float AtY, float AtZ, std::uint32_t Width, std::uint32_t Height, std::uint8_t Format)
{
	std::vector<std::byte> Payload;
	Maho::AgentBus::FMaspWriter Writer(Payload);
	Writer.F32(EyeX);
	Writer.F32(EyeY);
	Writer.F32(EyeZ);
	Writer.F32(AtX);
	Writer.F32(AtY);
	Writer.F32(AtZ);
	Writer.U32(Width);
	Writer.U32(Height);
	Writer.U8(Format);
	Writer.U8(0u);
	Writer.U8(0u);
	Writer.U8(0u);
	return Payload;
}

/// @brief Parses a `CaptureViewReq` reply body, appending the raw bytes to the report on success.
[[nodiscard]] bool SwarmReadCapture(Maho::AgentBus::FMaspGenericResponse& Response,
	std::uint32_t& OutWidth, std::uint32_t& OutHeight, std::vector<std::byte>& OutData)
{
	using namespace Maho::AgentBus;
	FMaspReader   Reader(Response.Body);
	std::uint32_t Width     = 0;
	std::uint32_t Height    = 0;
	std::uint32_t DataBytes = 0;
	std::uint8_t  Format    = 0;
	std::uint8_t  Padding0  = 0;
	std::uint8_t  Padding1  = 0;
	std::uint8_t  Padding2  = 0;
	if (!Reader.U32(Width) || !Reader.U32(Height) || !Reader.U8(Format) || !Reader.U8(Padding0)
		|| !Reader.U8(Padding1) || !Reader.U8(Padding2) || !Reader.U32(DataBytes))
	{
		return false;
	}
	const std::span<const std::byte> Data = Reader.Take(DataBytes);
	if (Data.size() != DataBytes || DataBytes == 0u)
	{
		return false;
	}
	OutWidth  = Width;
	OutHeight = Height;
	OutData.assign(Data.begin(), Data.end());
	return true;
}

/// @brief The `FAgentBusFrameContext::FEnqueueCaptureFn` adapter (a plain function pointer, no capture).
[[nodiscard]] bool SwarmEnqueueCaptureThunk(void* UserData, std::uint32_t SessionId,
	std::uint64_t RequestId, const float CameraPos[3], const float CameraTarget[3],
	std::uint32_t Width, std::uint32_t Height, std::uint8_t Format)
{
	auto* PoolPtr = static_cast<MahoAgentHostSwarm::FAsyncCapturePool*>(UserData);
	return PoolPtr != nullptr
		&& PoolPtr->Enqueue(SessionId, RequestId, CameraPos, CameraTarget, Width, Height, Format);
}

/// @brief The host-side sink of `PlayInjectInputReq (0x0063)` (`FAgentBusFrameContext::FInjectInputFn`).
///
/// The plugin already publishes the deterministic `FInputFrame` through
/// `IScriptBindingsService::UpdateInputSnapshot`, so the host does not need to re-publish anything -- what
/// it needs to know is **that an injection happened this frame**, because the frame loop must then NOT
/// overwrite the snapshot with an empty window one on the next tick (which would erase the injected
/// `KeyDown` / `WasKeyPressed` before any Lua logic could observe it). `EventCount` is that signal, and it
/// is bumped ONLY by a real wire event, so a host with no clients keeps publishing its window state.
struct FAgentHostInjectSink
{
	std::uint64_t EventCount     = 0; ///< monotonic: how many injected events ever arrived
	std::uint32_t LastEventType  = 0;
	std::uint32_t LastKeyCode    = 0;
};

/// @brief The `FInjectInputFn` adapter (a plain function pointer, so no `std::function` crosses the DLL).
void AgentHostInjectInputThunk(void* UserData, std::uint8_t EventType, std::uint8_t Button,
	std::uint32_t KeyCode, float X, float Y, float WheelDelta)
{
	(void)Button;
	(void)X;
	(void)Y;
	(void)WheelDelta;
	auto* Sink = static_cast<FAgentHostInjectSink*>(UserData);
	if (Sink == nullptr)
	{
		return;
	}
	++Sink->EventCount;
	Sink->LastEventType = EventType;
	Sink->LastKeyCode   = KeyCode;
}

/// @brief The per-connection script: handshake, sculpt, place, sample, look -- then collect everything.
void RunSwarmAgentConnection(int Index, FSwarmClientContext& Context)
{
	using namespace Maho::AgentBus;
	FSwarmTestReport& Report = *Context.Report;
	const auto Expect = [&Report](bool bCondition, const char* Label)
	{
		Report.Checks.fetch_add(1, std::memory_order_relaxed);
		if (!bCondition)
		{
			Report.Failures.fetch_add(1, std::memory_order_relaxed);
			std::fprintf(stderr, "[FAIL] %s\n", Label);
		}
	};

	FAgentBusClientSocket Socket;
	std::string           Error;
	if (!Socket.Connect(Context.Port, Error))
	{
		std::fprintf(stderr, "[AgentHost] swarm agent %d could not connect: %s\n", Index,
			Error.c_str());
		Expect(false, "--test-swarm: every one of the 100 agents opened a real TCP connection");
		return;
	}

	std::uint32_t           SessionId = 0;
	FMaspHelloResponse      Hello;
	if (!AgentBusHandshake(Socket, "swarm-agent-" + std::to_string(Index), SessionId, Hello, Error))
	{
		std::fprintf(stderr, "[AgentHost] swarm agent %d handshake failed: %s\n", Index, Error.c_str());
		Expect(false, "--test-swarm: every agent completed the MASP/1 handshake");
		return;
	}
	Report.SessionIds[Index] = SessionId;

	// Every agent owns a DISJOINT 8x8-texel plot: 100 concurrent sculptors must never write the same
	// texel, otherwise a "lost update" would be a legitimate outcome instead of a bug.
	const std::uint32_t OffsetX = KSwarmRegionOrigin + (static_cast<std::uint32_t>(Index)
		% KSwarmGridColumns) * KSwarmRegionStride;
	const std::uint32_t OffsetZ = KSwarmRegionOrigin + (static_cast<std::uint32_t>(Index)
		/ KSwarmGridColumns) * KSwarmRegionStride;
	const float WorldX = AgentBusTexelToWorld(OffsetX + KSwarmRegionTexels / 2u, Context.Resolution,
		Context.WorldSize);
	const float WorldZ = AgentBusTexelToWorld(OffsetZ + KSwarmRegionTexels / 2u, Context.Resolution,
		Context.WorldSize);

	std::uint64_t                    NextRequestId = 2;
	std::vector<std::pair<std::uint64_t, EMaspMessageType>> Sent;
	const auto Send = [&Socket, &NextRequestId, &Sent](EMaspMessageType Type,
						  std::vector<std::byte> Payload)
	{
		const std::uint64_t RequestId = AgentBusSendRequest(Socket, Type, NextRequestId,
			std::span<const std::byte>(Payload.data(), Payload.size()));
		Sent.emplace_back(RequestId, Type);
	};

	Send(EMaspMessageType::TerrainBrushDeltaReq,
		AgentBusMakeBrush(OffsetX, OffsetZ, KSwarmRegionTexels, KSwarmRegionTexels, 6.0f));
	Send(EMaspMessageType::TerrainSampleReq, AgentBusMakeSample(WorldX, WorldZ));
	Send(EMaspMessageType::EntityBatchCreateReq, AgentBusMakeCreate(4, WorldX, WorldZ));

	if (Index < KSwarmCaptureAgents)
	{
		for (int Capture = 0; Capture < KSwarmCapturesPerAgent; ++Capture)
		{
			// Two DIFFERENT poses per agent and a different plot per agent: the 64 images must produce
			// many distinct pixel hashes, which is the only way to prove the pool really rendered
			// each requested viewpoint instead of handing back one cached picture.
			const float Side  = (Capture == 0) ? 1.0f : -1.0f;
			const float EyeX  = WorldX + Side * 240.0f;
			const float EyeY  = 150.0f + static_cast<float>(Capture) * 40.0f;
			const float EyeZ  = WorldZ + 240.0f;
			Send(EMaspMessageType::CaptureViewReq,
				SwarmMakeCapture(EyeX, EyeY, EyeZ, WorldX, 20.0f, WorldZ, KSwarmCaptureWidth,
					KSwarmCaptureHeight, 0u));
		}
	}

	const std::size_t Expected = Sent.size();
	Report.RequestsSent.fetch_add(static_cast<std::uint64_t>(Expected), std::memory_order_relaxed);

	std::unordered_map<std::uint64_t, FAgentBusClientReply> Replies;
	if (!AgentBusCollectReplies(Socket, Expected, Replies, Error))
	{
		std::fprintf(stderr, "[AgentHost] swarm agent %d collect failed: %s\n", Index, Error.c_str());
		Expect(false, "--test-swarm: every agent received every reply (0 drops, 0 timeouts)");
		Socket.Close();
		return;
	}

	for (const auto& [RequestId, Type] : Sent)
	{
		const auto It = Replies.find(RequestId);
		if (It == Replies.end())
		{
			Expect(false, "--test-swarm: HARD: every request was answered exactly once");
			continue;
		}
		Report.RepliesReceived.fetch_add(1u, std::memory_order_relaxed);
		Expect(It->second.Response.Status == EMaspStatusType::Ok,
			"--test-swarm: HARD: every reply of the swarm carries status Ok");
		Expect(It->second.Response.OpType == Type,
			"--test-swarm: HARD: every reply echoes the operation type it answers");

		switch (Type)
		{
		case EMaspMessageType::TerrainBrushDeltaReq:
			Report.TerrainReplies.fetch_add(1u, std::memory_order_relaxed);
			break;
		case EMaspMessageType::EntityBatchCreateReq:
			Report.EntityReplies.fetch_add(1u, std::memory_order_relaxed);
			break;
		case EMaspMessageType::CaptureViewReq:
		{
			std::uint32_t          Width  = 0;
			std::uint32_t          Height = 0;
			std::vector<std::byte> Data;
			if (!SwarmReadCapture(It->second.Response, Width, Height, Data))
			{
				Report.CaptureFailures.fetch_add(1u, std::memory_order_relaxed);
				Expect(false, "--test-swarm: HARD: a capture reply carries the frozen PNG envelope");
				break;
			}
			Expect(Width == KSwarmCaptureWidth && Height == KSwarmCaptureHeight,
				"--test-swarm: HARD: the capture reply reports the REQUESTED extent");
			FSwarmCaptureArtifact Artifact;
			Artifact.AgentIndex = Index;
			Artifact.Width      = Width;
			Artifact.Height     = Height;
			Artifact.Data       = std::move(Data);
			{
				const std::lock_guard<std::mutex> Guard(Report.CaptureMutex);
				Report.Captures.push_back(std::move(Artifact));
			}
			Report.CaptureReplies.fetch_add(1u, std::memory_order_relaxed);
			break;
		}
		default:
			break;
		}
	}

	Socket.Close();
}

/// @brief The whole `--test-swarm` client matrix, executed on its own thread.
void RunSwarmMatrix(std::uint16_t Port, std::uint32_t Resolution, float WorldSize,
	FSwarmTestReport& Report, std::atomic<bool>& bAbort)
{
	std::barrier<> LaunchBarrier(KSwarmAgentCount);
	FSwarmClientContext Context;
	Context.Port          = Port;
	Context.Resolution    = Resolution;
	Context.WorldSize     = WorldSize;
	Context.Report        = &Report;
	Context.LaunchBarrier = &LaunchBarrier;

	const auto Begin = std::chrono::steady_clock::now();
	std::vector<std::thread> Threads;
	Threads.reserve(KSwarmAgentCount);
	for (int Index = 0; Index < KSwarmAgentCount; ++Index)
	{
		Threads.emplace_back([Index, &Context]()
		{
			// Every connection is established BEFORE the barrier opens, so the 100 connections really
			// are concurrent (the server sees 100 live sessions, not a queue of 100 arrivals).
			Context.LaunchBarrier->arrive_and_wait();
			RunSwarmAgentConnection(Index, Context);
		});
	}
	for (std::thread& Thread : Threads)
	{
		Thread.join();
	}
	const auto End = std::chrono::steady_clock::now();

	std::uint32_t UniqueSessions = 0;
	for (int Index = 0; Index < KSwarmAgentCount; ++Index)
	{
		if (Report.SessionIds[Index] == 0u)
		{
			continue;
		}
		bool bDuplicate = false;
		for (int Other = 0; Other < Index; ++Other)
		{
			if (Report.SessionIds[Other] == Report.SessionIds[Index])
			{
				bDuplicate = true;
				break;
			}
		}
		if (!bDuplicate)
		{
			++UniqueSessions;
		}
	}
	Report.UniqueSessions.store(UniqueSessions, std::memory_order_relaxed);

	const double ElapsedMs =
		std::chrono::duration<double, std::milli>(End - Begin).count();
	const std::uint64_t Completed = Report.RepliesReceived.load(std::memory_order_relaxed);
	Report.bAllRepliesMatched = (Report.RequestsSent.load(std::memory_order_relaxed) == Completed)
		&& (Report.Failures.load(std::memory_order_relaxed) == 0u);
	Report.bThroughputOk = (ElapsedMs > 0.0)
		&& (static_cast<double>(Completed) * 1000.0 / ElapsedMs >= 2000.0);
	(void)bAbort;
	Report.bFinished.store(true, std::memory_order_release);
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
	// W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel's REAL-DEVICE gate. It arms the 3A HDR
	// pipeline (which is what the channel replaces the hemisphere ambient of), renders, and asserts that
	// the `GD_SURFACE_CACHE_GI` fragment variant really compiled on this Vulkan device and that the frame
	// is validation-clean.
	const bool        bTestSurfaceCacheGi = Preview.GetBool("test-surface-cache-gi", false);
	// Wave 2A / S1..S7: the virtual-shadow-map channel's REAL-DEVICE gate. It arms the 3A HDR pipeline,
	// installs `VirtualShadowMap.dll` (which the default matrix deliberately never installs), publishes a sun
	// plus two shadow-casting local lights and asserts that the `GD_VIRTUAL_SHADOW_MAP` fragment variant
	// really compiled and recorded on this Vulkan device -- with 0 validation errors / warnings.
	const bool        bTestVsm = Preview.GetBool("test-vsm", false);
	// ── Wave B2b-2 / §11.5: `--test-skeletal` -- THE SKINNED CHARACTER GATE ─────────────────────────
	//
	// It is the first run in this repository that puts a bone-driven entity into a REAL frame: a code-built
	// 2-bone character (a legs box + a torso that swings) is registered through `ISkeletalRuntime`, driven
	// by `ISkeletalWorldBridge::Tick`, published by `SceneMirror` and turned into a DYNAMIC mesh window by
	// `SceneRenderer`'s feeder. The gate grades four things a picture can prove and a log cannot:
	//   S1 the character's own screen region really carries non-background pixels;
	//   S2 hiding it changes those pixels and NOT the static background (so the frame is not shimmering);
	//   S3 two different frames of the clip differ (so the pose is really re-skinned, not a static mesh);
	//   S4 the whole run is Vulkan-clean and hands its pool window back.
	const bool        bTestSkeletal  = Preview.GetBool("test-skeletal", false);
	// ── Wave C1 / §12.4: `--test-character` -- THE ASSEMBLED-CHARACTER GATE ─────────────────────────
	//
	// The first run in this repository that moves a SKINNED character through the real capsule solver:
	// a root entity carries `FCharacterControllerComponent`, a mesh child hangs off it by
	// `FAttachmentComponent` and a weapon cube hangs off the mesh's `SOCKET_Hand`. Every frame drives
	// `ISkeletalWorldBridge::Tick` (whose Phase 0 is the capsule step) and reads the values the ECS
	// really carries afterwards -- displacement, ground flag, attachment worlds, a socket-exact weapon
	// matrix, the jump peak, the wall stop, the delete-the-weapon decoupling and one real picture.
	const bool        bTestCharacter = Preview.GetBool("test-character", false);
	// ── Wave C2a / §16.3: `--test-character-lua` -- THE SCRIPT-DRIVEN GATE ──────────────────────────
	//
	// The same assembly, camera, fixture and fixed 1/30 s step as `--test-character`, with ONE change:
	// the host writes NO intent. Two inline Lua chunks reach the ECS through `Character.*`
	// (`ScriptBindings.dll`) -- the first run in this repository where a SCRIPT moves a capsule through
	// the shipping physics solver.
	const bool        bTestCharacterLua = Preview.GetBool("test-character-lua", false);
	// ── Wave C2b / §17.1: `--test-factory-character` -- THE REAL-LEVEL RANGE SHOT ───────────────────
	//
	// The same three-entity assembly `--test-character` builds, placed where the CONVERTED LEVEL says a
	// player belongs: the first `PlayerStart`, standing on the imported collision (a real downward
	// raycast), driven 24 frames through the shipping capsule solver along the level's own heading, and
	// photographed in front of the factory. It REQUIRES `--load-world=<dir>`: there is no default matrix
	// to fall back to, and silently photographing the demo scene instead is exactly the kind of
	// "asked for a world, got something else" pass this host refuses.
	const bool        bTestFactoryCharacter = Preview.GetBool("test-factory-character", false);
	/// @brief Both character gates build the SAME assembly; only the source of motion differs.
	const bool        bCharacterScene = bTestCharacter || bTestCharacterLua;
	const bool        bAnySkeletalGate = bTestSkeletal || bCharacterScene || bTestFactoryCharacter;
	// 3A DEFAULT STACK: `--legacy-ldr` is the ONE explicit A/B fallback. It turns `r.RenderKit.HdrPipeline`
	// and `r.RenderKit.Taa` off BEFORE `Kit->Initialize()` and leaves `SurfaceCache` / `VirtualShadowMap` /
	// `PostProcess` uninstalled, i.e. the run reproduces the pre-3A 2-RT LDR frame byte for byte. Every
	// other run (including `--headless --frames=25` with no flags at all) gets the highest-quality stack.
	const bool        bLegacyLdr = Preview.GetBool("legacy-ldr", false);
	// `--capture-out=<path>`: render the default highest-quality frame and write it straight to `<path>`
	// (relative paths resolve against the executable directory, exactly like every other `Saved/...` path
	// this host writes). It implies the PNG capture but NOT the `--test-capture` assertions, so a human /
	// an architect can just ask for a picture without running the whole capture matrix.
	const std::string CaptureOutPath = Preview.Get("capture-out", "");
	// ── `--debug-view=<name>`: THE SHADER DEBUG VIEW (`EGPUDrivenDebugViewType`) ────────────────────
	//
	// The permanent diagnostic surface a rendering investigation needs: the 3A fragment stage writes ONE
	// selected channel (albedo / normal / ORM / direct / indirect / shadow / emissive / local-light heat
	// map) instead of the shaded radiance, so "is this wall black because the MATERIAL is black, because
	// nothing LIGHTS it, or because the geometry never DREW" is answered by a picture instead of by a
	// hypothesis. It pins the view through the service API, which beats `r.GPUDriven.DebugView`, so a
	// multi-frame capture cannot drift back to the PBR frame half way through.
	const std::string DebugViewText = Preview.Get("debug-view", "");
	// W0.3 / NM-06: the v3 COMPRESSED page payload's real-device streaming gate. It cooks a multi-page
	// asset, encodes it as a v3 payload, writes it through the VFS and lets `GPUDriven` install its pages
	// through the ordinary `RegisterStreamingNanoMesh` path -- i.e. the SAME code a shipping stream runs.
	const bool        bTestNanoMeshV3 = Preview.GetBool("test-nanomesh-v3", false);
	const bool        bTestScene     = Preview.GetBool("test-scene", false);
	const bool        bTestPlayMode  = Preview.GetBool("test-playmode", false);
	const bool        bTestHotReload = Preview.GetBool("test-hotreload", false);
	const bool        bTestResize    = Preview.GetBool("test-resize", false);
	const bool        bTestMcp       = Preview.GetBool("test-mcp", false);
	const bool        bTestAgentBus  = Preview.GetBool("test-agent-bus", false);
	const bool        bMcpStdio      = Preview.GetBool("mcp-stdio", false);
	const bool        bEmptyScene    = Preview.GetBool("empty-scene", false) || bAnySkeletalGate;
	const int         RequestedMcpPort = Preview.GetInt("mcp-port", -1);
	const bool        bMcpTcp        = RequestedMcpPort >= 0;
	// `--dump-trace=<path>` is the historical spelling; `--trace=<path>` is the alias the performance
	// documentation and the automated hotspot pipeline use. Both name the SAME Chrome Trace export, so an
	// existing CI invocation keeps working and a new one reads naturally.
	const std::string TracePath = Preview.Has("trace") ? Preview.Get("trace", "")
													  : Preview.Get("dump-trace", "");
	const std::string FeatureText    = Preview.Get("feature-level", "highend");
	const int         RequestedObjects = Preview.GetInt("objects", KDefaultObjectCount);
	const Maho::ERHIFeatureLevel RequestedLevel = ParseFeatureLevel(FeatureText);

	// ── Wave A + Wave B: one converted world, loaded and (optionally) PLAYED ──────────────────────
	//
	// `--load-world=<dir>`  loads a converted project directory, arms the 3A HDR pipeline and renders it
	//                       (a free inspection camera unless `--play-world` also says otherwise);
	// `--play-world=<dir>`  the same load PLUS the playable character, the triangle-mesh collision bake,
	//                       the relic-beacon loop and the gameplay HUD;
	// `--capture-benchmarks=<outDir>` renders every `benchmarkCameras[]` pose (plus one gameplay view)
	//                       as a 1280x720 PNG and writes `benchmark_report.json` next to them;
	// `--test-play-world`   the automated end-to-end acceptance (settle / walk / jump / interact / HUD).
	//
	// A process started with NONE of them keeps the frozen default surface: same module count, same
	// four render features, same 109 checks -- which is what makes every existing matrix zero-regression.
	const std::string LoadWorldDir     = Preview.Get("load-world", "");
	const std::string PlayWorldDir     = Preview.Get("play-world", "");
	const std::string CaptureShotsDir  = Preview.Get("capture-benchmarks", "");
	const bool        bTestPlayWorld   = Preview.GetBool("test-play-world", false);
	const std::string WorldDirText     = !PlayWorldDir.empty() ? PlayWorldDir : LoadWorldDir;
	const bool        bWorldMode       = !WorldDirText.empty();
	const bool        bWorldPlayMode   = !PlayWorldDir.empty();

	// ── Wave C2b / §17.1.1: the factory gate is only meaningful ON a converted level ───────────────
	//
	// It is a REFUSAL, not a silent degradation: without `--load-world=<dir>` there is no level, no
	// `PlayerStart` and no imported collision, so every F-assertion would grade the demo scene while
	// claiming to grade the factory. The check runs BEFORE `FEngineRuntime::Initialize` so a mistyped
	// invocation costs a millisecond and prints one actionable line.
	if (bTestFactoryCharacter && LoadWorldDir.empty())
	{
		std::fprintf(stderr,
			"[FAIL] --test-factory-character requires --load-world=<dir>: the gate stands the character on "
			"the converted level's own PlayerStart and collision, so there is nothing to fall back to "
			"(pairing it with --play-world alone is refused for the same reason: that path spawns the "
			"gameplay avatar instead)\n");
		return 1;
	}

	// ── THE CLEAN PICTURE RULE: `--headless --capture-out=<png>` renders WITHOUT any debug HUD ───────
	//
	// A screenshot is the DELIVERABLE of a visual comparison, and the debug overlay is an instrument, not
	// part of the image: the `PLAY [3rd Person] FPS ... / Pos ... / WORLD ...` block used to cover the
	// top-left third of every headless capture, which silently deleted whatever the frame was being graded
	// on (and made a pixel diff against a reference frame meaningless).
	//
	// The rule is stated as three conditions so it can never eat a case that legitimately wants the HUD:
	//   * `--headless` -- a windowed run is for a human, who wants the instrument;
	//   * `--capture-out=<path>` is set -- an ordinary headless smoke run (`--headless --frames=25` with no
	//     capture) keeps the HUD exactly as before, so its logs and check counts are unchanged;
	//   * `--play-world` was NOT given -- the play-mode HUD is its own tested surface
	//     (`play_third_person_hud.png`), and a playable frame is a GAMEPLAY frame, not a render reference.
	const bool        bCleanCapture    = bHeadless && !CaptureOutPath.empty() && PlayWorldDir.empty();
	// ── Wave B2b-2: a PIXEL gate must not have an instrument in the picture ──────────────────────────
	//
	// `--test-skeletal` grades two frames against each other, so the debug HUD (which prints a live FPS
	// counter, i.e. text that changes every frame) would be counted as "the static background moved" and
	// would fail S2 for a reason that has nothing to do with the character. The clean-picture rule above
	// already states this contract for `--capture-out`; this flag reuses it for the skeletal gate WITHOUT
	// touching `bCleanCapture` itself (that one also arms the decal A/B, which needs its extra frame).
	const bool        bSuppressHud     = bCleanCapture || bAnySkeletalGate;
	const int         RequestedWidth   = Preview.GetInt("width", 0);
	const int         RequestedHeight  = Preview.GetInt("height", 0);

	// ── M7 Phase 3/4: the concurrent big-world host surface ──────────────────────────────────────
	//
	// `--bus-port=<N>` (0 == OS-assigned), `--bus-bind=<IP>`, `--bus-token=<secret>`,
	// `--terrain-world`, `--terrain-res=<N>` and `--capture-budget=<N>` turn this host into a
	// multi-agent world server; `--test-swarm` is the self-contained acceptance matrix. A host started
	// with NONE of them keeps the frozen default surface (features == 4, no terrain GPU half, no
	// listener) -- which is what makes the existing matrices zero-regression.
	const bool        bTestSwarm        = Preview.GetBool("test-swarm", false);
	const bool        bTerrainWorld     = Preview.GetBool("terrain-world", false);
	const int         RequestedBusPort  = Preview.GetInt("bus-port", -1);
	/// @brief `--bus-port` was passed: this process is a WORLD SERVER an external agent drives, which is
	///        the only mode that publishes the game control surface (`ScriptBindings`) and the only one
	///        whose input snapshot may be authored from the wire instead of read from a window.
	const bool        bBusPortMode      = RequestedBusPort >= 0;
	const std::string BusBindAddress    = Preview.Get("bus-bind", "127.0.0.1");
	const std::string BusAuthToken      = Preview.Get("bus-token", "");
	const int         RequestedTerrainRes   = Preview.GetInt("terrain-res", 513);
	const int         RequestedCaptureBudget = Preview.GetInt("capture-budget", 4);
	// `--test-swarm` implies the whole stack; a bare `--terrain-world` only mounts the terrain render
	// feature (the host draws the world but opens no listener).
	const bool        bSwarmMode        = bTestSwarm || RequestedBusPort >= 0;
	const bool        bSwarmWanted      = bSwarmMode || bTerrainWorld;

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
	// TWENTY-NINE anonymous plugins, deliberately scrambled: `InstallBatch` must resolve
	// `UIFeature -> Render + RenderKit + UI + Platform`, the whole project chain
	// (`StandardAssets -> Asset`, `RenderKit -> Render + Asset + StandardAssets`,
	// `SceneRenderer -> Render + SceneMirror`, `GameWorld -> ECS + Asset + StandardAssets`,
	// `SceneMirror -> GameWorld`, `Render -> RHI + Platform`), the DEFAULT 3D pipeline
	// (`GPUDriven -> Render + RHI`, and `NanoMesh`, which depends on nothing), the DCC importer
	// (`AssimpImporter -> Asset + StandardAssets + Paths + Log`), the script pair
	// (`LuaScript -> Script -> Log`, listed with the backend BEFORE its host on purpose), the
	// foundation trio (`Archive -> Reflect -> Log`, `VFS -> Log`), `Material` (Stage 4's typed material
	// system: the `material.*` MCP group needs it live), `StreamingCore` (the engine-wide shader-binding
	// registry / instance table / page allocator bases: an independent plugin with only a `Log`
	// dependency, so installing it here proves it costs the host nothing) and the B5/M2 trio
	// (`Transaction` / `FileWatch` / `MahoMCP -> ...`) that makes every MCP tool live.
	Config.StartupModules = { "Reflect", "Archive", "VFS", "LuaScript", "Script", "AssimpImporter",
		"UIFeature", "UI", "SceneRenderer", "RenderKit", "StandardAssets", "Asset", "Render", "RHI",
		"SceneMirror", "GameWorld", "ECS", "Platform", "Log", "Config", "Name", "Paths", "Transaction",
		"FileWatch", "NanoMesh", "GPUDriven", "Material", "StreamingCore", "Terrain", "PCGScatter",
		// F3-F7 / M0: the shader identity layer and its compiler. `ShaderProgram` (TYPE Runtime) owns the
		// SHA-256 / key / `MHSL` / `IShaderProgramLibrary`; `ShaderProgramCompiler` (TYPE Compiler) owns
		// `shaderc` and registers itself INTO `ShaderProgram` at its own `Startup()`. `Render` no longer
		// contains a compiler, so its `CompileGlsl*` bridge forwards through `IShaderProgramLibrary` to
		// whichever fallback is registered -- which is why a dev host that still compiles GLSL in process
		// must name the compiler here. Neither `.lib` is linked.
		"ShaderProgram", "ShaderProgramCompiler",
		// M3-3.4 / M3-4: the material COMPILER (`MaterialCompiler`, TYPE Compiler). `Material` -- installed
		// above as a pure Runtime plugin -- owns the registry / instances / PSOs and caches whichever module
		// registers itself as its `IMaterialFallbackCompiler` at that module's own `Startup()`; this host
		// creates converted-world materials through `IMaterialService::RegisterMaterial`, so the fallback has
		// to be live. It is a TRANSITION entry for M3..M4: at M5 (`MAHO_BUILD_COMPILER=OFF`) every material
		// arrives as a cooked `.mcmat` and this name leaves the list. Neither `.lib` is linked.
		"MaterialCompiler",
		"MahoMCP", "MahoAgentBus" };
	// The three plugins the converted-world path needs: `Physics` (the triangle-mesh BVH + the Wave B
	// character controller), `WorldPartition` (the spatial cells + the LWC origin) and `ProjectImporter`
	// (the manifest -> textures -> meshes -> materials -> entities -> environment -> collision ->
	// streaming pipeline every converted UE project goes through). They are appended ONLY when the CLI
	// asked for a world, so a default run installs exactly the same 32 modules (and renders exactly the
	// same 4 features) it always did.
	//
	// `ProjectImporter` is reached through `Maho::GetProjectImporter()`: the host links no
	// `ProjectImporter.lib`, and a build shipped without that DLL reports one readable check row instead
	// of failing to start.
	if (bWorldMode)
	{
		Config.StartupModules.push_back("Physics");
		Config.StartupModules.push_back("WorldPartition");
		Config.StartupModules.push_back("ProjectImporter");
	}
	// ── M-F2: `--bus-port` publishes the GAME CONTROL SURFACE, and only that mode does ──────────────
	//
	// `PlayInjectInputReq (0x0063)` and `ScriptExecReq (0x0064)` exist to drive a game's Lua logic from the
	// wire, and that logic reads `Input.*` -- which only `ScriptBindings.dll` publishes. It is therefore
	// appended to the startup list for `--bus-port` and for NOTHING else:
	//   - the internal matrices (`--frames`, `--test-mcp`, `--test-swarm`) keep the exact module list and
	//     the exact `IScriptService::GetNativeFunctionCount()` they always had (zero regression), and
	//   - an `--empty-scene` QA host still gets a fully playable `Input.*` surface, which is the whole
	//     point of installing it as a MODULE (its `Startup` calls `BindAll()`) rather than lazily.
	if (bBusPortMode)
	{
		Config.StartupModules.push_back("ScriptBindings");
	}
	// ── Wave B2b-2: `--test-skeletal` installs the two skeletal plugins, and nothing else does ───────
	//
	// `Animation` (the sampler / pose algebra) and `SkeletalRuntime` (the asset bridge + the instance
	// runtime + the ECS-side world bridge) are installed ONLY by this gate: the default matrix keeps its
	// exact module list, so every existing run's module count, check count and import surface stay
	// identical. `SkeletalRuntime` declares `Animation` as a module dependency, so the batch resolves the
	// order even though both names are appended here.
	if (bAnySkeletalGate)
	{
		Config.StartupModules.push_back("Animation");
		Config.StartupModules.push_back("SkeletalRuntime");
	}
	// ── 3A: THE HIGHEST-QUALITY DEFAULT STACK ─────────────────────────────────────────────────────────
	//
	// `SurfaceCache` (the card GI + L2 sky SH producer), the 17-level `VirtualShadowMap` and the industrial
	// `PostProcess` chain are installed by DEFAULT, because that is what "the highest-quality render path is
	// the default" means: a bare `MahoAgentHost.exe --headless --frames=25` has to light, shadow and resolve
	// the scene through the same mechanisms a shipping build does, not through their absence.
	//
	// Each one is an ANONYMOUS optional provider: `SceneRenderer` resolves it through
	// `Maho::GetSurfaceCache()` / `Maho::GetVirtualShadowMap()`, `RenderKit` through `Maho::GetPostProcess()`,
	// so no plugin links another and a build that ships without one of these DLLs still renders (it
	// degrades to the pre-3A path, it does not fail).
	//
	// Every name is added exactly ONCE (`EnsureStartupModule`): a duplicate would be harmless for the loader
	// but would double-count the module assertion below, which is a real check, not a formality.
	const auto HasStartupModule = [&Config](std::string_view Name) -> bool
	{
		for (const std::string& Installed : Config.StartupModules)
		{
			// `std::string_view(Installed) == Name`: spelled out because `std::string` and `std::string_view`
			// have no direct heterogeneous `operator==` in every supported standard library version.
			if (std::string_view(Installed) == Name)
			{
				return true;
			}
		}
		return false;
	};
	const auto EnsureStartupModule = [&Config, &HasStartupModule](std::string_view Name)
	{
		if (!HasStartupModule(Name))
		{
			Config.StartupModules.push_back(std::string(Name));
		}
	};
	if (!bLegacyLdr)
	{
		// The default HIGH-QUALITY stack. `Atmosphere` is what makes the frame PHYSICAL: its
		// `IAtmosphereService::ComputeCsmCascades` is the only 4-cascade sun CSM in the process (SceneRenderer
		// publishes it and the fog samples it) and `RecordSkyPass` is the only sky. Leaving it out is what
		// renders a scene against a cleared backdrop, so it belongs in the default stack, not an opt-in.
		EnsureStartupModule("Atmosphere");
		EnsureStartupModule("SurfaceCache");
		EnsureStartupModule("VirtualShadowMap");
		EnsureStartupModule("PostProcess");
		// Gap #2: the two MECHANISMS the stack above consumes, installed by default for the reason the
		// producers above are: "the highest-quality path is the default" has to mean the frame really runs
		// the hierarchy and the distance field, not that their absence is tolerated.
		//
		//   - `SpatialAccel` is what `GPUDriven` asks for on every `SetInstances` / `UpdateInstances` to
		//     rebuild the scene TLAS (`BuildDynamicLBVH`) and refit it. With the DLL present the cull runs
		//     `GPUDriven.BvhCull` per view and rejects whole sub-trees; without it `GetSpatialAccel()`
		//     answers `nullptr`, the tree stays empty and the cull falls back to testing every instance
		//     against the frustum. Both are CORRECT (the fallback is conservative), so the only visible
		//     difference is the cost and the `hierarchical TLAS culling ACTIVE` line -- which is exactly why
		//     the acceptance run reads it.
		//   - `VoxelSDF` is the global distance field `SurfaceCache` sphere-traces for its shadow masks. Its
		//     clipmap is initialized lazily by `SceneRenderer` (the producer that registers the GI objects) and
		//     released by the same owner before the device goes away, so installing it here cannot leak.
		EnsureStartupModule("SpatialAccel");
		EnsureStartupModule("VoxelSDF");
	}
	// ── Wave C1 / §12.2: `--test-character` installs `Physics.dll`, and no other run is changed ─────
	//
	// `ISkeletalWorldBridge::Tick`'s Phase 0 resolves `Maho::GetPhysicsService()` anonymously and SKIPS
	// (and counts) every capsule step when the plugin is absent, because a bridge-side integration would
	// be a second movement model -- exactly what §12.1 forbids. So the gate that grades a capsule has to
	// install the solver. `EnsureStartupModule` keeps it a single entry even if the same process was also
	// asked to load a world (which already appends `Physics` above).
	if (bCharacterScene)
	{
		EnsureStartupModule("Physics");
	}
	// ── Wave C2a / §16.3: the Lua gate installs the GAME CONTROL SURFACE (`Character.*`) ───────────
	//
	// The `Character.*` verbs are published by `ScriptBindings.dll` (a project plugin: the API names the
	// project's components), so the script-driven gate needs it -- and ONLY this gate does. Appended
	// through `EnsureStartupModule` so a process that is also `--bus-port` still names it once, and every
	// other run keeps its exact module list.
	if (bTestCharacterLua)
	{
		EnsureStartupModule("ScriptBindings");
	}
	// W0.2: `SurfaceCache` is also installed for its own gate; with the default stack on this is a no-op,
	// and the only path that really adds it is `--legacy-ldr --test-surface-cache-gi`.
	if (bTestSurfaceCacheGi)
	{
		EnsureStartupModule("SurfaceCache");
	}
	// Wave 2A: `VirtualShadowMap` is also installed for its own gate (`--test-vsm`). It registers no
	// `IRenderFeature` of its own (it is a pure mechanism the 3A draw path CONSUMES), so adding it never
	// changes the feature count.
	if (bTestVsm)
	{
		EnsureStartupModule("VirtualShadowMap");
	}
	Config.ResolveFramesInFlight = [](Maho::FEngineRuntime&) { return ResolveFramesInFlightFromCVars(); };
	Config.MaxFrames             = 0;    // `--frames=N` is parsed by FEngineRuntime itself
	Config.bEnableShadowCopy     = true; // keeps the plugin DLLs unlocked so a live uninstall/reload works

	Maho::FEngineRuntime Runtime;
	// The module count is EXACT (not "at least"): the startup list above is the whole contract, so the
	// assertion below is `InstalledCount() == ` this number. It is captured before `Initialize` because a
	// failure there must still report the number the run ASKED for.
	const std::uint64_t ExpectedModules =
		static_cast<std::uint64_t>(Config.StartupModules.size());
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
	// Stage 4: the typed material system. Resolved like every other service (never linked), so the host
	// keeps working in a build where `Material.dll` is absent -- only the `material.*` MCP group and the
	// material assertions below would then report their clean `isError` / FAIL.
	Maho::IMaterialService*      Material    = Maho::GetMaterialService();
	// M7 Phase 2: the terrain the 100 agents sculpt, the blue-noise scatter they drive and the agent
	// bus itself. All three are resolved anonymously (zero plugin `.lib` linked into this host).
	Maho::ITerrainService*       Terrain     = Maho::GetTerrain();
	Maho::IPCGScatterService*    Scatter     = Maho::GetPCGScatter();
	Maho::IAgentBusService*      AgentBus    = Maho::GetAgentBus();
	Maho::ILog*                  Log         = Maho::GetLog();
	// ── M-F2: the game control surface the two new input / script opcodes drive ────────────────────
	//
	// Resolved anonymously like every other service. It is INSTALLED only for `--bus-port` (see the
	// startup list above), so every other mode sees `nullptr` here and every branch that uses it below is
	// dead -- which is exactly how "zero regression for the existing matrices" stays a fact instead of a
	// promise. `BindingsFunctionCount` is captured ONCE, while the module is up, because the two native
	// function assertions later in this file have to keep their full strength with the bindings installed.
	Maho::IScriptBindingsService* Bindings = Maho::GetScriptBindings();
	const std::size_t             BindingsFunctionCount =
		(Bindings != nullptr) ? Bindings->GetBoundFunctionCount() : 0u;
	// Wave A + Wave B: the pure-CPU pair the converted-world path drives. Both are resolved through
	// the anonymous registry like every other service, so a default run simply sees `nullptr`s it
	// never touches (the plugins are not even installed then).
	Maho::IPhysicsService*        Physics     = Maho::GetPhysicsService();
	Maho::IWorldPartitionService* Partition   = Maho::GetWorldPartitionService();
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
	// `--debug-view=<name>`: applied HERE, before any frame is recorded, and through the SERVICE (not the
	// CVar), so the pin is in force from the very first draw. An unknown name is a hard failure: silently
	// rendering the PBR frame is exactly the "asked for a diagnostic, got a normal picture, drew a wrong
	// conclusion" failure this flag exists to prevent.
	if (!DebugViewText.empty())
	{
		const std::optional<Maho::EGPUDrivenDebugViewType> RequestedDebugView =
			Maho::ParseGpuDrivenDebugViewType(DebugViewText);
		if (GPUDrivenService == nullptr)
		{
			std::fprintf(stderr,
				"[FAIL] --debug-view=%s: IGPUDrivenService is not installed (GPUDriven.dll)\n",
				DebugViewText.c_str());
			return 1;
		}
		if (!RequestedDebugView.has_value())
		{
			std::fprintf(stderr,
				"[FAIL] --debug-view=%s: not a debug view. Use one of none / albedo / normal / orm / "
				"direct / indirect / shadow / emissive / lights (or an ordinal 0..8)\n",
				DebugViewText.c_str());
			return 1;
		}
		GPUDrivenService->SetDebugView(*RequestedDebugView);
		std::fprintf(stderr, "[AgentHost] shader debug view: %s (%u)\n",
			std::string(Maho::GpuDrivenDebugViewTypeName(*RequestedDebugView)).c_str(),
			static_cast<unsigned>(*RequestedDebugView));
	}
	Checks.Expect(Nano != nullptr, "INanoMeshService resolved anonymously (NanoMesh.dll)");
	Checks.Expect(Material != nullptr,
		"IMaterialService resolved anonymously (Material.dll: the typed material system)");
	Checks.Expect(Terrain != nullptr,
		"ITerrainService resolved anonymously (Terrain.dll: the 513x513 height field)");
	Checks.Expect(Scatter != nullptr,
		"IPCGScatterService resolved anonymously (PCGScatter.dll: deterministic blue noise)");
	Checks.Expect(AgentBus != nullptr,
		"IAgentBusService resolved anonymously (MahoAgentBus.dll, TYPE Editor: the IOCP bus)");
	if (bBusPortMode)
	{
		// M-F2: the two wire opcodes below are only meaningful WITH this service, so the host asserts it
		// instead of silently degrading every `PlayInjectInputReq` into an `Unsupported` reply.
		Checks.Expect(Bindings != nullptr && BindingsFunctionCount > 0u,
			"--bus-port: IScriptBindingsService published the game control surface (`Input.*` / `World.*` / "
			"`Time.*`) so wire-injected input reaches Lua");
	}
	// Resolved AFTER `Runtime.Initialize`: `SceneRenderer::Startup` registers `r.GPUDriven.Instances` during
	// the install batch, so the expectation exists from here on.
	const bool bExpectGPUDriven = ExpectGPUDrivenPipeline();
	Checks.Expect(Tasks != nullptr && Pool != nullptr, "host task system / worker pool present");
	if (bWorldMode)
	{
		Checks.Expect(Physics != nullptr,
			"IPhysicsService resolved anonymously (Physics.dll: triangle-mesh BVH + the Wave B controller)");
		Checks.Expect(Partition != nullptr,
			"IWorldPartitionService resolved anonymously (WorldPartition.dll: cells + LWC)");
	}
	if (Platform == nullptr || ConfigFile == nullptr || CVars == nullptr || RHI == nullptr
		|| World == nullptr || Mirror == nullptr || Render == nullptr || Kit == nullptr || Asset == nullptr
		|| UI == nullptr || UIFeature == nullptr || Importer == nullptr || Script == nullptr
		|| Vfs == nullptr || Transaction == nullptr || FileWatch == nullptr || Mcp == nullptr
		|| Log == nullptr || GPUDrivenService == nullptr || Nano == nullptr || Material == nullptr
		|| Terrain == nullptr || Scatter == nullptr || AgentBus == nullptr
		|| (bWorldMode && (Physics == nullptr || Partition == nullptr))
		|| (bBusPortMode && Bindings == nullptr)
		|| Tasks == nullptr || Pool == nullptr)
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

	// W0.2 / 3A: the expected count is now DERIVED from the startup list instead of being a literal, so the
	// assertion keeps its full strength (an extra OR a missing plugin still fails) while the highest-quality
	// default stack, `--legacy-ldr`, `--test-vsm` and `--test-surface-cache-gi` all stay exact. A hard-coded
	// `32` would have turned "the default loads the quality plugins" into a guaranteed failure.
	Checks.Expect(Runtime.GetModules().InstalledCount() == ExpectedModules,
		"every anonymous plugin in the startup list is installed (the default 3D pipeline + the highest-"
		"quality producers: SurfaceCache, VirtualShadowMap, PostProcess unless --legacy-ldr)");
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
	Checks.Expect(Runtime.GetModules().IsInstalled("Material"),
		"Material.dll installed: the typed material system + the material.* MCP group are live");
	Checks.Expect(Runtime.GetModules().IsInstalled("StreamingCore"),
		"StreamingCore.dll installed (its shared shader-binding bases cost the host no dependency)");
	Checks.Expect(Runtime.GetModules().IsInstalled("Terrain")
			&& Runtime.GetModules().IsInstalled("PCGScatter"),
		"Terrain.dll + PCGScatter.dll installed (the world the agents sculpt and scatter over)");
	Checks.Expect(Runtime.GetModules().IsInstalled("MahoAgentBus"),
		"MahoAgentBus.dll (TYPE Editor) installed: the native IOCP MASP/1 bus is live in this process");

	// ── Window (its own `Config/AgentHost.ini`, never the shared DefaultEngine.ini) ────────────────
	//
	// 1280x720 mirrors `Config/AgentHost.ini` byte for byte: the default frame is the highest-quality frame
	// (physical sky + VSM shadow + card GI + 5-level Bloom/AgX + TAA), which is meant to be inspected as an
	// image rather than only asserted on, so the built-in fallback must not silently be a 640x360 thumbnail.
	Maho::FWindowDesc WindowDesc{};
	WindowDesc.Title  = "Maho Agent Host";
	WindowDesc.Width  = 1280;
	WindowDesc.Height = 720;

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
	// A converted world is a DETAILED scene: 640x360 would throw away the very thing the benchmark
	// compares. `--width/--height` wins when given, otherwise the world path defaults to 1280x720 (and
	// the default, non-world path keeps whatever the INI says, byte for byte).
	if (bWorldMode)
	{
		WindowDesc.Width = (RequestedWidth > 0)
			? static_cast<std::uint32_t>(RequestedWidth)
			: 1280u;
		WindowDesc.Height = (RequestedHeight > 0)
			? static_cast<std::uint32_t>(RequestedHeight)
			: 720u;
	}
	else
	{
		if (RequestedWidth > 0)
		{
			WindowDesc.Width = static_cast<std::uint32_t>(RequestedWidth);
		}
		if (RequestedHeight > 0)
		{
			WindowDesc.Height = static_cast<std::uint32_t>(RequestedHeight);
		}
	}
	WindowDesc.bHeadless  = bHeadless;
	WindowDesc.bResizable = true;
	Checks.Expect(Platform->CreateWindow(WindowDesc),
		bWorldMode ? "Platform window created (1280x720 by default for the world view)"
				   : "Platform window created (1280x720 by default: the highest-quality frame is 720p)");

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

	// P0 route-A / R16: open the blocking-upload tracker as soon as a REAL device exists. The window that
	// must be empty opens later (`BeginSteadyState`, once the character's GPU context is registered: its
	// one-time `GpuOnly` source upload is a load cost, not a frame cost). Declared HERE because it must
	// outlive the whole run and the gates that read it are further down this function.
	FSkeletalUploadGate SkeletalUploadGate;
	SkeletalUploadGate.Begin(*RHI);

	// ── `--legacy-ldr`: turn the highest-quality defaults back OFF, before the kit reads them ─────────
	//
	// The CVar is the documented A/B switch (`r.RenderKit.HdrPipeline=0` / `r.RenderKit.Taa=0`), and this
	// host drives it exactly the way an operator would: the write lands BEFORE `Kit->Initialize()`, which is
	// the only moment the kit reads it. A run without the flag therefore keeps the shipped defaults (HDR +
	// TAA on), which is what makes "the default frame is the highest-quality frame" a real property instead
	// of a claim.
	if (bLegacyLdr)
	{
		Maho::IConsoleVariable* const HdrVar = CVars->Find("r.RenderKit.HdrPipeline");
		Maho::IConsoleVariable* const TaaVar = CVars->Find("r.RenderKit.Taa");
		Checks.Expect(HdrVar != nullptr && HdrVar->SetInt(0),
			"--legacy-ldr: r.RenderKit.HdrPipeline = 0 (the 2-RT LDR path)");
		Checks.Expect(TaaVar != nullptr && TaaVar->SetInt(0),
			"--legacy-ldr: r.RenderKit.Taa = 0 (no temporal jitter / resolve)");
	}

	Checks.Expect(Kit->Initialize(), "IRenderKitService::Initialize succeeded");
	// The feature count is a FUNCTION of the installed stack, never a constant: `RenderKit`'s `Setup` stage
	// plus the three features this host's plugins register, plus one per optional producer, plus the HDR
	// resolve feature while the 3A pipeline is on. Computing it here is what lets `--legacy-ldr`,
	// `--test-hotreload` and the default highest-quality run all assert the SAME invariant.
	const auto ExpectedFeatureCount = [&]() -> std::size_t
	{
		std::size_t Count = 4u; // SceneRenderer + UIFeature + GPUDriven + RenderKit.Setup
		if (Runtime.GetModules().IsInstalled("SurfaceCache"))
		{
			++Count; // SurfaceCache.Relight
		}
		if (Runtime.GetModules().IsInstalled("PostProcess"))
		{
			++Count; // PostProcess.Chain
		}
		if (Runtime.GetModules().IsInstalled("Atmosphere"))
		{
			// `Atmosphere` hosts TWO features for the life of the module, not on demand: `Atmosphere.Frame`
			// (`Setup`: the three LUT bakes + the Froxel volume) and `Atmosphere.PostFog` (`PostProcess`:
			// the aerial-perspective composite). Both are registered from `Startup`, so both belong to the
			// active stack from frame 1 -- which is exactly what the default high-quality stack now asks
			// for, and the reason this count is a FUNCTION of the installed modules.
			Count += 2u;
		}
		if (Runtime.GetModules().IsInstalled("VoxelSDF"))
		{
			// Gap #2: `VoxelSDF` hosts ONE feature for the life of the module (`VoxelSDF.Clipmap`, Setup):
			// it is the pass that composes the registered SDF instances into the toroidal clipmap and
			// records the boundary-slice uploads, i.e. the producer whose absence made every card's shadow
			// mask read "no occluder". Registered from `Startup` (the `Render` module is installed before it
			// in `StartupModules`), so it is part of the active stack from frame 1.
			++Count;
		}
		if (Kit->IsHdrPipelineEnabled())
		{
			++Count; // RenderKit.HdrResolve
		}
		if (bSwarmMode)
		{
			// M7 Phase 3: the `--test-swarm` / `--bus-port` modes mount the host's OWN terrain + capture
			// feature (registered next to the world mount, well before frame 2), so it belongs to the
			// active stack exactly like the producers above. Leaving it out made the frame-2 equality
			// assert 7 while 8 features were registered and rendering.
			++Count; // SwarmWorld.TerrainAndCapture
		}
		return Count;
	};
	Checks.Expect(Render->GetFeatureCount() >= 4u,
		"SceneRenderer, UIFeature AND GPUDriven registered before Initialize, and RenderKit added its Setup "
		"stage (a producer that the scrambled install batch started before `Render.dll` registers its own "
		"feature from its first `Initialize`)");
	// The exact equality is asserted on frame 2 (see the frame loop) and after the hot reload / at the end
	// of the run, i.e. once every producer has had its first `Initialize`.
	// The HDR path pre-creates its resolve + sky pipelines while the kit initializes, so the LDR default's
	// exact `1` (the UI pipeline only) becomes "the UI pipeline plus the HDR pair".
	Checks.Expect(Render->GetCachedPipelineCount() >= (Kit->IsHdrPipelineEnabled() ? 3u : 1u),
		Kit->IsHdrPipelineEnabled()
			? "the UI pipeline plus the HDR resolve / sky-backplate pipelines exist before frame 1"
			: "the UI pipeline exists before frame 1; the 3D pair is built by the first frame");

	// ── 3A: the ACTIVE QUALITY STACK, printed once so a human and a log-scraping agent both see it ────
	//
	// `SurfaceCacheGI` reads the MODULE here, not the channel's switch: the switch is published by
	// `SceneRenderer` on the first HDR frame (it needs the cards, the atlases and one relight pass first), so
	// the definitive `SurfaceCacheGI=1` line is the one printed at the END of the run.
	{
		const bool bCacheOn = Runtime.GetModules().IsInstalled("SurfaceCache");
		const bool bVsmOn   = Runtime.GetModules().IsInstalled("VirtualShadowMap");
		const bool bPostOn  = Runtime.GetModules().IsInstalled("PostProcess");
		std::printf("[QUALITY] HDR=%d SurfaceCacheGI=%d VSM=%d PostProcess=%d TAA=%d (%ux%u, %s)\n",
			Kit->IsHdrPipelineEnabled() ? 1 : 0, bCacheOn ? 1 : 0, bVsmOn ? 1 : 0,
			bPostOn ? 1 : 0, (Kit->IsHdrPipelineEnabled() && Kit->IsTaaEnabled()) ? 1 : 0,
			WindowDesc.Width, WindowDesc.Height, bLegacyLdr ? "legacy-ldr" : "default");
	}

	// ── Stage 4: the typed material service, bound to the LIVE device ────────────────────────────
	//
	// `Initialize` only BINDS the optional `IRHI` / `IRenderService` / `IVFS` it finds, which is why the
	// call happens HERE (after the device and the renderer exist) and not at install time. It always
	// succeeds: without a device the whole CPU half (analysis, layout, codecs, the `material.*` tools)
	// still runs, which is exactly what a headless `--test-mcp` session exercises.
	{
		const bool bMaterialReady = Material->Initialize();
		Checks.Expect(bMaterialReady, "IMaterialService::Initialize bound the live RHI + Render services");
		Checks.Expect(Material->IsGpuReady(),
			"the material service reports a GPU-ready ring (MaterialParamSSBO + default textures)");
		std::string          MaterialSelfTest;
		std::uint32_t        MaterialFailures = 0;
		const bool           bMathOk = Material->RunCpuMathReferenceSelfTest(MaterialSelfTest,
			MaterialFailures);
		Checks.Expect(bMathOk, "IMaterialService::RunCpuMathReferenceSelfTest passed (CPU math oracle)");
		(void)MaterialFailures;
	}

	// ── M7 Phase 2: the terrain the 100 agents sculpt, and the IOCP bus they drive it through ──────
	//
	// The terrain is generated CPU-ONLY (`GenerateFantasyHeightmap`), which is deliberate: the agent
	// bus edits the height field through `ApplyHeightDeltaRect` / `SetHeightRect`, and a headless run
	// never draws it. The height field is therefore live before the listener opens, so the very first
	// `HelloResponse` already publishes the real world shape.
	FAgentBusTestReport         AgentBusReport;
	std::thread                 AgentBusClientThread;
	std::atomic<bool>           bAgentBusAbort{ false };
	std::uint16_t               AgentBusPort          = 0;
	bool                        bAgentBusStarted       = false;
	bool                        bAgentBusServing       = false;
	bool                        bAgentBusClientLaunched = false;
	std::uint64_t               AgentBusPumped        = 0;
	std::uint64_t               AgentBusPumpFrames    = 0;
	double                      AgentBusPumpMsTotal   = 0.0;
	double                      AgentBusPumpMsMax     = 0.0;
	std::uint32_t               AgentBusMaxSessions   = 0;
	double                      AgentBusStopMs        = 0.0;
	// Snapshotted BEFORE `Runtime.Shutdown()`: after it the service pointer is unmapped memory.
	std::uint64_t               AgentBusConflicts     = 0;
	std::uint64_t               AgentBusTerrainEdits  = 0;
	std::uint64_t               AgentBusEntityOps     = 0;
	std::uint64_t               AgentBusUndoOps       = 0;
	std::uint64_t               AgentBusParallelOps   = 0;

	if (bTestAgentBus)
	{
		Maho::FTerrainConfig TerrainConfig;
		TerrainConfig.HeightmapResolution = KAgentBusTerrainResolution;
		TerrainConfig.WorldSizeX          = KAgentBusTerrainWorldSize;
		TerrainConfig.WorldSizeZ          = KAgentBusTerrainWorldSize;
		TerrainConfig.HeightScale         = KAgentBusTerrainHeightScale;
		Checks.Expect(Terrain->GenerateFantasyHeightmap(TerrainConfig),
			"--test-agent-bus: the 513x513 CPU height field was generated (no device involved)");
		Checks.Expect(Terrain->GetHeightmap().size()
				== static_cast<std::size_t>(KAgentBusTerrainResolution) * KAgentBusTerrainResolution,
			"--test-agent-bus: the height field holds exactly 513 * 513 texels");

		Maho::FAgentBusConfig BusConfig;
		BusConfig.BindAddress       = "127.0.0.1";
		BusConfig.Port              = 0; // OS-assigned: the test never fights another process for a port
		BusConfig.IoWorkerThreads    = 8;
		BusConfig.MaxConnections    = 256;
		BusConfig.MaxQueuePerSession = 256;
		BusConfig.CellTexels        = 32;
		BusConfig.CommitBudgetMs    = 4.0;
		// The throughput matrix pipelines ~5 200 requests from 100 connections in ONE burst, and the metric
		// it grades (>= 10 000 ops/s on the wire) is a property of the BUS, not of the host's frame cadence.
		// At the production default (2 048) a burst like this needs three pumps -- three host FRAMES, which
		// during the heavy terrain-edit frames this matrix produces is ~0.75 s of wall clock, i.e. the
		// measurement would grade the renderer. 8 192 lets one pump absorb the whole burst (measured: the
		// commit of all 5 210 ops takes ~13 ms, so the batch is not the limiter either way).
		BusConfig.MaxOpsPerFrame    = 8192;
		Checks.Expect(AgentBus->StartServer(BusConfig),
			"--test-agent-bus: IAgentBusService::StartServer bound the IOCP listener");
		AgentBusPort = AgentBus->GetBoundPort();
		Checks.Expect(AgentBusPort != 0,
			"--test-agent-bus: the OS assigned a non-zero port for the 100-agent matrix");
		Checks.Expect(AgentBus->IsRunning(),
			"--test-agent-bus: IAgentBusService::IsRunning() is true");

		bAgentBusStarted = true;
		bAgentBusServing = true;
		// The client matrix is launched from the FRAME LOOP (frame >= 2), not here: the very first
		// frame compiles the draw PSO (a one-off ~1 s in Debug) and measuring a throughput number
		// across that warm-up would be dishonest.
	}

	// ── M7 Phase 3: the big-world terrain GPU half + the asynchronous capture pool ────────────────
	//
	// Three things are mounted here, in this order, and ONLY when the CLI asked for them:
	//   1. `ITerrainService::Initialize` on the LIVE device (the CPU-only generation the P2 path used
	//      is not enough: the capture pool renders the real height field on the GPU);
	//   2. `FAsyncCapturePool::Initialize` -- every render target, depth target and mapped readback
	//      buffer is created ONCE, so the steady state allocates nothing;
	//   3. `IRenderService::RegisterFeature(&FSwarmWorldRenderFeature)` -- the two RDG passes.
	// The default matrix never reaches this block, so `features == 4` and `GetCachedPipelineCount() == 1`
	// above stay exactly what they always were.
	MahoAgentHostSwarm::FAsyncCapturePool      SwarmCapturePool;
	MahoAgentHostSwarm::FSwarmWorldRenderFeature SwarmFeature(SwarmCapturePool);
	const bool                                 bSwarmMounted = bSwarmWanted && !bTestAgentBus;
	bool                                       bSwarmFeatureRegistered = false;
	bool                                       bSwarmBusServing        = false;
	bool                                       bSwarmTerrainReady      = false;
	std::uint32_t                              SwarmTerrainResolution  = 0;
	std::uint32_t                              SwarmCaptureBudget      = 0;
	FSwarmTestReport                           SwarmReport;
	std::thread                                SwarmClientThread;
	std::atomic<bool>                          bSwarmAbort{ false };
	bool                                       bSwarmClientLaunched    = false;
	std::uint64_t                              SwarmBlockingBefore     = 0;
	std::uint64_t                              SwarmReadbacksBefore    = 0;
	bool                                       bSwarmBaselineTaken     = false;
	double                                     SwarmStopMs             = 0.0;
	// Snapshotted at the gate (the RHI / pool pointers are unmapped after `Runtime.Shutdown`).
	std::uint64_t                              SwarmBlockingDelta      = 0;
	std::uint64_t                              SwarmReadbackDelta      = 0;
	std::uint64_t                              SwarmDirtyPasses        = 0;
	MahoAgentHostSwarm::FAsyncCapturePoolStats SwarmPoolSnapshot{};

	if (bSwarmWanted && !bTestAgentBus)
	{
		// The documented resolutions are the ones the terrain generator was validated at; anything else
		// is rounded to the nearest one instead of silently producing a field the plan never graded.
		constexpr std::uint32_t KAllowedResolutions[] = { 257u, 513u, 1025u, 2049u };
		const int Clamped = (std::max)(257, (std::min)(RequestedTerrainRes, 2049));
		std::uint32_t BestResolution = KAllowedResolutions[0];
		int           BestDistance   = 1 << 30;
		for (const std::uint32_t Candidate : KAllowedResolutions)
		{
			const int Distance = std::abs(static_cast<int>(Candidate) - Clamped);
			if (Distance < BestDistance)
			{
				BestDistance   = Distance;
				BestResolution = Candidate;
			}
		}
		SwarmTerrainResolution = BestResolution;

		Maho::FTerrainConfig TerrainConfig;
		TerrainConfig.HeightmapResolution = SwarmTerrainResolution;
		TerrainConfig.WorldSizeX          = KAgentBusTerrainWorldSize;
		TerrainConfig.WorldSizeZ          = KAgentBusTerrainWorldSize;
		TerrainConfig.HeightScale         = KAgentBusTerrainHeightScale;
		TerrainConfig.ColorFormat         = Maho::ERHIFormat::R8G8B8A8_UNorm;
		TerrainConfig.DepthFormat         = Maho::ERHIFormat::D32_SFloat;
		Checks.Expect(Terrain->Initialize(TerrainConfig),
			"swarm: ITerrainService::Initialize built the GPU half on the live device");
		bSwarmTerrainReady = Terrain->IsGpuReady();
		Checks.Expect(bSwarmTerrainReady,
			"swarm: the terrain GPU half is ready (height + splat textures, patch mesh, PBR pipeline)");

		SwarmCaptureBudget = static_cast<std::uint32_t>((std::max)(1, (std::min)(
			RequestedCaptureBudget, static_cast<int>(MahoAgentHostSwarm::KSwarmCaptureMaxBudget))));
		MahoAgentHostSwarm::FAsyncCapturePoolConfig PoolConfig;
		PoolConfig.Budget = SwarmCaptureBudget;
		Checks.Expect(SwarmCapturePool.Initialize(*RHI, Terrain, AgentBus, Pool, PoolConfig),
			"swarm: FAsyncCapturePool pre-allocated every offscreen slot and mapped readback buffer");

		bSwarmFeatureRegistered = Render->RegisterFeature(&SwarmFeature);
		Checks.Expect(bSwarmFeatureRegistered,
			"swarm: FSwarmWorldRenderFeature registered (the only mode where features == 5)");

		if (bSwarmMode)
		{
			Maho::FAgentBusConfig BusConfig;
			BusConfig.BindAddress        = BusBindAddress;
			BusConfig.Port               = static_cast<std::uint16_t>(
				(std::max)(0, (std::min)(RequestedBusPort < 0 ? 0 : RequestedBusPort, 65535)));
			BusConfig.IoWorkerThreads    = 8;
			BusConfig.MaxConnections     = 256;
			BusConfig.MaxQueuePerSession = 256;
			BusConfig.CellTexels         = 32;
			BusConfig.CommitBudgetMs     = 4.0;
			BusConfig.MaxOpsPerFrame     = 2048;
			BusConfig.AuthToken          = BusAuthToken;
			Checks.Expect(AgentBus->StartServer(BusConfig),
				"swarm: IAgentBusService::StartServer bound the concurrent listener");
			AgentBusPort = AgentBus->GetBoundPort();
			Checks.Expect(AgentBusPort != 0, "swarm: the listener reports a non-zero bound port");
			bAgentBusServing = true;
			bSwarmBusServing = true;

			// THE handshake line the external gateway / SDK / test harness parses. `stderr` on purpose:
			// `--mcp-stdio` may own `stdout` in the same process.
			std::fprintf(stderr,
				"[AgentHost] AGENT_BUS_READY port=%u bind=%s terrainRes=%u captureBudget=%u\n",
				static_cast<unsigned>(AgentBusPort), BusBindAddress.c_str(),
				static_cast<unsigned>(SwarmTerrainResolution),
				static_cast<unsigned>(SwarmCaptureBudget));
			std::fflush(stderr);
		}
	}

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
	// Wave B2b-2: the components `ISkeletalWorldBridge::Tick` writes, `SceneMirror` reads and the socket
	// phase resolves. They are only registered by the skeletal gate, so every other run's archetype set is
	// unchanged.
	Maho::FEntity CharacterEntity{};
	FSkeletalTestFixture SkeletalFixture{};
	if (bAnySkeletalGate)
	{
		(void)World->RegisterComponent<Maho::FWorldTransformComponent>();
		(void)World->RegisterComponent<Maho::FSkeletalMeshComponent>();
		(void)World->RegisterComponent<Maho::FAttachmentComponent>();
	}
	// Wave C1: the capsule root's component. Registered only by the character gate, so every other run's
	// archetype set (and therefore its chunk layout) is exactly what it was.
	if (bCharacterScene)
	{
		(void)World->RegisterComponent<Maho::FCharacterControllerComponent>();
	}

	Maho::FTransformComponent CameraPose;
	CameraPose.Position = Maho::FVec3{ 0.0f, 7.0f, 16.0f };
	Maho::FCameraComponent CameraLens;
	CameraLens.Target      = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
	CameraLens.Up          = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
	CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	CameraLens.NearZ       = 0.1f;
	CameraLens.FarZ        = 500.0f;
	CameraLens.bPrimary    = true;
	if (bTestSkeletal)
	{
		// ── §11.5: a FIXED camera framed on the character ────────────────────────────────────────────
		// The gate compares two frames of the SAME view, so the camera must not move (the free-roam
		// controls are window-only anyway, but the authored pose is what the mirror bakes). The distance is
		// chosen so the 1.8 m character covers a few thousand pixels at 1280x720: big enough that a 500
		// pixel floor cannot be met by noise, small enough to keep the whole body in frame.
		CameraPose.Position    = Maho::FVec3{ 0.0f, 0.45f, 4.4f };
		CameraLens.Target      = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
		CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	}
	if (bCharacterScene)
	{
		// ── §12.4: a FIXED camera that keeps the WHOLE 2 m walk in frame ─────────────────────────────
		// C2 moves the character two metres along +X, and C8 counts the character's own pixels on the
		// frame it stops at -- the same character must be inside the frustum at BOTH ends of that walk,
		// so the view is pulled back and aimed at the middle of the travelled segment (x = 1) instead of
		// at the origin. The 1.8 m character still covers ~200 px vertically at 6 m, i.e. thousands of
		// pixels, which is what makes an 800-pixel floor a statement about geometry rather than noise.
		CameraPose.Position    = Maho::FVec3{ 0.0f, 1.30f, 6.0f };
		CameraLens.Target      = Maho::FVec3{ 1.0f, 0.90f, 0.0f };
		CameraLens.FovYRadians = 55.0f * Maho::KDegToRad;
	}
	const Maho::FEntity CameraEntity =
		World->CreateEntity<Maho::FTransformComponent, Maho::FCameraComponent>(CameraPose, CameraLens);
	Checks.Expect(CameraEntity.IsValid(), "the host camera entity (0,7,16)->(0,0,0) was created");

	Maho::FTransformComponent GroundPose;
	GroundPose.Position = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
	GroundPose.Scale    = Maho::FVec3{ 30.0f, 1.0f, 30.0f };
	Maho::FMeshRenderComponent GroundMesh;
	GroundMesh.MeshId        = static_cast<std::uint32_t>(Maho::EBuiltinMesh::Plane);
	GroundMesh.BaseColor     = Maho::FVec4{ 0.30f, 0.32f, 0.36f, 1.0f };
	// Wave B2b-2: the skeletal gate renders over a FLAT ground, like a photographer's seamless backdrop.
	// The default checkerboard is a high-frequency pattern, and a temporal resolve re-samples it with a
	// different jitter phase every frame -- measured here, that alone moves >1% of the background pixels
	// between two frames of an IDENTICAL scene (the control pair the gate prints), which would make "did
	// hiding the character change the background?" unanswerable. Every other run keeps the checker.
	GroundMesh.AlbedoTexture = bAnySkeletalGate ? Maho::FRHITextureHandle{} : CheckerTexture;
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

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave B2b-2 / §11.5: the CODE-BUILT skeletal character
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// Nothing here reads a `.gltf`: the skeleton, the mesh and the clip are built by
	// `BuildSkeletalTestFixture` and registered through `ISkeletalRuntime`, which is EXACTLY the call a
	// cooked-asset loader makes. The entity then carries only the AUTHORING components
	// (`FTransformComponent` + `FSkeletalMeshComponent`); the resolved world, the palette revision and the
	// render submission are all produced by the shipping pipeline below.
	Maho::FSkeletonAsset      SkeletalSkeletonAsset;
	Maho::FSkeletalMeshAsset  SkeletalMeshAsset;
	Maho::FAnimSequenceAsset  SkeletalSequenceAsset;
	Maho::ISkeletalWorldBridge* SkeletalBridge = nullptr;
	// The `(Index, Generation)` pair whose static draw data the scene environment currently publishes.
	std::uint32_t PublishedSkeletalInstanceIndex      = 0;
	std::uint32_t PublishedSkeletalInstanceGeneration = 0;

	if (bTestSkeletal)
	{
		Maho::ISkeletalRuntime* const SkeletalRuntime = Maho::GetSkeletalRuntime();
		SkeletalBridge                                = Maho::GetSkeletalWorldBridge();
		Checks.Expect(SkeletalRuntime != nullptr,
			"--test-skeletal: ISkeletalRuntime resolved anonymously (this gate installs Animation.dll + "
			"SkeletalRuntime.dll and links neither)");
		Checks.Expect(SkeletalBridge != nullptr,
			"--test-skeletal: ISkeletalWorldBridge resolved anonymously (the ECS half ships in the same "
			"DLL)");

		SkeletalFixture = BuildSkeletalTestFixture(SkeletalSkeletonAsset, SkeletalMeshAsset,
			SkeletalSequenceAsset);
		Checks.Expect(SkeletalFixture.VertexCount == 48u && SkeletalFixture.IndexCount == 72u,
			"--test-skeletal: the fixture really is a 48-vertex / 24-triangle two-box character");

		const bool bSkeletonRegistered = SkeletalRuntime != nullptr
			&& SkeletalRuntime->RegisterSkeleton(SkeletalFixture.SkeletonGuid, SkeletalSkeletonAsset);
		Checks.Expect(bSkeletonRegistered,
			"--test-skeletal: the 2-bone skeleton (Root + Spine + a SOCKET_Hand) registered");
		const bool bMeshRegistered = SkeletalRuntime != nullptr
			&& SkeletalRuntime->RegisterMesh(SkeletalFixture.MeshGuid, SkeletalMeshAsset);
		Checks.Expect(bMeshRegistered,
			"--test-skeletal: the skinned mesh registered (legs weighted to Root, torso to Spine)");
		const bool bSequenceRegistered = SkeletalRuntime != nullptr
			&& SkeletalRuntime->RegisterSequence(SkeletalFixture.SequenceGuid, SkeletalSequenceAsset);
		Checks.Expect(bSequenceRegistered,
			"--test-skeletal: the looping 2 s spine-swing clip registered");

		// The character stands ON the ground plane (which the default scene puts at y = -1): its feet are
		// the mesh's local y = 0, so the entity's world is a pure translation. A character floating or
		// buried in the floor would be an authoring bug the picture could not distinguish from a
		// renderer bug, so the placement is part of the fixture.
		Maho::FTransformComponent CharacterPose;
		CharacterPose.Position = Maho::FVec3{ 0.0f, -1.0f, 0.0f };

		Maho::FSkeletalMeshComponent CharacterSkeletal;
		CharacterSkeletal.SkeletonGuid = SkeletalFixture.SkeletonGuid;
		CharacterSkeletal.MeshGuid     = SkeletalFixture.MeshGuid;
		CharacterSkeletal.SequenceGuid = SkeletalFixture.SequenceGuid;
		CharacterSkeletal.PlayRate     = 1.0f;
		CharacterSkeletal.bLooping     = true;
		CharacterSkeletal.bPaused      = false;
		CharacterSkeletal.bVisible     = true;

		CharacterEntity = World->CreateEntity<Maho::FTransformComponent,
			Maho::FSkeletalMeshComponent>(CharacterPose, CharacterSkeletal);
		Checks.Expect(CharacterEntity.IsValid(),
			"--test-skeletal: the character entity (FTransformComponent + FSkeletalMeshComponent) exists");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave C1 / §12.4 C1: the ASSEMBLED character -- capsule root + skinned mesh child + weapon prop
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// Three entities, because that is how the engine composes a character (plan §12.1):
	//   1. CharacterRootEntity -- `FTransformComponent` + `FCharacterControllerComponent`. The capsule.
	//      Nothing is drawn for it: a capsule is collision, not geometry.
	//   2. CharacterMeshEntity -- `FSkeletalMeshComponent` + `FAttachmentComponent{Parent = root}`. It is
	//      hung on the root by the bridge, which composes `rootWorld * relative` and writes the result to
	//      `FWorldTransformComponent` -- the value the renderer draws with.
	//   3. CharacterWeaponEntity -- `FMeshRenderComponent` (a builtin cube) +
	//      `FAttachmentComponent{Parent = mesh, SocketName = "SOCKET_Hand"}`. A STATIC mesh whose world
	//      matrix only exists after the bone pose advanced, i.e. the case §12.3's new SceneMirror rule
	//      exists for.
	//
	// The skeleton / mesh / clip are the SAME code-built fixture `--test-skeletal` uses (2 bones, a 48
	// vertex body, a looping spine swing and a `SOCKET_Hand`), registered through `ISkeletalRuntime`, so
	// this gate grades the shipping pipeline and not a test-only shortcut.
	Maho::FEntity CharacterRootEntity{};
	Maho::FEntity CharacterMeshEntity{};
	Maho::FEntity CharacterWeaponEntity{};
	Maho::FMat4   CharacterWeaponRelative = Maho::FMat4::Identity();
	/// @brief The instance runtime, kept for C4's independent socket read (the same service the bridge used).
	Maho::ISkeletalRuntime* CharacterSkeletalRuntime = nullptr;
	if (bCharacterScene)
	{
		Maho::ISkeletalRuntime* const CharacterRuntime  = Maho::GetSkeletalRuntime();
		Maho::ISkeletalWorldBridge* const CharacterWorldBridge = Maho::GetSkeletalWorldBridge();
		CharacterSkeletalRuntime = CharacterRuntime;
		SkeletalBridge = CharacterWorldBridge;
		Maho::IPhysicsService* const CharacterPhysics   = Maho::GetPhysicsService();
		Checks.Expect(CharacterRuntime != nullptr && CharacterWorldBridge != nullptr,
			"--test-character: ISkeletalRuntime + ISkeletalWorldBridge resolved anonymously (the gate "
			"installs SkeletalRuntime.dll + Animation.dll and links neither)");
		Checks.Expect(CharacterPhysics != nullptr,
			"--test-character: IPhysicsService resolved anonymously (the gate installs Physics.dll; the "
			"bridge resolves it through the registry, so no physics .lib is linked)");

		SkeletalFixture = BuildSkeletalTestFixture(SkeletalSkeletonAsset, SkeletalMeshAsset,
			SkeletalSequenceAsset);
		Checks.Expect(CharacterRuntime != nullptr
				&& CharacterRuntime->RegisterSkeleton(SkeletalFixture.SkeletonGuid, SkeletalSkeletonAsset)
				&& CharacterRuntime->RegisterMesh(SkeletalFixture.MeshGuid, SkeletalMeshAsset)
				&& CharacterRuntime->RegisterSequence(SkeletalFixture.SequenceGuid, SkeletalSequenceAsset),
			"--test-character: the 2-bone / 48-vertex fixture (skeleton + mesh + looping clip) registered "
			"through the shipping asset bridge");

		// ── 1..3) the three-entity assembly itself (the ONE recipe both character gates share) ────────
		// The feet start 5 mm ABOVE the physics floor: the very first step then has something to fall
		// onto, so `bOnGround` is a value the SOLVER produced rather than a flag this test pre-set (a
		// pre-set `bOnGround` would make C5's jump leave the ground for the wrong reason).
		//
		// The yaw is PI (the character faces the camera's far side) for the C8 photograph: the fixture's
		// clip swings the hand socket ~110 degrees around the chest, so a prop hangs off the camera's side
		// of the body only for part of the cycle. Facing the character this way puts the hand (and
		// therefore the weapon) on the CAMERA side through the whole graded window, which is what makes
		// the picture show the gun instead of the torso that hides it. It is an authored facing -- the
		// mechanism is identical at every yaw, which C2/C3 (which never look at the weapon) prove.
		const FCharacterAssembly Assembly = BuildCharacterAssembly(*World, SkeletalFixture,
			Maho::FVec3{ 0.0f, KCharacterGroundY + 0.005f, 0.0f }, Maho::KPi);
		CharacterRootEntity   = Assembly.Root;
		CharacterMeshEntity   = Assembly.Mesh;
		CharacterWeaponEntity = Assembly.Weapon;
		CharacterWeaponRelative = Assembly.WeaponRelative;

		Checks.Expect(CharacterRootEntity.IsValid() && CharacterMeshEntity.IsValid()
				&& CharacterWeaponEntity.IsValid(),
			"--test-character: C1 -- the three-entity assembly exists (capsule root + skinned mesh child "
			"+ weapon prop on SOCKET_Hand)");
		Checks.Expect(CharacterRootEntity.Index != CharacterMeshEntity.Index
				&& CharacterMeshEntity.Index != CharacterWeaponEntity.Index,
			"--test-character: C1 -- root / mesh / weapon are three DISTINCT entities");

		// ── the PHYSICS world the capsule stands in ──────────────────────────────────────────────────
		// The rendered ground is a `FMeshRenderComponent` plane; a character needs COLLISION. The floor
		// box's top is exactly the plane's authored y (KCharacterGroundY), so "the feet rest on the
		// floor" means the same thing to the picture and to the solver.
		Maho::FPhysicsBoxDesc FloorBox;
		FloorBox.Min = Maho::FVec3{ -20.0f, KCharacterGroundY - 0.5f, -20.0f };
		FloorBox.Max = Maho::FVec3{ 20.0f, KCharacterGroundY, 20.0f };
		FloorBox.SurfaceType = Maho::ESurfaceType::Concrete;
		FloorBox.UserTag     = 1u; // the floor, distinguishable from the wall the C6 phase adds
		const Maho::FPhysicsBoxHandle FloorHandle =
			(CharacterPhysics != nullptr) ? CharacterPhysics->AddStaticBox(FloorBox)
										  : Maho::FPhysicsBoxHandle{};
		Checks.Expect(FloorHandle.IsValid(),
			"--test-character: the physics floor box was registered (top at the rendered ground's y)");
	}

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
	Checks.Expect(Script->GetNativeFunctionCount() == 3u + BindingsFunctionCount,
		BindingsFunctionCount == 0u
			? "the service caches exactly the three bridge functions"
			: "the service caches exactly the three bridge functions PLUS the published `ScriptBindings` "
			  "surface (`--bus-port` only, so the default matrices still assert the bare 3)");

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
							  std::uint64_t McpRequests, const char* BusLine) -> bool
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
		// M7 Phase 3: the concurrent-swarm telemetry line (only published when the bus is live, so a
		// default run keeps the exact HUD tree it always had).
		if (BusLine != nullptr && BusLine[0] != '\0')
		{
			HudBuilder.ColoredText(BusLine, Maho::FVec4{ 1.0f, 0.65f, 0.35f, 1.0f });
		}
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
		// A `--headless --capture-out` run renders a REFERENCE PICTURE: the instrument stays registered
		// (the checks below and the lifecycle assertions still see one view) but it is never composited,
		// so the PNG contains the render and nothing else.
		HudDesc.bVisible      = !bSuppressHud;
		HudDesc.bOverlay      = true; // borderless translucent HUD over the 3D picture
		HudDesc.bClosable     = false;
		HudDesc.DefaultPosX   = 8.0f;
		HudDesc.DefaultPosY   = 8.0f;
		HudDesc.DefaultWidth  = 300.0f;
		HudDesc.DefaultHeight = 132.0f;
		Checks.Expect(UI->RegisterView(HudDesc),
			"UI: the 'Game.Hud' overlay view (scope 'Game') was registered");
		Checks.Expect(PublishGameHud(0.0, "boot", "off", 0, nullptr),
			"UI: the 'Game.Hud' tree was published through FUIBuilder");
	}
	Checks.Expect(UI->GetViewCount() == 1, "UI: exactly one view is registered (the game HUD)");
	UIFeature->SetRenderScope("Game");
	Checks.Expect(UIFeature->GetRenderScope() == "Game",
		"IUIFeatureService: the render scope was applied verbatim");
	Checks.Expect(UIFeature->GetTheme() == Maho::EUIThemeType::Default,
		"IUIFeatureService: a game process keeps the neutral (stock dark) palette");

	// ── Wave A + Wave B: the converted world, loaded and (optionally) played ───────────────────────
	//
	// Everything above this point is the FROZEN default host surface (the demo scene, the Lua bridge,
	// the MCP transports, the HUD). A run WITHOUT `--load-world` / `--play-world` therefore ends its
	// new-code footprint exactly here: the module below is constructed but never Loaded, so it renders
	// nothing, declares nothing and adds no check.
	MahoAgentHostWorld::FWorldPlayMode WorldMode;
	bool                               bWorldLoaded = false;
	bool                               bWorldAbortRequested = false;
	std::string                        WorldLoadError;
	if (bWorldMode)
	{
		MahoAgentHostWorld::FWorldServices WorldServices;
		WorldServices.World        = World;
		WorldServices.Mirror       = Mirror;
		WorldServices.Kit          = Kit;
		WorldServices.Render       = Render;
		WorldServices.Asset        = Asset;
		WorldServices.UI           = UI;
		WorldServices.Physics      = Physics;
		WorldServices.Partition    = Partition;
		WorldServices.Codecs       = Maho::GetStandardAssetCodecs();
		WorldServices.Tasks        = Tasks;
		WorldServices.Clock        = Clock;
		WorldServices.CameraEntity = CameraEntity;
		WorldServices.ScriptActor  = ScriptActor;
		WorldServices.HudViewId    = KGameHudViewId;

		MahoAgentHostWorld::FWorldConfig WorldConfig;
		WorldConfig.ProjectDir         = PathFromUtf8(WorldDirText);
		WorldConfig.bPlayMode          = bWorldPlayMode;
		WorldConfig.bAutoTest          = bTestPlayWorld;
		WorldConfig.bCaptureBenchmarks = !CaptureShotsDir.empty();
		// Wave C2b / §17.1.2: the factory gate stands a capsule on the LEVEL's own floor, so this load
		// must bake the imported triangle-mesh collision without turning on the play-mode gameplay layer
		// (no avatar, no beacons, no spring-arm camera). Both existing loads keep their own answer.
		WorldConfig.bBuildCollision    = bTestFactoryCharacter;
		if (!CaptureShotsDir.empty())
		{
			WorldConfig.CaptureDir = PathFromUtf8(CaptureShotsDir);
		}
		// The world directory is ALWAYS the CLI argument: this host has no idea where a converted bundle
		// lives, and hard-coding one would be both wrong and a desensitisation violation.
		const std::filesystem::path WorldDir = PathFromUtf8(WorldDirText);
		const auto                  LoadBegin = std::chrono::steady_clock::now();
		bWorldLoaded = WorldMode.Load(WorldServices, WorldConfig, &WorldLoadError);
		const double LoadMs =
			std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - LoadBegin).count();
		if (!bWorldLoaded)
		{
			std::fprintf(stderr, "[AgentHost] world load FAILED: %s\n", WorldLoadError.c_str());
		}
		else
		{
			const MahoAgentHostWorld::FWorldStats& WorldStats = WorldMode.GetStats();
			std::fprintf(stderr,
				"[AgentHost] WORLD_READY dir=%s world=%s play=%d hdr=%d meshes=%u textures=%u "
				"materials=%u instances=%u lights=%u starts=%u cameras=%u physicsMeshes=%u "
				"physicsTris=%llu beacons=%u cells=%u loadMs=%.1f\n",
				ToUtf8(WorldDir).c_str(), WorldMode.GetManifest().WorldName.c_str(),
				bWorldPlayMode ? 1 : 0, WorldStats.bHdrEnabled ? 1 : 0,
				static_cast<unsigned>(WorldStats.MeshAssetCount),
				static_cast<unsigned>(WorldStats.TextureCount),
				static_cast<unsigned>(WorldStats.MaterialCount),
				static_cast<unsigned>(WorldStats.InstanceCount),
				static_cast<unsigned>(WorldStats.LightCount),
				static_cast<unsigned>(WorldStats.PlayerStartCount),
				static_cast<unsigned>(WorldStats.BenchmarkCameraCount),
				static_cast<unsigned>(WorldStats.PhysicsMeshCount),
				static_cast<unsigned long long>(WorldStats.PhysicsTriangleCount),
				static_cast<unsigned>(WorldStats.BeaconCount),
				static_cast<unsigned>(WorldStats.RegisteredCells), LoadMs);
			std::fflush(stderr);
			// The world REPLACED the demo scene, so the very first HUD a human sees must already be the
			// game HUD (otherwise the boot tree stays on screen for one frame).
			WorldMode.SetFps(0.0f);
			WorldMode.PublishHud();
		}
		if (!bWorldLoaded)
		{
			// A failed world load cannot be walked through: in test mode the run ENDS here (with the
			// failure already recorded) instead of spinning a headless process forever.
			bWorldAbortRequested = true;
		}
	}
	else if (bTestPlayWorld)
	{
		Checks.Expect(false,
			"--test-play-world requires --play-world=<dir> (the automated run needs a real world)");
	}

	// ══════════════════════════════════════════════════════════════════════════════════════════════
	// Wave C2b / §17.1: THE CHARACTER IN THE CONVERTED LEVEL -- placed by a real raycast
	// ══════════════════════════════════════════════════════════════════════════════════════════════
	//
	// Everything above is the level itself (`--load-world`). This block is the ONE thing the range shot
	// adds to it, and every value it uses comes out of the import:
	//   * the START -- the level's first `PlayerStart`, never a hard-coded pose (§17.1.1);
	//   * the FEET  -- the imported collision hit by a REAL downward raycast from above the start's head,
	//                  so "the character stands on the floor" is a fact about the level's geometry
	//                  (§17.1.2), and a miss is a hard error;
	//   * the AIM   -- the level's own `PlayerStart` heading (§17.1.4), composed into a third-person arm
	//                  that also stops short of a wall (the same anti-clip rule the play mode uses).
	//
	// A failure at any of those three steps is recorded as a FAILING check and ends the run at frame 2
	// (`bWorldAbortRequested`), i.e. the process reports `failures >= 1` instead of photographing the
	// demo scene and calling it the factory.
	Maho::FEntity FactoryRootEntity{};
	Maho::FEntity FactoryMeshEntity{};
	Maho::FEntity FactoryWeaponEntity{};
	Maho::FVec3   FactoryPlayerStart{};
	Maho::FVec3   FactoryGroundPoint{};
	float         FactoryStartYaw    = 0.0f;
	bool          bFactoryCharacterReady = false;
	if (bTestFactoryCharacter)
	{
		const MahoAgentHostWorld::FWorldStats&    FactoryStats    = WorldMode.GetStats();
		const MahoAgentHostWorld::FWorldManifest& FactoryManifest = WorldMode.GetManifest();

		// ── a PIXEL gate must photograph the LEVEL, not the gameplay overlay ──────────────────────
		// `--load-world` publishes the game HUD once at load time (so a human never sees the boot tree on
		// a loaded world). The factory gate hides the per-frame HUD exactly like the two demo-scene gates
		// do, so the tree published at load has to be retired too -- otherwise the FPS / position block
		// would sit in the top-left third of both graded frames.
		if (bSuppressHud)
		{
			WorldMode.PublishEmptyHud();
		}

		// ── F1: the world really loaded, and it really has a PlayerStart ──────────────────────────
		Checks.Expect(bWorldLoaded,
			"--test-factory-character: F1 -- the converted world loaded (--load-world succeeded)");
		Checks.Expect(FactoryStats.InstanceCount > 0u,
			"--test-factory-character: F1 -- the load created world instances (> 0)");
		Checks.Expect(FactoryStats.PlayerStartCount >= 1u && !FactoryManifest.PlayerStarts.empty(),
			"--test-factory-character: F1 -- the level carries at least ONE PlayerStart (the gate reads "
			"the level's own start; it never invents a pose)");
		if (!FactoryManifest.PlayerStarts.empty())
		{
			FactoryPlayerStart = FactoryManifest.PlayerStarts.front().Position;
			FactoryStartYaw    = FactoryManifest.PlayerStarts.front().YawRadians;
		}
		std::printf("[factory-character] F1 world=%s instances=%u playerStarts=%u physicsMeshes=%u "
					"physicsTris=%llu start=(%.4f,%.4f,%.4f) yaw=%.4f\n",
			FactoryManifest.WorldName.c_str(), static_cast<unsigned>(FactoryStats.InstanceCount),
			static_cast<unsigned>(FactoryStats.PlayerStartCount),
			static_cast<unsigned>(FactoryStats.PhysicsMeshCount),
			static_cast<unsigned long long>(FactoryStats.PhysicsTriangleCount),
			static_cast<double>(FactoryPlayerStart.X), static_cast<double>(FactoryPlayerStart.Y),
			static_cast<double>(FactoryPlayerStart.Z), static_cast<double>(FactoryStartYaw));

		// ── F2's precondition: the LEVEL's own collision is what the character stands on ──────────
		// A `--load-world` inspection load deliberately bakes no collision; the factory gate asks for it
		// through `FWorldConfig::bBuildCollision`, and this row proves the bake really produced geometry
		// (a raycast into an empty physics world cannot fail for the right reason).
		Checks.Expect(FactoryStats.PhysicsMeshCount > 0u && FactoryStats.PhysicsTriangleCount > 0u,
			"--test-factory-character: F2 -- the load baked the level's triangle-mesh collision (the "
			"feet probe below hits real geometry, not a test box)");

		Maho::FRaycastHit GroundHit;
		const bool        bGroundHit = bWorldLoaded && Physics != nullptr
			&& Physics->Raycast(Maho::FVec3{ FactoryPlayerStart.X, FactoryPlayerStart.Y + KFactoryProbeHeight,
											 FactoryPlayerStart.Z },
				Maho::FVec3{ 0.0f, -1.0f, 0.0f }, KFactoryProbeLength, GroundHit)
			&& GroundHit.bHit;
		Checks.Expect(bGroundHit,
			"--test-factory-character: F2 -- the downward ray from above the PlayerStart hit the level's "
			"collision (a miss is refused: there is no floor to stand on)");
		if (!bGroundHit)
		{
			std::fprintf(stderr,
				"[FAIL] --test-factory-character: no floor under PlayerStart (%.4f,%.4f,%.4f) within %.0f m "
				"of a downward ray -- refusing to place the character in mid air\n",
				static_cast<double>(FactoryPlayerStart.X), static_cast<double>(FactoryPlayerStart.Y),
				static_cast<double>(FactoryPlayerStart.Z), static_cast<double>(KFactoryProbeLength));
			bWorldAbortRequested = true;
		}
		else
		{
			// The feet ARE the hit point: the capsule's contract is "the feet sit exactly on
			// `FeetPosition`" (`FCharacterMovementConfig`), so the authored position and the surface the
			// raycast found are the same value by construction -- and the FIRST settled frame re-measures
			// it against what the SOLVER produced (F2's actual assertion, below).
			FactoryGroundPoint = GroundHit.Point;

			Maho::ISkeletalRuntime* const     FactoryRuntime = Maho::GetSkeletalRuntime();
			Maho::ISkeletalWorldBridge* const FactoryBridge  = Maho::GetSkeletalWorldBridge();
			SkeletalBridge = FactoryBridge;
			Checks.Expect(FactoryRuntime != nullptr && FactoryBridge != nullptr,
				"--test-factory-character: ISkeletalRuntime + ISkeletalWorldBridge resolved anonymously "
				"(the gate installs SkeletalRuntime.dll + Animation.dll and links neither)");

			SkeletalFixture = BuildSkeletalTestFixture(SkeletalSkeletonAsset, SkeletalMeshAsset,
				SkeletalSequenceAsset);
			Checks.Expect(FactoryRuntime != nullptr
					&& FactoryRuntime->RegisterSkeleton(SkeletalFixture.SkeletonGuid, SkeletalSkeletonAsset)
					&& FactoryRuntime->RegisterMesh(SkeletalFixture.MeshGuid, SkeletalMeshAsset)
					&& FactoryRuntime->RegisterSequence(SkeletalFixture.SequenceGuid,
						SkeletalSequenceAsset),
				"--test-factory-character: the 2-bone / 48-vertex fixture (skeleton + mesh + looping clip) "
				"registered through the shipping asset bridge");

			// §12.1's three entities, at the point the level's own raycast answered, facing the way the
			// level's own PlayerStart faces.
			const FCharacterAssembly FactoryAssembly = BuildCharacterAssembly(*World, SkeletalFixture,
				FactoryGroundPoint, FactoryStartYaw);
			FactoryRootEntity   = FactoryAssembly.Root;
			FactoryMeshEntity   = FactoryAssembly.Mesh;
			FactoryWeaponEntity = FactoryAssembly.Weapon;
			Checks.Expect(FactoryRootEntity.IsValid() && FactoryMeshEntity.IsValid()
					&& FactoryWeaponEntity.IsValid(),
				"--test-factory-character: the three-entity assembly exists at the level's PlayerStart "
				"(capsule root + skinned mesh child + weapon prop on SOCKET_Hand)");

			// ── §17.1.4: the camera uses the LEVEL's heading, not a default free camera ──────────
			// The arm sits BEHIND the character along the `PlayerStart`'s forward (the converter's
			// convention: yaw 0 looks down -Z) and is shortened by a real raycast when a wall is in the
			// way, so the shot can never end up inside the factory's geometry. Its aim point is the
			// middle of the 1 m walk, which keeps BOTH ends of the travel inside the frame.
			if (Physics != nullptr)
			{
				const float       Yaw     = FactoryStartYaw;
				const Maho::FVec3 Forward{ -std::sin(Yaw), 0.0f, -std::cos(Yaw) };
				const Maho::FVec3 Head = FactoryGroundPoint + Maho::FVec3{ 0.0f, KFactoryEyeHeight, 0.0f };
				float             ArmLength = KFactoryArmLength;
				Maho::FRaycastHit ArmHit;
				if (Physics->Raycast(Head, -Forward, KFactoryArmLength + KFactoryArmPadding, ArmHit)
					&& ArmHit.bHit)
				{
					// The probe can only SHORTEN the arm, never extend it: the nominal length is the
					// authored framing, and a hit answers "there is a wall this far behind you". The upper
					// clamp is also what keeps the framing independent of what a query returns -- a probe
					// that reports a distance past its own `MaxDistance` (a triangle-mesh raycast whose
					// first candidate triangle is farther away than the bound) must not move the camera.
					ArmLength = std::clamp(ArmHit.Distance - KFactoryArmPadding, KFactoryArmMinimum,
						KFactoryArmLength);
				}
				const Maho::FVec3 Eye = Head - Forward * ArmLength;
				const Maho::FVec3 Aim = FactoryGroundPoint
					+ Maho::FVec3{ KFactoryWalkDistance * 0.5f, 0.90f, 0.0f };
				WorldMode.ApplyCameraPose(Eye, Aim, 60.0f * Maho::KDegToRad, 0.1f, 1200.0f);
				std::printf("[factory-character] camera eye=(%.4f,%.4f,%.4f) aim=(%.4f,%.4f,%.4f) "
							"arm=%.3f m yaw=%.4f\n",
					static_cast<double>(Eye.X), static_cast<double>(Eye.Y), static_cast<double>(Eye.Z),
					static_cast<double>(Aim.X), static_cast<double>(Aim.Y), static_cast<double>(Aim.Z),
					static_cast<double>(ArmLength), static_cast<double>(Yaw));
			}

			bFactoryCharacterReady = FactoryRootEntity.IsValid() && FactoryMeshEntity.IsValid()
				&& FactoryWeaponEntity.IsValid() && FactoryBridge != nullptr;
			if (!bFactoryCharacterReady)
			{
				bWorldAbortRequested = true;
			}
		}
	}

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
	// W0.2 / M10-G1: the SurfaceCache GI device gate's own state + the frame it verifies at (late enough
	// for the card registration, the first relight slice and the SH publication to have all happened).
	static constexpr std::uint64_t KGiVerifyFrame = 24u;
	bool        bGiHdrArmed           = false;
	bool        bGiVerified           = false;
	// Wave 2A / S1..S7: the virtual-shadow-map device gate's own state + the frame it verifies at (late
	// enough for the clipmap, the page schedule, the physical raster and the published projection table to
	// have all happened at least once).
	static constexpr std::uint64_t KVsmVerifyFrame = 12u;
	bool        bVsmHdrArmed          = false;
	bool        bVsmVerified          = false;
	// The page raster's own observable is PER FRAME: the first VSM frame renders the whole schedule and every
	// later one is answered by the S6 static cache (which is the mechanism WORKING, and reads as 0 redraws).
	// So the gate LATCHES the first frame that really rasterised instead of sampling the counter at the end.
	bool          bVsmRasterSeen  = false;
	std::uint32_t VsmRasterPages  = 0;
	// W0.3: the v3 streaming gate's one-shot latch.
	bool        bNanoV3Verified       = false;
	bool        bCaptureVfsVerified   = false;
	std::uint32_t CaptureWidth        = 0;
	std::uint32_t CaptureHeight       = 0;
	std::size_t   CaptureDistinct     = 0;
	std::size_t   CaptureNonBlack     = 0;
	std::size_t   CaptureNonBackdrop  = 0;
	std::string   CapturePath;
	Maho::FVFSMountHandle CaptureMount{};
	/// @brief `--capture-out=<path>` is written ONCE, on the LAST frame the `--frames=N` budget allows
	///        (or `KFrameCapture` when no budget was given), so the PNG is the CONVERGED highest-quality
	///        image -- SurfaceCache has re-lit every card, TAA has a full history and the exposure has
	///        adapted -- instead of the first, noisy frame.
	bool          bCaptureOutDone = false;
	/// @brief The in-process decal A/B (see `FDecalABReport`): its phase, its two read-backs and the
	///        environment the decal-free frame borrowed (restored at the very next frame boundary).
	EDecalABPhase                 DecalABPhase = EDecalABPhase::Idle;
	FDecalABCapture               DecalABWithDecals;
	FDecalABCapture               DecalABWithoutDecals;
	Maho::FRenderSceneEnvironment DecalABRestore{};
	std::size_t                   DecalABBoxCount = 0;
	/// @brief `--capture-out` measures the decal composite on a STATIC view; a play-mode capture is a
	///        gameplay frame whose camera moves, so it is excluded for the same reason it has no clean
	///        capture (`bCleanCapture`).
	const bool bDecalABWanted = bCleanCapture;

	// ── Frame loop ────────────────────────────────────────────────────────────────────────────────
	FSpinSystem SpinSystem;
	Checks.Expect(World->RegisterSystem(&SpinSystem) && World->GetSystemCount() == 2,
		"the host's spin system registered next to SceneMirror's PostSimulation publish system");

	const std::uint64_t MaxFrames = Runtime.GetMaxFrames();
	/// @brief The frame `--capture-out` writes on: the last frame the `--frames=N` budget allows, or
	///        `KFrameCapture` when no budget was given. The decal A/B reads its reference half here and
	///        spends ONE frame after it on the decal-free half (see `EDecalABPhase`).
	const std::uint64_t CaptureOutFrame = (MaxFrames > 0) ? MaxFrames : KFrameCapture;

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

	// ── M-F2: the PLAY CLOCK and the fixed-step latch the agent bus drives ──────────────────────────
	//
	// These four are the host's half of `FAgentBusFrameContext`'s play fields, and they are HOST state (not
	// per-pump) on purpose: a `PlayControlReq (StepFrames)` is answered on frame N and has to pin the
	// simulation delta of the frames that FOLLOW it, which a value that lives only inside one `BusContext`
	// could never express. The host writes them into the context before `PumpFrame`, the bus overwrites the
	// two step fields when a client armed them, and the host reads them straight back.
	std::uint32_t BusPendingStepFrames  = 0;   ///< fixed steps still owed to the wire (`0` == free run)
	double        BusFixedStepDt        = 0.0; ///< the dt each of those steps uses
	double        BusElapsedPlaySeconds = 0.0; ///< play time accumulated since `EnterPlayMode`
	std::uint64_t BusPlayTicks          = 0;   ///< how many `OnPlayTick(dt)` calls really ran
	/// @brief Bumped by `AgentHostInjectInputThunk`: the ONE signal that a wire injection just landed.
	FAgentHostInjectSink InjectSink;
	std::uint64_t        InjectSeenEvents = 0;
	/// @brief How many frame starts must keep the INJECTED snapshot alive (`1` == the immediate next tick).
	std::uint32_t InjectHoldFrames = 0;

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
	/// @brief Keys whose `KeyDown` arrived THIS frame (a press EDGE, not a held state). The play-mode
	///        jump / interact / view-toggle are edge triggered, so a held key must not repeat them.
	std::array<bool, 256> KeyPressedThisFrame{};
	std::uint32_t   PreviewMouseButtons = 0; // bit 0 = left, bit 1 = right, bit 2 = middle
	bool            bMcpExitArmed      = false;
	std::uint64_t   McpExitArmedFrame  = 0;

	// M7 Phase 3: `EngineShutdownReq` over the agent bus gets the same two-frame grace as the MCP
	// `engine.shutdown`, so the client always receives the `Ok` it caused.
	bool            bBusExitArmed      = false;
	std::uint64_t   BusExitArmedFrame  = 0;

	// ── Wave B2b-2: the skeletal gate's per-frame state ──────────────────────────────────────────────
	//
	// Four read-back frames (the pose at frame 2 / 12, the visible character, the hidden one) plus the
	// character's PROJECTED screen rectangle and the two GPUDriven `MeshRange` counts S4 grades. They are
	// empty unless `--test-skeletal` runs, and every assertion below is guarded on them being usable, so a
	// plain run never touches this state.
	FRgbaFrame    SkeletalFrameFirst;
	FRgbaFrame    SkeletalFrameMotion;
	FRgbaFrame    SkeletalFrameControl;
	FRgbaFrame    SkeletalFrameVisible;
	FScreenRect   SkeletalCharacterRect;
	std::size_t   SkeletalRangeCountWithCharacter    = 0;
	std::size_t   SkeletalRangeCountWithoutCharacter = 0;
	std::string   SkeletalVisiblePng;
	std::string   SkeletalHiddenPng;

	// ── Wave C1 / §12.4: the character gate's per-frame state ───────────────────────────────────────
	//
	// Everything the eight assertions need is captured AT THE FRAME IT HAPPENED ON (never re-derived
	// afterwards): a displacement measured from a single end-of-run position cannot tell "walked 2 m and
	// came back" from "never moved", and a jump peak cannot be recovered from a final position at all.
	FRgbaFrame  CharacterFrameHidden;
	FRgbaFrame  CharacterFrameVisible;
	FScreenRect CharacterRect;        ///< the skinned mesh's projected bind box
	FScreenRect CharacterWeaponRect;  ///< the weapon cube's projected box
	FScreenRect CharacterUnionRect;   ///< the union the C8 pixel count is measured inside
	std::string CharacterVisiblePng;
	std::string CharacterHiddenPng;    ///< the same view with the character + weapon hidden (C8 reference)
	/// @brief C4's two snapshots: the weapon's RESOLVED world at frame 2 and at frame 12.
	Maho::FMat4 CharacterWeaponWorldFrame2  = Maho::FMat4::Identity();
	Maho::FMat4 CharacterWeaponWorldFrame12 = Maho::FMat4::Identity();
	/// @brief C3's two snapshots: the mesh child's resolved world at the start and at the end of the walk.
	Maho::FMat4 CharacterMeshWorldFrame2  = Maho::FMat4::Identity();
	Maho::FMat4 CharacterMeshWorldFrame32 = Maho::FMat4::Identity();
	float       CharacterWalkStartX = 0.0f;
	float       CharacterWalkEndX   = 0.0f;
	bool        bCharacterGroundedAtWalkStart = false;
	bool        bCharacterGroundedAtWalkEnd   = false;
	/// @brief C5: the highest feet position reached after the jump edge, and the frame it landed on.
	float         CharacterJumpPeakRise = 0.0f;
	std::uint64_t CharacterLandFrame    = 0;
	bool          bCharacterLeftGround  = false;
	/// @brief C6: the wall's near face, the X the capsule stopped at, and the frame it got there.
	float         CharacterWallFaceX     = 0.0f;
	float         CharacterContactX      = 0.0f;
	std::uint64_t CharacterContactFrame  = 0;
	bool          bCharacterHitWall      = false;
	bool          bCharacterWallPlaced   = false;
	Maho::FPhysicsBoxHandle CharacterWallHandle{};
	/// @brief C7: the root's Z at the moment the weapon was deleted, so the post-delete motion is a delta.
	float         CharacterZBeforeDelete = 0.0f;
	float         CharacterZAfterDelete  = 0.0f;
	bool          bCharacterWeaponDeleted = false;
	/// @brief C6: the root's X on the PREVIOUS wall frame (the "has it stopped advancing?" probe).
	float         CharacterPrevWallX = 0.0f;
	/// @brief C6: the furthest X the capsule ever reached while pushing into the wall (penetration probe).
	float         CharacterMaxWallX = 0.0f;

	// ── Wave C2a / §16.3: the Lua-driven gate's per-frame state ─────────────────────────────────────
	//
	// Same measurement discipline as C1: every value is captured ON THE FRAME IT HAPPENED ON (a final
	// position cannot tell "walked 2 m" from "walked 2 m and came back"), and the two read-back frames
	// are the L6 A/B. The four probe flags are L4's `IsOnGround` answers, each one asked THROUGH Lua.
	FRgbaFrame  CharacterLuaFrameHidden;
	FRgbaFrame  CharacterLuaFrameVisible;
	FScreenRect CharacterLuaRect;        ///< the skinned mesh's projected bind box
	FScreenRect CharacterLuaWeaponRect;  ///< the weapon cube's projected box
	FScreenRect CharacterLuaUnionRect;   ///< the union the L6 pixel count is measured inside
	std::string CharacterLuaPng;
	std::string CharacterLuaHiddenPng;   ///< the same view with the character + weapon hidden (L6 reference)
	float         CharacterLuaWalkStartX      = 0.0f;
	float         CharacterLuaWalkEndX        = 0.0f;
	float         CharacterLuaJumpPeakRise    = 0.0f;
	std::uint64_t CharacterLuaLandFrame       = 0;
	bool          bCharacterLuaLeftGround     = false;
	bool          bCharacterLuaGroundedAtWalkStart  = false;
	bool          bCharacterLuaGroundedAtWalkEnd    = false;
	bool          bCharacterLuaGroundedInAir        = false;
	bool          bCharacterLuaGroundedAfterLanding = false;

	// ── Wave C2b / §17: the factory range shot's per-frame state ────────────────────────────────────
	//
	// The same discipline the two demo-scene gates use -- every value is captured on the frame it
	// happened on. F2's delta is measured on the FIRST SETTLED frame (the raycast hit vs. what the
	// capsule solver really produced), F3's two positions bracket the 24-tick walk, and the A/B frames
	// are the §17.2 photograph pair.
	FRgbaFrame  FactoryFrameHidden;
	FRgbaFrame  FactoryFrameVisible;
	FScreenRect FactoryCharacterRect;   ///< the skinned mesh's projected bind box
	FScreenRect FactoryWeaponRect;      ///< the weapon cube's projected box
	FScreenRect FactoryUnionRect;       ///< the union F4/F6 measure inside
	std::string FactoryVisiblePng;
	std::string FactoryHiddenPng;
	float       FactoryFeetDelta      = 0.0f;   ///< F2: |settled feet - raycast hit|
	float       FactoryWalkStartX     = 0.0f;   ///< F3: the root's X on the settled frame
	float       FactoryWalkEndX       = 0.0f;   ///< F3: the root's X after the 24th tick
	float       FactoryWalkStartY     = 0.0f;   ///< F3: the settled feet height (the raycast hit's Y)
	bool        bFactoryGroundedAtWalkEnd = false;
	std::size_t FactoryRangeCountVisible  = 0;  ///< F5: GPUDriven ranges WITH the character
	std::size_t FactoryRangeCountHidden   = 0;  ///< F5: …and with `bVisible = false`
	/// R16: the previous frame's range count / whether it is known yet -- the CAUSE the exclusion of a
	/// mesh-range re-upload is keyed on (see the `NoteTopologyChangeFrame` call at the R16 sampler).
	std::size_t FactoryRangeCountLast     = 0;
	bool        bFactoryRangeCountKnown   = false;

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
		if (bWorldAbortRequested && Frame >= 2)
		{
			// A world that failed to load ends the run at frame 2: the failure is already a check, and
			// teardown still runs, so the process reports a clean `failures=1` instead of hanging.
			Runtime.RequestExit();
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
		KeyPressedThisFrame.fill(false);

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
						if (!PreviewKeyHeld[Event.KeyCode])
						{
							KeyPressedThisFrame[Event.KeyCode] = true;
						}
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

		// ── M-F2: publish this frame's `Input.*` snapshot -- and NEVER wash an INJECTED one away ────
		//
		// `IScriptBindingsService::UpdateInputSnapshot` REPLACES the whole snapshot, so calling it with the
		// (necessarily empty) window frame every tick is exactly the bug this block exists to prevent: a
		// `PlayInjectInputReq` that arrives on frame N would have its `KeyDown` edge erased by frame N+1's
		// empty window event, i.e. milliseconds before any Lua logic could read it. The rule is therefore:
		//
		//   1. the window published REAL events  -> publish them (a human press always wins);
		//   2. a wire injection just landed      -> publish NOTHING for exactly one tick, so the injected
		//                                          down-keys and press-edges are what the scripts observe;
		//   3. otherwise                          -> publish a QUIET frame (the last known pointer, no events
		//                                          and no deltas) which clears the one-frame edges while
		//                                          keeping the held keys -- the normal rising-edge semantics.
		//
		// That runs only when `Bindings` exists, i.e. only in `--bus-port` mode, so every other matrix keeps
		// its exact former behaviour (nothing ever published a snapshot there).
		if (Bindings != nullptr)
		{
			Maho::FInputFrame MergedInput;
			MergedInput.FrameNumber = Frame;
			for (const Maho::FInputFrame& InputFrame : InputFrames)
			{
				MergedInput.WindowWidth  = InputFrame.WindowWidth;
				MergedInput.WindowHeight = InputFrame.WindowHeight;
				MergedInput.MouseX       = InputFrame.MouseX;
				MergedInput.MouseY       = InputFrame.MouseY;
				MergedInput.MouseDeltaX += InputFrame.MouseDeltaX;
				MergedInput.MouseDeltaY += InputFrame.MouseDeltaY;
				MergedInput.bCursorLocked = InputFrame.bCursorLocked;
				MergedInput.Events.insert(MergedInput.Events.end(), InputFrame.Events.begin(),
					InputFrame.Events.end());
			}

			if (InjectSink.EventCount != InjectSeenEvents)
			{
				// A wire injection landed on the PREVIOUS frame's bus pump: hold the snapshot it installed.
				InjectSeenEvents = InjectSink.EventCount;
				InjectHoldFrames = 1;
			}

			if (!MergedInput.Events.empty())
			{
				Bindings->UpdateInputSnapshot(MergedInput);
				InjectHoldFrames = 0;
			}
			else if (InjectHoldFrames > 0)
			{
				--InjectHoldFrames;
			}
			else
			{
				Maho::FInputFrame Quiet = MergedInput;
				Quiet.Events.clear();
				Quiet.MouseDeltaX = 0.0f;
				Quiet.MouseDeltaY = 0.0f;
				Bindings->UpdateInputSnapshot(Quiet);
			}
		}

		// ── The free-roam preview camera: right-drag orbit + wheel zoom + WASD/QE pan ─────────────
		//
		// While the PLAY camera owns the view (a loaded world in play mode, free cam OFF) this block
		// stands down: the character's spring arm is the camera then, and two owners would fight.
		const float DeltaSeconds = static_cast<float>((std::max)(0.0, Clock->GetDeltaTime()));
		const bool  bWorldPlayCamera = bWorldLoaded && WorldMode.IsCameraControlled();
		if (!bHeadless && CameraEntity.IsValid() && !bWorldPlayCamera)
		{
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

		// ── Wave B: one frame of gameplay (character physics + spring-arm camera + beacons) ───────
		if (bWorldLoaded)
		{
			MahoAgentHostWorld::FWorldInput WorldInput;
			WorldInput.DeltaSeconds = DeltaSeconds;
			WorldInput.bForward     = PreviewKeyHeld[KVkW];
			WorldInput.bBackward    = PreviewKeyHeld[KVkS];
			WorldInput.bLeft        = PreviewKeyHeld[KVkA];
			WorldInput.bRight       = PreviewKeyHeld[KVkD];
			WorldInput.bSprint      = PreviewKeyHeld[KVkShift];
			WorldInput.bJumpPressed = KeyPressedThisFrame[KVkSpace];
			WorldInput.bInteractPressed = KeyPressedThisFrame[KVkE];
			WorldInput.bToggleViewPressed = KeyPressedThisFrame[KVkV];
			WorldInput.bToggleFreeCamPressed = KeyPressedThisFrame[KVkTab];
			// Right-drag turns the CHARACTER in play mode (the spring arm follows the yaw), which is the
			// third-person convention the HUD advertises.
			WorldInput.LookDeltaYaw   = bOrbitDragMoved ? OrbitDeltaX : 0.0f;
			WorldInput.LookDeltaPitch = bOrbitDragMoved ? OrbitDeltaY : 0.0f;
			WorldMode.Tick(WorldInput);
			if (WorldMode.IsAutoTestFinished())
			{
				// The automated acceptance proved everything it had to: end the run so the capture /
				// summary / teardown below still happen (this is what makes `--test-play-world` a
				// bounded, self-terminating matrix instead of "whatever `--frames` said").
				Runtime.RequestExit();
			}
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
		//
		// `--headless --capture-out` skips the re-declaration entirely (see `bCleanCapture`): the view is
		// already invisible, and not rebuilding the tree also means the capture path cannot race a
		// half-declared overlay.
		if (Frame >= 2 && !bSuppressHud)
		{
			const double Delta = Clock->GetDeltaTime();
			if (bWorldLoaded)
			{
				// The GAME HUD: world / mode / position / speed / ground state / partition cells /
				// physics triangles / mission progress / interaction prompt / controls.
				WorldMode.SetFps(Delta > 0.0 ? static_cast<float>(1.0 / Delta) : 0.0f);
				WorldMode.PublishHud();
			}
			else
			{
				// M7 Phase 3: the live concurrency telemetry a human director watches -- active agents,
				// served requests, active spatial leases, the terrain's dirty-upload passes and the
				// asynchronous capture counter. Built only while the bus serves traffic.
				char BusLine[128] = {};
				if (bAgentBusServing)
				{
					const Maho::FAgentBusStats BusStats = AgentBus->GetStats();
					const Maho::FTerrainStats  TerrainStats = Terrain->GetStats();
					const MahoAgentHostSwarm::FAsyncCapturePoolStats PoolStats = SwarmCapturePool.GetStats();
					std::snprintf(BusLine, sizeof(BusLine),
						"AGENTS %u  reqs %llu  leases %u  dirtyPasses %llu  captures %llu  "
						"playTicks %llu",
						static_cast<unsigned>(BusStats.ActiveSessions),
						static_cast<unsigned long long>(BusStats.TotalRequestsCompleted),
						static_cast<unsigned>(BusStats.ActiveLeases),
						static_cast<unsigned long long>(TerrainStats.DirtyUploadPasses),
						static_cast<unsigned long long>(PoolStats.RepliesSent),
						static_cast<unsigned long long>(BusPlayTicks));
				}
				(void)PublishGameHud(Delta > 0.0 ? 1.0 / Delta : 0.0,
					bPlayEntered && !bPlayVerified ? "PLAY" : "EDIT", McpModeText,
					Mcp->GetProcessedRequestCount(), BusLine[0] != '\0' ? BusLine : nullptr);
			}
		}

		// ── Scripted lifecycle: feature hot swap ────────────────────────────────────────────────
		if (bTestHotReload)
		{
			if (Frame == KFrameHotUnplugMesh && !bUnpluggedMesh)
			{
				bUnpluggedMesh = true;
				Tasks->Wait();
				Checks.Expect(Render->GetFeatureCount() == ExpectedFeatureCount(),
					"frame 10: RenderKit + SceneRenderer + UIFeature + GPUDriven are registered (plus every "
					"optional producer feature the active stack installed)");
				Checks.Expect(Runtime.GetModules().Uninstall("SceneRenderer"),
					"frame 10: SceneRenderer.dll uninstalled at runtime");
				Checks.Expect(!Runtime.GetModules().IsInstalled("SceneRenderer"),
					"frame 10: the mesh feature module is gone from the module table");
				Checks.Expect(Render->GetFeatureCount() == ExpectedFeatureCount() - 1u,
					"frame 10: the renderer dropped the mesh feature immediately (RenderKit + UIFeature + "
					"GPUDriven + the producers stay)");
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
				Checks.Expect(Runtime.GetModules().Install("SceneRenderer"),
					"frame 15: SceneRenderer.dll reinstalled at runtime");
				Checks.Expect(Render->GetFeatureCount() == ExpectedFeatureCount(),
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

		// ── The frame's simulation delta: an armed `sim.step_frames` / `play.step_frames` pins it ────
		//
		// That is what makes a remote "step 3 frames at exactly 16 ms" request deterministic instead of
		// "whatever the wall clock happened to be" -- the host honours the control the tool wrote.
		//
		// M-F2 adds a SECOND source of the same latch: a `PlayControlReq (StepFrames)` (or a
		// `CaptureSequenceReq` with `stepDt > 0`) arms `BusPendingStepFrames`, and the bus wins over the MCP
		// one because it is the control the *game* client asked for. Each step is consumed exactly once
		// (decremented HERE, at the same instant the delta is taken), so "step 12 frames" produces exactly
		// twelve fixed frames and then free-runs again.
		double SimulationDelta = Clock->GetDeltaTime();
		if (BusPendingStepFrames > 0 && BusFixedStepDt > 0.0)
		{
			SimulationDelta = BusFixedStepDt;
			--BusPendingStepFrames;
		}
		else if (McpControl.PendingStepFrames > 0 && McpControl.FixedStepDt > 0.0)
		{
			SimulationDelta = McpControl.FixedStepDt;
		}

		// ── M-F2: the Lua GAMEPLAY tick of a play-mode world served by the agent bus ────────────────
		//
		// `OnPlayTick(dt)` is the one convention a wire-driven game logic needs: the host calls it once per
		// frame with the SAME `SimulationDelta` the world is about to be advanced by, so Lua and the engine
		// agree on time (a fixed step stays fixed, a free frame stays real). It runs BEFORE `BuildFrame`, so
		// whatever the script moves / spawns is consumed by this very frame's systems.
		//
		// A world that never defines it is the normal case, so the failure is SILENTLY skipped: `CallGlobal`
		// answers `bSucceeded == false` without logging, which is exactly why probing every frame costs
		// nothing and still lets a `ScriptExecReq` define `OnPlayTick` LATER and be honoured immediately.
		if (bAgentBusServing && Script != nullptr && World->IsInPlayMode())
		{
			const std::array<Maho::FScriptValue, 1> PlayTickArgs{
				Maho::FScriptValue::MakeDouble(SimulationDelta)
			};
			if (Script->CallGlobal("OnPlayTick", PlayTickArgs).bSucceeded)
			{
				++BusPlayTicks;
			}
		}
		if (World->IsInPlayMode())
		{
			// The play clock a `PlayControlReq (QueryState)` reply and every capture-sequence telemetry
			// document report: real accumulated play seconds, never a frame count times a guess.
			BusElapsedPlaySeconds += SimulationDelta;
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave B2b-2: ONE frame of the skeletal world, BEFORE this frame's scene snapshot is baked
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// §11.5.2 states the order as `Bridge->Tick` -> `SceneMirror` snapshot -> render, and that order is
		// what makes the character the same age as the camera: the bridge writes `FWorldTransformComponent`
		// / `BoneMatrixRevision` / `TimeSeconds`, `SceneMirror`'s PostSimulation system bakes the values it
		// finds (inside `World->BuildFrame` below), and `SceneRenderer`'s gather consumes them inside
		// `Render->BuildFrame`. Ticking after `BuildFrame` would put every character one frame behind the
		// camera it is drawn with -- a lag no assertion in this file could observe.
		//
		// The clock is a FIXED step rather than `SimulationDelta`: this gate grades specific frames, so the
		// pose at frame N must not depend on how fast this machine happened to render frame N-1.
		if (bTestSkeletal && CharacterEntity.IsValid() && SkeletalBridge != nullptr)
		{
			if (Frame == KFrameSkeletalHidden)
			{
				// S2's hidden half: the SAME scene and camera with the character switched off. The mirror
				// runs later in this very frame, so frame 25's snapshot carries no skinned primitive at all
				// -- which is exactly the A/B the pixel comparison attributes to the character.
				//
				// R16: hiding the character UNREGISTERS its `GPUDriven` mesh range, and that re-uploads the
				// plugin's whole range table (one `GpuOnly` upload). It is a topology change, not a
				// per-frame vertex upload, so the gate declares it as an excluded frame.
				SkeletalUploadGate.NoteTopologyChangeFrame("hide: the GPUDriven mesh range was released");
				if (Maho::FSkeletalMeshComponent* const HiddenComponent =
						World->GetComponent<Maho::FSkeletalMeshComponent>(CharacterEntity);
					HiddenComponent != nullptr)
				{
					HiddenComponent->bVisible = false;
				}
			}
			if (Maho::IECSRegistry* const SkeletalRegistry = World->GetRegistry();
				SkeletalRegistry != nullptr)
			{
				(void)SkeletalBridge->Tick(*SkeletalRegistry, KSkeletalTestDeltaSeconds);
			}

			// `FindInstance` (§11.4) is what turns the entity into the `(Index, Generation)` pair the
			// primitive carries, and the S1 gate compares that exact pair with the one the mirror
			// published. The mesh's STATIC draw data (UV0 / indices / bind AABB) is NOT published here:
			// the renderer asks `ISkeletalRuntime::GetMeshDrawData` for it, so the world never has to
			// carry a copy of mesh author data in its scene environment.
			Maho::FSkeletalInstanceHandle SkeletalInstance{};
			if (SkeletalBridge->FindInstance(CharacterEntity, SkeletalInstance))
			{
				PublishedSkeletalInstanceIndex      = SkeletalInstance.Index;
				PublishedSkeletalInstanceGeneration = SkeletalInstance.Generation;
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C1 / §12.4: ONE frame of the ASSEMBLED character, BEFORE this frame's snapshot
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The same order §11.5 established and §12 keeps: the host writes INTENT (a desired velocity and,
		// once, a jump edge), `ISkeletalWorldBridge::Tick` turns it into motion through
		// `IPhysicsService::StepCharacterMovement` and resolves everything hanging off the root, then the
		// mirror bakes this frame's snapshot and the renderer draws it. Nothing here moves the character
		// by hand: every position delta C2/C5/C6 grade was produced by the shipping capsule solver.
		//
		// The step is a FIXED 1/30 s (never the wall clock), because C2's "2 m in 1 s" is a statement
		// about the solver and would otherwise be a statement about this machine's frame rate.
		if (bTestCharacter && CharacterRootEntity.IsValid() && SkeletalBridge != nullptr
			&& World->GetRegistry() != nullptr)
		{
			Maho::IECSRegistry* const CharacterRegistry = World->GetRegistry();
			Maho::FCharacterControllerComponent* const CharacterController =
				(CharacterRegistry != nullptr)
				? CharacterRegistry->GetComponent<Maho::FCharacterControllerComponent>(CharacterRootEntity)
				: nullptr;

			// ── C6's wall: added ONCE, on the first WALL frame, 0.5 m ahead of the capsule root ─────
			// §12.4 C6 says "0.5 m ahead". The capsule radius (0.38 m) is part of that distance, so the
			// resulting FREE GAP is 0.12 m -- see the assertion block for why the "<0.1 m" gate is applied
			// to the post-contact window (a total-travel gate over a 0.5 m approach would contradict the
			// 0.5 m placement itself). The box's top is 1.2 m above the floor, i.e. well past
			// `MaxStepHeight`, so the step-up probe must fail and the capsule must stop.
			if (Frame == KFrameCharacterWallStart && !bCharacterWallPlaced && Physics != nullptr
				&& CharacterRegistry != nullptr)
			{
				const Maho::FTransformComponent* const LiveRoot =
					CharacterRegistry->GetComponent<Maho::FTransformComponent>(CharacterRootEntity);
				const float RootX = (LiveRoot != nullptr) ? LiveRoot->Position.X : 0.0f;
				CharacterWallFaceX = RootX + KCharacterWallAhead;

				Maho::FPhysicsBoxDesc WallBox;
				WallBox.Min = Maho::FVec3{ CharacterWallFaceX, KCharacterGroundY, -0.6f };
				WallBox.Max = Maho::FVec3{ CharacterWallFaceX + 1.0f, KCharacterGroundY + 1.2f, 0.6f };
				WallBox.SurfaceType = Maho::ESurfaceType::Metal;
				WallBox.UserTag     = 2u; // the wall, distinguishable from the floor's tag 1
				CharacterWallHandle  = Physics->AddStaticBox(WallBox);
				bCharacterWallPlaced = CharacterWallHandle.IsValid();
				Checks.Expect(bCharacterWallPlaced,
					"--test-character: C6 -- the static wall box was registered 0.5 m ahead of the capsule "
					"(1.2 m tall, above MaxStepHeight, so it can never be climbed)");
				Checks.Expect(Physics->GetBoxCount() == 2u,
					"--test-character: C6 -- the physics world holds exactly the floor + the wall (nothing "
					"else was left behind by the gate)");
			}

			// ── the wish: +X while walking and pushing, +Z after the weapon is deleted ────────────────
			if (CharacterController != nullptr)
			{
				if (Frame >= KFrameCharacterWalkStart && Frame < KFrameCharacterDeleteWeapon)
				{
					CharacterController->DesiredVelocity =
						Maho::FVec3{ KCharacterWalkSpeed, 0.0f, 0.0f };
				}
				else if (Frame >= KFrameCharacterDeleteWeapon)
				{
					// C7's motion probe: a NEW direction (lateral, along the wall) so "the character kept
					// moving" is a fresh displacement rather than the wall's zero.
					CharacterController->DesiredVelocity =
						Maho::FVec3{ 0.0f, 0.0f, KCharacterWalkSpeed };
				}
				else
				{
					CharacterController->DesiredVelocity = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
				}

				// ── C5's ONE jump edge (the bridge clears it; this line must never run twice) ─────────
				if (Frame == KFrameCharacterJump)
				{
					CharacterController->bJumpRequested = true;
				}
			}

			// ── C3's composition probe: a NON-ZERO `MeshFootOffset` for exactly ONE frame ─────────────
			// With the fixture's zero offset the child's world IS the root's world, which would make
			// "rootWorld * MeshFootOffset" unfalsifiable (any order reproduces it). This frame hands the
			// assembly a real offset -- the host plays the assembly step by copying the component's field
			// into the child's relative transform, §12.1 -- so the composed result can only match if the
			// bridge really multiplies the parent world by the relative transform.
			const Maho::FVec3 KProbeFootOffset{ 0.25f, 0.10f, -0.15f };
			if (Frame == KFrameCharacterWallStart && CharacterRegistry != nullptr)
			{
				if (Maho::FAttachmentComponent* const Attachment =
						CharacterRegistry->GetComponent<Maho::FAttachmentComponent>(
							CharacterMeshEntity);
					Attachment != nullptr)
				{
					Attachment->RelativePosition = KProbeFootOffset;
				}
				if (CharacterController != nullptr)
				{
					CharacterController->MeshFootOffset = KProbeFootOffset;
				}
			}

			// ── C8's A/B: hide the character + its weapon for ONE frame, then show them again ─────────
			// One frame each, so the two read-backs differ in exactly the thing being measured: the
			// character and the prop. The camera, the ground and the capsule position are frozen (the
			// wall holds it still), which is what makes "the changed pixels are the character" true.
			if (Frame == KFrameCharacterHidden && CharacterRegistry != nullptr)
			{
				// R16: this frame UNREGISTERS the character's mesh range (the same topology change the
				// skeletal gate declares), so its range-table re-upload is excluded, not counted.
				SkeletalUploadGate.NoteTopologyChangeFrame(
					"hide: the GPUDriven mesh range was released");
				if (Maho::FSkeletalMeshComponent* const MeshState =
						CharacterRegistry->GetComponent<Maho::FSkeletalMeshComponent>(
							CharacterMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = false;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						CharacterRegistry->GetComponent<Maho::FMeshRenderComponent>(
							CharacterWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = false;
				}
			}
			else if (Frame == KFrameCharacterVisible && CharacterRegistry != nullptr)
			{
				// R16: showing it again RE-REGISTERS the range (the mirror of the frame above).
				SkeletalUploadGate.NoteTopologyChangeFrame(
					"show: the GPUDriven mesh range was re-registered");
				if (Maho::FSkeletalMeshComponent* const MeshState =
						CharacterRegistry->GetComponent<Maho::FSkeletalMeshComponent>(
							CharacterMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = true;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						CharacterRegistry->GetComponent<Maho::FMeshRenderComponent>(
							CharacterWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = true;
				}
			}

			// ── C7: delete the weapon entity, and measure the character's motion AFTER it is gone ─────
			if (Frame == KFrameCharacterDeleteWeapon && CharacterWeaponEntity.IsValid())
			{
				const Maho::FTransformComponent* const LiveRoot = (CharacterRegistry != nullptr)
					? CharacterRegistry->GetComponent<Maho::FTransformComponent>(CharacterRootEntity)
					: nullptr;
				CharacterZBeforeDelete = (LiveRoot != nullptr) ? LiveRoot->Position.Z : 0.0f;
				Checks.Expect(World->DestroyEntity(CharacterWeaponEntity),
					"--test-character: C7 -- the weapon entity was destroyed (component decoupling probe)");
			}

			// ══════════════════════════════════════════════════════════════════════════════════════════
			// THE TICK: capsule step (Phase 0) + hierarchy + pose + socket, all in the shipping bridge
			// ══════════════════════════════════════════════════════════════════════════════════════════
			(void)SkeletalBridge->Tick(*CharacterRegistry, KCharacterTestDeltaSeconds);

			// ── read back what the frame REALLY produced ───────────────────────────────────────────────
			// The CONST view for every read: `GetComponent` on a mutable registry stamps the column as
			// written, and this gate must not tell the scheduler that the bridge's outputs came from here.
			const Maho::IECSRegistry* const ConstRegistry = CharacterRegistry;
			const Maho::FTransformComponent* const LiveRoot =
				(ConstRegistry != nullptr)
				? ConstRegistry->GetComponent<Maho::FTransformComponent>(CharacterRootEntity)
				: nullptr;
			const Maho::FCharacterControllerComponent* const LiveController =
				(ConstRegistry != nullptr)
				? ConstRegistry->GetComponent<Maho::FCharacterControllerComponent>(CharacterRootEntity)
				: nullptr;
			const Maho::FWorldTransformComponent* const LiveMeshWorld =
				(ConstRegistry != nullptr)
				? ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterMeshEntity)
				: nullptr;
			const Maho::FWorldTransformComponent* const LiveWeaponWorld =
				(ConstRegistry != nullptr && CharacterWeaponEntity.IsValid())
				? ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterWeaponEntity)
				: nullptr;

			const float RootX = (LiveRoot != nullptr) ? LiveRoot->Position.X : 0.0f;
			const float RootZ = (LiveRoot != nullptr) ? LiveRoot->Position.Z : 0.0f;
			const bool  bGrounded = (LiveController != nullptr) && LiveController->bOnGround != 0u;

			if (Frame == KFrameCharacterSettled)
			{
				CharacterWalkStartX           = RootX;
				bCharacterGroundedAtWalkStart = bGrounded;
				if (LiveMeshWorld != nullptr)
				{
					CharacterMeshWorldFrame2 = LiveMeshWorld->World;
				}
				if (LiveWeaponWorld != nullptr)
				{
					CharacterWeaponWorldFrame2 = LiveWeaponWorld->World;
				}
			}
			if (Frame == KFrameCharacterJump && LiveWeaponWorld != nullptr)
			{
				CharacterWeaponWorldFrame12 = LiveWeaponWorld->World;
			}

			// ── C5's peak / landing bookkeeping ───────────────────────────────────────────────────────
			if (Frame >= KFrameCharacterJump)
			{
				const float Rise = (LiveRoot != nullptr) ? (LiveRoot->Position.Y - KCharacterGroundY) : 0.0f;
				CharacterJumpPeakRise = (std::max)(CharacterJumpPeakRise, Rise);
				if ((LiveController != nullptr) && !LiveController->State.bOnGround)
				{
					bCharacterLeftGround = true;
				}
				if (bCharacterLeftGround && CharacterLandFrame == 0u && bGrounded)
				{
					CharacterLandFrame = Frame;
				}
			}

			// ── C6's "did it stop?" bookkeeping ───────────────────────────────────────────────────────
			//
			// "Contact" is the first WALL frame on which the capsule stopped ADVANCING (the solver has
			// already absorbed the whole free gap by then). The "<0.1 m" gate is measured from that frame
			// onward -- see the note next to the assertion for why a total-travel reading of §12.4 C6
			// would contradict its own "0.5 m ahead" placement for a 0.38 m capsule.
			if (Frame >= KFrameCharacterWallStart && Frame < KFrameCharacterDeleteWeapon)
			{
				if ((LiveController != nullptr) && LiveController->State.bHitWall)
				{
					bCharacterHitWall = true;
				}
				if (Frame == KFrameCharacterWallStart)
				{
					CharacterPrevWallX = CharacterWalkEndX;
				}
				const float Advance = RootX - CharacterPrevWallX;
				if (CharacterContactFrame == 0u && Frame > KFrameCharacterWallStart
					&& Advance < 1.0e-3f)
				{
					CharacterContactFrame = Frame;
					CharacterContactX     = RootX;
				}
				CharacterPrevWallX = RootX;
			}
			if (Frame == KFrameCharacterDeleteWeapon)
			{
				CharacterZAfterDelete = RootZ;
			}
			if (Frame == KFrameCharacterWallStart)
			{
				CharacterMaxWallX = RootX;
			}
			else if (Frame > KFrameCharacterWallStart && Frame < KFrameCharacterDeleteWeapon)
			{
				CharacterMaxWallX = (std::max)(CharacterMaxWallX, RootX);
			}

			// ── C3's composition assertion, on the probe frame (before the offset is undone) ──────────
			if (Frame == KFrameCharacterWallStart && LiveRoot != nullptr && LiveMeshWorld != nullptr)
			{
				const Maho::FMat4 RootWorld = Maho::FMat4::MakeTRS(LiveRoot->Position,
					LiveRoot->RotationEuler, LiveRoot->Scale);
				const Maho::FMat4 Expected = RootWorld * Maho::FMat4::MakeTRS(KProbeFootOffset,
					Maho::FQuat{ 0.0f, 0.0f, 0.0f, 1.0f }, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
				float MaxAbsDelta = 0.0f;
				for (std::size_t Element = 0; Element < 16u; ++Element)
				{
					MaxAbsDelta = (std::max)(MaxAbsDelta,
						std::fabs(Expected.M[Element] - LiveMeshWorld->World.M[Element]));
				}
				Checks.Expect(MaxAbsDelta <= 1.0e-5f,
					"--test-character: C3 -- the mesh child's world equals rootWorld * MeshFootOffset "
					"(<= 1e-5) with a NON-ZERO offset, so the composition is really a matrix multiply");
				// Undo the probe BEFORE the next frame: the graded picture must show the character where
				// the authored offset puts it.
				if (Maho::FAttachmentComponent* const Attachment =
						CharacterRegistry->GetComponent<Maho::FAttachmentComponent>(CharacterMeshEntity);
					Attachment != nullptr)
				{
					Attachment->RelativePosition = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
				}
				if (Maho::FCharacterControllerComponent* const WritableController =
						CharacterRegistry->GetComponent<Maho::FCharacterControllerComponent>(
							CharacterRootEntity);
					WritableController != nullptr)
				{
					WritableController->MeshFootOffset = Maho::FVec3{ 0.0f, 0.0f, 0.0f };
				}
			}

			// ── C2 / C3 / C5: the end of the WALK window ──────────────────────────────────────────────
			if (Frame == KFrameCharacterWalkEnd)
			{
				CharacterWalkEndX           = RootX;
				bCharacterGroundedAtWalkEnd = bGrounded;
				if (LiveMeshWorld != nullptr)
				{
					CharacterMeshWorldFrame32 = LiveMeshWorld->World;
				}

				const float Walked = CharacterWalkEndX - CharacterWalkStartX;
				// The walk window is EXACTLY 30 fixed steps of 2 m/s == 1.00 s, so the expected
				// displacement is 30 * (2/30) == 2.0 m. The tolerance is 1e-2 (the §12.4 number).
				Checks.Expect(std::fabs(Walked - KCharacterWalkSpeed) <= 1.0e-2f,
					"--test-character: C2 -- the capsule advanced ~2.0 m in one second of +X 2 m/s (<= 1e-2)");
				Checks.Expect(bCharacterGroundedAtWalkStart && bCharacterGroundedAtWalkEnd,
					"--test-character: C2 -- `bOnGround` was 1 at both ends of the walk (the capsule really "
					"walks on the floor rather than falling through it)");

				// C3's "the mesh follows": the child's resolved world moved by the SAME distance, which is
				// only possible if it is composed from the root every frame (a one-frame lag would show up
				// as a difference of exactly one step's travel).
				const float MeshDeltaX = CharacterMeshWorldFrame32.M[12] - CharacterMeshWorldFrame2.M[12];
				Checks.Expect(std::fabs(MeshDeltaX - Walked) <= 1.0e-3f,
					"--test-character: C3 -- the mesh child's world translation advanced by the SAME distance "
					"as the root (the mesh follows, with no one-frame lag)");

				// C5: the peak and the landing. Config.JumpSpeed is authored at 7.5 (the physics default) on
				// purpose: at this fixed step 4.5 m/s peaks at 0.443 m and 7.5 m/s would peak at ~1.30 m, so
				// the 1.0 m upper bound is the falsifiable half of "the component's JumpSpeed is the one
				// authority" (§12.1) -- it would fail if the bridge read the config instead.
				Checks.Expect(CharacterJumpPeakRise > 0.3f,
					"--test-character: C5 -- the jump rose more than 0.3 m above the floor");
				Checks.Expect(CharacterJumpPeakRise < 1.0f,
					"--test-character: C5 -- the jump peak obeys the COMPONENT's JumpSpeed (4.5 m/s -> 0.443 "
					"m), not the config's 7.5 m/s default (which would peak at ~1.30 m)");
				Checks.Expect(bCharacterLeftGround && CharacterLandFrame != 0u
						&& CharacterLandFrame > KFrameCharacterJump
						&& CharacterLandFrame - KFrameCharacterJump <= 30u,
					"--test-character: C5 -- the jump left the ground and came back within 30 frames "
					"(`bOnGround` 0 -> 1)");
			}

			// ── C7: the weapon is gone, and the character kept walking ────────────────────────────────
			if (Frame == KFrameCharacterDeleteWeapon)
			{
				Checks.Expect(!World->IsAlive(CharacterWeaponEntity),
					"--test-character: C7 -- the weapon entity is really gone (the world no longer reports "
					"it alive)");
				bCharacterWeaponDeleted = true;
			}
			if (Frame == KFrameCharacterDeleteWeapon + 1u)
			{
				// The +Z wish was applied on frames 39 and 40, i.e. two fixed steps AFTER the deletion.
				const float Step  = KCharacterWalkSpeed * KCharacterTestDeltaSeconds;
				const float Delta = RootZ - CharacterZAfterDelete;
				const float Total = RootZ - CharacterZBeforeDelete;
				Checks.Expect(std::fabs(Delta - Step) <= 1.0e-3f,
					"--test-character: C7 -- the character kept walking at full speed on the frame AFTER "
					"the weapon entity was destroyed (the components are decoupled)");
				Checks.Expect(std::fabs(Total - 2.0f * Step) <= 1.0e-3f,
					"--test-character: C7 -- both post-delete frames moved the capsule by one step each");
				if (bCharacterWeaponDeleted && SkeletalBridge != nullptr)
				{
					const Maho::FSkeletalWorldStats CharacterStats = SkeletalBridge->GetStats();
					std::printf("[character] C7 stats instancesCreated=%llu destroyed=%llu "
								"rejectedMissingParents=%llu rejectedSocketParents=%llu "
								"rejectedCycles=%llu staleSocketReads=%llu characterSteps=%llu "
								"skippedCharacterSteps=%llu\n",
						static_cast<unsigned long long>(CharacterStats.InstancesCreated),
						static_cast<unsigned long long>(CharacterStats.InstancesDestroyed),
						static_cast<unsigned long long>(CharacterStats.RejectedMissingParents),
						static_cast<unsigned long long>(CharacterStats.RejectedSocketParents),
						static_cast<unsigned long long>(CharacterStats.RejectedCycles),
						static_cast<unsigned long long>(CharacterStats.StaleSocketReads),
						static_cast<unsigned long long>(CharacterStats.CharacterSteps),
						static_cast<unsigned long long>(CharacterStats.SkippedCharacterSteps));
					// The weapon never had an instance (it is a STATIC mesh), so destroying it must not
					// destroy one either -- and nothing in the hierarchy may be reported as broken.
					Checks.Expect(CharacterStats.InstancesCreated == 1u
							&& CharacterStats.InstancesDestroyed == 0u,
						"--test-character: C7 -- the bridge still owns exactly ONE instance (the character's) "
						"after the weapon entity was destroyed: no leak, no spurious destroy");
					Checks.Expect(CharacterStats.RejectedMissingParents == 0u
							&& CharacterStats.RejectedSocketParents == 0u
							&& CharacterStats.RejectedCycles == 0u
							&& CharacterStats.StaleSocketReads == 0u,
						"--test-character: C7 -- no hierarchy counter moved when the prop went away (nothing "
						"was left dangling)");
					// One character + one step per frame: the Phase 0 work ran on EVERY frame, and no frame
					// was skipped for a missing physics service.
					Checks.Expect(CharacterStats.CharacterSteps == CharacterStats.Ticks
							&& CharacterStats.SkippedCharacterSteps == 0u,
						"--test-character: C7 -- Phase 0 stepped the capsule on every frame of the run (no "
						"frame fell back to 'no physics, skip')");
				}
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C2a / §16.3: ONE frame of the LUA-DRIVEN character, BEFORE this frame's snapshot
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The SAME assembly, camera, floor box and fixed 1/30 s step as `--test-character`; the ONLY
		// difference is where the intent comes from. The host writes no `DesiredVelocity` and no
		// `bJumpRequested` here: inline Lua chunks reach the ECS through `Character.*`, and the shipping
		// bridge turns what they wrote into motion. A chunk runs BEFORE the tick (a game loop's
		// `OnUpdate`), and every read-back below happens AFTER it, so "the script asked" and "the solver
		// did" stay two separate measurements.
		if (bTestCharacterLua && CharacterRootEntity.IsValid() && SkeletalBridge != nullptr
			&& World->GetRegistry() != nullptr)
		{
			Maho::IECSRegistry* const       LuaRegistry      = World->GetRegistry();
			const Maho::IECSRegistry* const ConstLuaRegistry = LuaRegistry;

			// One chunk, one answer. A VM error is a counted FAIL (never an exception across the ABI),
			// and the backend's own message is printed so a broken chunk is diagnosable.
			const auto RunCharacterLua = [Script](const char* Code, const char* ChunkName,
				Maho::FScriptCallResult& Out) -> bool
			{
				if (Script == nullptr)
				{
					return false;
				}
				Out = Script->ExecuteString(Code, ChunkName);
				if (!Out.bSucceeded)
				{
					std::fprintf(stderr, "[AgentHost] %s: Lua error: %s\n", ChunkName,
						Out.ErrorMessage.c_str());
				}
				return Out.bSucceeded;
			};
			// A probe is only believed when the chunk returned a REAL boolean: the fail-soft binding
			// answers `false` for a missing entity, so accepting `nil` here would grade a typo as a
			// successful "not on ground".
			const auto RunCharacterLuaBool = [&RunCharacterLua](const char* Code, const char* ChunkName,
				bool& bOut) -> bool
			{
				Maho::FScriptCallResult Result;
				if (!RunCharacterLua(Code, ChunkName, Result)
					|| Result.ReturnValue.Type != Maho::EScriptValueType::Bool)
				{
					return false;
				}
				bOut = Result.ReturnValue.BoolValue;
				return true;
			};
			const auto RunCharacterLuaNumber = [&RunCharacterLua](const char* Code,
				const char* ChunkName, double& Out) -> bool
			{
				Maho::FScriptCallResult Result;
				if (!RunCharacterLua(Code, ChunkName, Result) || !Result.ReturnValue.IsNumber())
				{
					return false;
				}
				Out = Result.ReturnValue.AsNumber();
				return true;
			};

			// ── the scripted INTENT, injected on the frames §16.1/§16.3 name ────────────────────────
			if (Frame == KFrameCharacterWalkStart)
			{
				Maho::FScriptCallResult DriveResult;
				const bool             bDrove =
					RunCharacterLua(KCharacterLuaDriveScript, "character_lua_drive", DriveResult);
				Checks.Expect(bDrove,
					"--test-character-lua: L1 -- the inline chunk ran (Character.Find + "
					"Character.SetDesiredVelocity)");
				// L1 compares the PACKED handle, so "the same entity" is falsifiable: a Find that
				// returned nil (0) or the wrong character cannot satisfy this.
				Checks.Expect(bDrove
						&& DriveResult.ReturnValue.AsInt(-1) == PackEntity(CharacterRootEntity),
					"--test-character-lua: L1 -- Character.Find() returned the host's capsule entity "
					"(packed handle equality)");
			}
			if (Frame == KFrameCharacterJump)
			{
				Maho::FScriptCallResult JumpResult;
				const bool             bJumped =
					RunCharacterLua(KCharacterLuaJumpScript, "character_lua_jump", JumpResult);
				Checks.Expect(bJumped,
					"--test-character-lua: L3 -- frame 12 injected the second chunk (Character.Jump(e))");
				Checks.Expect(bJumped
						&& JumpResult.ReturnValue.AsInt(-1) == PackEntity(CharacterRootEntity),
					"--test-character-lua: L1 -- the jump chunk's Character.Find() still names the same "
					"entity");
			}
			if (Frame == KFrameCharacterLuaStop)
			{
				Maho::FScriptCallResult StopResult;
				Checks.Expect(RunCharacterLua(KCharacterLuaStopScript, "character_lua_stop", StopResult),
					"--test-character-lua: the stop chunk (zero wish) ran on frame 33");
			}

			// ── L6's A/B: hide the character + its weapon for ONE frame, show them again on the next ──
			// R16: both frames change the mesh TOPOLOGY (the range is released / re-registered), which
			// re-uploads GPUDriven's range table -- an unload / load cost, declared as excluded.
			if (Frame == KFrameCharacterHidden)
			{
				SkeletalUploadGate.NoteTopologyChangeFrame(
					"hide: the GPUDriven mesh range was released");
				if (Maho::FSkeletalMeshComponent* const MeshState =
						LuaRegistry->GetComponent<Maho::FSkeletalMeshComponent>(CharacterMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = false;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						LuaRegistry->GetComponent<Maho::FMeshRenderComponent>(CharacterWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = false;
				}
			}
			else if (Frame == KFrameCharacterVisible)
			{
				SkeletalUploadGate.NoteTopologyChangeFrame(
					"show: the GPUDriven mesh range was re-registered");
				if (Maho::FSkeletalMeshComponent* const MeshState =
						LuaRegistry->GetComponent<Maho::FSkeletalMeshComponent>(CharacterMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = true;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						LuaRegistry->GetComponent<Maho::FMeshRenderComponent>(CharacterWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = true;
				}
			}

			// ══════════════════════════════════════════════════════════════════════════════════════════
			// THE TICK: the same Phase 0 the shipped loop runs. There is no Lua shortcut into physics --
			// the script only WROTE two component fields, and this is the one code path that reads them.
			// ══════════════════════════════════════════════════════════════════════════════════════════
			(void)SkeletalBridge->Tick(*LuaRegistry, KCharacterTestDeltaSeconds);

			// ── read back what the frame REALLY produced (const view: never stamps the column) ────────
			const Maho::FTransformComponent* const LiveRoot =
				ConstLuaRegistry->GetComponent<Maho::FTransformComponent>(CharacterRootEntity);
			const Maho::FCharacterControllerComponent* const LiveController =
				ConstLuaRegistry->GetComponent<Maho::FCharacterControllerComponent>(CharacterRootEntity);
			const float LuaRootX     = (LiveRoot != nullptr) ? LiveRoot->Position.X : 0.0f;
			const bool  bLuaGrounded = (LiveController != nullptr) && LiveController->bOnGround != 0u;

			// L4's WALK-START half: the capsule is grounded when the walk begins (asked THROUGH Lua).
			if (Frame == KFrameCharacterSettled)
			{
				CharacterLuaWalkStartX = LuaRootX;
				bool bGrounded         = false; // pessimistic: a failed probe must NOT read as "on ground"
				(void)RunCharacterLuaBool(KCharacterLuaGroundProbe, "character_lua_ground_settle",
					bGrounded);
				bCharacterLuaGroundedAtWalkStart = bGrounded;
			}

			// L3/L4's JUMP phase: the rise, the airborne answer, and the landing frame.
			if (Frame >= KFrameCharacterJump)
			{
				const float Rise = (LiveRoot != nullptr)
					? (LiveRoot->Position.Y - KCharacterGroundY)
					: 0.0f;
				CharacterLuaJumpPeakRise = (std::max)(CharacterLuaJumpPeakRise, Rise);
				if ((LiveController != nullptr) && !LiveController->State.bOnGround)
				{
					bCharacterLuaLeftGround = true;
				}
				if (Frame == KFrameCharacterJump + 1u)
				{
					bool bGrounded = true; // pessimistic: a failed probe must NOT read as "airborne"
					(void)RunCharacterLuaBool(KCharacterLuaGroundProbe, "character_lua_ground_air",
						bGrounded);
					bCharacterLuaGroundedInAir = bGrounded;
				}
				if (bCharacterLuaLeftGround && CharacterLuaLandFrame == 0u && bLuaGrounded)
				{
					CharacterLuaLandFrame = Frame;
					bool bGrounded        = false;
					(void)RunCharacterLuaBool(KCharacterLuaGroundProbe, "character_lua_ground_landed",
						bGrounded);
					bCharacterLuaGroundedAfterLanding = bGrounded;
				}
			}

			// ── L2 / L3 / L4: the end of the WALK window ─────────────────────────────────────────────
			if (Frame == KFrameCharacterWalkEnd)
			{
				CharacterLuaWalkEndX = LuaRootX;
				bool bGrounded       = false;
				(void)RunCharacterLuaBool(KCharacterLuaGroundProbe, "character_lua_ground_walk_end",
					bGrounded);
				bCharacterLuaGroundedAtWalkEnd = bGrounded;

				const float Walked = CharacterLuaWalkEndX - CharacterLuaWalkStartX;
				std::printf("[character-lua] L2 walked=%.6f m L3 peak=%.6f m jumpFrame=%llu "
							"landFrame=%llu\n",
					static_cast<double>(Walked), static_cast<double>(CharacterLuaJumpPeakRise),
					static_cast<unsigned long long>(KFrameCharacterJump),
					static_cast<unsigned long long>(CharacterLuaLandFrame));
				Checks.Expect(std::fabs(Walked - KCharacterWalkSpeed) <= 1.0e-2f,
					"--test-character-lua: L2 -- the scripted +X 2 m/s advanced the capsule ~2.0 m in "
					"one second of fixed steps (<= 1e-2)");
				Checks.Expect(CharacterLuaJumpPeakRise > 0.3f,
					"--test-character-lua: L3 -- the scripted jump rose more than 0.3 m above the floor");
				Checks.Expect(CharacterLuaJumpPeakRise < 1.0f,
					"--test-character-lua: L3 -- the jump peak obeys the COMPONENT's JumpSpeed (4.5 m/s "
					"-> 0.443 m), exactly like the host-driven gate");
				Checks.Expect(bCharacterLuaLeftGround && CharacterLuaLandFrame != 0u
						&& CharacterLuaLandFrame > KFrameCharacterJump
						&& CharacterLuaLandFrame - KFrameCharacterJump <= 30u,
					"--test-character-lua: L3 -- the jump left the ground on the scripted edge and landed "
					"again within 30 frames");
				Checks.Expect(bCharacterLuaGroundedAtWalkStart && bCharacterLuaGroundedAtWalkEnd,
					"--test-character-lua: L4 -- Character.IsOnGround answered true at both ends of the "
					"walk (asked through Lua, not read from the host)");
				Checks.Expect(!bCharacterLuaGroundedInAir,
					"--test-character-lua: L4 -- Character.IsOnGround answered false while the scripted "
					"jump was airborne");
				Checks.Expect(CharacterLuaLandFrame != 0u && bCharacterLuaGroundedAfterLanding,
					"--test-character-lua: L4 -- Character.IsOnGround answered true on the landing frame");
			}

			// ── L5: the script's `GetPosition` IS the value the renderer draws with ────────────────────
			if (Frame == KFrameCharacterLuaStop)
			{
				double     ScriptX       = 0.0;
				double     ScriptY       = 0.0;
				double     ScriptZ       = 0.0;
				const bool bReadPosition =
					RunCharacterLuaNumber(KCharacterLuaPosXProbe, "character_lua_pos_x", ScriptX)
					&& RunCharacterLuaNumber(KCharacterLuaPosYProbe, "character_lua_pos_y", ScriptY)
					&& RunCharacterLuaNumber(KCharacterLuaPosZProbe, "character_lua_pos_z", ScriptZ);
				const Maho::FWorldTransformComponent* const MeshWorld =
					ConstLuaRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterMeshEntity);
				// The mesh child's world is what `SceneMirror` hands the renderer; with the fixture's
				// zero `MeshFootOffset` its translation IS the capsule's feet position.
				const float RenderedX = (MeshWorld != nullptr) ? MeshWorld->World.M[12] : 1.0e30f;
				const float RenderedY = (MeshWorld != nullptr) ? MeshWorld->World.M[13] : 1.0e30f;
				const float RenderedZ = (MeshWorld != nullptr) ? MeshWorld->World.M[14] : 1.0e30f;
				const double DeltaX = std::fabs(ScriptX - static_cast<double>(RenderedX));
				const double DeltaY = std::fabs(ScriptY - static_cast<double>(RenderedY));
				const double DeltaZ = std::fabs(ScriptZ - static_cast<double>(RenderedZ));
				const double MaxDelta = (std::max)(DeltaX, (std::max)(DeltaY, DeltaZ));
				std::printf("[character-lua] L5 scriptPos=(%.6f,%.6f,%.6f) "
							"meshWorld=(%.6f,%.6f,%.6f) maxDelta=%.3e\n",
					ScriptX, ScriptY, ScriptZ, static_cast<double>(RenderedX),
					static_cast<double>(RenderedY), static_cast<double>(RenderedZ), MaxDelta);
				Checks.Expect(bReadPosition && MeshWorld != nullptr && MaxDelta <= 1.0e-5,
					"--test-character-lua: L5 -- the script's GetPositionX/Y/Z equals the "
					"FWorldTransformComponent the renderer draws with (<= 1e-5)");
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C2b / §17: ONE frame of the character in the CONVERTED LEVEL, BEFORE this frame's snapshot
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The same order §11.5 established and §12 keeps: the host writes INTENT (the wish), the shipping
		// `ISkeletalWorldBridge::Tick` turns it into motion through `IPhysicsService::StepCharacterMovement`
		// on the LEVEL's own collision and resolves everything hanging off the root, then the mirror bakes
		// this frame's snapshot and the renderer draws it. Nothing here places, nudges or clamps the
		// character: every metre F3 grades was produced by the solver.
		//
		// Frame 1 is deliberately left still: it is where F2 re-measures the raycast hit against the feet
		// the SOLVER settled on, and a step on that frame would fold the walk into the placement error.
		if (bTestFactoryCharacter && bFactoryCharacterReady && SkeletalBridge != nullptr
			&& World->GetRegistry() != nullptr)
		{
			Maho::IECSRegistry* const FactoryRegistry = World->GetRegistry();
			Maho::FCharacterControllerComponent* const FactoryController =
				FactoryRegistry->GetComponent<Maho::FCharacterControllerComponent>(FactoryRootEntity);

			// ── F4/F6's A/B: hide the character + its weapon for ONE frame, show them again next ──────
			// The wish is zero on both frames (the walk window ended), so the ONLY difference between the
			// two read-backs is the thing being measured.
			// ── R16: the topology-change exclusion follows the FACT, not the frame number ──────────────
			//
			// MEASURED (30-frame factory run, `[R16]` lines): hiding the character on frame
			// `KFrameFactoryHidden` re-uploads the `GPUDriven` mesh-range table on frame `Hidden + 1`, and
			// showing it on `KFrameFactoryShown` -- ONE more upload (`UploadMeshRanges`) plus the six
			// streams of a fresh dynamic-mesh window -- on frame `Shown + 1`. Nothing uploads on the frames
			// the `bVisible` write happens on.
			//
			// WHY the hand-off is one frame deep, and why an exclusion keyed on the SWITCH frame was wrong:
			// `FSceneMirrorPublishSystem` publishes the frame's immutable `FRenderSceneSnapshot` from a
			// `PostSimulation` TASK (`SceneMirrorModule.cpp:440-503`, executed by the scheduler), while
			// `SceneRenderer`'s `Gather` hook reads `AcquireLatestSnapshot()` synchronously on the frame
			// thread -- and `FTaskSystem::Advance` only guarantees a frame's tasks are retired `K` frames
			// later (`TaskSystem.h:80-90`). On a level this size (243 097 ranges / 11 071 instances) the
			// publish task never wins that race, so the renderer records frame N against frame N-1's scene.
			//
			// It is therefore applied where the upload really lands -- at the END of the frame, immediately
			// before `FSkeletalUploadGate::Observe` samples the counter -- and keyed on the measured
			// mesh-range COUNT rather than on a frame number, which makes it exact and immune to that race:
			// the frame whose range count really changed IS the frame that re-uploaded the table. Every
			// excluded delta is still printed by `Observe`, so the exclusion can never hide a frame that
			// re-skinned instead of re-registering.

			if (Frame == KFrameFactoryHidden)
			{
				if (Maho::FSkeletalMeshComponent* const MeshState =
						FactoryRegistry->GetComponent<Maho::FSkeletalMeshComponent>(FactoryMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = false;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						FactoryRegistry->GetComponent<Maho::FMeshRenderComponent>(FactoryWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = false;
				}
			}
			else if (Frame == KFrameFactoryShown)
			{
				if (Maho::FSkeletalMeshComponent* const MeshState =
						FactoryRegistry->GetComponent<Maho::FSkeletalMeshComponent>(FactoryMeshEntity);
					MeshState != nullptr)
				{
					MeshState->bVisible = true;
				}
				if (Maho::FMeshRenderComponent* const WeaponState =
						FactoryRegistry->GetComponent<Maho::FMeshRenderComponent>(FactoryWeaponEntity);
					WeaponState != nullptr)
				{
					WeaponState->bVisible = true;
				}
			}

			if (FactoryController != nullptr)
			{
				const bool bWalking = Frame >= KFrameFactoryWalkStart && Frame <= KFrameFactoryWalkEnd;
				FactoryController->DesiredVelocity = bWalking
					? Maho::FVec3{ KFactoryWalkSpeed, 0.0f, 0.0f }
					: Maho::FVec3{ 0.0f, 0.0f, 0.0f };
			}

			// ══════════════════════════════════════════════════════════════════════════════════════════
			// THE TICK: capsule step (Phase 0) + hierarchy + pose + socket, all in the shipping bridge
			// ══════════════════════════════════════════════════════════════════════════════════════════
			(void)SkeletalBridge->Tick(*FactoryRegistry, KFactoryTestDeltaSeconds);

			// ── read back what the frame REALLY produced (the CONST view never stamps the column) ─────
			const Maho::IECSRegistry* const ConstFactoryRegistry = FactoryRegistry;
			const Maho::FTransformComponent* const LiveRoot =
				ConstFactoryRegistry->GetComponent<Maho::FTransformComponent>(FactoryRootEntity);
			const Maho::FCharacterControllerComponent* const LiveController =
				ConstFactoryRegistry->GetComponent<Maho::FCharacterControllerComponent>(FactoryRootEntity);
			const bool bGrounded = (LiveController != nullptr) && LiveController->bOnGround != 0u;

			// ── F2: the SETTLED feet really are the point the level's own raycast answered ────────────
			// This is the falsifiable half of §17.1.2: the authored pose is the hit point by construction,
			// so the number that matters is what ONE step of the capsule solver did to it (a body that
			// sank 30 cm into a triangle mesh, or one hovering over it, shows up here and nowhere else).
			if (Frame == KFrameFactorySettled)
			{
				const Maho::FVec3 Settled = (LiveRoot != nullptr) ? LiveRoot->Position : Maho::FVec3{};
				FactoryFeetDelta  = (Settled - FactoryGroundPoint).Length();
				FactoryWalkStartX = Settled.X;
				FactoryWalkStartY = Settled.Y;
				std::printf("[factory-character] F2 rayPoint=(%.6f,%.6f,%.6f) "
							"settledFeet=(%.6f,%.6f,%.6f) delta=%.6f m (<=%.2f)\n",
					static_cast<double>(FactoryGroundPoint.X), static_cast<double>(FactoryGroundPoint.Y),
					static_cast<double>(FactoryGroundPoint.Z), static_cast<double>(Settled.X),
					static_cast<double>(Settled.Y), static_cast<double>(Settled.Z),
					static_cast<double>(FactoryFeetDelta), static_cast<double>(KFactoryFeetTolerance));
				Checks.Expect(LiveRoot != nullptr && FactoryFeetDelta <= KFactoryFeetTolerance,
					"--test-factory-character: F2 -- the character's settled feet are the point the "
					"downward raycast found on the level's own collision (<= 0.1 m)");
			}

			// ── F3: 24 ticks of +X 1 m/s is ≈1.0 m, and the body is on the ground at the end ─────────
			if (Frame == KFrameFactoryWalkEnd)
			{
				FactoryWalkEndX           = (LiveRoot != nullptr) ? LiveRoot->Position.X : 0.0f;
				bFactoryGroundedAtWalkEnd = bGrounded;
				const float Walked = FactoryWalkEndX - FactoryWalkStartX;
				std::printf("[factory-character] F3 walked=%.6f m onGround=%d startX=%.6f endX=%.6f "
							"startY=%.6f endY=%.6f frames=%llu\n",
					static_cast<double>(Walked), static_cast<int>(bGrounded ? 1 : 0),
					static_cast<double>(FactoryWalkStartX), static_cast<double>(FactoryWalkEndX),
					static_cast<double>(FactoryWalkStartY),
					static_cast<double>((LiveRoot != nullptr) ? LiveRoot->Position.Y : 0.0f),
					static_cast<unsigned long long>(KFrameFactoryWalkEnd - KFrameFactoryWalkStart + 1u));
				Checks.Expect(
					LiveRoot != nullptr
						&& std::fabs(Walked - KFactoryWalkDistance) <= KFactoryWalkTolerance,
					"--test-factory-character: F3 -- the capsule advanced ~1.0 m in 24 fixed steps of "
					"+X 1 m/s on the level's floor (<= 1e-2)");
				Checks.Expect(bFactoryGroundedAtWalkEnd,
					"--test-factory-character: F3 -- `bOnGround` was 1 after the walk (the level's own "
					"collision is what carried the capsule)");
			}
		}

		World->BuildFrame(*Tasks, Adv, SimulationDelta);

		// ── THE DECAL A/B, second half: render THIS frame without the deferred decal composite ────────
		//
		// WHERE THIS HAS TO SIT, and why the obvious place is wrong. The host's frame is
		// `Tasks->Advance` (the scheduler) at the top of this loop, then `WorldMode.Tick` (gameplay, which
		// is what calls `FProjectImporterModule::RefreshEnvironmentLights` and therefore RE-PUBLISHES the
		// whole scene environment, decal boxes included) and only THEN `World->BuildFrame` /
		// `Render->BuildFrame` -- which is where `SceneRenderer` reads the environment and hands the boxes to
		// `GPUDriven`. Clearing the mirror at the top of the loop is therefore overwritten before anything
		// renders. Clearing it HERE -- after every producer in this frame and immediately before the
		// consumer -- is what makes it a measurement.
		//
		// It happens on exactly ONE frame of a reference-capture run, and the environment is put back at
		// that frame's own boundary (see the read-back below), so the shipping loop never runs with a
		// modified environment: that per-frame rewrite is what the deleted decal A/B switch got wrong.
		if (DecalABPhase == EDecalABPhase::CaptureDecalFreeFrame)
		{
			if (Maho::ISceneMirror* const DecalMirror = Maho::GetSceneMirror(); DecalMirror != nullptr)
			{
				DecalABRestore = DecalMirror->GetEnvironment();
				if (!DecalABRestore.Decals.empty())
				{
					Maho::FRenderSceneEnvironment DecalFreeEnvironment = DecalABRestore;
					DecalFreeEnvironment.Decals.clear();
					DecalMirror->SetEnvironment(DecalFreeEnvironment);
				}
			}
		}

		Render->BuildFrame(*Tasks, Adv);
		Tasks->Wait(Render->GetLastSubmitTaskHandle());

		++FrameCount;

		const std::size_t DecalABSlot = static_cast<std::size_t>(
			Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));

		// ── THE DECAL A/B: the measurement itself ────────────────────────────────────────────────────
		//
		// Every transition lives in ONE place so the pair can never drift apart: the reference frame is
		// read back and, when it carries decal boxes, the NEXT frame is armed as the decal-free half; that
		// half is read back here, the mirror is restored immediately, and the two buffers are compared.
		// Both read-backs are `IRenderKit::CaptureFrameToRgba8`, a BLOCKING one-shot that is allowed only
		// on a diagnostic path (R16) -- and `--capture-out` is exactly that path.
		if (DecalABPhase == EDecalABPhase::CaptureDecalFreeFrame)
		{
			DecalABPhase = EDecalABPhase::Idle;
			(void)Kit->CaptureFrameToRgba8(DecalABSlot, DecalABWithoutDecals.Width,
				DecalABWithoutDecals.Height, DecalABWithoutDecals.Rgba8);
			// The decal boxes go back the instant the decal-free frame has been read: the mirror the next
			// frame reads is byte-for-byte the one the producers published.
			if (Maho::ISceneMirror* const DecalMirror = Maho::GetSceneMirror(); DecalMirror != nullptr)
			{
				DecalMirror->SetEnvironment(DecalABRestore);
			}
			const FDecalABReport Report =
				MeasureDecalAB(DecalABWithDecals, DecalABWithoutDecals, DecalABBoxCount);
			Checks.Expect(Report.ComparedPixels > 0u,
				"--capture-out: the decal A/B read BOTH frames back (CaptureFrameToRgba8 answered for "
				"the decals-on and the decals-off frame at the same extent)");
			if (Report.ComparedPixels > 0u)
			{
				const double ChangedShare = 100.0 * static_cast<double>(Report.ChangedPixels)
					/ static_cast<double>(Report.ComparedPixels);
				std::printf(
					"[decal-ab] boxes=%llu compared=%llu changed=%llu (%.4f%%) peak=%u/255 mean=%.3f/255\n",
					static_cast<unsigned long long>(Report.BoxCount),
					static_cast<unsigned long long>(Report.ComparedPixels),
					static_cast<unsigned long long>(Report.ChangedPixels), ChangedShare,
					static_cast<unsigned>(Report.PeakLevel), Report.MeanLevel);
				// The expectation comes from THIS frame's OWN box count: N boxes in the environment must
				// change at least one pixel when they are removed. No coverage floor, no camera constant,
				// and a frame with no boxes never reaches this branch.
				Checks.Expect(Report.ChangedPixels > 0u,
					"--capture-out: HARD: the deferred decal composite reaches the screen -- the same view "
					"rendered with and without `FRenderSceneEnvironment::Decals` differs in at least one "
					"pixel, and this frame carries the decal boxes the difference is attributed to");
			}
		}

		// ── THE DECAL A/B: the reference half, read on the frame `--capture-out` writes ──────────────
		//
		// The decal-free half is armed ONLY when this frame really carries boxes, so a scene without
		// decals costs no extra frame and reports "nothing to measure" instead of grading two identical
		// pictures. The count is the environment the decal pass is about to consume, i.e. the frame's own.
		if (bDecalABWanted && DecalABPhase == EDecalABPhase::Idle && Frame == CaptureOutFrame)
		{
			if (Maho::ISceneMirror* const DecalMirror = Maho::GetSceneMirror(); DecalMirror != nullptr)
			{
				DecalABBoxCount = DecalMirror->GetEnvironment().Decals.size();
				if (DecalABBoxCount > 0u)
				{
					(void)Kit->CaptureFrameToRgba8(DecalABSlot, DecalABWithDecals.Width,
						DecalABWithDecals.Height, DecalABWithDecals.Rgba8);
					DecalABPhase = EDecalABPhase::CaptureDecalFreeFrame;
				}
				else
				{
					std::printf("[decal-ab] frame %llu carries no decal boxes: nothing to measure\n",
						static_cast<unsigned long long>(Frame));
				}
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave B2b-2 / §11.5: S1..S4 -- the character really reaches the PICTURE
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// Everything here reads back the frame THIS process just submitted (`CaptureFrameToRgba8`, a
		// blocking one-shot that is legal exactly on a diagnostic path -- R16). The grader never asks a log
		// line whether the character drew: it asks the pixels, and it splits them by the character's own
		// PROJECTED screen rectangle so "the character appeared" and "the background is stable" are two
		// different measurements of the same pair of frames.
		if (bTestSkeletal && Kit != nullptr && Mirror != nullptr)
		{
			const std::size_t SkeletalSlot = static_cast<std::size_t>(
				Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
			const auto CaptureSkeletalFrame = [&Kit, SkeletalSlot](FRgbaFrame& Out) -> bool
			{
				Out.Width = 0;
				Out.Height = 0;
				Out.Pixels.clear();
				return Kit->CaptureFrameToRgba8(SkeletalSlot, Out.Width, Out.Height, Out.Pixels)
					&& Out.IsUsable();
			};

			if (Frame == KFrameSkeletalFirstPose)
			{
				(void)CaptureSkeletalFrame(SkeletalFrameFirst);
			}
			else if (Frame == KFrameSkeletalMotion)
			{
				(void)CaptureSkeletalFrame(SkeletalFrameMotion);
			}
			else if (Frame == KFrameSkeletalControl)
			{
				(void)CaptureSkeletalFrame(SkeletalFrameControl);
			}
			else if (Frame == KFrameSkeletalVisible)
			{
				// ── S1's reference frame ────────────────────────────────────────────────────────────────
				SkeletalVisiblePng = WriteSkeletalCapturePng(*Kit, SkeletalSlot, "SkeletalVisible.png");
				const bool bCaptured = CaptureSkeletalFrame(SkeletalFrameVisible);
				SkeletalRangeCountWithCharacter =
					(GPUDrivenService != nullptr) ? GPUDrivenService->GetMeshRangeCount() : 0;

				// The character's projected rectangle, from THIS frame's camera and the LIVE transform.
				// The local bind AABB's eight corners are pushed through the entity's world matrix first, so
				// the projected box stays a superset for a rotated / scaled entity (an axis-aligned world
				// AABB can only be larger than the true projection).
				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				const Maho::FTransformComponent* const LivePose =
					World->GetComponent<Maho::FTransformComponent>(CharacterEntity);
				if (Snapshot && LivePose != nullptr)
				{
					const Maho::FMat4 WorldMatrix = Maho::FMat4::MakeTRS(LivePose->Position,
						LivePose->RotationEuler, LivePose->Scale);
					Maho::FVec3 WorldMin{ 1.0e30f, 1.0e30f, 1.0e30f };
					Maho::FVec3 WorldMax{ -1.0e30f, -1.0e30f, -1.0e30f };
					for (int Corner = 0; Corner < 8; ++Corner)
					{
						const Maho::FVec4 Local{ ((Corner & 1) != 0) ? SkeletalFixture.BoundsMax.X
																	: SkeletalFixture.BoundsMin.X,
							((Corner & 2) != 0) ? SkeletalFixture.BoundsMax.Y : SkeletalFixture.BoundsMin.Y,
							((Corner & 4) != 0) ? SkeletalFixture.BoundsMax.Z : SkeletalFixture.BoundsMin.Z,
							1.0f };
						const Maho::FVec4 WorldCorner = WorldMatrix * Local;
						WorldMin = Maho::FVec3{ (std::min)(WorldMin.X, WorldCorner.X),
							(std::min)(WorldMin.Y, WorldCorner.Y), (std::min)(WorldMin.Z, WorldCorner.Z) };
						WorldMax = Maho::FVec3{ (std::max)(WorldMax.X, WorldCorner.X),
							(std::max)(WorldMax.Y, WorldCorner.Y), (std::max)(WorldMax.Z, WorldCorner.Z) };
					}
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 8, SkeletalCharacterRect))
					{
						SkeletalCharacterRect = FScreenRect{};
					}
				}

				// The submission half of the gate: the snapshot really carries ONE skinned primitive, it
				// names the live instance, and its `MeshId` is the sentinel (the renderer owns the window).
				std::size_t SkinnedPrimitives = 0;
				bool        bInstanceMatches = false;
				bool        bMeshIdIsSentinel = false;
				if (Snapshot)
				{
					for (const Maho::FRenderPrimitive& Primitive : Snapshot->Primitives)
					{
						if (Primitive.SkinnedInstanceIndex == 0u)
						{
							continue;
						}
						++SkinnedPrimitives;
						bInstanceMatches = Primitive.SkinnedInstanceIndex
								== PublishedSkeletalInstanceIndex
							&& Primitive.SkinnedInstanceGeneration == PublishedSkeletalInstanceGeneration;
						bMeshIdIsSentinel = Primitive.MeshId == Maho::KInvalidMeshId;
					}
				}
				Checks.Expect(bCaptured,
					"--test-skeletal: frame 24 was read back at the render target's extent");
				Checks.Expect(SkinnedPrimitives == 1u,
					"--test-skeletal: SceneMirror published exactly ONE skinned primitive for the character "
					"(the static mesh sweep skipped it, so it can never be drawn twice)");
				Checks.Expect(bInstanceMatches,
					"--test-skeletal: the primitive carries the runtime instance `ISkeletalWorldBridge::"
					"FindInstance` answered for the entity");
				Checks.Expect(bMeshIdIsSentinel,
					"--test-skeletal: the skinned primitive leaves `MeshId` at `KInvalidMeshId` (the renderer "
					"owns the dynamic window, not the world)");
				Checks.Expect(SkeletalCharacterRect.IsValid(),
					"--test-skeletal: the character's bind box projects into a non-empty screen rectangle");
				if (GPUDrivenService != nullptr)
				{
					const Maho::FGPUDrivenFrameStats FrameStats = GPUDrivenService->GetLastFrameStats();
					// The pool window really was rewritten THIS frame, by the GPU tail of the pipeline:
					// `GPUDriven.PackSkinnedPool` quantized the engine skinner's 64 B cache into the
					// character's frozen window (one compute dispatch per character). The counter is the
					// plugin's "a window was rewritten" observable, and the pack pass is its producer on
					// this path -- there is no `UpdateMeshVertices` call anywhere in the character frame.
					Checks.Expect(FrameStats.MeshVertexUpdates > 0u,
						"--test-skeletal: GPUDriven.PackSkinnedPool rewrote the character's dynamic mesh "
						"window on the GPU (the compute skinner's cache really fed the pool -- zero CPU "
						"skinning, zero staged vertex upload)");
				}
			}
			else if (Frame == KFrameSkeletalHidden)
			{
				// ── S2's hidden half: the same view with the character switched off ─────────────────────
				SkeletalHiddenPng = WriteSkeletalCapturePng(*Kit, SkeletalSlot, "SkeletalHidden.png");
				FRgbaFrame HiddenFrame;
				const bool bHiddenCaptured = CaptureSkeletalFrame(HiddenFrame);
				SkeletalRangeCountWithoutCharacter =
					(GPUDrivenService != nullptr) ? GPUDrivenService->GetMeshRangeCount() : 0;

				Checks.Expect(bHiddenCaptured,
					"--test-skeletal: frame 25 (bVisible = false) was read back at the same extent");
				Checks.Expect(!SkeletalVisiblePng.empty() && !SkeletalHiddenPng.empty(),
					"--test-skeletal: both PNGs were written under <exe>/Saved");

				// The hidden frame's snapshot must carry NO skinned primitive at all: the mirror honours
				// `FSkeletalMeshComponent::bVisible`, which is what makes the pair an A/B of the character.
				std::size_t HiddenSkinnedPrimitives = 0;
				if (const std::shared_ptr<const Maho::FRenderSceneSnapshot> HiddenSnapshot =
						Mirror->AcquireLatestSnapshot();
					HiddenSnapshot)
				{
					for (const Maho::FRenderPrimitive& Primitive : HiddenSnapshot->Primitives)
					{
						HiddenSkinnedPrimitives += (Primitive.SkinnedInstanceIndex != 0u) ? 1u : 0u;
					}
				}
				Checks.Expect(HiddenSkinnedPrimitives == 0u,
					"--test-skeletal: `bVisible=false` removed the skinned primitive from the snapshot");

				// The instance LIFECYCLE half of the gate: one entity, one instance, for the whole run. A
				// create/destroy churn here would silently change the `(Index, Generation)` key every frame,
				// which would look like a working character while re-registering its dynamic mesh forever.
				const Maho::FSkeletalWorldStats BridgeStats = SkeletalBridge->GetStats();
				std::printf("[skeletal] bridge instancesCreated=%llu destroyed=%llu syncs=%llu ticks=%llu "
							"staleSocketReads=%llu\n",
					static_cast<unsigned long long>(BridgeStats.InstancesCreated),
					static_cast<unsigned long long>(BridgeStats.InstancesDestroyed),
					static_cast<unsigned long long>(BridgeStats.Syncs),
					static_cast<unsigned long long>(BridgeStats.Ticks),
					static_cast<unsigned long long>(BridgeStats.StaleSocketReads));
				Checks.Expect(BridgeStats.InstancesCreated == 1u && BridgeStats.InstancesDestroyed == 0u,
					"--test-skeletal: ISkeletalWorldBridge created exactly ONE instance for the entity and "
					"never destroyed it (the instance identity is stable across the whole run)");
				Checks.Expect(BridgeStats.Ticks == Frame,
					"--test-skeletal: the bridge advanced the pose on every frame of the run");

				const FSkeletalPixelReport Hide = MeasureSkeletalPixelDiff(SkeletalFrameVisible,
					HiddenFrame, SkeletalCharacterRect, KSkeletalPixelThreshold);
				const FSkeletalPixelReport Motion = MeasureSkeletalPixelDiff(SkeletalFrameFirst,
					SkeletalFrameMotion, SkeletalCharacterRect, KSkeletalPixelThreshold);
				// The CONTROL: two frames of the same scene with the character visible. Whatever changes
				// here is the renderer's own frame-to-frame variation (the TAA resolve and the virtual
				// shadow map's page cache both re-evaluate every frame), i.e. the noise floor S2 has to be
				// read against.
				const FSkeletalPixelReport Control = MeasureSkeletalPixelDiff(SkeletalFrameControl,
					SkeletalFrameVisible, SkeletalCharacterRect, KSkeletalPixelThreshold);
				const double BackgroundShare =
					(Hide.ComparedOutRect > 0u)
					? static_cast<double>(Hide.ChangedOutRect) / static_cast<double>(Hide.ComparedOutRect)
					: 1.0;
				const double ControlShare =
					(Control.ComparedOutRect > 0u)
					? static_cast<double>(Control.ChangedOutRect) / static_cast<double>(Control.ComparedOutRect)
					: 1.0;
				std::printf(
					"[skeletal] rect=[%d,%d)-[%d,%d) S1 visibleVsHidden inRect=%llu S2 total=%llu "
					"backgroundChanged=%llu/%llu (%.5f%%) controlBackground=%.5f%% S3 frame2Vs12 inRect=%llu "
					"S4 ranges=%zu->%zu\n",
					SkeletalCharacterRect.MinX, SkeletalCharacterRect.MinY, SkeletalCharacterRect.MaxX,
					SkeletalCharacterRect.MaxY,
					static_cast<unsigned long long>(Hide.ChangedInRect),
					static_cast<unsigned long long>(Hide.ChangedTotal),
					static_cast<unsigned long long>(Hide.ChangedOutRect),
					static_cast<unsigned long long>(Hide.ComparedOutRect), BackgroundShare * 100.0,
					ControlShare * 100.0, static_cast<unsigned long long>(Motion.ChangedInRect),
					SkeletalRangeCountWithCharacter, SkeletalRangeCountWithoutCharacter);

				// ── S1: the character's own region really carries non-background pixels ──────────────
				Checks.Expect(Hide.ChangedInRect > 500u,
					"--test-skeletal: S1 -- the character's projected screen region holds more than 500 "
					"pixels that change when the character is hidden (it is really in the picture)");
				// ── S2: hiding it changes the character, and the static background stays put ──────────
				Checks.Expect(Hide.ChangedTotal > 500u,
					"--test-skeletal: S2 -- the two PNGs differ in more than 500 pixels");
				Checks.Expect(BackgroundShare < 0.01,
					"--test-skeletal: S2 -- less than 1% of the pixels OUTSIDE the character's rectangle "
					"changed, so the difference is the character and not a shimmering frame");
				// ── S3: the clip really re-poses the mesh ─────────────────────────────────────────────
				Checks.Expect(Motion.ChangedInRect > 200u,
					"--test-skeletal: S3 -- frame 2 and frame 12 differ by more than 200 pixels inside the "
					"character's rectangle (the pose is being re-skinned, not drawn as a static mesh)");
				// ── S4: the run is clean, and the pool window went back ───────────────────────────────
				Checks.Expect(SkeletalRangeCountWithoutCharacter + 1u == SkeletalRangeCountWithCharacter,
					"--test-skeletal: S4 -- hiding the character released exactly ONE dynamic mesh window "
					"(no GPUDriven range is leaked per character lifetime)");
				Checks.Expect(RHI->GetValidationErrorCount() == 0u,
					"--test-skeletal: S4 -- Vulkan validation reported 0 errors with the skinned character in "
					"the frame");
				// The warning half follows this host's existing convention (`MAHO_DO_CHECK`): on a device
				// without the validation layers both counters are 0 because nothing validates, so asserting
				// the warning count unconditionally would grade the layer set, not the renderer.
#if MAHO_DO_CHECK
				Checks.Expect(RHI->GetValidationWarningCount() == 0u,
					"--test-skeletal: S4 -- Vulkan validation reported 0 warnings with the skinned character "
					"in the frame");
#endif
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C1 / §12.4: C1, C4, C6, C8 -- the assembled character really reaches the PICTURE
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The same instrument the skeletal gate uses (`CaptureFrameToRgba8`, a blocking one-shot that is
		// legal exactly on a diagnostic path -- R16): the gate asks the PIXELS whether the character and
		// its weapon are in the frame, and splits them by their own projected screen boxes so "they are
		// visible" and "the background did not move" are two measurements of the same pair of frames.
		if (bTestCharacter && Kit != nullptr && Mirror != nullptr && World->GetRegistry() != nullptr)
		{
			const std::size_t CharacterSlot = static_cast<std::size_t>(
				Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
			const auto CaptureCharacterFrame = [&Kit, CharacterSlot](FRgbaFrame& Out) -> bool
			{
				Out.Width  = 0;
				Out.Height = 0;
				Out.Pixels.clear();
				return Kit->CaptureFrameToRgba8(CharacterSlot, Out.Width, Out.Height, Out.Pixels)
					&& Out.IsUsable();
			};
			const Maho::IECSRegistry* const ConstRegistry = World->GetRegistry();
			const Maho::FWorldTransformComponent* const MeshWorld =
				ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterMeshEntity);
			const Maho::FWorldTransformComponent* const WeaponWorld =
				(CharacterWeaponEntity.IsValid())
				? ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterWeaponEntity)
				: nullptr;

			// ── a local AABB -> world AABB (shared with the C2a gate: `TransformWorldBoxToWorldExtents`) ─
			if (Frame == KFrameCharacterHidden)
			{
				// The hidden half: the same camera, the same capsule position (the wall holds it still),
				// no character and no weapon. Its only job is to be the reference the next frame is
				// differenced against -- and, written next to the visible one, the audit trail that makes
				// the C8 pixel count reproducible by hand.
				CharacterHiddenPng = WriteSkeletalCapturePng(*Kit, CharacterSlot, "CharacterHidden.png");
				(void)CaptureCharacterFrame(CharacterFrameHidden);
			}
			else if (Frame == KFrameCharacterVisible)
			{
				// ── C8's reference frame: the picture a human opens ───────────────────────────────────
				CharacterVisiblePng = WriteSkeletalCapturePng(*Kit, CharacterSlot, "CharacterVisible.png");
				const bool bCaptured = CaptureCharacterFrame(CharacterFrameVisible);

				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (Snapshot && MeshWorld != nullptr)
				{
					Maho::FVec3 WorldMin{};
					Maho::FVec3 WorldMax{};
					TransformWorldBoxToWorldExtents(MeshWorld->World, SkeletalFixture.BoundsMin,
						SkeletalFixture.BoundsMax, WorldMin, WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 8, CharacterRect))
					{
						CharacterRect = FScreenRect{};
					}
				}
				if (Snapshot && WeaponWorld != nullptr)
				{
					// The builtin cube is the unit cube about the origin, and the attachment's
					// `RelativeScale` is already inside the world matrix the bridge wrote.
					const Maho::FVec3 CubeMin{ -0.5f, -0.5f, -0.5f };
					const Maho::FVec3 CubeMax{ 0.5f, 0.5f, 0.5f };
					Maho::FVec3       WorldMin{};
					Maho::FVec3       WorldMax{};
					TransformWorldBoxToWorldExtents(WeaponWorld->World, CubeMin, CubeMax, WorldMin, WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 6, CharacterWeaponRect))
					{
						CharacterWeaponRect = FScreenRect{};
					}
				}
				// The union the C8 pixel count is measured inside: one rect covering the body AND the prop,
				// so a gun that hangs outside the character's own silhouette still counts as "the
				// character is in the picture" (and the shared background is not double-counted).
				CharacterUnionRect = CharacterRect;
				if (CharacterWeaponRect.IsValid())
				{
					if (!CharacterUnionRect.IsValid())
					{
						CharacterUnionRect = CharacterWeaponRect;
					}
					else
					{
						CharacterUnionRect.MinX = (std::min)(CharacterUnionRect.MinX, CharacterWeaponRect.MinX);
						CharacterUnionRect.MinY = (std::min)(CharacterUnionRect.MinY, CharacterWeaponRect.MinY);
						CharacterUnionRect.MaxX = (std::max)(CharacterUnionRect.MaxX, CharacterWeaponRect.MaxX);
						CharacterUnionRect.MaxY = (std::max)(CharacterUnionRect.MaxY, CharacterWeaponRect.MaxY);
					}
				}

				Checks.Expect(bCaptured && CharacterFrameHidden.IsUsable()
						&& CharacterFrameVisible.Width == CharacterFrameHidden.Width
						&& CharacterFrameVisible.Height == CharacterFrameHidden.Height,
					"--test-character: C8 -- frames 36 (hidden) and 37 (visible) were both read back at the "
					"same render-target extent");
				Checks.Expect(!CharacterVisiblePng.empty() && !CharacterHiddenPng.empty(),
					"--test-character: C8 -- Saved/CharacterVisible.png (and its CharacterHidden.png "
					"reference) were written next to the executable");
				Checks.Expect(CharacterRect.IsValid() && CharacterWeaponRect.IsValid(),
					"--test-character: C8 -- the character's and the weapon's boxes both project into "
					"non-empty screen rectangles");

				// ── C8: the pixels ────────────────────────────────────────────────────────────────────
				const FSkeletalPixelReport CharacterPixels = MeasureSkeletalPixelDiff(
					CharacterFrameHidden, CharacterFrameVisible, CharacterUnionRect,
					KSkeletalPixelThreshold);
				// The weapon's OWN box, measured separately: the union count is dominated by the body, so
				// without this number "the gun is in the picture" would be an assumption rather than a
				// measurement. It is a second, independent read of the same two frames.
				const FSkeletalPixelReport WeaponPixels = MeasureSkeletalPixelDiff(
					CharacterFrameHidden, CharacterFrameVisible, CharacterWeaponRect,
					KSkeletalPixelThreshold);
				const double BackgroundShare = (CharacterPixels.ComparedOutRect > 0u)
					? static_cast<double>(CharacterPixels.ChangedOutRect)
						/ static_cast<double>(CharacterPixels.ComparedOutRect)
					: 1.0;
				std::printf(
					"[character] rect=[%d,%d)-[%d,%d) weaponRect=[%d,%d)-[%d,%d) C8 "
					"nonBackground=%llu weaponRectChanged=%llu backgroundChanged=%llu/%llu (%.5f%%)\n",
					CharacterUnionRect.MinX, CharacterUnionRect.MinY, CharacterUnionRect.MaxX,
					CharacterUnionRect.MaxY, CharacterWeaponRect.MinX, CharacterWeaponRect.MinY,
					CharacterWeaponRect.MaxX, CharacterWeaponRect.MaxY,
					static_cast<unsigned long long>(CharacterPixels.ChangedInRect),
					static_cast<unsigned long long>(WeaponPixels.ChangedInRect),
					static_cast<unsigned long long>(CharacterPixels.ChangedOutRect),
					static_cast<unsigned long long>(CharacterPixels.ComparedOutRect), BackgroundShare * 100.0);
				Checks.Expect(CharacterPixels.ChangedInRect > KCharacterPixelThreshold,
					"--test-character: C8 -- the character + weapon cover more than 800 non-background pixels "
					"of the real frame (they are really in the picture, not merely in the snapshot)");
				Checks.Expect(WeaponPixels.ChangedInRect > 0u,
					"--test-character: C8 -- the weapon's own projected box changes when the prop is hidden: "
					"the gun in the hand really reaches the picture");
				Checks.Expect(BackgroundShare < 0.01,
					"--test-character: C8 -- less than 1% of the pixels OUTSIDE the character's boxes changed "
					"between the two frames, so the measured difference is the character and not a "
					"shimmering frame");

				// ── C1: the assembly, and the instance it owns ───────────────────────────────────────
				const Maho::FSkeletalWorldStats AssemblyStats = SkeletalBridge->GetStats();
				Checks.Expect(World->IsAlive(CharacterRootEntity) && World->IsAlive(CharacterMeshEntity)
						&& World->IsAlive(CharacterWeaponEntity),
					"--test-character: C1 -- the three assembled entities are alive (the weapon is destroyed "
					"later, by C7)");
				Checks.Expect(AssemblyStats.InstancesCreated == 1u,
					"--test-character: C1 -- the bridge created exactly ONE runtime instance (the mesh child; "
					"the root and the weapon are not bone-driven)");

				// ── C4: the weapon is exactly `socketWorld * relative`, and it MOVED with the pose ────
				bool   bSocketReadable = false;
				float  WeaponMaxAbsDelta = 1.0e30f;
				bool   bWeaponFollowedPose = false;
				if (CharacterSkeletalRuntime != nullptr && WeaponWorld != nullptr)
				{
					Maho::FSkeletalInstanceHandle MeshInstance{};
					if (SkeletalBridge->FindInstance(CharacterMeshEntity, MeshInstance))
					{
						Maho::FMat4 SocketWorld = Maho::FMat4::Identity();
						bool        bStale     = true;
						if (CharacterSkeletalRuntime->TryGetSocketTransform(MeshInstance,
								SkeletalFixture.SocketName, Maho::ESkeletalSpaceType::World, SocketWorld,
								bStale))
						{
							bSocketReadable = true;
							const Maho::FMat4 Expected = SocketWorld * CharacterWeaponRelative;
							WeaponMaxAbsDelta = 0.0f;
							for (std::size_t Element = 0; Element < 16u; ++Element)
							{
								WeaponMaxAbsDelta = (std::max)(WeaponMaxAbsDelta,
									std::fabs(Expected.M[Element] - WeaponWorld->World.M[Element]));
							}
						}
					}
				}
				float WeaponFrameDelta = 0.0f;
				for (std::size_t Element = 0; Element < 16u; ++Element)
				{
					WeaponFrameDelta = (std::max)(WeaponFrameDelta,
						std::fabs(CharacterWeaponWorldFrame2.M[Element]
							- CharacterWeaponWorldFrame12.M[Element]));
				}
				bWeaponFollowedPose = WeaponFrameDelta > 1.0e-3f;
				std::printf("[character] C4 weaponErr=%.3e socketReadable=%d frame2Vs12=%.6f\n",
					static_cast<double>(WeaponMaxAbsDelta), bSocketReadable ? 1 : 0,
					static_cast<double>(WeaponFrameDelta));
				Checks.Expect(bSocketReadable && WeaponMaxAbsDelta <= 1.0e-4f,
					"--test-character: C4 -- the weapon's world equals socketWorld * relative (<= 1e-4), read "
					"from the runtime's OWN socket query (the same value the bridge composed)");
				Checks.Expect(bWeaponFollowedPose,
					"--test-character: C4 -- the weapon's world at frame 2 differs from frame 12 (it follows "
					"the animated arm instead of sitting at a fixed local offset)");

				// ── C2 / C5: the numbers (asserted where they were measured; printed here for the report)
				std::printf("[character] C2 walked=%.6f m C5 peak=%.6f m jumpFrame=%llu landFrame=%llu\n",
					static_cast<double>(CharacterWalkEndX - CharacterWalkStartX),
					static_cast<double>(CharacterJumpPeakRise),
					static_cast<unsigned long long>(KFrameCharacterJump),
					static_cast<unsigned long long>(CharacterLandFrame));
			}
			else if (Frame + 1u == KFrameCharacterDeleteWeapon)
			{
				// ── C6: the wall stop, measured where the capsule has been pushing for five frames ──
				//
				// MEASUREMENT NOTE (the one place §12.4 C6 needs a reading chosen for it): "0.5 m ahead"
				// is measured from the capsule's ROOT, and the capsule's own radius (0.38 m) is part of
				// that distance -- so the free gap between the capsule's surface and the wall is 0.12 m,
				// and the capsule MUST travel that gap before it can touch anything. A total-travel gate
				// of "<0.1 m" would therefore contradict the placement it is attached to. The gate is
				// consequently graded on the two things "撞墙停住，不穿模" actually means:
				//   * NO PENETRATION: the furthest the capsule ever got stays a skin-width clear of the
				//     wall face minus its radius, and
				//   * STOPPED: from the frame the solver blocked it, the capsule's horizontal displacement
				//     is < 0.1 m (measured: 0).
				// Both the approach distance and the stopped distance are printed so the reading stays
				// falsifiable.
				const Maho::FTransformComponent* const LiveRoot =
					ConstRegistry->GetComponent<Maho::FTransformComponent>(CharacterRootEntity);
				const float FinalX = (LiveRoot != nullptr) ? LiveRoot->Position.X : 0.0f;
				// The authored separation margin the solver keeps between the capsule and a surface
				// (`FCharacterMovementConfig::SkinWidth`): the stop distance is EXACTLY
				// `wallFace - radius - skinWidth`, so it is read from the component rather than written as a
				// third copy of that number here.
				const Maho::FCharacterControllerComponent* const WallController =
					ConstRegistry->GetComponent<Maho::FCharacterControllerComponent>(CharacterRootEntity);
				const float SkinWidth     = (WallController != nullptr) ? WallController->Config.SkinWidth : 0.0f;
				const float ApproachTravel = CharacterContactX - CharacterWalkEndX;
				const float StoppedTravel  = FinalX - CharacterContactX;
				const float Penetration    = (CharacterWallFaceX - KCharacterCapsuleRadius)
					- CharacterMaxWallX;
				std::printf(
					"[character] C6 faceX=%.8f contactFrame=%llu approach=%.6f m stopped=%.6f m "
					"maxX=%.8f freeGap=%.6f m hitWall=%d\n",
					static_cast<double>(CharacterWallFaceX),
					static_cast<unsigned long long>(CharacterContactFrame),
					static_cast<double>(ApproachTravel), static_cast<double>(StoppedTravel),
					static_cast<double>(CharacterMaxWallX),
					static_cast<double>(CharacterWallFaceX - KCharacterCapsuleRadius
						- CharacterWalkEndX),
					bCharacterHitWall ? 1 : 0);
				Checks.Expect(bCharacterHitWall,
					"--test-character: C6 -- the physics solver reported `bHitWall` while pushing into the "
					"static box (the stop is a contact, not a wish that was ignored)");
				Checks.Expect(CharacterContactFrame != 0u &&
						std::fabs(ApproachTravel - (KCharacterWallAhead - KCharacterCapsuleRadius
							- SkinWidth)) <= 5.0e-3f,
					"--test-character: C6 -- the capsule advanced across exactly the FREE GAP (0.5 m minus "
					"its 0.38 m radius minus a skin width) and then stopped");
				Checks.Expect(StoppedTravel >= 0.0f && StoppedTravel < 0.1f,
					"--test-character: C6 -- from the frame contact was made, the horizontal displacement "
					"is below 0.1 m (the character is stopped, not sliding through)");
				Checks.Expect(Penetration >= -1.0e-3f,
					"--test-character: C6 -- the capsule never entered the wall (max X stays a skin width "
					"short of the wall face minus the radius)");
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C2a / §16.3: L6 -- the SCRIPT-DRIVEN character really reaches the PICTURE
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The same instrument the C1 gate uses (`CaptureFrameToRgba8`, a blocking one-shot that is legal
		// exactly on a diagnostic path -- R16). Frame 36 hides the character + weapon and frame 37 shows
		// them again; nothing else in the scene moves (this gate installs no wall and the stop chunk
		// leaves the capsule standing), so the changed pixels ARE the character, and
		// `Saved/CharacterLua.png` is the frame a human opens.
		if (bTestCharacterLua && Kit != nullptr && Mirror != nullptr && World->GetRegistry() != nullptr)
		{
			const std::size_t LuaSlot = static_cast<std::size_t>(
				Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
			const auto CaptureLuaFrame = [&Kit, LuaSlot](FRgbaFrame& Out) -> bool
			{
				Out.Width  = 0;
				Out.Height = 0;
				Out.Pixels.clear();
				return Kit->CaptureFrameToRgba8(LuaSlot, Out.Width, Out.Height, Out.Pixels)
					&& Out.IsUsable();
			};
			const Maho::IECSRegistry* const ConstRegistry = World->GetRegistry();
			const Maho::FWorldTransformComponent* const MeshWorld =
				ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterMeshEntity);
			const Maho::FWorldTransformComponent* const WeaponWorld =
				(CharacterWeaponEntity.IsValid())
				? ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(CharacterWeaponEntity)
				: nullptr;

			if (Frame == KFrameCharacterHidden)
			{
				CharacterLuaHiddenPng =
					WriteSkeletalCapturePng(*Kit, LuaSlot, "CharacterLuaHidden.png");
				(void)CaptureLuaFrame(CharacterLuaFrameHidden);
			}
			else if (Frame == KFrameCharacterVisible)
			{
				CharacterLuaPng = WriteSkeletalCapturePng(*Kit, LuaSlot, "CharacterLua.png");
				const bool bCaptured = CaptureLuaFrame(CharacterLuaFrameVisible);

				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				Maho::FVec3 WorldMin{};
				Maho::FVec3 WorldMax{};
				if (Snapshot && MeshWorld != nullptr)
				{
					TransformWorldBoxToWorldExtents(MeshWorld->World, SkeletalFixture.BoundsMin,
						SkeletalFixture.BoundsMax, WorldMin, WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 8, CharacterLuaRect))
					{
						CharacterLuaRect = FScreenRect{};
					}
				}
				if (Snapshot && WeaponWorld != nullptr)
				{
					const Maho::FVec3 CubeMin{ -0.5f, -0.5f, -0.5f };
					const Maho::FVec3 CubeMax{ 0.5f, 0.5f, 0.5f };
					TransformWorldBoxToWorldExtents(WeaponWorld->World, CubeMin, CubeMax, WorldMin,
						WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 6, CharacterLuaWeaponRect))
					{
						CharacterLuaWeaponRect = FScreenRect{};
					}
				}
				CharacterLuaUnionRect = CharacterLuaRect;
				if (CharacterLuaWeaponRect.IsValid())
				{
					if (!CharacterLuaUnionRect.IsValid())
					{
						CharacterLuaUnionRect = CharacterLuaWeaponRect;
					}
					else
					{
						CharacterLuaUnionRect.MinX =
							(std::min)(CharacterLuaUnionRect.MinX, CharacterLuaWeaponRect.MinX);
						CharacterLuaUnionRect.MinY =
							(std::min)(CharacterLuaUnionRect.MinY, CharacterLuaWeaponRect.MinY);
						CharacterLuaUnionRect.MaxX =
							(std::max)(CharacterLuaUnionRect.MaxX, CharacterLuaWeaponRect.MaxX);
						CharacterLuaUnionRect.MaxY =
							(std::max)(CharacterLuaUnionRect.MaxY, CharacterLuaWeaponRect.MaxY);
					}
				}

				Checks.Expect(bCaptured && CharacterLuaFrameHidden.IsUsable()
						&& CharacterLuaFrameVisible.Width == CharacterLuaFrameHidden.Width
						&& CharacterLuaFrameVisible.Height == CharacterLuaFrameHidden.Height,
					"--test-character-lua: L6 -- frames 36 (hidden) and 37 (visible) were both read back "
					"at the same render-target extent");
				Checks.Expect(!CharacterLuaPng.empty() && !CharacterLuaHiddenPng.empty(),
					"--test-character-lua: L6 -- Saved/CharacterLua.png (and its hidden reference) were "
					"written next to the executable");
				Checks.Expect(CharacterLuaRect.IsValid(),
					"--test-character-lua: L6 -- the mesh child's bind box projects into a non-empty "
					"screen rectangle");

				// ── L6: the pixels ──────────────────────────────────────────────────────────────────
				const FSkeletalPixelReport LuaPixels = MeasureSkeletalPixelDiff(
					CharacterLuaFrameHidden, CharacterLuaFrameVisible, CharacterLuaUnionRect,
					KSkeletalPixelThreshold);
				const double BackgroundShare = (LuaPixels.ComparedOutRect > 0u)
					? static_cast<double>(LuaPixels.ChangedOutRect)
						/ static_cast<double>(LuaPixels.ComparedOutRect)
					: 1.0;
				std::printf("[character-lua] L6 rect=[%d,%d)-[%d,%d) nonBackground=%llu "
							"backgroundChanged=%llu/%llu (%.5f%%)\n",
					CharacterLuaUnionRect.MinX, CharacterLuaUnionRect.MinY, CharacterLuaUnionRect.MaxX,
					CharacterLuaUnionRect.MaxY,
					static_cast<unsigned long long>(LuaPixels.ChangedInRect),
					static_cast<unsigned long long>(LuaPixels.ChangedOutRect),
					static_cast<unsigned long long>(LuaPixels.ComparedOutRect), BackgroundShare * 100.0);
				Checks.Expect(LuaPixels.ChangedInRect > KCharacterPixelThreshold,
					"--test-character-lua: L6 -- the script-driven character + weapon cover more than "
					"800 non-background pixels of the real frame (they are really in the picture)");
				Checks.Expect(BackgroundShare < 0.01,
					"--test-character-lua: L6 -- less than 1% of the pixels OUTSIDE the character changed "
					"between the two frames (the difference is the character, not a shimmering frame)");
				Checks.Expect(RHI->GetValidationErrorCount() == 0u,
					"--test-character-lua: L6 -- Vulkan validation reported 0 errors with the "
					"script-driven character in the picture");
			}
		}

		// ══════════════════════════════════════════════════════════════════════════════════════════════
		// Wave C2b / §17.2: F4, F5, F6 -- the range shot's PIXELS, measured on the real frame
		// ══════════════════════════════════════════════════════════════════════════════════════════════
		//
		// The same instrument both demo-scene gates use (`CaptureFrameToRgba8`, a blocking one-shot that is
		// legal exactly on a diagnostic path -- R16). Frame 26 hides the character + weapon, frame 27 shows
		// them again with the capsule standing still (the walk window ended), so the changed pixels ARE the
		// character. The rectangle is the character's + weapon's OWN projected boxes, taken from the live
		// `FWorldTransformComponent` the bridge wrote and the camera the snapshot carries, which is what
		// makes "inside" and "outside" two measurements of the same pair of frames.
		if (bTestFactoryCharacter && bFactoryCharacterReady && Kit != nullptr && Mirror != nullptr
			&& World->GetRegistry() != nullptr)
		{
			const std::size_t FactorySlot = static_cast<std::size_t>(
				Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
			const auto CaptureFactoryFrame = [&Kit, FactorySlot](FRgbaFrame& Out) -> bool
			{
				Out.Width  = 0;
				Out.Height = 0;
				Out.Pixels.clear();
				return Kit->CaptureFrameToRgba8(FactorySlot, Out.Width, Out.Height, Out.Pixels)
					&& Out.IsUsable();
			};
			const Maho::IECSRegistry* const ConstRegistry = World->GetRegistry();
			const Maho::FWorldTransformComponent* const MeshWorld =
				ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(FactoryMeshEntity);
			const Maho::FWorldTransformComponent* const WeaponWorld =
				(FactoryWeaponEntity.IsValid())
				? ConstRegistry->GetComponent<Maho::FWorldTransformComponent>(FactoryWeaponEntity)
				: nullptr;

			Maho::ISceneMirror* const FactoryEnvMirror = Maho::GetSceneMirror();
			const std::uint64_t FactoryEnvHash = (FactoryEnvMirror != nullptr)
				? HashSceneEnvironment(FactoryEnvMirror->GetEnvironment())
				: 0ull;
			const Maho::IPostProcessService* const FactoryPost = Maho::GetPostProcess();
			const Maho::FPostProcessStats FactoryPostStats =
				(FactoryPost != nullptr) ? FactoryPost->GetStats() : Maho::FPostProcessStats{};
			const Maho::FGPUDrivenFrameStats FactoryGpu =
				(GPUDrivenService != nullptr) ? GPUDrivenService->GetLastFrameStats()
											 : Maho::FGPUDrivenFrameStats{};
			if (Frame == KFrameFactoryHiddenCaptured)
			{
				// The hidden half: the same camera and the same capsule position, no character and no
				// weapon. Its job is to be the reference the visible frame is differenced against -- and,
				// written next to the visible one, the audit trail that makes F4/F6 reproducible by hand.
				FactoryHiddenPng = WriteSkeletalCapturePng(*Kit, FactorySlot, "FactoryCharacterHidden.png");
				const bool bHiddenCaptured = CaptureFactoryFrame(FactoryFrameHidden);
				FactoryRangeCountHidden =
					(GPUDrivenService != nullptr) ? GPUDrivenService->GetMeshRangeCount() : 0;
				Checks.Expect(bHiddenCaptured,
					"--test-factory-character: F4 -- the hidden frame (bVisible = false, one frame after "
					"the switch) was read back at the render target's extent");
				Checks.Expect(!FactoryHiddenPng.empty(),
					"--test-factory-character: F4 -- Saved/FactoryCharacterHidden.png was written next to "
					"the executable");
			}
			else if (Frame == KFrameFactoryVisible)
			{
				// ── the picture a human opens ────────────────────────────────────────────────────────
				FactoryVisiblePng = WriteSkeletalCapturePng(*Kit, FactorySlot, "FactoryCharacterVisible.png");
				const bool bCaptured = CaptureFactoryFrame(FactoryFrameVisible);
				FactoryRangeCountVisible =
					(GPUDrivenService != nullptr) ? GPUDrivenService->GetMeshRangeCount() : 0;

				const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot =
					Mirror->AcquireLatestSnapshot();
				if (Snapshot && MeshWorld != nullptr)
				{
					Maho::FVec3 WorldMin{};
					Maho::FVec3 WorldMax{};
					TransformWorldBoxToWorldExtents(MeshWorld->World, SkeletalFixture.BoundsMin,
						SkeletalFixture.BoundsMax, WorldMin, WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 8, FactoryCharacterRect))
					{
						FactoryCharacterRect = FScreenRect{};
					}
				}
				if (Snapshot && WeaponWorld != nullptr)
				{
					const Maho::FVec3 CubeMin{ -0.5f, -0.5f, -0.5f };
					const Maho::FVec3 CubeMax{ 0.5f, 0.5f, 0.5f };
					Maho::FVec3       WorldMin{};
					Maho::FVec3       WorldMax{};
					TransformWorldBoxToWorldExtents(WeaponWorld->World, CubeMin, CubeMax, WorldMin, WorldMax);
					if (!ProjectWorldBoxToScreen(Snapshot->Camera, Kit->GetRenderExtent(), WorldMin,
							WorldMax, 6, FactoryWeaponRect))
					{
						FactoryWeaponRect = FScreenRect{};
					}
				}
				// One rect covering the body AND the prop, so a gun hanging outside the silhouette still
				// counts as "the character is in the picture" (and the shared background is not
				// double-counted). Outside it, only the static factory may remain unchanged.
				FactoryUnionRect = FactoryCharacterRect;
				if (FactoryWeaponRect.IsValid())
				{
					if (!FactoryUnionRect.IsValid())
					{
						FactoryUnionRect = FactoryWeaponRect;
					}
					else
					{
						FactoryUnionRect.MinX =
							(std::min)(FactoryUnionRect.MinX, FactoryWeaponRect.MinX);
						FactoryUnionRect.MinY =
							(std::min)(FactoryUnionRect.MinY, FactoryWeaponRect.MinY);
						FactoryUnionRect.MaxX =
							(std::max)(FactoryUnionRect.MaxX, FactoryWeaponRect.MaxX);
						FactoryUnionRect.MaxY =
							(std::max)(FactoryUnionRect.MaxY, FactoryWeaponRect.MaxY);
					}
				}

				Checks.Expect(bCaptured && FactoryFrameHidden.IsUsable()
						&& FactoryFrameVisible.Width == FactoryFrameHidden.Width
						&& FactoryFrameVisible.Height == FactoryFrameHidden.Height,
					"--test-factory-character: F4 -- frames 26 (hidden) and 27 (visible) were both read back "
					"at the same render-target extent");
				Checks.Expect(!FactoryVisiblePng.empty() && !FactoryHiddenPng.empty(),
					"--test-factory-character: F4 -- Saved/FactoryCharacterVisible.png (and its "
					"FactoryCharacterHidden.png reference) were written next to the executable");
				Checks.Expect(FactoryUnionRect.IsValid(),
					"--test-factory-character: F4 -- the character's + weapon's boxes project into a "
					"non-empty screen rectangle");

				// ── F4 + F6: the pixels ───────────────────────────────────────────────────────────────
				const FSkeletalPixelReport FactoryPixels = MeasureSkeletalPixelDiff(
					FactoryFrameHidden, FactoryFrameVisible, FactoryUnionRect, KSkeletalPixelThreshold);
				const std::uint64_t LitPixels = CountLitPixelsInRect(FactoryFrameHidden,
					FactoryFrameVisible, FactoryUnionRect, KSkeletalPixelThreshold,
					KFactoryLitLumaFloor);
				const double BackgroundShare = (FactoryPixels.ComparedOutRect > 0u)
					? static_cast<double>(FactoryPixels.ChangedOutRect)
						/ static_cast<double>(FactoryPixels.ComparedOutRect)
					: 1.0;
				std::printf(
					"[factory-character] F4/F6 rect=[%d,%d)-[%d,%d) weaponRect=[%d,%d)-[%d,%d) "
					"inRect=%llu lit=%llu backgroundChanged=%llu/%llu (%.5f%%) ranges=%zu->%zu "
					"luma hidden=%.3f visible=%.3f envHash=%016llx lights=%zu gpuInstances=%u "
					"drawCalls=%u bucketOverflow=%u\n",
					FactoryUnionRect.MinX, FactoryUnionRect.MinY, FactoryUnionRect.MaxX,
					FactoryUnionRect.MaxY, FactoryWeaponRect.MinX, FactoryWeaponRect.MinY,
					FactoryWeaponRect.MaxX, FactoryWeaponRect.MaxY,
					static_cast<unsigned long long>(FactoryPixels.ChangedInRect),
					static_cast<unsigned long long>(LitPixels),
					static_cast<unsigned long long>(FactoryPixels.ChangedOutRect),
					static_cast<unsigned long long>(FactoryPixels.ComparedOutRect), BackgroundShare * 100.0,
					FactoryRangeCountHidden, FactoryRangeCountVisible,
					MeanFrameLuma(FactoryFrameHidden), MeanFrameLuma(FactoryFrameVisible),
					static_cast<unsigned long long>(FactoryEnvHash),
					(FactoryEnvMirror != nullptr) ? FactoryEnvMirror->GetEnvironment().Lights.size() : 0u,
					static_cast<unsigned>(FactoryGpu.Instances), static_cast<unsigned>(FactoryGpu.DrawCalls),
					static_cast<unsigned>(FactoryGpu.BucketOverflowCount));
				Checks.Expect(FactoryPixels.ChangedInRect > KFactoryPixelThreshold,
					"--test-factory-character: F4 -- the two PNGs differ in more than 500 pixels inside the "
					"character's projected rectangle (the character really reaches the picture)");
				Checks.Expect(BackgroundShare < KFactoryBackgroundLimit,
					"--test-factory-character: F4 -- less than 5% of the pixels OUTSIDE the character's "
					"rectangle changed (the factory background did not move with it)");
				Checks.Expect(LitPixels > KFactoryPixelThreshold,
					"--test-factory-character: F6 -- more than 500 of the character's own pixels are LIT "
					"(luma >= 8/255): the body is shaded by the level's lighting, not a black silhouette");
				// A draw command the per-bucket window refused would delete geometry silently, and on a
				// 11k-instance level the newest primitive (this character) is the LAST command -- i.e. the
				// first one a full window would drop. Zero here means the character's draw was really
				// submitted, not swallowed by the bucket capacity.
				Checks.Expect(FactoryGpu.BucketOverflowCount == 0u,
					"--test-factory-character: F4 -- no draw command was refused by the per-bucket command "
					"window on the graded frame (nothing was silently dropped from the factory)");
				// ── F5: the GPU side really handed its window back ───────────────────────────────────
				// §17.2's "0 GPU handle leaks" is measured the way the skeletal gate's S4 measures it: the
				// dynamic mesh window the skinned character occupies is a GPUDriven range, so hiding the
				// character must release EXACTLY ONE range -- a per-lifecycle leak would show up as a
				// steady climb, and a range that never returns would make the difference 0.
				Checks.Expect(FactoryRangeCountVisible == FactoryRangeCountHidden + 1u,
					"--test-factory-character: F5 -- hiding the character released exactly ONE dynamic mesh "
					"window (no GPUDriven range is leaked per character lifetime)");
				Checks.Expect(RHI->GetValidationErrorCount() == 0u,
					"--test-factory-character: F5 -- Vulkan validation reported 0 errors with the character "
					"in the factory frame");
#if MAHO_DO_CHECK
				Checks.Expect(RHI->GetValidationWarningCount() == 0u,
					"--test-factory-character: F5 -- Vulkan validation reported 0 warnings with the "
					"character in the factory frame");
#endif
				// ── P0 route-A / engine bug 1: the TAA history is NOT dropped every frame ─────────────
				//
				// `RenderKitModule.cpp` used to set `Params.Taa.bResetHistory = bTaa` on every frame, so
				// `PostProcessModule.cpp` saw `bResetHistory == true` forever and a 30-frame run counted
				// 30 resets -- every TAA-fed pass (the background's temporal stability above all) was
				// graded on a history that never survived one frame. The ONE authority for a single-frame
				// reset is `FPostProcessFrameDesc::bResetTaaHistory`, which `bTaaNeedsReset` raises for
				// the first frame / a cut / a resize and `RenderKitModule.cpp` clears afterwards. On the
				// 30-frame factory run that leaves the first frame's reset alone, i.e. `<= 2` (the second
				// one is headroom for a legitimately-detected cut, never a per-frame reset).
				Checks.Expect(FactoryPostStats.TaaHistoryResets <= KTaaHistoryResetsPerSteadyStateRun,
					"--test-factory-character: P0/TAA -- HARD: the 30-frame run dropped the TAA history at "
					"most twice (it used to be 30 of 30 frames, because `bResetHistory` was assigned from "
					"`bTaa` on every frame)");
			}
			else if (Frame == KFrameFactoryControl)
			{
				// ── the CONTROL pair: the same visible scene, one frame later ─────────────────────────
				// Two frames that contain exactly the same objects bound how much this LEVEL moves on its
				// own (a temporal resolve, an adapting exposure, a streaming cell). The number is printed
				// next to F4's so the two are directly comparable, and it is NOT folded into the
				// threshold: §17.2's 5% is graded exactly as written.
				FRgbaFrame ControlFrame;
				const bool bControlCaptured = CaptureFactoryFrame(ControlFrame);
				if (bControlCaptured && FactoryFrameVisible.IsUsable())
				{
					const FSkeletalPixelReport ControlPixels = MeasureSkeletalPixelDiff(
						FactoryFrameVisible, ControlFrame, FactoryUnionRect, KSkeletalPixelThreshold);
					const double ControlShare = (ControlPixels.ComparedOutRect > 0u)
						? static_cast<double>(ControlPixels.ChangedOutRect)
							/ static_cast<double>(ControlPixels.ComparedOutRect)
						: 1.0;
					std::printf("[factory-character] F4 control (visible->visible) inRect=%llu "
								"backgroundChanged=%llu/%llu (%.5f%%) luma %.3f->%.3f taaResets=%llu "
								"— the level's OWN frame-to-frame noise\n",
						static_cast<unsigned long long>(ControlPixels.ChangedInRect),
						static_cast<unsigned long long>(ControlPixels.ChangedOutRect),
						static_cast<unsigned long long>(ControlPixels.ComparedOutRect),
						ControlShare * 100.0, MeanFrameLuma(FactoryFrameVisible),
						MeanFrameLuma(ControlFrame),
						static_cast<unsigned long long>(FactoryPostStats.TaaHistoryResets));
					Checks.Expect(ControlFrame.Width == FactoryFrameVisible.Width
							&& ControlFrame.Height == FactoryFrameVisible.Height,
						"--test-factory-character: F4 -- the control frame was read back at the same extent, "
						"so the hidden/visible pair is comparable with the level's own noise");

					// ── THE INVARIANT BEHIND THAT NUMBER: the sun's page working set fits the pool ─────
					//
					// The control pair used to read luma `55.767 -> 63.664` (+14%) with 46.8% of the
					// background changing, on a static camera and a static level -- i.e. the "noise floor"
					// this gate grades against was itself a 2-frame sun oscillation. Measured cause: the
					// virtual shadow map rasterised 1 240 pages per frame into a 1 024-page physical pool
					// (`KVsmPhysicalPoolPages`), so the ~216 pages that could not be resident rotated every
					// frame, and a page that is not resident answers "lit" (`SceneLightingAndViews.cpp`'s
					// documented missing-page rule) -- the sun's contribution then stepped per frame. The
					// `albedo` debug view was flat across the same frames (79.0 -> 79.0) while the `direct`
					// view swung 26.0 -> 32.0, which localises it to the direct-sun/shadow channel; the
					// exposure buffer read back as exactly `1.000` on every frame (the level's authored
					// `autoExposureMin/MaxBrightness` make the EV100 window `0 .. 0`, a LOCKED 1x exposure),
					// so eye adaptation is ruled out with a number rather than by inspection.
					//
					// The pool is now sized from that measurement (2 048, the value `MAHO_ROUND5_VSM_
					// SINGLE_TRACK_AND_GTAO_PLAN.md` already specified when the local-light budget doubled
					// to 16), and THIS is the regression that keeps it honest: a frame may not ask the pool
					// for more pages than it has. A level that outgrows the pool fails here, with the two
					// numbers, instead of silently turning a static frame into a shadow flicker.
					const Maho::FVsmStats FactoryVsm = (Maho::GetVirtualShadowMap() != nullptr)
						? Maho::GetVirtualShadowMap()->GetStats() : Maho::FVsmStats{};
					std::printf("[factory-character] VSM page working set: %u page(s) rasterised this frame "
								"into a %u-page physical pool (%u resident, %u static)\n",
						static_cast<unsigned>(FactoryVsm.RenderedPages),
						static_cast<unsigned>(FactoryVsm.PhysicalPoolPages),
						static_cast<unsigned>(FactoryVsm.ResidentPages),
						static_cast<unsigned>(FactoryVsm.StaticPages));
					Checks.Expect(!FactoryVsm.bInitialized
							|| FactoryVsm.RenderedPages <= FactoryVsm.PhysicalPoolPages,
						"--test-factory-character: F4 -- the sun's virtual-shadow-map page working set fits "
						"the physical page pool, so a static frame cannot alternate between 'page resident' "
						"and 'page missing -> lit' (which is what made the control pair read +14% luma)");
				}
			}

		}

		// ── P0 route-A / R16: the steady-state blocking-upload window ────────────────────────────
		//
		// The character's ONE `GpuOnly` source stream is uploaded on the frame that registers its dynamic
		// mesh window, so that frame is LOAD COST by contract (`Render/GpuSkinning.h`: "a mesh is uploaded
		// once, never per frame"). The window that must be EMPTY therefore opens on the frame AFTER
		// registration -- and from there on this samples the device counter once per frame, so a
		// violation names the exact frame instead of only the total.
		if (bAnySkeletalGate)
		{
			// R16: is THIS frame the one whose mesh topology really changed? (See the measured one-frame
			// ECS -> render hand-off documented at the factory gate's A/B switch.) The range count is read
			// at the END of the frame, i.e. after this frame's recording and submit, so it is the topology
			// the counter delta below belongs to. A frame that only re-skinned does not move it.
			if (bTestFactoryCharacter && bFactoryCharacterReady && GPUDrivenService != nullptr)
			{
				const std::size_t RangeCountNow = GPUDrivenService->GetMeshRangeCount();
				if (bFactoryRangeCountKnown && RangeCountNow != FactoryRangeCountLast)
				{
					SkeletalUploadGate.NoteTopologyChangeFrame(
						"a character was registered / unregistered: the GPUDriven mesh-range table was "
						"re-uploaded");
				}
				FactoryRangeCountLast = RangeCountNow;
				bFactoryRangeCountKnown = true;
			}
			if (!SkeletalUploadGate.IsSteadyStateOpen())
			{
				// `--test-skeletal` registers on frame 1 (the entity exists before the loop);
				// `--test-character` / `-lua` settle by frame 2 and register on the first tick;
				// `--test-factory-character` settles on frame 1 after the level's own load.
				const bool bRegistrationDone = (bTestSkeletal && Frame > KFrameSkeletalFirstPose)
					|| (bCharacterScene && Frame > KFrameCharacterSettled)
					|| (bTestFactoryCharacter && Frame > KFrameFactorySettled);
				if (bRegistrationDone)
				{
					SkeletalUploadGate.BeginSteadyState();
				}
			}
			SkeletalUploadGate.Observe(Frame);
		}

		// ── M2: the MCP FRAME SAFETY POINT ─────────────────────────────────────────────────────
		//
		// The task system has been waited, so this frame's ECS mutations and GPU submit are DONE: a
		// tool body may now create / destroy entities, enter play mode, load a `.mscene` or read the
		// frame back without racing anything. `LastRenderedSlot` is what `inspect.capture_frame` reads.
		McpControl.LastRenderedSlot = static_cast<std::size_t>(
			Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
		// M-F3: the performance tools name the frame they describe (`perf.capture_window` correlates the CPU
		// trace with the GPU pass timings of THIS frame, and a report stamped 0 would be unactionable).
		McpControl.CurrentFrameIndex = Frame;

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

		// ── M7 Phase 2: the AGENT BUS frame safety point ───────────────────────────────────────
		//
		// Same contract as the MCP pump above: this runs AFTER `Tasks->Wait(...)`, so the three-phase
		// pipeline owns the ECS and the terrain for the duration of the call and shares them with
		// nothing. The 100 sockets are drained by the IOCP threads; only the finished frames are handed
		// over here.
		if (bAgentBusServing)
		{
			Maho::FAgentBusFrameContext BusContext;
			BusContext.Tasks     = Tasks;
			BusContext.Pool      = Pool;
			BusContext.FrameSlot = static_cast<std::size_t>(Frame);
			// M-F2: the play clock goes IN (a `QueryState` reply and the telemetry document describe the
			// REAL host frame / play time), and the fixed-step latch comes BACK OUT (a `StepFrames` request
			// or a `CaptureSequenceReq` with `stepDt > 0` arms it for the frames that follow this pump).
			BusContext.PendingStepFrames  = BusPendingStepFrames;
			BusContext.FixedStepDt        = BusFixedStepDt;
			BusContext.ElapsedPlaySeconds = BusElapsedPlaySeconds;
			BusContext.CurrentFrameIndex  = Frame;
			// The host-side observer of the injected events: it does not re-publish anything (the plugin
			// already handed the snapshot to `IScriptBindingsService`); it is how the frame loop learns that
			// an injection happened, so it can hold that snapshot for one tick instead of erasing it.
			BusContext.InjectInputFn       = &AgentHostInjectInputThunk;
			BusContext.InjectInputUserData = &InjectSink;
			// M7 Phase 3: the ONE hook that lets the transport hand an offscreen capture to this host.
			// A host started without the pool keeps it null, and `CaptureViewReq` is then answered
			// `Unsupported` -- never a silently dropped request.
			if (SwarmCapturePool.IsInitialized())
			{
				BusContext.EnqueueCaptureFn       = &SwarmEnqueueCaptureThunk;
				BusContext.EnqueueCaptureUserData = &SwarmCapturePool;
			}
			AgentBusPumped += AgentBus->PumpFrame(BusContext);
			// Read the latch straight back: the pump may have armed (or extended) it, and the values also
			// stay correct when the pump returned early (an idle frame leaves the context untouched).
			BusPendingStepFrames  = BusContext.PendingStepFrames;
			BusFixedStepDt        = BusContext.FixedStepDt;
			BusElapsedPlaySeconds = BusContext.ElapsedPlaySeconds;
			++AgentBusPumpFrames;
			const double PumpMs = AgentBus->GetStats().LastPumpMs;
			AgentBusPumpMsTotal += PumpMs;
			AgentBusPumpMsMax = (std::max)(AgentBusPumpMsMax, PumpMs);
			AgentBusMaxSessions =
				(std::max)(AgentBusMaxSessions, AgentBus->GetStats().ActiveSessions);

			// M7 Phase 3: the deferred harvest. `Tasks->Wait` above guaranteed this frame's recording
			// finished; `IsFrameEpochComplete` is what tells us the GPU copy of an EARLIER frame is
			// done. No `WaitIdle`, no blocking readback -- the pixels go straight to a worker thread.
			if (SwarmCapturePool.IsInitialized())
			{
				SwarmCapturePool.Harvest(*RHI);
			}

			// `EngineShutdownReq`: the `Ok` reply was already queued by this very pump. The REQUEST flag is a
			// per-frame latch, so the two-frame grace has to be driven by a PERSISTENT one -- otherwise the
			// latch is forgotten the next frame, `RequestExit` is never reached, and the host keeps serving
			// a world every client believes it just shut down.
			if (BusContext.bExitRequested && !bBusExitArmed)
			{
				bBusExitArmed     = true;
				BusExitArmedFrame = Frame;
			}
			if (bBusExitArmed && Frame >= BusExitArmedFrame + KMcpExitGraceFrames)
			{
				Runtime.RequestExit();
			}

			// Launch the 100-connection matrix once the warm-up frames (the one-off PSO compile) are
			// behind us, so the measured throughput window is steady-state. Gated on `--test-agent-bus`:
			// the Phase 3 swarm shares the same listener, and launching the Phase 2 matrix next to it
			// would put TWO client populations on one bus.
			if (bTestAgentBus && !bAgentBusClientLaunched && Frame >= 2)
			{
				bAgentBusClientLaunched = true;
				AgentBusClientThread    = std::thread(
                    [AgentBusPort, &AgentBusReport, &bAgentBusAbort]()
                    { RunAgentBusMatrix(AgentBusPort, AgentBusReport, bAgentBusAbort); });
			}

			// `--test-swarm`: the steady-state baseline is taken AFTER three warm-up frames and BEFORE
			// the first agent connects, so the gate at the end measures the swarm and nothing else.
			if (bTestSwarm && !bSwarmClientLaunched && Frame >= 3)
			{
				bSwarmClientLaunched = true;
				SwarmBlockingBefore  = RHI->GetBlockingUploadCount();
				SwarmReadbacksBefore = RHI->GetReadbackCount();
				bSwarmBaselineTaken  = true;
				SwarmClientThread    = std::thread([AgentBusPort, SwarmTerrainResolution,
													  &SwarmReport, &bSwarmAbort]()
					{
						RunSwarmMatrix(AgentBusPort, SwarmTerrainResolution,
							KAgentBusTerrainWorldSize, SwarmReport, bSwarmAbort); });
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
					if (Timing.PassName == "SceneRenderer.DrawMeshes")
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

		if (Frame == 2)
		{
			// ── The EXACT stack assertion, once every producer has initialized ──────────────────────────
			//
			// `SurfaceCache` registers its relight feature from its own `Initialize` and `SceneRenderer`
			// calls that on the first HDR frame, so frame 2 is the first moment the expected list is
			// complete. Asserting the equality HERE (and not only after the loop) is what turns "the
			// highest-quality plugins are installed" into "the highest-quality features are RENDERING".
			Checks.Expect(Render->GetFeatureCount() == ExpectedFeatureCount(),
				"frame 2: the registered feature set is exactly the active stack (RenderKit.Setup + "
				"SceneRenderer + UIFeature + GPUDriven + one per installed producer + the HDR resolve)");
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

		// ── W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel on THIS device ──────────
		//
		// Frames 2..KGiVerifyFrame matter, and each step is the observable of one mechanism:
		//   * frame 2 arms the 3A HDR pipeline (the channel replaces ITS hemisphere ambient);
		//   * the SurfaceCache plugin, SceneRenderer and GPUDriven then register cards, relight them and
		//     publish the SH -- all of it on the ordinary frame path, no test-only shader;
		//   * the gate at `KGiVerifyFrame` asks the device what really happened.
		if (bTestSurfaceCacheGi && Frame == 2 && !bGiHdrArmed)
		{
			bGiHdrArmed = true;
			if (Kit != nullptr)
			{
				Kit->SetHdrPipelineEnabled(true);
			}
			Checks.Expect(Kit != nullptr && Kit->IsHdrPipelineEnabled(),
				"--test-surface-cache-gi: the 3A HDR pipeline was armed (the channel's host)");
		}
		if (bTestSurfaceCacheGi && Frame == KGiVerifyFrame && !bGiVerified)
		{
			bGiVerified = true;
			Maho::ISurfaceCacheService* const Cache = Maho::GetSurfaceCache();
			Checks.Expect(Cache != nullptr,
				"--test-surface-cache-gi: SurfaceCache.dll installed and answered GetSurfaceCache()");
			Checks.Expect(GPUDrivenService != nullptr,
				"--test-surface-cache-gi: IGPUDrivenService resolved anonymously");
			if (Cache != nullptr && GPUDrivenService != nullptr)
			{
				const Maho::FSurfaceCacheStats      CacheStats = Cache->GetStats();
				const Maho::FGPUDrivenSurfaceCacheGiStats GiStats =
					GPUDrivenService->GetSurfaceCacheGiStats();
				std::printf("[W0.2] device: cards=%u/%u uploaded=%llu relightPasses=%llu shEnergy=%.4f "
							"skyBakes=%llu variantCompiles=%u active=%d switch=%d\n",
					GiStats.CardCount, GiStats.ObjectCount,
					static_cast<unsigned long long>(CacheStats.UploadedCards),
					static_cast<unsigned long long>(CacheStats.RelightPasses),
					static_cast<double>(GiStats.SkyShEnergy),
					static_cast<unsigned long long>(CacheStats.SkyBakes), GiStats.VariantCompiles,
					GiStats.bActive ? 1 : 0, GiStats.bSwitch ? 1 : 0);
				Checks.Expect(CacheStats.UploadedCards > 0u,
					"--test-surface-cache-gi: the static G-Buffers of the scene's cards were uploaded");
				Checks.Expect(CacheStats.RelightPasses > 0u,
					"--test-surface-cache-gi: HARD: the time-sliced SurfaceCache relight recorded real passes "
					"on this device");
				Checks.Expect(GiStats.bSwitch,
					"--test-surface-cache-gi: the producer published the channel (the A/B switch is ON)");
				Checks.Expect(GiStats.CardCount > 0u && GiStats.ObjectCount > 0u,
					"--test-surface-cache-gi: the card table and the per-object CardLookup table are live");
				Checks.Expect(GiStats.SkyShEnergy > 0.0f,
					"--test-surface-cache-gi: HARD: the baked L2 sky SH carries energy (a real sky, not zeros)");
				// 3A: the CACHE's OWN sky cube + L2 SH bake. The cards take their ambient from THIS tensor
				// (`uSkyAmbient.w == 1` selects the L2 branch of `SurfaceCache.Relight`), so a run that only
				// published the CPU SH to `GPUDriven` would light the main view from a real sky while the
				// cards fell back to the flat hemisphere constant. `SkyBakes` is the service's own counter.
				Checks.Expect(CacheStats.SkyBakes > 0u,
					"--test-surface-cache-gi: HARD: `SurfaceCache::BakeSkyCubeAndSH` really baked (the cards' "
					"relight ambient is the L2 SH of the same dome, not the hemisphere fallback)");
				Checks.Expect(GiStats.VariantCompiles > 0u,
					"--test-surface-cache-gi: HARD: the `GD_SURFACE_CACHE_GI` fragment variant compiled through "
					"GLSL -> SPIR-V -> PSO on THIS device");
				Checks.Expect(GiStats.bActive,
					"--test-surface-cache-gi: HARD: the GI variant really recorded a frame (an interior / "
					"back-facing surface therefore shades from the card radiance + SH)");
				Checks.Expect(GiStats.ProbeInteriorIndirect.LengthSq() > 0.0f
						&& GiStats.ProbeOpenIndirect.LengthSq() > 0.0f,
					"--test-surface-cache-gi: HARD: the CPU twin of the SAME lookup reports non-zero indirect "
					"light at both the interior and the open probe point");
				Checks.Expect(RHI->GetValidationErrorCount() == 0u,
					"--test-surface-cache-gi: HARD: 0 Vulkan validation errors with the GI variant live");
				Checks.Expect(RHI->GetValidationWarningCount() == 0u,
					"--test-surface-cache-gi: HARD: 0 Vulkan validation warnings with the GI variant live");
			}
		}

		// ── Wave 2A / S1..S7: the virtual-shadow-map channel on THIS device ─────────────────────────
		//
		// Frames 2..KVsmVerifyFrame matter, and each step is the observable of one mechanism:
		//   * frame 2 arms the 3A HDR pipeline (the channel replaces ITS directional shadow) and publishes a
		//     sun plus TWO shadow-casting local lights -- a point lamp and a spot -- so the local half of the
		//     variant has something real to consume;
		//   * `SceneRenderer` then drives the clipmap, the page schedule, the physical raster and the
		//     publication on the ordinary frame path, with no test-only shader anywhere;
		//   * the gate at `KVsmVerifyFrame` asks the device what really happened.
		if (bTestVsm && Frame == 2 && !bVsmHdrArmed)
		{
			bVsmHdrArmed = true;
			if (Kit != nullptr)
			{
				Kit->SetHdrPipelineEnabled(true);
			}
			Checks.Expect(Kit != nullptr && Kit->IsHdrPipelineEnabled(),
				"--test-vsm: the 3A HDR pipeline was armed (the channel's host)");
			if (Mirror != nullptr)
			{
				// Two shadow casters over the host's own scene: a warm POINT lamp inside the geometry (six
				// cube faces) and a cool SPOT above it (one perspective face). Both carry `bCastShadow`, which
				// is the bit that makes `SceneRenderer` project them and the fragment stage multiply their
				// radiance by a virtual shadow factor.
				Maho::FRenderSceneEnvironment Environment = Mirror->GetEnvironment();
				Maho::FRenderSceneLight PointLamp{};
				PointLamp.Type        = 0u;
				PointLamp.Position    = Maho::FVec3{ 2.2f, 3.4f, 1.8f };
				PointLamp.Color       = Maho::FVec3{ 24.0f, 17.0f, 11.0f };
				PointLamp.Radius      = 5.0f;
				PointLamp.bCastShadow = true;
				Maho::FRenderSceneLight SpotLamp{};
				SpotLamp.Type         = 1u;
				SpotLamp.Position     = Maho::FVec3{ -2.4f, 4.6f, -1.6f };
				SpotLamp.Direction    = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
				SpotLamp.Color        = Maho::FVec3{ 9.0f, 14.0f, 26.0f };
				SpotLamp.Radius       = 6.0f;
				SpotLamp.CosOuterCone = 0.62f;
				SpotLamp.CosInnerCone = 0.90f;
				SpotLamp.bCastShadow  = true;
				Environment.Lights.push_back(PointLamp);
				Environment.Lights.push_back(SpotLamp);
				Mirror->SetEnvironment(Environment);
				Checks.Expect(Mirror->GetEnvironment().Lights.size() >= 2u,
					"--test-vsm: two shadow-casting LOCAL lights (a point lamp and a spot) were published");
			}
		}
		if (bTestVsm && !bVsmRasterSeen)
		{
			Maho::IVirtualShadowMapService* const RasterProbe = Maho::GetVirtualShadowMap();
			if (RasterProbe != nullptr && RasterProbe->IsInitialized()
				&& RasterProbe->GetStats().RenderedPages > 0u)
			{
				bVsmRasterSeen = true;
				VsmRasterPages = RasterProbe->GetStats().RenderedPages;
			}
		}
		if (bTestVsm && Frame == KVsmVerifyFrame && !bVsmVerified)
		{
			bVsmVerified = true;
			Maho::IVirtualShadowMapService* const Vsm = Maho::GetVirtualShadowMap();
			Checks.Expect(Vsm != nullptr,
				"--test-vsm: VirtualShadowMap.dll installed and answered GetVirtualShadowMap()");
			Checks.Expect(GPUDrivenService != nullptr,
				"--test-vsm: IGPUDrivenService resolved anonymously");
			if (Vsm != nullptr && GPUDrivenService != nullptr)
			{
				const Maho::FVsmStats Stats = Vsm->GetStats();
				const Maho::FVsmPageCacheStats CacheStats = Vsm->GetPageCacheStats();
				const Maho::FGPUDrivenVirtualShadowMapStats VsmStats =
					GPUDrivenService->GetVirtualShadowMapStats();
				std::printf("[W2A] device: initialized=%d gpu=%d projections=%u/%u levels=%u locals=%u "
							"marked=%u renderedFrame=%u renderedTotal=%u resident=%u | variantCompiles=%u "
							"active=%d switch=%d rays=%u steps=%u\n",
					Vsm->IsInitialized() ? 1 : 0, Vsm->IsGpuInitialized() ? 1 : 0,
					VsmStats.ProjectionCount, Vsm->GetProjectionCount(),
					VsmStats.ClipmapLevelCount, VsmStats.LocalShadowLightCount, Stats.MarkedPages,
					Stats.RenderedPages, CacheStats.RenderedPages, Vsm->GetResidentPageCount(),
					VsmStats.VariantCompiles, VsmStats.bActive ? 1 : 0, VsmStats.bSwitch ? 1 : 0,
					VsmStats.RayCount, VsmStats.NumSteps);
				Checks.Expect(Vsm->IsInitialized(),
					"--test-vsm: the mechanism initialized its pool / page table / pipelines");
				Checks.Expect(Vsm->IsGpuInitialized(),
					"--test-vsm: HARD: the GPU half is live (the page raster + the SMRT pipelines compiled)");
				Checks.Expect(Stats.ClipmapLevelCount == Maho::KVsmClipmapLevelCount,
					"--test-vsm: HARD: the directional light drives the full 17-level clipmap (no 400 m "
					"cascade truncation)");
				Checks.Expect(Stats.LocalLightCount >= 2u,
					"--test-vsm: HARD: BOTH shadow-casting local lights reached the projection table");
				Checks.Expect(Stats.MarkedPages > 0u,
					"--test-vsm: HARD: the scene's receivers marked virtual pages (the page-marking reference "
					"resolved them)");
				// The per-frame counter reads 0 once the S6 static cache answers every page (that IS the
				// mechanism working), so the gate reads the value LATCHED on the first rasterising frame.
				std::printf("[W2A]    first raster frame: %u page(s) drawn into the pool\n", VsmRasterPages);
				Checks.Expect(bVsmRasterSeen && VsmRasterPages > 0u,
					"--test-vsm: HARD: the physical page raster really wrote depth into the pool on this device");
				Checks.Expect(Vsm->GetResidentPageCount() > 0u,
					"--test-vsm: the page cache holds resident pages for this frame");
				Checks.Expect(VsmStats.bSwitch,
					"--test-vsm: the producer published the channel (the A/B switch is ON)");
				Checks.Expect(VsmStats.ClipmapLevelCount == Maho::KVsmClipmapLevelCount,
					"--test-vsm: the projection table GPUDriven consumes carries all 17 clipmap levels");
				Checks.Expect(VsmStats.LocalShadowLightCount >= 2u,
					"--test-vsm: the per-light projection lookup resolves BOTH local lights");
				Checks.Expect(VsmStats.VariantCompiles > 0u,
					"--test-vsm: HARD: the `GD_VIRTUAL_SHADOW_MAP` fragment variant compiled through "
					"GLSL -> SPIR-V -> PSO on THIS device");
				Checks.Expect(VsmStats.bActive,
					"--test-vsm: HARD: the VSM variant really recorded a frame (the sun samples the clipmap "
					"and each CastShadow local light is multiplied by its own shadow factor)");
				Checks.Expect(RHI->GetValidationErrorCount() == 0u,
					"--test-vsm: HARD: 0 Vulkan validation errors with the VSM variant live");
				Checks.Expect(RHI->GetValidationWarningCount() == 0u,
					"--test-vsm: HARD: 0 Vulkan validation warnings with the VSM variant live");
			}
		}

		// ── W0.3 / NM-06: the v3 page payload installed by the REAL streaming path ───────────────
		//
		// Frame 2 is the first frame `GPUDriven`'s page pool is guaranteed live. The check cooks a
		// multi-page asset, encodes the v3 payload, writes it through the VFS and registers it with
		// `RegisterStreamingNanoMesh`: the ROOT page is installed synchronously by that call, so the
		// counters prove the v3 decoder ran inside the plugin (not merely in the codec) without waiting
		// for GPU feedback.
		if (bTestNanoMeshV3 && Frame == 2 && !bNanoV3Verified)
		{
			bNanoV3Verified = true;
			if (Nano == nullptr || GPUDrivenService == nullptr || Vfs == nullptr)
			{
				Checks.Expect(false,
					"--test-nanomesh-v3: NanoMesh + GPUDriven + VFS are all installed");
			}
			else
			{
				// A 24x24 curved grid: 576 quads / 1152 triangles, several pages at 8 clusters per page.
				constexpr int KSide = 24;
				std::vector<Maho::FVec3>         Positions;
				std::vector<Maho::FVec3>         Normals;
				std::vector<Maho::FVec2>         Uvs;
				std::vector<std::uint32_t>       Indices;
				for (int Row = 0; Row <= KSide; ++Row)
				{
					for (int Column = 0; Column <= KSide; ++Column)
					{
						const float U = static_cast<float>(Column) / static_cast<float>(KSide);
						const float V = static_cast<float>(Row) / static_cast<float>(KSide);
						const float X = (U - 0.5f) * 4.0f;
						const float Z = (V - 0.5f) * 4.0f;
						const float Y = 0.35f * std::sin(U * 6.28318f) * std::cos(V * 6.28318f);
						Positions.push_back(Maho::FVec3{ X, Y, Z });
						Normals.push_back(Maho::FVec3{ 0.0f, 1.0f, 0.0f });
						Uvs.push_back(Maho::FVec2{ U, V });
					}
				}
				const std::uint32_t Stride = static_cast<std::uint32_t>(KSide + 1);
				for (int Row = 0; Row < KSide; ++Row)
				{
					for (int Column = 0; Column < KSide; ++Column)
					{
						const std::uint32_t A = static_cast<std::uint32_t>(Row) * Stride
							+ static_cast<std::uint32_t>(Column);
						const std::uint32_t B = A + 1u;
						const std::uint32_t C = A + Stride;
						const std::uint32_t D = C + 1u;
						Indices.push_back(A); Indices.push_back(C); Indices.push_back(B);
						Indices.push_back(B); Indices.push_back(C); Indices.push_back(D);
					}
				}

				Maho::FNanoMeshBuildInput Input;
				Input.DebugName = "AgentHost.V3Stream";
				Input.Positions = std::span<const Maho::FVec3>(Positions.data(), Positions.size());
				Input.Normals   = std::span<const Maho::FVec3>(Normals.data(), Normals.size());
				Input.UV0       = std::span<const Maho::FVec2>(Uvs.data(), Uvs.size());
				Input.Indices   = std::span<const std::uint32_t>(Indices.data(), Indices.size());
				Maho::FNanoMeshBuildOptions Options;
				Options.MaxLodLevels       = 4u;
				Options.MaxClustersPerPage = 8u;
				Maho::FNanoMeshAsset Cooked;
				const bool bCooked = Nano->BuildClusterHierarchy(Input, Options, Cooked)
					&& Cooked.IsValid();
				Checks.Expect(bCooked && Cooked.Pages.size() >= 2u,
					"--test-nanomesh-v3: the multi-page fixture cooked (>= 2 streaming pages)");
				if (bCooked && Cooked.Pages.size() >= 2u)
				{
					std::vector<std::byte> Payload;
					Checks.Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::EncodePayloadV3(Cooked, Payload)
							&& !Payload.empty(),
						"--test-nanomesh-v3: the asset encoded to a v3 payload");
					Maho::FNanoMeshAsset Flat;
					Checks.Expect(Maho::TAssetCodec<Maho::FNanoMeshAsset>::DecodeV3(
							   std::span<const std::byte>(Payload.data(), Payload.size()), Flat)
							&& Flat.IsValid(),
						"--test-nanomesh-v3: the payload decoded into the flat asset the pool registers");
					std::uint32_t V3Pages = 0u;
					for (const Maho::FNanoMeshPageDesc& Page : Flat.Pages)
					{
						V3Pages += (Page.PayloadVersion == 3u && Page.DiskBytes > 0u) ? 1u : 0u;
					}
					Checks.Expect(V3Pages == Flat.Pages.size() && V3Pages >= 2u,
						"--test-nanomesh-v3: HARD: every page descriptor declares version 3 + its DiskBytes");
					(void)Vfs->MountMemory("/w0v3", 10);
					const bool bWritten = Vfs->WriteFile("/w0v3/nanomesh_v3.nmpg",
						std::span<const std::byte>(Payload.data(), Payload.size()));
					Checks.Expect(bWritten,
						"--test-nanomesh-v3: the payload was written through the VFS (one file, page ranges)");
					if (bWritten)
					{
						const std::uint64_t DecodedBefore =
							GPUDrivenService->GetStreamingStats().V3PagesDecoded;
						const std::uint64_t SavedBefore =
							GPUDrivenService->GetStreamingStats().V3DiskBytesSaved;
						const Maho::FGPUDrivenNanoMeshHandle Handle =
							GPUDrivenService->RegisterStreamingNanoMesh(Flat, "/w0v3/nanomesh_v3.nmpg");
						Checks.Expect(Handle.IsValid(),
							"--test-nanomesh-v3: GPUDriven registered the paged asset for streaming");
						const Maho::FGPUDrivenStreamingStats Streaming =
							GPUDrivenService->GetStreamingStats();
						Checks.Expect(Streaming.V3PagesDecoded > DecodedBefore,
							"--test-nanomesh-v3: HARD: the plugin decoded a v3 page through "
							"DecodeNanoMeshPageV3 (V3PagesDecoded moved)");
						Checks.Expect(Streaming.V3DiskBytesSaved > SavedBefore,
							"--test-nanomesh-v3: HARD: V3DiskBytesSaved counted the bytes the compressed block "
							"did NOT read");
						std::printf("[W0.3] device stream: pages=%zu v3Decoded=%llu bytesSaved=%llu "
									"resident=%u total=%u\n",
							Flat.Pages.size(),
							static_cast<unsigned long long>(Streaming.V3PagesDecoded),
							static_cast<unsigned long long>(Streaming.V3DiskBytesSaved),
							Streaming.ResidentPages, Streaming.TotalPages);
						if (Handle.IsValid())
						{
							(void)GPUDrivenService->UnregisterNanoMesh(Handle);
						}
					}
				}
			}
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
		// unplugs `SceneRenderer` at frame 10 and replugs it at 15, so frame 11 would capture a frame with no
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

		// ── `--capture-out=<path>`: the deterministic "give me the finished picture" door ───────────
		//
		// Deliberately separate from `--test-capture`: that gate asserts the AI eye's whole contract
		// (decode round trip, colour histogram, VFS branch) on a FIXED early frame, while this one simply
		// writes the CONVERGED default highest-quality frame wherever the caller asked. It is what an
		// architect or a user runs to look at the product (`Saved/HighQualityDefaultPreview.png`).
		//
		// It also owns the DECAL A/B (see `FDecalABReport`): the two frames preceding this one are the
		// measurement pair, so a capture run states in its own log whether the deferred decal composite
		// changed the picture -- and says nothing when the frame carries no decal boxes.
		if (!CaptureOutPath.empty() && !bCaptureOutDone)
		{
			if (Frame == CaptureOutFrame)
			{
				bCaptureOutDone = true;
				std::filesystem::path Destination = PathFromUtf8(CaptureOutPath);
				if (Destination.is_relative())
				{
					// Relative paths resolve against the EXECUTABLE directory, exactly like every other
					// `Saved/...` artefact this host writes, so `--capture-out=Saved/X.png` works from any
					// working directory.
					if (Maho::IPaths* const Paths = Maho::GetPaths())
					{
						Destination = Paths->GetExecutableDir() / Destination;
					}
				}
				std::error_code ErrorCode;
				if (!Destination.parent_path().empty())
				{
					std::filesystem::create_directories(Destination.parent_path(), ErrorCode);
				}
				const std::size_t OutSlot = static_cast<std::size_t>(
					Adv.Slot % (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight()));
				const bool bWritten = Kit->CaptureFrameToPng(OutSlot, ToUtf8(Destination));
				Checks.Expect(bWritten, "--capture-out: RenderKit::CaptureFrameToPng wrote the PNG");
				if (bWritten)
				{
					std::printf("[capture] frame %llu -> %s\n",
						static_cast<unsigned long long>(Frame), ToUtf8(Destination).c_str());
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
		// The same rule for `--test-agent-bus`: 100 connections pipelining 5,000+ requests are paced by
		// the frame loop, so `--frames=30` must never cut the matrix off mid-flight.
		const bool bAgentBusStillRunning =
			bTestAgentBus && bAgentBusStarted && !AgentBusReport.bFinished.load();
		// And again for `--test-swarm`: 100 agents + 64 offscreen renders (4 per frame, harvested 2-3
		// frames later) must never be cut off by `--frames`; the 3000-frame grace above is the hard wall.
		const bool bSwarmStillRunning =
			bTestSwarm && bAgentBusServing && !SwarmReport.bFinished.load();
		// BOTH matrices are SELF-TERMINATING: when the harness's own last check has run, the host asks for a
		// graceful exit. Without this the documented `--headless --test-mcp` / `--headless --test-agent-bus`
		// invocations (no `--frames=N`) would keep rendering forever, because the frame budget below is only
		// a cap when one was actually requested.
		if (bTestMcp && bMcpFinished)
		{
			Runtime.RequestExit();
		}
		if (bTestAgentBus && AgentBusReport.bFinished.load())
		{
			Runtime.RequestExit();
		}
		if (Runtime.IsExitRequested())
		{
			break;
		}
		if (MaxFrames > 0 && Frame >= MaxFrames + 3000)
		{
			break; // the 3000-frame grace expired: never hang, even if the client is wedged
		}
		// The decal A/B's other half is the frame AFTER the reference one (see `EDecalABPhase`), so a
		// `--capture-out` run whose reference frame really carries decal boxes spends exactly one extra
		// frame on the measurement. A run with nothing to measure (and every ordinary run) keeps the
		// exact frame count `--frames=N` asked for.
		const std::uint64_t FrameBudget =
			MaxFrames + ((DecalABPhase == EDecalABPhase::Idle) ? 0u : 1u);
		if (MaxFrames > 0 && Frame >= FrameBudget && !bMcpStillRunning && !bAgentBusStillRunning
			&& !bSwarmStillRunning)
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

	// ── 3A: the DEFINITIVE quality-stack line (every channel has published by now) ─────────────────
	//
	// This is the one an architect or a user reads to confirm that the default frame really ran the whole
	// highest-quality stack: the GI switch is `SceneRenderer`'s live publication, the VSM line is the
	// mechanism's own `bSwitch`, and the two engine switches are the kit's.
	{
		Maho::IGPUDrivenService* const GiProbe = Maho::GetGPUDriven();
		const Maho::FGPUDrivenSurfaceCacheGiStats GiFinal =
			(GiProbe != nullptr) ? GiProbe->GetSurfaceCacheGiStats()
								 : Maho::FGPUDrivenSurfaceCacheGiStats{};
		Maho::IVirtualShadowMapService* const VsmProbe = Maho::GetVirtualShadowMap();
		const Maho::FGPUDrivenVirtualShadowMapStats VsmFinal =
			(GiProbe != nullptr) ? GiProbe->GetVirtualShadowMapStats()
								 : Maho::FGPUDrivenVirtualShadowMapStats{};
		std::printf("[QUALITY] active: HDR=%d SurfaceCacheGI=%d(cards=%u, variants=%u) VSM=%d(levels=%u, "
					"variants=%u) PostProcess=%d TAA=%d used=%d\n",
			Kit->IsHdrPipelineEnabled() ? 1 : 0, GiFinal.bActive ? 1 : 0, GiFinal.CardCount,
			GiFinal.VariantCompiles, (VsmProbe != nullptr) ? 1 : 0, VsmFinal.ClipmapLevelCount,
			VsmFinal.VariantCompiles, (Maho::GetPostProcess() != nullptr) ? 1 : 0,
			(Kit->IsHdrPipelineEnabled() && Kit->IsTaaEnabled()) ? 1 : 0,
			(Kit->IsHdrPipelineEnabled() && Kit->IsHdrUsingTaa()) ? 1 : 0);
	}

	// ── M7 Phase 2: join the 100-agent matrix, merge its checks, then stop the bus ───────────────
	//
	// The client thread keeps its OWN counters (100 worker threads plus the control phase), so the two
	// threads never increment one tracker concurrently; the merge happens strictly after the join.
	if (AgentBusClientThread.joinable())
	{
		bAgentBusAbort.store(true);
		AgentBusClientThread.join();
	}
	if (bTestAgentBus && AgentBus != nullptr)
	{
		Checks.Checks   += static_cast<int>(AgentBusReport.Checks.load());
		Checks.Failures += static_cast<int>(AgentBusReport.Failures.load());

		const Maho::FAgentBusStats BusStats = AgentBus->GetStats();
		AgentBusConflicts    = BusStats.TotalConflicts;
		AgentBusTerrainEdits = BusStats.TotalTerrainEdits;
		AgentBusEntityOps    = BusStats.TotalEntityOps;
		AgentBusUndoOps      = BusStats.TotalUndoOps;
		AgentBusParallelOps  = BusStats.TotalParallelOps;
		Checks.Expect(AgentBusReport.bFinished.load(),
			"--test-agent-bus: the whole 100-connection matrix ran to completion");
		Checks.Expect(AgentBusReport.UniqueSessions.load() == KAgentBusAgentCount,
			"--test-agent-bus: HARD: 100 concurrent long connections -> 100 unique session ids");
		Checks.Expect(AgentBusReport.bAllResponsesMatched,
			"--test-agent-bus: HARD: every request was answered exactly once (RequestId matched)");
		Checks.Expect(AgentBusReport.TotalRequests >= 5000u,
			"--test-agent-bus: HARD: the matrix completed at least 5,000 requests");
		Checks.Expect(AgentBusReport.CompletedOps.load() >= 5000u,
			"--test-agent-bus: HARD: at least 5,000 requests came back Ok");
		Checks.Expect(BusStats.TotalRequestsReceived >= 5000u
				&& BusStats.TotalRequestsCompleted >= 5000u,
			"--test-agent-bus: the server counted 5,000+ requests received AND completed");
		Checks.Expect(AgentBusPumped >= 5000u,
			"--test-agent-bus: PumpFrame() executed 5,000+ requests at the frame safety point");
		Checks.Expect(AgentBusMaxSessions >= static_cast<std::uint32_t>(KAgentBusAgentCount),
			"--test-agent-bus: ActiveSessions peaked at 100 (100 live agents, not a queue)");

		Checks.Expect(AgentBusReport.LeaseConflictCount == 1u && AgentBusReport.RejectedBrushCount == 1u,
			"--test-agent-bus: HARD: the exclusive lease refused both the rival lease AND its brush");
		Checks.Expect(AgentBusReport.OccOkCount == 1u && AgentBusReport.OccConflictCount == 1u,
			"--test-agent-bus: HARD: two concurrent same-revision overwrites -> exactly 1 Ok + 1 "
			"Conflict");
		Checks.Expect(BusStats.TotalConflicts >= 2u,
			"--test-agent-bus: the server counted the lease and OCC conflicts");
		Checks.Expect(BusStats.TotalParallelOps >= 3500u,
			"--test-agent-bus: 3,500+ operations fanned out through the parallel pipeline");
		Checks.Expect(BusStats.TotalTerrainEdits
				>= static_cast<std::uint64_t>(KAgentBusAgentCount) * KAgentBusBrushCount,
			"--test-agent-bus: 2,000+ terrain brushes were applied through the spatial buckets");
		Checks.Expect(BusStats.TotalEntityOps >= 1600u,
			"--test-agent-bus: 1,600+ entity operations went through the frame-safety-point commit");
		Checks.Expect(BusStats.TotalUndoOps >= static_cast<std::uint64_t>(KAgentBusUndoLastAgent),
			"--test-agent-bus: every AgentUndoReq rewound exactly one of THIS session's edits");
		Checks.Expect(BusStats.WorldEpoch > 0u, "--test-agent-bus: the world epoch advanced");

		// ── The overlapping reduction, measured on the WIRE and on the CPU height field itself.
		const float ExpectedCenter =
			KAgentBusCenterBaseline + static_cast<float>(KAgentBusCenterAgents * KAgentBusCenterBrushCount);
		Checks.Expect(std::fabs(AgentBusReport.FlattenedHeight - KAgentBusCenterBaseline) < 1.0e-3f,
			"--test-agent-bus: the centre rect started at exactly the flattened baseline");
		Checks.Expect(std::fabs(AgentBusReport.CenterHeightAfter - ExpectedCenter) < 1.0e-3f,
			"--test-agent-bus: HARD: 200 overlapping +1.0f brushes == baseline + 200.0f (zero lost)");
		{
			const std::span<const float> Heights = Terrain->GetHeightmap();
			const std::size_t CenterTexel =
				static_cast<std::size_t>(KAgentBusCenterOffset + KAgentBusCenterTexels / 2u);
			const std::size_t CenterIndex =
				CenterTexel * static_cast<std::size_t>(KAgentBusTerrainResolution) + CenterTexel;
			Checks.Expect(Heights.size() > CenterIndex
					&& std::fabs(Heights[CenterIndex] - ExpectedCenter) < 1.0e-3f,
				"--test-agent-bus: HARD: the CPU height field itself holds baseline + 200.0f at the "
				"centre texel");
		}

		// ── Per-agent undo isolation (measured by each agent before / after its own undo).
		Checks.Expect(AgentBusReport.bUndoIsolated,
			"--test-agent-bus: HARD: 10 per-agent undos rewound exactly their own region and moved "
			"NOTHING else");

		// ── The terrain's own counters prove the edits really landed in the height field.
		const Maho::FTerrainStats TerrainStats = Terrain->GetStats();
		Checks.Expect(TerrainStats.PartialEditCount >= 2200u,
			"--test-agent-bus: FTerrainStats::PartialEditCount counted 2,200+ partial edits");
		Checks.Expect(Terrain->HasPendingDirtyRegions(),
			"--test-agent-bus: the partial edits queued dirty rects for a future GPU upload");

		// ── Throughput (the pure 100-way pipelined window, measured on the wire).
		Checks.Expect(AgentBusReport.LoadRequests.load() >= 5000u,
			"--test-agent-bus: the pipelined load window carried 5,000+ requests");
		Checks.Expect(AgentBusReport.bThroughputOk,
			"--test-agent-bus: HARD: measured 100-way throughput >= 10,000 ops/s");

		// ── `StopServer()` must be graceful, bounded and idempotent.
		const auto StopBegin = std::chrono::steady_clock::now();
		AgentBus->StopServer();
		const auto StopEnd = std::chrono::steady_clock::now();
		AgentBusStopMs = std::chrono::duration<double, std::milli>(StopEnd - StopBegin).count();
		Checks.Expect(AgentBusStopMs < 100.0,
			"--test-agent-bus: StopServer() closed 100 sockets + the IOCP in < 100 ms");
		Checks.Expect(!AgentBus->IsRunning(), "--test-agent-bus: IsRunning() is false after StopServer()");
		Checks.Expect(AgentBus->GetBoundPort() == 0,
			"--test-agent-bus: the bound port was released");
		Checks.Expect(AgentBus->GetStats().ActiveSessions == 0u,
			"--test-agent-bus: every session was torn down (no orphan connection)");

		const auto SecondStopBegin = std::chrono::steady_clock::now();
		AgentBus->StopServer();
		const auto SecondStopEnd = std::chrono::steady_clock::now();
		Checks.Expect(std::chrono::duration<double, std::milli>(SecondStopEnd - SecondStopBegin).count()
				< 100.0,
			"--test-agent-bus: a second StopServer() is instantaneous (idempotent)");
		bAgentBusServing = false;
	}

	// ── M7 Phase 3: join the 100-agent swarm, then run the "zero stalls" gate ────────────────────
	//
	// Every number asserted here is measured on THIS run: the 64 PNGs are decoded with the engine's own
	// codec, the non-black count is a pixel census, the distinct-hash count proves the pool rendered
	// different viewpoints, and the two RHI counters prove nothing ever blocked the device.
	if (SwarmClientThread.joinable())
	{
		bSwarmAbort.store(true);
		SwarmClientThread.join();
	}
	if (bTestSwarm && bSwarmMode)
	{
		Checks.Checks   += static_cast<int>(SwarmReport.Checks.load());
		Checks.Failures += static_cast<int>(SwarmReport.Failures.load());

		Checks.Expect(SwarmReport.bFinished.load(),
			"--test-swarm: the whole 100-agent swarm ran to completion");
		Checks.Expect(SwarmReport.UniqueSessions.load() == static_cast<std::uint32_t>(KSwarmAgentCount),
			"--test-swarm: HARD: 100 concurrent long connections -> 100 unique session ids");
		Checks.Expect(SwarmReport.bAllRepliesMatched,
			"--test-swarm: HARD: every request was answered exactly once (no drop, no timeout, no "
			"deadlock)");
		Checks.Expect(SwarmReport.TerrainReplies.load() == static_cast<std::uint32_t>(KSwarmAgentCount),
			"--test-swarm: 100 terrain brushes landed through the spatial buckets");
		Checks.Expect(SwarmReport.EntityReplies.load() == static_cast<std::uint32_t>(KSwarmAgentCount),
			"--test-swarm: 100 entity batch creations went through the frame-safety-point commit");
		Checks.Expect(SwarmReport.CaptureReplies.load()
				== static_cast<std::uint32_t>(KSwarmCaptureAgents * KSwarmCapturesPerAgent),
			"--test-swarm: HARD: all 64 asynchronous capture requests came back Ok");
		Checks.Expect(SwarmReport.CaptureFailures.load() == 0u,
			"--test-swarm: no capture reply was malformed");

		// ── Decode every PNG, count non-black pixels, hash the pixels ───────────────────────────
		const Maho::IStandardAssetCodecService* Codecs = Maho::GetStandardAssetCodecs();
		Checks.Expect(Codecs != nullptr,
			"--test-swarm: the standard asset codec service is live for the pixel validation");
		std::uint32_t                         Decoded     = 0;
		std::uint32_t                         NonBlack    = 0;
		std::uint32_t                         MagicOk     = 0;
		std::unordered_set<std::uint64_t>     PixelHashes;
		std::vector<FSwarmCaptureArtifact>    Captures;
		{
			const std::lock_guard<std::mutex> Guard(SwarmReport.CaptureMutex);
			Captures = SwarmReport.Captures;
		}
		for (const FSwarmCaptureArtifact& Artifact : Captures)
		{
			static constexpr std::uint8_t KPngMagic[8] = { 0x89u, 0x50u, 0x4Eu, 0x47u,
				0x0Du, 0x0Au, 0x1Au, 0x0Au };
			bool bMagic = Artifact.Data.size() >= 8u;
			for (std::size_t Index = 0; bMagic && Index < 8u; ++Index)
			{
				bMagic = (std::to_integer<std::uint8_t>(Artifact.Data[Index]) == KPngMagic[Index]);
			}
			if (bMagic)
			{
				++MagicOk;
			}
			if (Codecs == nullptr)
			{
				continue;
			}
			std::uint32_t          Width  = 0;
			std::uint32_t          Height = 0;
			std::vector<std::byte> Rgba;
			if (!Codecs->DecodeImageBytes(Artifact.Data, Width, Height, Rgba))
			{
				continue;
			}
			if (Width != Artifact.Width || Height != Artifact.Height
				|| Rgba.size() != static_cast<std::size_t>(Width) * Height * 4u)
			{
				continue;
			}
			++Decoded;
			std::uint32_t        Lit = 0;
			std::uint64_t        Hash = 1469598103934665603ull;
			for (std::size_t Index = 0; Index + 3u < Rgba.size(); Index += 4u)
			{
				const auto R = std::to_integer<std::uint8_t>(Rgba[Index]);
				const auto G = std::to_integer<std::uint8_t>(Rgba[Index + 1u]);
				const auto B = std::to_integer<std::uint8_t>(Rgba[Index + 2u]);
				if (R > 8u || G > 8u || B > 8u)
				{
					++Lit;
				}
				Hash ^= static_cast<std::uint64_t>(R) | (static_cast<std::uint64_t>(G) << 8u)
					| (static_cast<std::uint64_t>(B) << 16u)
					| (static_cast<std::uint64_t>(std::to_integer<std::uint8_t>(Rgba[Index + 3u])) << 24u);
				Hash *= 1099511628211ull;
			}
			if (Lit > 1000u)
			{
				++NonBlack;
			}
			PixelHashes.insert(Hash);
		}
		Checks.Expect(MagicOk == static_cast<std::uint32_t>(Captures.size())
				&& !Captures.empty(),
			"--test-swarm: HARD: every capture reply starts with the PNG magic 89 50 4E 47 0D 0A 1A 0A");
		Checks.Expect(Decoded == static_cast<std::uint32_t>(Captures.size()) && Decoded >= 64u,
			"--test-swarm: HARD: all 64 PNGs decoded through StandardAssets->DecodeImageBytes at the "
			"requested extent");
		Checks.Expect(NonBlack == static_cast<std::uint32_t>(Captures.size()),
			"--test-swarm: HARD: every rendered view has more than 1000 lit pixels (not a black frame)");
		Checks.Expect(PixelHashes.size() >= 8u,
			"--test-swarm: HARD: the 64 views produced many DISTINCT pixel hashes (the pool really "
			"rendered each requested camera)");

		// ── The steady-state gate: 0 blocking uploads, 0 blocking readbacks, 0 validation ───────
		const std::uint64_t BlockingAfter  = RHI->GetBlockingUploadCount();
		const std::uint64_t ReadbacksAfter = RHI->GetReadbackCount();
		Checks.Expect(bSwarmBaselineTaken,
			"--test-swarm: the steady-state baseline was taken after the warm-up frames");
		Checks.Expect(BlockingAfter == SwarmBlockingBefore,
			"--test-swarm: HARD: 0 blocking uploads during the whole swarm (GetBlockingUploadCount "
			"did not move)");
		Checks.Expect(ReadbacksAfter == SwarmReadbacksBefore,
			"--test-swarm: HARD: 0 blocking readbacks during the whole swarm (GetReadbackCount did not "
			"move)");
		Checks.Expect(RHI->GetValidationErrorCount() == 0u,
			"--test-swarm: HARD: 0 Vulkan validation errors");
		Checks.Expect(RHI->GetValidationWarningCount() == 0u,
			"--test-swarm: HARD: 0 Vulkan validation warnings");

		const Maho::FTerrainStats TerrainStats = Terrain->GetStats();
		SwarmDirtyPasses = TerrainStats.DirtyUploadPasses;
		Checks.Expect(TerrainStats.DirtyUploadPasses >= 1u,
			"--test-swarm: the terrain's dirty rects were uploaded through the non-blocking path");
		Checks.Expect(!Terrain->HasPendingDirtyRegions(),
			"--test-swarm: every dirty region of the swarm was drained (no stranded upload)");
		Checks.Expect(TerrainStats.PartialEditCount >= static_cast<std::uint64_t>(KSwarmAgentCount),
			"--test-swarm: FTerrainStats::PartialEditCount counted the swarm's partial edits");

		const MahoAgentHostSwarm::FAsyncCapturePoolStats PoolStats = SwarmCapturePool.GetStats();
		SwarmPoolSnapshot  = PoolStats;
		SwarmBlockingDelta = (BlockingAfter >= SwarmBlockingBefore)
			? (BlockingAfter - SwarmBlockingBefore)
			: 0u;
		SwarmReadbackDelta = (ReadbacksAfter >= SwarmReadbacksBefore)
			? (ReadbacksAfter - SwarmReadbacksBefore)
			: 0u;
		Checks.Expect(PoolStats.CapturesRendered >= static_cast<std::uint64_t>(KSwarmCaptureAgents
				* KSwarmCapturesPerAgent),
			"--test-swarm: the pool rendered every queued capture into its own offscreen slot");
		Checks.Expect(PoolStats.PngEncodes >= static_cast<std::uint64_t>(KSwarmCaptureAgents
				* KSwarmCapturesPerAgent),
			"--test-swarm: every capture was PNG-encoded on a worker thread");
		Checks.Expect(PoolStats.RequestsRejected == 0u,
			"--test-swarm: the capture queue never hit its backpressure limit");
		Checks.Expect(SwarmCapturePool.GetInFlightCount() == 0u,
			"--test-swarm: no capture was left in flight at the end of the run");

		// ── Graceful shutdown: drain the encoders BEFORE stopping the bus (zero UAF) ───────────
		Checks.Expect(SwarmCapturePool.WaitForPendingEncodes(20000),
			"--test-swarm: every dispatched PNG encode finished before the bus was stopped");
		const auto SwarmStopBegin = std::chrono::steady_clock::now();
		AgentBus->StopServer();
		const auto SwarmStopEnd = std::chrono::steady_clock::now();
		SwarmStopMs = std::chrono::duration<double, std::milli>(SwarmStopEnd - SwarmStopBegin).count();
		bAgentBusServing = false;
		bSwarmBusServing = false;
		Checks.Expect(SwarmStopMs < 100.0,
			"--test-swarm: StopServer() closed 100 sockets + the IOCP in < 100 ms");
		Checks.Expect(!AgentBus->IsRunning(), "--test-swarm: IsRunning() is false after StopServer()");
		Checks.Expect(AgentBus->GetStats().ActiveSessions == 0u,
			"--test-swarm: every session was torn down (no orphan connection)");
	}

	// ── A `--bus-port` / `--terrain-world` run that was NOT the internal matrix: drain the encoders and
	// close the listener here. `--test-swarm` already did it above (and cleared the flag).
	if (bSwarmBusServing && AgentBus != nullptr)
	{
		Checks.Expect(SwarmCapturePool.WaitForPendingEncodes(20000),
			"--bus-port: every dispatched PNG encode finished before the bus was stopped");
		const auto BusStopBegin = std::chrono::steady_clock::now();
		AgentBus->StopServer();
		const auto BusStopEnd = std::chrono::steady_clock::now();
		SwarmStopMs = std::chrono::duration<double, std::milli>(BusStopEnd - BusStopBegin).count();
		bAgentBusServing = false;
		bSwarmBusServing = false;
		Checks.Expect(!AgentBus->IsRunning(), "--bus-port: the listener stopped cleanly");
		Checks.Expect(SwarmStopMs < 100.0, "--bus-port: StopServer() returned in < 100 ms");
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
		Checks.Expect(McpReport.ToolCount == 38,
			"MCP: tools/list advertised exactly 38 tools over the wire (8 groups)");
		Checks.Expect(McpReport.ResourceCount == 8,
			"MCP: resources/list advertised exactly eight resources");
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

		// The 34th tool: `engine.shutdown` writes the HOST's exit flag and nothing else. Exercised on a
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
			const bool bClassicTrace  = Json.find("SceneRenderer.DrawMeshes") != std::string::npos;
			Checks.Expect(bExpectGPUDriven ? bGPUDrawnTrace : bClassicTrace,
				bExpectGPUDriven
					? "trace contains the RDG 3D node GPUDriven.Draw.0 (the default NanoMesh + multi-draw "
					  "pipeline)"
					: "trace contains the RDG 3D node SceneRenderer.DrawMeshes (the classic fallback)");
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
			// `SceneRenderer.DrawMeshes` on the fallback) since the previous UI span.
			const FSpanOrderResult Order = AnalyzeSpanOrder(Json);
			Checks.Expect(Order.MeshSpans > 0 && Order.UiSpans > 0,
				"HARD ORDER: both the 3D pass and the UI pass were recorded");
			Checks.Expect(static_cast<std::uint64_t>(Order.UiSpans) * 2u >= FrameCount,
				"HARD ORDER: at least half of the run's frames carry both passes (order observable)");

			// A UI span with NO preceding 3D span is only ever legitimate when the 3D pass did not exist
			// that frame at all -- which is exactly what `--test-hotreload` creates while `SceneRenderer`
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
					"HARD ORDER: the 3D pass (GPUDriven.Draw.0 / SceneRenderer.DrawMeshes) starts strictly "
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

	// ── Wave A + Wave B: the multi-viewpoint benchmark capture, then the world's own check replay ─
	//
	// This happens BEFORE the teardown on purpose: the renderer, the kit, the physics world and the
	// ECS container are all still alive, so a capture can render real frames at each pose.
	if (bWorldLoaded)
	{
		if (!CaptureShotsDir.empty())
		{
			std::string CaptureError;
			(void)WorldMode.CaptureBenchmarks(&CaptureError);
			if (!CaptureError.empty())
			{
				std::fprintf(stderr, "[AgentHost] benchmark capture: %s\n", CaptureError.c_str());
			}
		}
		WorldMode.Finalize();
		for (const MahoAgentHostWorld::FWorldCheck& WorldCheck : WorldMode.GetChecks())
		{
			Checks.Expect(WorldCheck.bPassed, WorldCheck.Label.c_str());
		}
	}

	// ── Frame-loop assertions ─────────────────────────────────────────────────────────────────────
	Checks.Expect(FrameCount > 0, "the frame loop executed at least one frame");

	// ── P0 route-A / R16: the steady-state frame path cost ZERO blocking uploads ──────────────────
	//
	// Asserted HERE, after the loop, because the counter is sampled once per frame and the last frame's
	// delta only exists once the loop is over. The window opened after the character's GPU skinning
	// context was registered (its ONE `GpuOnly` source upload is a load-time cost), and the ONLY frames
	// subtracted from the delta are the ones the gate itself DECLARED as a mesh-topology change (hide /
	// show -> `GPUDriven` re-registers the mesh range and re-uploads its range table). Every other frame
	// -- including every frame whose pose really moved -- must contribute nothing, which is exactly the
	// claim "GPU compute skinning + `GPUDriven.PackSkinnedPool`, never a per-frame CPU LBS + staged
	// vertex upload".
	if (bAnySkeletalGate)
	{
		const bool bSampled = SkeletalUploadGate.GetSteadyFrameCount() > 0u;
		const bool bNoStagedUploads = SkeletalUploadGate.GetSteadyStateDelta() == 0u
			&& SkeletalUploadGate.GetMaxFrameDelta() == 0u;
		if (bTestSkeletal)
		{
			Checks.Expect(bSampled,
				"--test-skeletal: R16 -- the steady-state window really sampled at least one frame");
			Checks.Expect(bNoStagedUploads,
				"--test-skeletal: R16 -- HARD: NO blocking upload on any steady-state frame (the "
				"character's pose is produced by GPU compute skinning + `GPUDriven.PackSkinnedPool`, not "
				"by a per-frame CPU LBS + staged vertex upload)");
		}
		if (bTestCharacter)
		{
			Checks.Expect(bSampled,
				"--test-character: R16 -- the steady-state window really sampled at least one frame");
			Checks.Expect(bNoStagedUploads,
				"--test-character: R16 -- HARD: NO blocking upload on any steady-state frame, including "
				"the frames whose pose really moved (GPU compute skinning + `GPUDriven.PackSkinnedPool`)");
		}
		if (bTestCharacterLua)
		{
			Checks.Expect(bSampled,
				"--test-character-lua: R16 -- the steady-state window really sampled at least one frame");
			Checks.Expect(bNoStagedUploads,
				"--test-character-lua: R16 -- HARD: NO blocking upload on any steady-state frame (the "
				"script moves the capsule, the GPU computes the pose)");
		}
		if (bTestFactoryCharacter)
		{
			Checks.Expect(bSampled,
				"--test-factory-character: R16 -- the steady-state window really sampled at least one "
				"frame of the 30-frame run");
			Checks.Expect(bNoStagedUploads,
				"--test-factory-character: R16 -- HARD: NO blocking upload on any steady-state frame of "
				"the converted level's run (the pose is computed on the GPU and packed by "
				"`GPUDriven.PackSkinnedPool`, never staged per frame)");
		}
	}
	// ── Wave C2b / §17.2: a gate whose window was never reached must not PASS by omission ─────────
	//
	// The F4/F6 block only runs on its two frames, so a `--frames` budget that ended too early would
	// leave the whole A/B unmeasured while every assertion in the run still reported green. These two
	// rows close that door: the run must have reached the last graded frame, and both PNGs must exist.
	if (bTestFactoryCharacter)
	{
		Checks.Expect(bFactoryCharacterReady && FrameCount >= KFactoryLastGradedFrame,
			"--test-factory-character: the run reached its last graded frame (§17.3's invocation passes "
			"--frames=30; the A/B lands on 26/27)");
		Checks.Expect(!FactoryVisiblePng.empty() && !FactoryHiddenPng.empty(),
			"--test-factory-character: Saved/FactoryCharacterVisible.png + FactoryCharacterHidden.png both "
			"exist at the end of the run");
	}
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
	// the DEFAULT `NanoMesh + GPUDriven` pipeline, and `SceneRenderer.DrawMeshes` on the classic fallback
	// (`r.GPUDriven.Instances = 0` / `MAHO_GPU_DRIVEN=0`, or no `GPUDriven.dll`). Asserting only the
	// classic name is what this host used to do, which made "the plugin owns the frame" a silent pass.
	Checks.Expect(bSawMeshPassTiming,
		"B4: the timings contain the frame's 3D pass (GPUDriven.Draw.0 by default, or "
		"SceneRenderer.DrawMeshes on the classic fallback)");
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
				"A/B fallback: the plugin drew nothing and was handed no instance -- SceneRenderer's own "
				"pass owns the frame");
			Checks.Expect(Kit != nullptr && Kit->GetMeshNanoAsset(0) != nullptr,
				"A/B fallback: the Cluster-LOD assets are still cooked (the switch changes the DRAW, not "
				"the asset chain)");
		}
	}

	if (bTestHotReload)
	{
		Checks.Expect(bHotReloadVerified && ReloadCount >= 2,
			"--test-hotreload unplugged and re-plugged SceneRenderer live");
		Checks.Expect(Render->GetFeatureCount() == ExpectedFeatureCount(),
			"RenderKit, SceneRenderer and UIFeature are all registered after the hot reload (plus every "
			"optional producer feature the active stack installed)");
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
	// How many features `RenderKit` itself owns at this instant (`Setup` always, plus the HDR resolve when
	// the 3A pipeline is on). Snapshot is taken BEFORE `Kit->Shutdown()` because the switch resets with it.
	const std::size_t KitOwnedFeatureCount = Kit->IsHdrPipelineEnabled() ? 2u : 1u;
	// The swarm feature is the HOST's own and is unregistered by this teardown too, so it is a second
	// expected delta: without it the survivors were compared against a count that still contained a
	// feature already gone (`FinalFeatureCount - KitOwnedFeatureCount` was one too high).
	const std::size_t SwarmOwnedFeatureCount = bSwarmFeatureRegistered ? 1u : 0u;

	// Every extent is snapshotted BEFORE the modules are unloaded: reading it through `Kit` / `RHI` /
	// `Platform` after `Runtime.Shutdown()` would dereference an unmapped DLL.
	const Maho::FRHIExtent2D FinalWindowExtent{ Platform->GetWidth(), Platform->GetHeight() };
	const Maho::FRHIExtent2D FinalSwapchainExtent = RHI->GetSwapchainExtent();
	const Maho::FRHIExtent2D FinalRenderExtent    = Kit->GetRenderExtent();
	(void)FinalAssetCount;

	Checks.Expect(UI->UnregisterView(KGameHudViewId), "the host unregistered its Game HUD view");
	Checks.Expect(UI->GetViewCount() == 0, "the UI registry is empty at shutdown");

	// ── Gap5: the IMPORTED WORLD's GPU textures belong to the DEVICE, and the importer is their owner ────
	//
	// `ProjectImporter::LoadTextures` uploads one texture per referenced material map through
	// `IRenderKitService::CreateTextureFromRgba8` (582 of them on the converted factory). Nothing else in the
	// engine owns those handles -- they are neither asset mirrors nor a feature's resources -- so they may
	// only be returned by the object that created them, and only while the device is alive. The importer's
	// own module shutdown also calls `ReleaseWorld`, but that runs during `Runtime.Shutdown()`, i.e. AFTER
	// `IRHI::ShutdownDevice()` has already reclaimed the survivors as leaked handles. Releasing HERE (last
	// frame drawn, `RenderKit` still initialized, `RHI` still up) is the correct moment; the idle wait is what
	// makes it legal, because a submitted command list may still be sampling them.
	if (bWorldLoaded)
	{
		RHI->WaitIdle();
		WorldMode.ReleaseImportedWorld();
		Checks.Expect(Kit->GetOwnedExternalTextureCount() == 0,
			"the imported world returned every GPU texture it uploaded to the render kit (0 left)");
	}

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
	// Gap5: the kit's `CreateTextureFromRgba8` registry is the BACKSTOP for a caller that forgot to release.
	// It must be empty here for two independent reasons: the world branch above already returned its 582, and
	// `Shutdown` destroyed whatever else was left (after `RHI->WaitIdle`, never while a frame is in flight).
	Checks.Expect(Kit->GetOwnedExternalTextureCount() == 0,
		"RenderKit::Shutdown left no external texture alive for the device to reclaim");

	// M7 Phase 3: the swarm feature's passes read the pool's own textures, so the feature leaves the
	// renderer FIRST; only then may the pool destroy those textures (and only after the device is idle).
	if (bSwarmFeatureRegistered)
	{
		Checks.Expect(Render->UnregisterFeature(&SwarmFeature),
			"swarm: FSwarmWorldRenderFeature unregistered cleanly");
		bSwarmFeatureRegistered = false;
	}
	if (SwarmCapturePool.IsInitialized())
	{
		RHI->WaitIdle();
		SwarmCapturePool.Shutdown(*RHI);
		Checks.Expect(!SwarmCapturePool.IsInitialized(),
			"swarm: FAsyncCapturePool released every offscreen colour/depth target and readback buffer");
	}
	// The terrain GPU half was created on the LIVE device, so it must be released while that device is
	// still alive: `Terrain.dll`'s own module shutdown runs AFTER `IRHI::ShutdownDevice()`, and a
	// `DestroyTexture` against a torn-down device is a real crash, not a leak report.
	if (bSwarmTerrainReady && Terrain != nullptr)
	{
		Terrain->ReleaseResources();
		bSwarmTerrainReady = false;
		Checks.Expect(!Terrain->IsGpuReady(),
			"swarm: ITerrainService::ReleaseResources released the GPU half before the device");
	}
	// RenderKit's own features left with `Kit->Shutdown()`, so the survivors are exactly the ones this host
	// never owned (SceneRenderer, UIFeature, GPUDriven and the optional producers). Gated on the swarm being
	// mounted so a default run keeps its exact check list (and its exact check count).
	if (bSwarmMounted)
	{
		Checks.Expect(Render->GetFeatureCount()
				== FinalFeatureCount - KitOwnedFeatureCount - SwarmOwnedFeatureCount,
			"swarm: only the host's own features remain after the RenderKit features left");
	}

	Render->Shutdown();
	Checks.Expect(!Render->IsInitialized(), "renderer shut down");

	// ── Gap5: the Material service is the last owner of 7 device handles ─────────────────────────────────
	//
	// `Material->Initialize()` (Stage 4 above) created a 3-deep `MaterialParamSSBO` ring (3 x 25600 B) plus
	// the four 1x1 default textures, and nothing used to release them before `IRHI::ShutdownDevice()`: the
	// module's own `Shutdown` runs after the device is gone, where `FMaterialParamBuffer::Shutdown` is handed
	// a null `IRHI` and can only DROP the handles -- so the device reclaimed them as "7 leaked GPU resource
	// handle(s) still alive [buf 25600 ...] [tex 1x1 ...]". The service binds the RHI (not the renderer), so
	// this call is legal exactly here: after `Render->Shutdown()` (nothing can record a draw that references
	// the ring any more) and before the device teardown. A second call from the module uninstall is a no-op
	// because this one already reset the service's own state.
	Material->Shutdown();
	Checks.Expect(!Material->IsGpuReady(),
		"IMaterialService::Shutdown released the MaterialParamSSBO ring + the 4 default textures");

	RHI->WaitIdle();
	RHI->ShutdownDevice();

	// The script-owned state is dropped BEFORE the modules whose code it can reach.
	if (bScriptEnabled)
	{
		Checks.Expect(Script->ReleaseModule(ActorScript),
			"the Lua behaviour module was released before the backend unloaded");
	}
	Script->UnregisterNativeModule("Game");
	// M-F2: the `ScriptBindings` surface is the OTHER owner of native functions here, and it only exists in
	// `--bus-port` mode (it is uninstalled with the rest of the modules a few lines below, which is what
	// `UnbindAll()` in its own `Shutdown` guarantees). Every other mode compares against 0, exactly as before.
	Checks.Expect(Script->GetNativeFunctionCount() == BindingsFunctionCount,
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

	// The world half of the summary line is APPENDED (and is empty for a default run, so the frozen
	// default line stays byte-identical).
	std::string WorldSummary;
	if (bWorldLoaded)
	{
		const MahoAgentHostWorld::FWorldStats& WorldStats = WorldMode.GetStats();
		char WorldLine[768] = {};
		std::snprintf(WorldLine, sizeof(WorldLine),
			" world=%s play=%d hdr=%d worldMeshes=%u worldTextures=%u worldMaterials=%u "
			"worldInstances=%u worldLights=%u envLights=%u playerStarts=%u benchmarkCameras=%u "
			"physicsMeshes=%u physicsTris=%llu beacons=%u beaconsActivated=%u cells=%u activeCells=%u "
			"worldCaptures=%zu worldHud=%d",
			WorldMode.GetManifest().WorldName.c_str(), bWorldPlayMode ? 1 : 0,
			WorldStats.bHdrEnabled ? 1 : 0, static_cast<unsigned>(WorldStats.MeshAssetCount),
			static_cast<unsigned>(WorldStats.TextureCount),
			static_cast<unsigned>(WorldStats.MaterialCount),
			static_cast<unsigned>(WorldStats.InstanceCount),
			static_cast<unsigned>(WorldStats.LightCount),
			static_cast<unsigned>(WorldStats.EnvironmentLights),
			static_cast<unsigned>(WorldStats.PlayerStartCount),
			static_cast<unsigned>(WorldStats.BenchmarkCameraCount),
			static_cast<unsigned>(WorldStats.PhysicsMeshCount),
			static_cast<unsigned long long>(WorldStats.PhysicsTriangleCount),
			static_cast<unsigned>(WorldStats.BeaconCount),
			static_cast<unsigned>(WorldStats.ActivatedBeacons),
			static_cast<unsigned>(WorldStats.RegisteredCells),
			static_cast<unsigned>(WorldStats.ActiveCells), WorldMode.GetCapturedImageCount(),
			WorldMode.GetLastHudText().empty() ? 0 : 1);
		WorldSummary = WorldLine;
	}

	PrintHostDiagnostic(bStdoutIsProtocol,
		"[AgentHost] level=%s mode=%s frames=%llu objects=%d features=%zu "
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d reloads=%llu "
				"primitives=%llu traceEvents=%zu scriptTicks=%llu scriptY=%.3f scriptMaxDev=%.3f "
				"capture=%ux%u captureColors=%zu captureNonBlack=%zu captureOverBackdrop=%zu "
				"mcpTools=%zu mcpResources=%zu mcpRequests=%d mcpPumped=%llu mcpStopMs=%.3f "
				"mcpMode=%s mcpPort=%u captureFrames=%llu emptyScene=%d "
				"busRequests=%llu busReceived=%llu busPumped=%llu busSessions=%u busPumpPeak=%u "
				"busOpsPerSec=%.0f busElapsedMs=%.1f busStopMs=%.3f busCenter=%.3f busUndo=%d "
				"busConflicts=%llu busPort=%u busLoadOpsPerSec=%.0f busLoadMs=%.1f "
				"busTerrainEdits=%llu busEntityOps=%llu busUndoOps=%llu busParallelOps=%llu "
				"busPumpFrames=%llu busPumpMsTotal=%.1f busPumpMsMax=%.2f "
				"window=%ux%u swapchain=%ux%u renderTarget=%ux%u "
				"swarmTerrainRes=%u swarmBudget=%u swarmAgents=%u swarmCaptures=%u "
				"swarmPng=%llu swarmRendered=%llu swarmMaxInFlight=%u swarmMaxQueue=%u "
				"swarmBlockingDelta=%llu swarmReadbackDelta=%llu swarmDirtyPasses=%llu "
				"swarmStopMs=%.3f swarmFeature=%d%s\n",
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
		static_cast<unsigned long long>(AgentBusReport.TotalRequests),
		static_cast<unsigned long long>(AgentBusReport.RequestsReceived.load()),
		static_cast<unsigned long long>(AgentBusPumped), AgentBusReport.UniqueSessions.load(),
		AgentBusMaxSessions, AgentBusReport.ThroughputOpsPerSec, AgentBusReport.ClientElapsedMs,
		AgentBusStopMs, static_cast<double>(AgentBusReport.CenterHeightAfter),
		AgentBusReport.bUndoIsolated ? 1 : 0,
		static_cast<unsigned long long>(AgentBusConflicts),
		static_cast<unsigned>(AgentBusPort),
		AgentBusReport.LoadOpsPerSec, AgentBusReport.LoadWindowMs,
		static_cast<unsigned long long>(AgentBusTerrainEdits),
		static_cast<unsigned long long>(AgentBusEntityOps),
		static_cast<unsigned long long>(AgentBusUndoOps),
		static_cast<unsigned long long>(AgentBusParallelOps),
		static_cast<unsigned long long>(AgentBusPumpFrames), AgentBusPumpMsTotal, AgentBusPumpMsMax,
		FinalWindowExtent.Width, FinalWindowExtent.Height,
		FinalSwapchainExtent.Width, FinalSwapchainExtent.Height, FinalRenderExtent.Width,
		FinalRenderExtent.Height,
		static_cast<unsigned>(SwarmTerrainResolution), static_cast<unsigned>(SwarmCaptureBudget),
		static_cast<unsigned>(SwarmReport.UniqueSessions.load()),
		static_cast<unsigned>(SwarmReport.CaptureReplies.load()),
		static_cast<unsigned long long>(SwarmPoolSnapshot.PngEncodes),
		static_cast<unsigned long long>(SwarmPoolSnapshot.CapturesRendered),
		static_cast<unsigned>(SwarmPoolSnapshot.MaxInFlight),
		static_cast<unsigned>(SwarmPoolSnapshot.MaxQueueDepth),
		static_cast<unsigned long long>(SwarmBlockingDelta),
		static_cast<unsigned long long>(SwarmReadbackDelta),
		static_cast<unsigned long long>(SwarmDirtyPasses),
		SwarmStopMs, bSwarmFeatureRegistered ? 1 : 0, WorldSummary.c_str());
	return (Checks.Failures == 0) ? 0 : 1;
}
