/// @file
/// @brief MahoAgentHost serves MCP and MASP, interactive worlds and headless captures.
///
/// Runtime options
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
///   - `--width=<W> --height=<H>`: overrides the window / target extent of any mode.
///
/// The DECAL A/B is NOT a switch. `--capture-out` renders the reference view twice inside this process
/// (once with the deferred decal composite, once with `FRenderSceneEnvironment::Decals` emptied between
/// the two) and reports the pixel difference it measured -- see `FDecalABReport`.
///
/// Agent transports and interactive preview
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
/// The default scene loads a Lua actor in memory and updates it once per frame.

#include <Archive/IArchive.h>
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
#include <SurfaceCache/ISurfaceCache.h>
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
#include <Paths/IPaths.h>
#include <PCGScatter/IPCGScatter.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>
#include <SceneMirror/ISceneMirror.h>
#include <Script/IScript.h>
#include <ScriptBindings/IScriptBindings.h>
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

#include <algorithm>
#include <array>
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
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>
#include <utility>
#include <vector>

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

constexpr std::uint64_t KFrameCapture           = 11;
constexpr std::uint64_t KFrameScriptActorCheck  = 8;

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

/// @brief Compare the final imported scene with the resident geometry, once after rendering.
void CheckWorldGeometry(FCheckTracker& Checks, const Maho::ISceneMirror& Mirror,
	const Maho::IRenderKitService& Kit, const Maho::IGPUDrivenService& Driven)
{
	const auto Snapshot = Mirror.AcquireLatestSnapshot();
	Checks.Expect(Snapshot && !Snapshot->Primitives.empty(), "world: a nonempty render snapshot was published");
	if (!Snapshot || Snapshot->Primitives.empty())
	{
		return;
	}

	// SceneGeometryFeeder shares static geometry by MeshId. A skinned instance owns its own
	// vertex window, keyed by the runtime handle rather than by the static mesh id.
	std::unordered_set<std::uint32_t> Meshes;
	std::unordered_set<std::uint64_t> Skinned;
	std::size_t ExtraClusterRanges = 0;
	bool bResolved = true;
	for (const auto& Primitive : Snapshot->Primitives)
	{
		if (Primitive.SkinnedInstanceIndex != 0u)
		{
			Skinned.insert((static_cast<std::uint64_t>(Primitive.SkinnedInstanceGeneration) << 32)
				| Primitive.SkinnedInstanceIndex);
		}
		else if (Meshes.insert(Primitive.MeshId).second)
		{
			const auto Asset = Kit.GetMeshNanoAsset(Primitive.MeshId);
			if (Asset && Asset->IsValid())
			{
				ExtraClusterRanges += Asset->Clusters.size() - 1u;
			}
			else
			{
				const auto Geometry = Kit.GetMeshCpuGeometry(Primitive.MeshId);
				bResolved = bResolved && Geometry && Geometry->IsValid();
			}
		}
	}
	Checks.Expect(bResolved, "world: every static mesh resolves to cluster or whole-mesh geometry");

	// The object queue submits one instance per primitive. CPU expansion can submit several.
	const std::size_t Objects = Snapshot->Primitives.size();
	const std::size_t Instances = Driven.GetInstanceCount();
	const bool bObjectQueue = Driven.IsNanoObjectQueueEnabled();
	Checks.Expect(bObjectQueue ? Instances == Objects : Instances >= Objects,
		"world: the GPU instance table covers the complete render snapshot");

	// Whole meshes need one live range. Each successfully registered NanoMesh needs one per
	// cluster. The registry can also retain hidden meshes, so only a lower bound is valid.
	std::size_t RequiredRanges = Meshes.size() + Skinned.size();
	if (bObjectQueue && ExtraClusterRanges > 0 && Driven.GetNanoObjectQueueStats().NanoObjectCount == Objects)
	{
		RequiredRanges += ExtraClusterRanges;
	}
	const std::size_t LiveRanges = Driven.GetMeshRangeCount();
	Checks.Expect(LiveRanges >= RequiredRanges,
		"world: live GPU ranges cover the distinct meshes in the render snapshot");
	std::fprintf(stderr, "[AgentHost] world geometry: primitives=%zu instances=%zu meshes=%zu "
		"skinned=%zu requiredRanges=%zu liveRanges=%zu\n",
		Objects, Instances, Meshes.size(), Skinned.size(), RequiredRanges, LiveRanges);
}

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

constexpr float         KAgentBusTerrainWorldSize  = 2048.0f;
constexpr float         KAgentBusTerrainHeightScale = 300.0f;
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

} // namespace

int main(int Argc, char** Argv)
{
	FCheckTracker Checks;

	Maho::FCommandLine Preview;
	Preview.Parse(Argc, Argv);
	const bool        bHeadless      = Preview.GetBool("headless", false);
	// 3A DEFAULT STACK: `--legacy-ldr` is the ONE explicit A/B fallback. It turns `r.RenderKit.HdrPipeline`
	// and `r.RenderKit.Taa` off BEFORE `Kit->Initialize()` and leaves `SurfaceCache` / `VirtualShadowMap` /
	// `PostProcess` uninstalled, i.e. the run reproduces the pre-3A 2-RT LDR frame byte for byte. Every
	// other run (including `--headless --frames=25` with no flags at all) gets the highest-quality stack.
	const bool        bLegacyLdr = Preview.GetBool("legacy-ldr", false);
	// `--capture-out=<path>`: render the default highest-quality frame and write it straight to `<path>`
	// (relative paths resolve against the executable directory, exactly like every other `Saved/...` path
	// this host writes).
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
	const bool        bMcpStdio      = Preview.GetBool("mcp-stdio", false);
	const bool        bEmptyScene    = Preview.GetBool("empty-scene", false);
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
	const std::string LoadWorldDir     = Preview.Get("load-world", "");
	const std::string PlayWorldDir     = Preview.Get("play-world", "");
	const std::string CaptureShotsDir  = Preview.Get("capture-benchmarks", "");
	const std::string WorldDirText     = !PlayWorldDir.empty() ? PlayWorldDir : LoadWorldDir;
	const bool        bWorldMode       = !WorldDirText.empty();
	const bool        bWorldPlayMode   = !PlayWorldDir.empty();

	// ── THE CLEAN PICTURE RULE: a headless CAPTURE run renders WITHOUT any debug HUD ─────────────────
	//
	// A screenshot is the DELIVERABLE of a visual comparison, and the debug overlay is an instrument, not
	// part of the image: the `PLAY [3rd Person] FPS ... / Pos ... / WORLD ...` block used to cover the
	// top-left third of every headless capture, which silently deleted whatever the frame was being graded
	// on (and made a pixel diff against a reference frame meaningless).
	//
	// The rule is stated as a set of conditions so it can never eat a case that legitimately wants the HUD:
	//   * `--headless` -- a windowed run is for a human, who wants the instrument;
	//   * a capture was requested -- `--capture-out=<png>` OR `--capture-benchmarks=<dir>`. The benchmark
	//     door used to be MISSING from this test, and that is the entire reason `--headless
	//     --capture-benchmarks` still painted the HUD's background box in the top-left corner of every
	//     benchmark PNG: the view was registered VISIBLE and the overlay's own 300x132 background at (8,8)
	//     is drawn by the UI compositor even when the tree is empty (see
	//     `WorldPlayMode::CaptureBenchmarks`, which now also HIDES the view rather than only emptying it);
	//   * `--play-world` was NOT given -- the play-mode HUD is its own tested surface
	//     (`play_third_person_hud.png`), and a playable frame is a GAMEPLAY frame, not a render reference.
	//
	// A `--play-world --capture-benchmarks` run is the one mixed case: this stays `false` (the HUD is a
	// legitimate part of that run's game frames), and `CaptureBenchmarks` hides the view for every
	// `bKeepHud == false` pose and re-shows it exactly once for the `play_third_person_hud.png` shot.
	const bool        bCleanCapture    = bHeadless && PlayWorldDir.empty()
		&& (!CaptureOutPath.empty() || !CaptureShotsDir.empty());
	const int         RequestedWidth   = Preview.GetInt("width", 0);
	const int         RequestedHeight  = Preview.GetInt("height", 0);

	// A bus listener mounts a terrain world. A bare --terrain-world mounts it without a listener.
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
	const bool        bSwarmMounted     = bBusPortMode || bTerrainWorld;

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
	// installed for --bus-port even when the scene is empty.
	if (bBusPortMode)
	{
		Config.StartupModules.push_back("ScriptBindings");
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
	// Capture the native function count while the optional script bindings are installed.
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

	// Derive the expected module count from the active startup list.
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
	// resolve feature while the 3A pipeline is on.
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
		if (bSwarmMounted)
		{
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
	// call happens after the device and renderer exist.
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

	std::uint16_t               AgentBusPort          = 0;
	bool                        bAgentBusServing       = false;
	std::uint64_t               AgentBusPumped        = 0;
	std::uint64_t               AgentBusPumpFrames    = 0;
	double                      AgentBusPumpMsTotal   = 0.0;
	double                      AgentBusPumpMsMax     = 0.0;
	std::uint32_t               AgentBusMaxSessions   = 0;
	Maho::FAgentBusStats        AgentBusStats{};

	MahoAgentHostSwarm::FAsyncCapturePool      SwarmCapturePool;
	MahoAgentHostSwarm::FSwarmWorldRenderFeature SwarmFeature(SwarmCapturePool);
	bool                                       bSwarmFeatureRegistered = false;
	bool                                       bSwarmTerrainReady      = false;
	std::uint32_t                              SwarmTerrainResolution  = 0;
	std::uint32_t                              SwarmCaptureBudget      = 0;
	double                                     SwarmStopMs             = 0.0;
	std::uint64_t                              SwarmDirtyPasses        = 0;
	MahoAgentHostSwarm::FAsyncCapturePoolStats SwarmPoolSnapshot{};

	if (bSwarmMounted)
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
			"swarm: FSwarmWorldRenderFeature registered");

		if (bBusPortMode)
		{
			Maho::FAgentBusConfig BusConfig;
			BusConfig.BindAddress        = BusBindAddress;
			BusConfig.Port               = static_cast<std::uint16_t>(
				(std::min)(RequestedBusPort, 65535));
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

			// The gateway and SDK read the handshake from stderr because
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
	Checks.Expect(Script->GetNativeFunctionCount() == 3u + BindingsFunctionCount,
		BindingsFunctionCount == 0u
			? "the service caches exactly the three bridge functions"
			: "the service caches exactly the three bridge functions PLUS the published `ScriptBindings` "
			  "surface (`--bus-port` only)");

	// `--empty-scene` keeps the world empty, so the behaviour actor (which needs a demo entity to drive)
	// is not created either. The three bridge functions above stay registered: an agent reaches them from
	// its own Lua through `script.exec_lua` regardless of the scene contents.
	const bool bScriptEnabled = !bEmptyScene;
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

	std::string ScriptLoadError;
	const Maho::FScriptHandle ActorScript = bScriptEnabled
		? Script->LoadModuleFromString(KAgentActorScript, "behavior_actor.lua", &ScriptLoadError)
		: Maho::FScriptHandle{};
	if (bScriptEnabled && !ActorScript.IsValid())
	{
		std::fprintf(stderr, "[AgentHost] Lua LoadModuleFromString failed: %s\n", ScriptLoadError.c_str());
	}
	Checks.Expect(ActorScript.IsValid() || !bScriptEnabled,
		"the Lua behaviour script loaded through the language-agnostic API");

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
		HudDesc.bVisible      = !bCleanCapture;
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
		WorldConfig.bCaptureBenchmarks = !CaptureShotsDir.empty();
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
			// End a failed load with the recorded error even in an unbounded headless run.
			bWorldAbortRequested = true;
		}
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
	///        capture (`bCleanCapture`). A `--capture-benchmarks`-only run is excluded as well: it has no
	///        single reference frame to measure the pair on (each pose would need its own A/B), and its
	///        frame budget must not grow by the measurement's extra frame.
	const bool bDecalABWanted = bCleanCapture && !CaptureOutPath.empty();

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
	std::uint64_t ScriptTickCount    = 0;
	std::uint64_t SnapshotPrimitives = 0;
	bool          bExtentInvariant   = false;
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

	Maho::FMCPFrameControl        McpControl;
	std::uint64_t                 McpPumped = 0;
	double                        McpStopServerMs = 0.0;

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

	const bool bMcpServing = bMcpStdioStarted || bMcpTcpStarted;
	const char* const McpModeText =
		bMcpStdioStarted ? "stdio" : (bMcpTcpStarted ? "tcp" : "off");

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
		// Only a bus listener publishes a game input snapshot.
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
		}

		if (!RHI->IsHeadless() && bResizeEventSeen)
		{
			if (LatestResizeWidth != 0 && LatestResizeHeight != 0)
			{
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
		if (Frame >= 2 && !bCleanCapture)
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
					World->IsInPlayMode() ? "PLAY" : "EDIT", McpModeText,
					Mcp->GetProcessedRequestCount(), BusLine[0] != '\0' ? BusLine : nullptr);
			}
		}

		// ── Real frame: ECS + snapshot + flat RDG + GPU submit ─────────────────────────────────
		Asset->PumpCompleted();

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
			const std::uint64_t ExpectedPrimitives = bWorldLoaded
				? WorldMode.GetStats().InstanceCount
				: static_cast<std::uint64_t>(bEmptyScene ? 1 : RequestedObjects);
			Checks.Expect(SnapshotPrimitives >= ExpectedPrimitives,
				"ISceneMirror published the scene's primitives to the renderer");
		}

		// ── `--capture-out=<path>`: the deterministic "give me the finished picture" door ───────────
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

		if (Runtime.IsExitRequested())
		{
			break;
		}
		// The decal A/B's other half is the frame AFTER the reference one (see `EDecalABPhase`), so a
		// `--capture-out` run whose reference frame really carries decal boxes spends exactly one extra
		// frame on the measurement. A run with nothing to measure (and every ordinary run) keeps the
		// exact frame count `--frames=N` asked for.
		const std::uint64_t FrameBudget =
			MaxFrames + ((DecalABPhase == EDecalABPhase::Idle) ? 0u : 1u);
		if (MaxFrames > 0 && Frame >= FrameBudget)
		{
			break;
		}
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

	if (bAgentBusServing && AgentBus != nullptr)
	{
		Checks.Expect(SwarmCapturePool.WaitForPendingEncodes(20000),
			"--bus-port: every dispatched PNG encode finished before the bus was stopped");
		AgentBusStats = AgentBus->GetStats();
		SwarmPoolSnapshot = SwarmCapturePool.GetStats();
		SwarmDirtyPasses = Terrain->GetStats().DirtyUploadPasses;
		const auto BusStopBegin = std::chrono::steady_clock::now();
		AgentBus->StopServer();
		const auto BusStopEnd = std::chrono::steady_clock::now();
		SwarmStopMs = std::chrono::duration<double, std::milli>(BusStopEnd - BusStopBegin).count();
		bAgentBusServing = false;
		Checks.Expect(!AgentBus->IsRunning(), "--bus-port: the listener stopped cleanly");
		Checks.Expect(SwarmStopMs < 100.0, "--bus-port: StopServer() returned in < 100 ms");
	}

	// An interactive session (`--mcp-stdio` / `--mcp-port`) ends here: the reply to `engine.shutdown` (or
	// the last answer before an EOF) is still sitting in the transport, so `StopServer()` is what flushes
	// it to the socket and then joins the threads -- the client always sees the reply it caused.
	const std::uint64_t McpRequests = Mcp != nullptr ? Mcp->GetProcessedRequestCount() : 0;
	if (bMcpServing && Mcp != nullptr)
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

			Checks.Expect(Order.MeshSpans >= Order.UiSpans && Order.Violations == 0,
				"HARD ORDER: the 3D pass (GPUDriven.Draw.0 / SceneRenderer.DrawMeshes) starts strictly "
				"BEFORE UIFeature.DrawUI in every frame (the UI composite samples an already-drawn 3D "
				"target)");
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
	// An imported world replaces the default objects, including when --empty-scene skipped their creation.
	if (bWorldLoaded || ObjectCount > 0)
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
			if (bWorldLoaded)
			{
				CheckWorldGeometry(Checks, *Mirror, *Kit, *GPUDrivenService);
			}
			else
			{
				Checks.Expect(GPUDrivenService->GetMeshRangeCount() >= 3,
					"POSITIVE: GPUDriven holds >= 3 cluster ranges -- several REAL meshes were cooked and "
					"registered through NanoMesh (no hard-coded cube)");
			}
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
				"validationErrors=%llu validationWarnings=%llu checks=%d failures=%d "
				"primitives=%llu traceEvents=%zu scriptTicks=%llu scriptY=%.3f scriptMaxDev=%.3f "
				"mcpRequests=%llu mcpPumped=%llu mcpStopMs=%.3f "
				"mcpMode=%s mcpPort=%u captureFrames=%llu emptyScene=%d "
				"busRequests=%llu busReceived=%llu busPumped=%llu busPumpPeak=%u "
				"busConflicts=%llu busPort=%u "
				"busTerrainEdits=%llu busEntityOps=%llu busUndoOps=%llu busParallelOps=%llu "
				"busPumpFrames=%llu busPumpMsTotal=%.1f busPumpMsMax=%.2f "
				"window=%ux%u swapchain=%ux%u renderTarget=%ux%u "
				"swarmTerrainRes=%u swarmBudget=%u swarmCaptures=%llu "
				"swarmPng=%llu swarmRendered=%llu swarmMaxInFlight=%u swarmMaxQueue=%u "
				"swarmDirtyPasses=%llu "
				"swarmStopMs=%.3f swarmFeature=%d%s\n",
		Maho::ToString(EffectiveLevel), bHeadless ? "Headless" : "Win32",
		static_cast<unsigned long long>(FrameCount), ObjectCount, FinalFeatureCount,
		static_cast<unsigned long long>(ValidationErrors),
		static_cast<unsigned long long>(ValidationWarnings), Checks.Checks, Checks.Failures,
		static_cast<unsigned long long>(SnapshotPrimitives), TraceEventCount,
		static_cast<unsigned long long>(ScriptTickCount), static_cast<double>(ScriptLastValue),
		static_cast<double>(ScriptMaxDeviation), static_cast<unsigned long long>(McpRequests),
		static_cast<unsigned long long>(McpPumped), McpStopServerMs,
		McpModeText, static_cast<unsigned>(McpTcpBoundPort),
		static_cast<unsigned long long>(CaptureFramesRendered), bEmptyScene ? 1 : 0,
		static_cast<unsigned long long>(AgentBusStats.TotalRequestsCompleted),
		static_cast<unsigned long long>(AgentBusStats.TotalRequestsReceived),
		static_cast<unsigned long long>(AgentBusPumped), AgentBusMaxSessions,
		static_cast<unsigned long long>(AgentBusStats.TotalConflicts),
		static_cast<unsigned>(AgentBusPort),
		static_cast<unsigned long long>(AgentBusStats.TotalTerrainEdits),
		static_cast<unsigned long long>(AgentBusStats.TotalEntityOps),
		static_cast<unsigned long long>(AgentBusStats.TotalUndoOps),
		static_cast<unsigned long long>(AgentBusStats.TotalParallelOps),
		static_cast<unsigned long long>(AgentBusPumpFrames), AgentBusPumpMsTotal, AgentBusPumpMsMax,
		FinalWindowExtent.Width, FinalWindowExtent.Height,
		FinalSwapchainExtent.Width, FinalSwapchainExtent.Height, FinalRenderExtent.Width,
		FinalRenderExtent.Height,
		static_cast<unsigned>(SwarmTerrainResolution), static_cast<unsigned>(SwarmCaptureBudget),
		static_cast<unsigned long long>(SwarmPoolSnapshot.RepliesSent),
		static_cast<unsigned long long>(SwarmPoolSnapshot.PngEncodes),
		static_cast<unsigned long long>(SwarmPoolSnapshot.CapturesRendered),
		static_cast<unsigned>(SwarmPoolSnapshot.MaxInFlight),
		static_cast<unsigned>(SwarmPoolSnapshot.MaxQueueDepth),
		static_cast<unsigned long long>(SwarmDirtyPasses),
		SwarmStopMs, bSwarmFeatureRegistered ? 1 : 0, WorldSummary.c_str());
	return (Checks.Failures == 0) ? 0 : 1;
}
