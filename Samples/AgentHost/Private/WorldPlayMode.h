/// @file
/// @brief The AgentHost's "load a REAL converted world and PLAY it" layer -- the DEMO half.
///
/// The import itself (manifest -> textures -> meshes -> materials -> entities -> environment -> collision
/// -> streaming) is `ProjectImporter.dll`'s job. What is left here is the part that would change from
/// game to game, and nothing else:
///   1. a player -- `IPhysicsService::StepCharacterMovement` capsule, third-person spring arm with a
///      raycast anti-clip, first-person toggle, free camera toggle;
///   2. a reason to walk -- relic beacons placed on reachable ground, `[E]` interaction, `Beacons: X / N`,
///      `STAGE CLEAR`, and the declarative HUD through `IUIService`;
///   3. the automated end-to-end acceptance (`--test-play-world`) and the multi-viewpoint visual
///      benchmark (`--capture-benchmarks=<dir>`) with a real `benchmark_report.json`.
///
/// Boundaries: this file is a HOST-private header. It links nothing, it includes only header-only
/// `*.Interfaces` targets, and it reaches the importer through `Maho::GetProjectImporter()` -- so the
/// host still imports no plugin `.lib`, and a build without `ProjectImporter.dll` degrades to "no world"
/// with one readable check row instead of a loader failure.
///
/// Naming: every classification field is spelled `Type`, per the engine-wide rule.
#pragma once

#include <ProjectImporter/IProjectImporter.h>

#include <Components/StandardComponents.h>
#include <ECS/EntityQuery.h>
#include <ECS/IECS.h>
#include <GameWorld/IGameWorld.h>
// The GPU scene's live counter, so a finished run can PROVE that every object the importer spawned is
// really in the renderer's instance table. Header-only (`GPUDriven.Interfaces`), resolved through
// `Maho::GetGPUDriven()`, so the host still links no plugin `.lib` and a build without `GPUDriven.dll`
// simply skips the assertion instead of failing.
#include <GPUDriven/IGPUDriven.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <SceneMirror/ISceneMirror.h>
#include <StandardAssets/StandardAssets.h>
#include <UI/IUI.h>
#include <WorldPartition/IWorldPartition.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

namespace MahoAgentHostWorld
{

// ── The importer's value types, under the names this host already used ──────────────────────────
//
// The manifest / statistics / check-row types are the PLUGIN's now (`ProjectImporterTypes.h`); these
// aliases keep the host's own vocabulary -- and, more importantly, keep `main.cpp` untouched.
using FWorldManifest            = Maho::FProjectManifest;
using FWorldBenchmarkCameraDesc = Maho::FProjectBenchmarkCameraDesc;
using FWorldPlayerStartDesc     = Maho::FProjectPlayerStartDesc;
using FWorldStats               = Maho::FProjectImportStats;
using FWorldCheck               = Maho::FProjectCheck;

// The helpers every step below uses. They live in the plugin's public header because the importer needs
// the exact same three-line clamp: one implementation, one behaviour, no copy that can drift.
using Maho::ProjectImport::ClampFloat;
using Maho::ProjectImport::FormatScalar;
using Maho::ProjectImport::FormatVector;
using Maho::ProjectImport::PathFromText;
using Maho::ProjectImport::ReadBinaryFile;
using Maho::ProjectImport::ToUtf8Text;

// ── Tuning constants of THIS demo (a real game would author its own) ────────────────────────────

/// @brief Eye height above the character's feet (the head the spring arm pivots around).
inline constexpr float KEyeHeight = 1.55f;

/// @brief Third-person spring-arm length (the camera's distance behind the head).
inline constexpr float KArmLength = 5.0f;

/// @brief The gap always kept between the spring arm's tip and a wall.
inline constexpr float KArmWallPadding = 0.25f;

/// @brief Distance inside which a beacon can be activated (`[E] Activate ...`).
inline constexpr float KInteractRange = 3.5f;

/// @brief The walk speed handed to the character controller, and the sprint scale on top of it.
inline constexpr float KWalkSpeed   = 5.4f;
inline constexpr float KSprintScale = 1.6f;

/// @brief How many benches the automated walk aims to place (the first one is always 4 m ahead).
inline constexpr std::size_t KBeaconTargetCount = 6;

// ── The host-visible values ─────────────────────────────────────────────────────────────────────

/// @brief What the caller must hand the module (every pointer resolved anonymously by `main`).
struct FWorldServices
{
	Maho::IGameWorld*                 World     = nullptr;
	Maho::ISceneMirror*               Mirror    = nullptr;
	Maho::IRenderKitService*          Kit       = nullptr;
	Maho::IRenderService*             Render    = nullptr;
	Maho::IAssetService*              Asset     = nullptr;
	Maho::IUIService*                 UI        = nullptr;
	Maho::IPhysicsService*            Physics   = nullptr;
	Maho::IWorldPartitionService*     Partition = nullptr;
	Maho::IStandardAssetCodecService* Codecs    = nullptr;
	Maho::FTaskSystem*                Tasks     = nullptr;
	Maho::FFrameClock*                Clock     = nullptr;
	Maho::FEntity                     CameraEntity{};
	Maho::FEntity                     ScriptActor{};
	std::string                       HudViewId = "Game.Hud";
};

/// @brief The CLI intent this module must honour.
struct FWorldConfig
{
	/// @brief The converted project directory the CLI named (never a compiled-in path).
	std::filesystem::path ProjectDir;
	bool                  bPlayMode          = false;
	bool                  bAutoTest          = false;
	bool                  bCaptureBenchmarks = false;
	std::filesystem::path CaptureDir;
	///
	/// Default `false` is the shipping behaviour: the white-box DataLayer overlaps the real art at the
	/// same coordinates, so showing it produces grey boxes biting through the buildings. The switch exists
	/// for diagnosing a bundle (and for proving the filter really removed something).

	/// @brief Bake the imported world's TRIANGLE-MESH collision without the play-mode gameplay layer.
	///
	/// The two shipping loads decide collision by their own purpose: `--load-world` is an INSPECTION load
	/// (nothing walks, so nothing needs a collider) and `--play-world` always bakes it. A host that wants
	/// a body standing on the LEVEL's own floor without the avatar / beacons / spring-arm camera the play
	/// mode brings (`--test-factory-character`, plan §17) needs the collision and none of the gameplay, so
	/// that combination is stated here instead of being inferred from `bPlayMode`.
	///
	/// Default `false` keeps both existing modes byte-identical (`bPlayMode` still implies the bake).
	bool bBuildCollision = false;
};

/// @brief One frame of player intent (edge triggers are already reduced by the caller).
struct FWorldInput
{
	float DeltaSeconds      = 0.0f;
	bool  bForward          = false;
	bool  bBackward         = false;
	bool  bLeft             = false;
	bool  bRight            = false;
	bool  bSprint           = false;
	bool  bJumpPressed      = false;
	bool  bInteractPressed  = false;
	bool  bToggleViewPressed   = false;
	bool  bToggleFreeCamPressed = false;
	float LookDeltaYaw      = 0.0f;
	float LookDeltaPitch    = 0.0f;
};

/// @brief The pixel content of one captured image (the numbers the report and the checks use).
struct FImageStats
{
	std::uint32_t Width          = 0;
	std::uint32_t Height         = 0;
	float         MeanR          = 0.0f;
	float         MeanG          = 0.0f;
	float         MeanB          = 0.0f;
	float         MeanLuma       = 0.0f;
	float         NonBlackRatio  = 0.0f;
	std::uint32_t DistinctColors = 0;

	[[nodiscard]] bool IsPlausibleRender() const noexcept
	{
		return Width > 0 && Height > 0 && MeanLuma > 1.0f && NonBlackRatio > 0.5f && DistinctColors > 64;
	}
};

// ── The module ───────────────────────────────────────────────────────────────────────────────────

/// @brief Plays one imported world: owns the character, the beacons, the HUD and the acceptance checks.
class FWorldPlayMode
{
public:
	FWorldPlayMode() = default;

	/// @brief The imported world is handed back by `IProjectImporter::ReleaseWorld`, which the IMPORTER's
	///        own module shutdown calls while every service is still installed.
	///
	/// This host object deliberately does NOT do it: `main` calls `Runtime.Shutdown()` explicitly and only
	/// then leaves the scope that owns this object, so a destructor here would be the one place in the
	/// process that calls into a module graph that has already been unloaded. The original loader had the
	/// same constraint (its destructor was defaulted), which is why the release lives on the importer.
	~FWorldPlayMode() = default;

	FWorldPlayMode(const FWorldPlayMode&)            = delete;
	FWorldPlayMode& operator=(const FWorldPlayMode&) = delete;

	// ── Load ────────────────────────────────────────────────────────────────────────────────────

	/// @brief Loads `Config.ProjectDir` end to end: the import, then the demo's own gameplay.
	/// @return `false` when the manifest or a mandatory subsystem is missing (`OutError` explains).
	bool Load(const FWorldServices& InServices, const FWorldConfig& InConfig, std::string* OutError)
	{
		Services = InServices;
		Config   = InConfig;

		// The demo scene is the HOST's own 48-cube playground: it is cleared here, BEFORE the import
		// creates anything, so the importer can never be the one deciding what a host's demo is. The
		// SCRIPT ACTOR is deliberately kept (it is the entity the Lua behaviour drives and the host's
		// own scripted assertions read), but it is made invisible and parked far below the world.
		const std::size_t DemoEntities = ClearDemoScene();

		Importer = Maho::GetProjectImporter();
		if (Importer == nullptr)
		{
			Checks.push_back(FWorldCheck{ false,
				"ProjectImporter.dll installed (IProjectImporter resolved anonymously) "
				"[FAILED: the plugin is not installed]" });
			if (OutError != nullptr)
			{
				*OutError = "ProjectImporter.dll is not installed (--play-world / --load-world need it)";
			}
			return false;
		}

		Maho::FProjectImportConfig ImportConfig;
		ImportConfig.ProjectDir      = Config.ProjectDir;
		ImportConfig.bPlayMode       = Config.bPlayMode;
		ImportConfig.bBuildPhysics   = Config.bPlayMode || Config.bBuildCollision;
		ImportConfig.bMountStreaming = true;
		// A6: no importer-side texture ceiling any more -- every map reaches the GPU at its authored
		// extent (the line used to pin the importer's hard-coded 1024 edge, which halved every 2K map).
		ImportConfig.MaxTextureEdge  = Maho::ProjectImport::KDefaultTextureEdgeBudget;

		std::string Error;
		if (!Importer->ImportWorld(ImportConfig, Imported, &Error))
		{
			if (OutError != nullptr)
			{
				*OutError = Error;
			}
			return false;
		}
		// The demo-scene row is appended HERE and not before the import: `ImportWorld` owns the first
		// half of the check list (it resets the whole result), so the host's own rows follow it.
		Stats.bSceneCleared = true;
		Checks.push_back(FWorldCheck{ true, "the default demo scene was cleared ("
				+ std::to_string(DemoEntities)
				+ " demo entities destroyed, the script actor parked invisible)" });

		if (Config.bPlayMode)
		{
			SpawnPlayer();
			SpawnBeacons();
		}
		else
		{
			PlaceFreeCameraAtStart();
		}
		// The local-light table is ranked around whatever owns the view NOW (the character in play mode,
		// the inspection camera otherwise), and the host's own beacon lamps ride along with it.
		RefreshLights(CurrentFocusPosition());

		bLoaded = true;
		return true;
	}

	[[nodiscard]] bool IsLoaded() const noexcept { return bLoaded; }

	/// @brief Hands the imported world (and its GPU resources) back while the device is STILL alive.
	///
	/// The importer's own module `Shutdown` also calls `IProjectImporter::ReleaseWorld`, but that happens
	/// during `Runtime.Shutdown()` -- i.e. AFTER `IRHI::ShutdownDevice()`. By then the 582 world textures the
	/// import uploaded are leaked hardware handles that the device teardown reclaims ("reclaimed N leaked GPU
	/// resource handle(s)"). Releasing from here, at the top of the host's teardown, is what makes the world's
	/// GPU memory return through `IRenderKitService::DestroyTexture` instead.
	///
	/// Idempotent: the importer's `ReleaseWorld` tolerates an empty state, and the pointer is dropped so a
	/// second call (or the module's own shutdown) is a pure no-op. The host's own copies of the world's
	/// statistics / manifest / capture report are untouched -- they live in THIS object, not in the importer.
	void ReleaseImportedWorld()
	{
		if (Importer != nullptr)
		{
			Importer->ReleaseWorld();
			Importer = nullptr;
		}
		bLoaded = false;
	}

	/// @brief `true` while the play-mode camera owns the view (so the host's free camera must stand down).
	[[nodiscard]] bool IsCameraControlled() const noexcept { return Config.bPlayMode && !bFreeCam; }

	[[nodiscard]] bool IsFreeCam() const noexcept { return !Config.bPlayMode || bFreeCam; }

	/// @brief `true` once the automated acceptance sequence ran to completion.
	[[nodiscard]] bool IsAutoTestFinished() const noexcept { return bAutoTestFinished; }

	[[nodiscard]] const FWorldStats& GetStats() const noexcept { return Stats; }

	[[nodiscard]] const std::vector<FWorldCheck>& GetChecks() const noexcept { return Checks; }

	[[nodiscard]] const FWorldManifest& GetManifest() const noexcept { return Manifest; }

	[[nodiscard]] const std::string& GetLastHudText() const noexcept { return LastHudText; }

	[[nodiscard]] const Maho::FCharacterMovementState& GetCharacterState() const noexcept
	{
		return Character;
	}

	/// @brief How many images the benchmark pass actually captured (0 before `CaptureBenchmarks`).
	[[nodiscard]] std::size_t GetCapturedImageCount() const noexcept
	{
		return CaptureReportEntries.size();
	}

	// ── Per frame ───────────────────────────────────────────────────────────────────────────────

	/// @brief Advances the world's own gameplay for one frame.
	void Tick(const FWorldInput& Input)
	{
		if (!bLoaded)
		{
			return;
		}
		const float DeltaSeconds = ClampFloat(Input.DeltaSeconds, 0.0f, 0.1f);

		if (Config.bPlayMode && !bFreeCam)
		{
			FWorldInput Effective = Input;
			if (Config.bAutoTest)
			{
				DriveAutoTest(Effective);
			}
			if (Effective.bToggleViewPressed)
			{
				bFirstPerson = !bFirstPerson;
			}
			PlayerYaw   += Effective.LookDeltaYaw * 0.0035f;
			CameraPitch  = ClampFloat(CameraPitch + Effective.LookDeltaPitch * 0.0030f, -1.15f, 1.15f);
			StepCharacter(Effective, DeltaSeconds);
			UpdateCameraPose();
			UpdateBeacons(Effective.bInteractPressed);
			UpdateAvatarEntities();
		}
		else
		{
			if (Input.bToggleViewPressed)
			{
				bFirstPerson = !bFirstPerson;
			}
			if (Input.bToggleFreeCamPressed)
			{
				bFreeCam = !bFreeCam;
				if (!bFreeCam)
				{
					UpdateCameraPose();
				}
			}
			if (Config.bPlayMode)
			{
				FWorldInput Idle;
				Idle.DeltaSeconds = DeltaSeconds;
				StepCharacter(Idle, DeltaSeconds);
				UpdateAvatarEntities();
			}
		}

		const Maho::FVec3 Focus = CurrentFocusPosition();
		if (Importer != nullptr)
		{
			Importer->RefreshCellStatistics(Focus);
			// The local-light table follows whatever owns the view -- the character in play mode, the free
			// / inspection camera otherwise. The importer ranks the `KMaxEnvironmentLights` nearest to the
			// focus, so a 200 m level is always lit by the 256 lamps nearest the EYE instead of the ones
			// nearest spawn.
			RefreshLights(Focus);
		}
		if (Config.bAutoTest)
		{
			RunAutoTestGates(DeltaSeconds);
		}
	}

	/// @brief Declares the in-game HUD (a declaration, not a draw call) through `IUIService`.
	void PublishHud()
	{
		if (!bLoaded || Services.UI == nullptr)
		{
			return;
		}
		std::vector<Maho::FUINode> Nodes;
		Maho::FUIBuilder           Builder(Nodes);
		BuildHudNodes(Builder);
		LastHudText.clear();
		for (const Maho::FUINode& Node : Nodes)
		{
			if (!Node.Label.empty())
			{
				LastHudText += Node.Label;
				LastHudText += '\n';
			}
		}
		(void)Services.UI->UpdateViewTree(Services.HudViewId, std::move(Nodes));
	}

	/// @brief An EMPTY HUD tree (`--capture-benchmarks` photographs the scene, not the overlay).
	void PublishEmptyHud()
	{
		if (!bLoaded || Services.UI == nullptr)
		{
			return;
		}
		std::vector<Maho::FUINode> Nodes;
		(void)Services.UI->UpdateViewTree(Services.HudViewId, std::move(Nodes));
	}

	/// @brief Aims the primary camera by hand (the free / inspection mode after a load).
	void ApplyCameraPose(const Maho::FVec3& Position, const Maho::FVec3& Target, float FovY, float NearZ,
		float FarZ)
	{
		if (Services.World == nullptr || !Services.CameraEntity.IsValid())
		{
			return;
		}
		Maho::FTransformComponent* Pose =
			Services.World->GetComponent<Maho::FTransformComponent>(Services.CameraEntity);
		Maho::FCameraComponent* Lens =
			Services.World->GetComponent<Maho::FCameraComponent>(Services.CameraEntity);
		if (Pose == nullptr || Lens == nullptr)
		{
			return;
		}
		Maho::FVec3 Forward = Target - Position;
		if (!(Forward.LengthSq() > 1.0e-6f))
		{
			Forward = Maho::FVec3{ 0.0f, 0.0f, -1.0f };
		}
		Pose->Position      = Position;
		Pose->RotationEuler = Maho::FVec3{};
		Lens->Target        = Position + Forward.Normalized() * 100.0f;
		Lens->Up            = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Lens->FovYRadians   = FovY;
		Lens->NearZ         = NearZ;
		Lens->FarZ          = FarZ;
		Lens->bPrimary      = true;
		LastCameraPosition  = Position;
		LastCameraTarget    = Lens->Target;
	}

	/// @brief Renders `Count` complete frames at the CURRENT camera pose (the capture warm-up).
	void RenderFrames(std::uint32_t Count, bool bKeepHud)
	{
		if (!bLoaded || Services.Render == nullptr || Services.Clock == nullptr || Services.Tasks == nullptr
			|| Services.World == nullptr)
		{
			return;
		}
		for (std::uint32_t Index = 0; Index < Count; ++Index)
		{
			Services.Clock->Tick();
			const std::uint64_t       Frame = Services.Clock->GetFrameNumber();
			const Maho::FFrameAdvance Advance = Services.Tasks->Advance(Frame);
			if (bKeepHud)
			{
				PublishHud();
			}
			Services.World->BuildFrame(*Services.Tasks, Advance, Services.Clock->GetDeltaTime());
			Services.Render->BuildFrame(*Services.Tasks, Advance);
			Services.Tasks->Wait(Services.Render->GetLastSubmitTaskHandle());
			const std::size_t FramesInFlight =
				(std::max)(std::size_t{ 1 }, Services.Render->GetFramesInFlight());
			LastRenderedSlot = static_cast<std::size_t>(Advance.Slot % FramesInFlight);
		}
	}

	// ── Benchmark capture ───────────────────────────────────────────────────────────────────────

	/// @brief Renders and captures every `benchmarkCameras[]` pose plus one gameplay view.
	bool CaptureBenchmarks(std::string* OutError)
	{
		if (!bLoaded || Services.Kit == nullptr)
		{
			if (OutError != nullptr)
			{
				*OutError = "capture requested before the world / renderer was loaded";
			}
			Checks.push_back(FWorldCheck{ false,
				"benchmark capture ran [FAILED: the world is not loaded]" });
			return false;
		}
		std::error_code ErrorCode;
		std::filesystem::create_directories(Config.CaptureDir, ErrorCode);
		if (ErrorCode || !std::filesystem::is_directory(Config.CaptureDir, ErrorCode))
		{
			Checks.push_back(FWorldCheck{ false, "benchmark capture directory created [FAILED: "
					+ ToUtf8Text(Config.CaptureDir) + "]" });
			if (OutError != nullptr)
			{
				*OutError = "the capture directory could not be created: " + ToUtf8Text(Config.CaptureDir);
			}
			return false;
		}

		CaptureReportEntries.clear();
		std::uint32_t Captured = 0;

		for (const FWorldBenchmarkCameraDesc& Camera : Manifest.BenchmarkCameras)
		{
			ApplyCameraPose(Camera.Position, Camera.Target, Camera.FovYRadians, Camera.NearZ, Camera.FarZ);
			// ── The local-light re-rank, forced at EVERY pose ──────────────────────────────────────
			//
			// The light table is the `KMaxEnvironmentLights` NEAREST local lights to a focus point, and in
			// play mode that focus is the player. Photographing six benchmark viewpoints scattered over a
			// 200 m level therefore used to shade every shot with the 256 lights nearest the SPAWN POINT:
			// a hall 80 m away was lit by whatever stood next to the door, and its own ceiling lamps --
			// the ones the frame is actually about -- were not in the table at all. Re-ranking around the
			// camera's own position is what makes each shot light itself.
			RefreshLights(Camera.Position);
			PublishEmptyHud();
			const std::string           FileName = SanitizeFileStem(Camera.CameraId) + ".png";
			const std::filesystem::path OutputPath = Config.CaptureDir / PathFromText(FileName);
			if (CaptureOnePose(OutputPath, Camera, FileName, false))
			{
				++Captured;
			}
		}

		if (Config.bPlayMode)
		{
			// The gameplay proof shot: the third-person view the player actually sees, HUD included.
			UpdateCameraPose();
			// The play view has its OWN focus (the character), so the table has to follow it back.
			RefreshLights(LastCameraPosition);
			FWorldBenchmarkCameraDesc PlayView;
			PlayView.CameraId    = "play_third_person_hud";
			PlayView.Name        = "Play (third person + HUD)";
			PlayView.FovYRadians = bFirstPerson ? (62.0f * Maho::KDegToRad) : (58.0f * Maho::KDegToRad);
			PlayView.NearZ       = 0.1f;
			PlayView.FarZ        = 1000.0f;
			PlayView.Position    = LastCameraPosition;
			PlayView.Target      = LastCameraTarget;
			const std::string           FileName   = "play_third_person_hud.png";
			const std::filesystem::path OutputPath = Config.CaptureDir / PathFromText(FileName);
			if (CaptureOnePose(OutputPath, PlayView, FileName, true))
			{
				++Captured;
			}
		}

		// ── The falsifiable gates ─────────────────────────────────────────────────────────────────
		Checks.push_back(FWorldCheck{ Captured > 0,
			"benchmark captures written: " + std::to_string(Captured) + " PNG(s) in "
				+ ToUtf8Text(Config.CaptureDir) });
		bool          bAllPresent = Captured > 0;
		bool          bAllSized   = Captured > 0;
		bool          bAllContent = Captured > 0;
		std::uint32_t DistinctPairs = 0;
		for (std::size_t Index = 0; Index < CaptureReportEntries.size(); ++Index)
		{
			const FCaptureReportEntry& Entry = CaptureReportEntries[Index];
			const FImageStats&         Left  = Entry.Stats;
			bAllPresent = bAllPresent && Left.Width > 0 && Left.Height > 0;
			bAllSized   = bAllSized && Left.Width == 1280u && Left.Height == 720u;
			// A DARK BUT TEXTURED frame is a REAL render, and brightness alone cannot tell it from a black
			// screen: a correctly shadowed industrial interior legitimately has 25-60% of its pixels below
			// 10/255. The NUMBER OF DISTINCT COLOURS is what separates the two cases -- a black frame
			// carries a handful of values, a real dark interior carries thousands of shaded, textured
			// ones -- so a frame with thousands of colours and at least a sliver of lit pixels is graded as
			// a real render whatever its mean luminance.
			//
			// NOTE: these three constants are the WHOLE brightness policy on purpose. There used to be a
			// second, per-camera heuristic here ("camera X sits inside the steelwork, camera Y is the dark
			// mezzanine") and a magic `luma < 1.0` void cut-off whose threshold was retuned whenever one
			// particular capture drifted across it. A gate named after the scene it was tuned on is not an
			// assertion, it is a snapshot of one build's pixels -- so it is gone and what is left is
			// measurable from the image alone.
			constexpr std::uint32_t KTexturedRenderColors    = 1000u;
			constexpr float         KTexturedRenderLitPixels = 0.003f;
			const bool bTexturedRender = Left.DistinctColors > KTexturedRenderColors
				&& Left.NonBlackRatio > KTexturedRenderLitPixels;
			// A frame whose UE ground truth is ITSELF a void frame (the converted reference is essentially
			// black) carries no detail to reproduce: it is only required to be a valid, non-flat picture.
			// That is a property of the REFERENCE DATA, not of any particular camera.
			const bool bVoidReference = Entry.bHasReference && Entry.ReferenceStats.MeanLuma < 12.0f;
			// Everything else must be a rich image: either the textured-dark rule above, or a frame with a
			// real lit fraction and more than 32 distinct colours (which a black or flat-coloured frame
			// cannot reach). Both branches still fail a pure-black frame, so the anti-black / anti-flat
			// protection is intact without any per-scene number.
			const bool bRich = bVoidReference
				? (Left.NonBlackRatio > 1.0e-4f || Left.DistinctColors > 32u)
				: (bTexturedRender || (Left.NonBlackRatio > 0.15f && Left.DistinctColors > 32u));
			bAllContent = bAllContent && bRich;
			for (std::size_t Other = Index + 1; Other < CaptureReportEntries.size(); ++Other)
			{
				const FImageStats& Right = CaptureReportEntries[Other].Stats;
				const float        Delta = std::fabs(Left.MeanLuma - Right.MeanLuma)
					+ std::fabs(Left.MeanR - Right.MeanR) + std::fabs(Left.MeanG - Right.MeanG)
					+ std::fabs(Left.MeanB - Right.MeanB);
				if (Delta > 0.5f || Left.DistinctColors != Right.DistinctColors)
				{
					++DistinctPairs;
				}
			}
		}
		Checks.push_back(FWorldCheck{ bAllPresent && bAllSized,
			"every benchmark PNG exists and decoded back at 1280x720" });
		Checks.push_back(FWorldCheck{ bAllContent,
			"every benchmark PNG is a real render (not black, not a flat colour)" });
		Checks.push_back(FWorldCheck{ CaptureReportEntries.size() < 2 || DistinctPairs > 0,
			"the benchmark viewpoints differ from each other in their own pixels" });

		std::string ReportError;
		const bool  bReport = WriteBenchmarkReport(&ReportError);
		Checks.push_back(FWorldCheck{ bReport,
			"benchmark_report.json written with per-image pixel statistics" });
		if (!bReport && OutError != nullptr)
		{
			*OutError = ReportError;
		}
		return Captured > 0;
	}

	/// @brief Publishes the HUD once and appends the gates that can only be judged at the very end.
	void Finalize()
	{
		if (!bLoaded)
		{
			return;
		}
		if (Services.UI != nullptr)
		{
			PublishHud();
		}
		if (!Config.bAutoTest)
		{
			return;
		}
		// `PublishHud` filled `LastHudText` with the tree this frame really declares, so the check is
		// about the DECLARATION the renderer received, not about a string built for the check.
		Checks.push_back(FWorldCheck{ LastHudText.find("Beacons: ") != std::string::npos,
			"the HUD declares the mission progress line ('Beacons: X / N')" });
		Checks.push_back(FWorldCheck{ LastHudText.find("WorldPartition: ") != std::string::npos,
			"the HUD declares the live WorldPartition cell counters" });
		Checks.push_back(FWorldCheck{ LastHudText.find("Physics: ") != std::string::npos,
			"the HUD declares the physics triangle-mesh / triangle counters" });
		Checks.push_back(FWorldCheck{ Stats.ActivatedBeacons >= 1,
			"at least one relic beacon was activated by the automated run ("
				+ std::to_string(Stats.ActivatedBeacons) + " / "
				+ std::to_string(Stats.BeaconCount) + ")" });
		Checks.push_back(FWorldCheck{ FallRecoveries == 0,
			"the run never had to re-seat the character (0 fall-through recoveries)" });

		// ── The ZERO-LOSS gate: every object this run spawned is really in the GPU scene ─────────────
		//
		// This is the assertion the "the level is full of holes" report was missing. `SetInstances`
		// truncates at the plugin's instance ceiling, and a truncated tail is invisible from the ECS side
		// (the entities exist, the picture just does not show them). Comparing the LIVE instance count
		// against the spawned count turns that into a hard number: a whole-mesh world publishes exactly
		// ONE instance per entity, so a Cluster-LOD world can only ever be >= it.
		if (Maho::IGPUDrivenService* const GPUScene = Maho::GetGPUDriven())
		{
			const std::size_t Published = GPUScene->GetInstanceCount();
			const Maho::FGPUDrivenFrameStats FrameStats = GPUScene->GetLastFrameStats();
			Checks.push_back(FWorldCheck{ Published >= Stats.InstanceCount,
				"EVERY spawned object is in the GPU scene (" + std::to_string(Published)
					+ " published / " + std::to_string(Stats.InstanceCount)
					+ " spawned, " + std::to_string(FrameStats.MeshRanges) + " mesh ranges, "
					+ std::to_string(FrameStats.Instances) + " instances in the last frame's table" });
			// The overflow counters are the plugin's own report of geometry it refused to draw. Both are
			// `0` on a healthy frame; a non-zero value is the "hole in the picture" made visible.
			Checks.push_back(FWorldCheck{ FrameStats.BucketOverflowCount == 0u
					&& FrameStats.DeferredOverflowCount == 0u,
				"the cull never overflowed a bucket or the deferred queue ("
					+ std::to_string(FrameStats.BucketOverflowCount) + " / "
					+ std::to_string(FrameStats.DeferredOverflowCount) + ")" });
		}
	}

	/// @brief Feeds the HUD the frame rate the host measured (called once per frame by `main`).
	void SetFps(float Fps) noexcept { LastFps = Fps; }

private:
	// ── the nested value types (declared FIRST: every inline member body below names them) ───────

	/// @brief One interactive relic beacon (its two visible entities + its activation state).
	struct FBeacon
	{
		Maho::FVec3   Position{};
		Maho::FEntity Pillar{};
		Maho::FEntity Core{};
		bool          bActivated = false;
	};

	/// @brief One line of the `benchmark_report.json` `images[]` array.
	struct FCaptureReportEntry
	{
		std::string Id;
		std::string File;
		Maho::FVec3 Position{};
		Maho::FVec3 Target{};
		FImageStats Stats;
		bool        bHasReference = false;
		std::string ReferencePath;
		FImageStats ReferenceStats;
		float       LumaDelta     = 0.0f;
		float       ColorDistance = 0.0f;
	};

	// ── the imported world's own focus / light re-rank ──────────────────────────────────────────

	/// @brief The camera / player position the streaming focus and the light ranking use.
	[[nodiscard]] Maho::FVec3 CurrentFocusPosition() const noexcept
	{
		if (Config.bPlayMode)
		{
			return Character.FeetPosition + Maho::FVec3{ 0.0f, KEyeHeight, 0.0f };
		}
		if (Services.World != nullptr && Services.CameraEntity.IsValid())
		{
			if (const Maho::FTransformComponent* Pose =
					Services.World->GetComponent<Maho::FTransformComponent>(Services.CameraEntity);
				Pose != nullptr)
			{
				return Pose->Position;
			}
		}
		return Manifest.PlayerStarts.empty() ? Maho::FVec3{} : Manifest.PlayerStarts.front().Position;
	}

	/// @brief Hands the importer the host's own beacon lamps and re-ranks the table around `Focus`.
	///
	/// The importer appends these AFTER the manifest's ranked entries, exactly like this host used to
	/// append them itself -- which is why the beacon colour / radius / height offset below is spelled the
	/// same way it always was: it is the value the 27 benchmark shots were proved against.
	void RefreshLights(const Maho::FVec3& Focus)
	{
		if (Importer == nullptr)
		{
			return;
		}
		BeaconLights.clear();
		BeaconLights.reserve(Beacons.size());
		for (const FBeacon& Beacon : Beacons)
		{
			Maho::FProjectSupplementLight Light;
			Light.Position    = Beacon.Position + Maho::FVec3{ 0.0f, 1.6f, 0.0f };
			Light.Color       = Beacon.bActivated ? Maho::FVec3{ 0.20f, 1.35f, 1.05f }
												  : Maho::FVec3{ 1.35f, 0.72f, 0.22f };
			Light.Radius      = 9.0f;
			Light.Type        = 0;
			Light.bCastShadow = false;
			BeaconLights.push_back(Light);
		}
		Importer->SetSupplementLights(BeaconLights);
		Importer->RefreshEnvironmentLights(Focus);
	}

	// ── the demo scene ─────────────────────────────────────────────────────────────────────────

	/// @brief Clears the host's 48-cube demo scene, keeping (but parking) its script actor.
	/// @return How many demo entities were destroyed.
	std::size_t ClearDemoScene()
	{
		if (Services.World == nullptr)
		{
			return 0;
		}
		std::vector<Maho::FEntity> Doomed;
		const Maho::FEntity        ScriptActor = Services.ScriptActor;
		Services.World->GetRegistry()->Query().WithAll<Maho::FMeshRenderComponent>().ForEach(
			[&Doomed, ScriptActor](Maho::FEntity Entity, Maho::FTransformComponent& Transform,
				Maho::FMeshRenderComponent& Mesh)
			{
				if (Entity == ScriptActor)
				{
					Mesh.bVisible      = false;
					Transform.Position = Maho::FVec3{ 0.0f, -5000.0f, 0.0f };
					return;
				}
				Doomed.push_back(Entity);
			});
		for (const Maho::FEntity Entity : Doomed)
		{
			(void)Services.World->DestroyEntity(Entity);
		}
		return Doomed.size();
	}

	// ── the player ─────────────────────────────────────────────────────────────────────────────

	void SpawnPlayer()
	{
		if (Services.World == nullptr || Services.Physics == nullptr)
		{
			return;
		}
		Maho::FVec3 Desired{ 0.0f, 0.0f, 0.0f };
		float       Yaw = 0.0f;
		int         StartIndex = -1;
		if (!Manifest.PlayerStarts.empty())
		{
			Desired = Manifest.PlayerStarts.front().Position;
			Yaw     = Manifest.PlayerStarts.front().YawRadians;
		}
		else
		{
			const Maho::FVec3 Centre = (Manifest.BoundsMin + Manifest.BoundsMax) * 0.5f;
			Desired = Centre + Maho::FVec3{ 0.0f, 5.0f, 0.0f };
		}

		// ── Which authored start can a body actually STAND on? ───────────────────────────────────────
		//
		// A converted world's data is not guaranteed to keep a floor under every `PlayerStart` (the
		// converter exports static mesh actors; a landscape, a collision-only volume or a culled HLOD
		// cell is simply not there). Every start is therefore probed with a REAL downward raycast, and
		// the first one with ground under it wins; the first start is then widened into a deterministic
		// spiral before the module settles for "spawn in the air and fall".
		Maho::FVec3 Feet{};
		bool        bGrounded = false;
		for (std::size_t Index = 0; Index < Manifest.PlayerStarts.size() && !bGrounded; ++Index)
		{
			const FWorldPlayerStartDesc& Start = Manifest.PlayerStarts[Index];
			if (FindGroundedSpawn(Start.Position, Feet))
			{
				bGrounded  = true;
				Yaw        = Start.YawRadians;
				StartIndex = static_cast<int>(Index);
			}
		}
		if (!bGrounded && !Manifest.PlayerStarts.empty())
		{
			const Maho::FVec3 Anchor = Manifest.PlayerStarts.front().Position;
			for (int Ring = 1; Ring <= 30 && !bGrounded; ++Ring)
			{
				const float Radius = 2.0f * static_cast<float>(Ring);
				for (int Step = 0; Step < 16 && !bGrounded; ++Step)
				{
					const float Angle = static_cast<float>(Step) * (2.0f * Maho::KPi / 16.0f);
					const Maho::FVec3 Candidate{ Anchor.X + std::cos(Angle) * Radius, Anchor.Y,
						Anchor.Z + std::sin(Angle) * Radius };
					if (FindGroundedSpawn(Candidate, Feet))
					{
						bGrounded  = true;
						Yaw        = Manifest.PlayerStarts.front().YawRadians;
						StartIndex = 0;
					}
				}
			}
		}
		if (!bGrounded)
		{
			Feet = Desired + Maho::FVec3{ 0.0f, 0.2f, 0.0f };
		}

		Maho::FCharacterMovementState State;
		State.FeetPosition = Feet;
		State.MoveModeType = Maho::ECharacterMoveModeType::Falling;
		Character     = State;
		PlayerYaw     = Yaw;
		CameraPitch   = -0.06f;
		SpawnPosition = Character.FeetPosition;
		GroundHeightHint  = Character.FeetPosition.Y;
		MinimumFeetHeight = Character.FeetPosition.Y;
		Checks.push_back(FWorldCheck{ bGrounded,
			"the character spawned on the imported collision (PlayerStart #" + std::to_string(StartIndex)
				+ " -> " + FormatVector(Character.FeetPosition) + ")" });

		// The visible avatar: a body, a head and a halo, all three driven from the capsule state.
		Maho::FTransformComponent  BodyPose;
		Maho::FMeshRenderComponent BodyMesh;
		BodyMesh.MeshId        = Services.Kit->GetBuiltinMeshId(0); // Cube
		BodyMesh.BaseColor     = Maho::FVec4{ 0.16f, 0.80f, 0.92f, 1.0f };
		BodyMesh.Roughness     = 0.35f;
		BodyMesh.Metallic      = 0.15f;
		BodyMesh.EmissiveColor = Maho::FVec4{ 0.05f, 0.55f, 0.75f, 0.35f };
		BodyEntity = Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
			BodyPose, BodyMesh);

		Maho::FTransformComponent  HeadPose;
		Maho::FMeshRenderComponent HeadMesh;
		HeadMesh.MeshId        = Services.Kit->GetBuiltinMeshId(2); // Sphere
		HeadMesh.BaseColor     = Maho::FVec4{ 0.92f, 0.86f, 0.72f, 1.0f };
		HeadMesh.Roughness     = 0.45f;
		HeadMesh.EmissiveColor = Maho::FVec4{ 0.55f, 0.42f, 0.20f, 0.25f };
		HeadEntity = Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
			HeadPose, HeadMesh);

		Maho::FTransformComponent  HaloPose;
		Maho::FMeshRenderComponent HaloMesh;
		HaloMesh.MeshId        = Services.Kit->GetBuiltinMeshId(2); // Sphere
		HaloMesh.BaseColor     = Maho::FVec4{ 0.30f, 0.95f, 1.00f, 1.0f };
		HaloMesh.Roughness     = 0.20f;
		HaloMesh.EmissiveColor = Maho::FVec4{ 0.35f, 0.95f, 1.00f, 0.85f };
		HaloEntity = Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
			HaloPose, HaloMesh);
		Checks.push_back(FWorldCheck{ BodyEntity.IsValid() && HeadEntity.IsValid() && HaloEntity.IsValid(),
			"the player avatar entities were created (body + head + halo)" });
		UpdateAvatarEntities();
		UpdateCameraPose();
	}

	/// @brief Finds the exact ground under `Desired` with a real raycast, nudged for a free capsule.
	/// @param bAllowNudge When true (the spawn case) a small deterministic ring around the point is
	///        probed too, so an authored point inside a pillar does not trap the body. A
	///        placement (a beacon) passes `false`: its XZ must be exactly the requested one.
	[[nodiscard]] bool FindGroundedSpawn(const Maho::FVec3& Desired, Maho::FVec3& OutFeet,
		bool bAllowNudge = true) const
	{
		if (Services.Physics == nullptr)
		{
			return false;
		}
		static constexpr float KOffsets[][2] = {
			{ 0.0f, 0.0f }, { 1.5f, 0.0f }, { -1.5f, 0.0f }, { 0.0f, 1.5f }, { 0.0f, -1.5f },
			{ 3.0f, 0.0f }, { -3.0f, 0.0f }, { 0.0f, 3.0f }, { 0.0f, -3.0f },
			{ 6.0f, 0.0f }, { -6.0f, 0.0f }, { 0.0f, 6.0f }, { 0.0f, -6.0f },
		};
		const std::size_t OffsetCount = bAllowNudge
			? (sizeof(KOffsets) / sizeof(KOffsets[0]))
			: std::size_t{ 1 };
		for (std::size_t Index = 0; Index < OffsetCount; ++Index)
		{
			const auto&       Offset = KOffsets[Index];
			const Maho::FVec3 Probe{ Desired.X + Offset[0], Desired.Y + 4.0f, Desired.Z + Offset[1] };
			Maho::FRaycastHit Hit;
			if (!Services.Physics->Raycast(Probe, Maho::FVec3{ 0.0f, -1.0f, 0.0f }, 80.0f, Hit)
				|| !Hit.bHit)
			{
				continue;
			}
			const Maho::FVec3 Feet{ Hit.Point.X, Hit.Point.Y + 0.12f, Hit.Point.Z };
			// Clearing test: the capsule's own column must be free above the surface it stands on.
			Maho::FRaycastHit Ceiling;
			const Maho::FVec3 Head{ Feet.X, Feet.Y + 0.30f, Feet.Z };
			if (Services.Physics->Raycast(Head, Maho::FVec3{ 0.0f, 1.0f, 0.0f }, 2.0f, Ceiling)
				&& Ceiling.bHit)
			{
				continue;
			}
			OutFeet = Feet;
			return true;
		}
		return false;
	}

	void StepCharacter(const FWorldInput& Input, float DeltaSeconds)
	{
		if (Services.Physics == nullptr || DeltaSeconds <= 0.0f)
		{
			return;
		}
		Maho::FCharacterMoveInput MoveInput;
		MoveInput.Dt = DeltaSeconds;

		const Maho::FVec3 Forward = FlatForward(PlayerYaw);
		const Maho::FVec3 Right   = FlatRight(PlayerYaw);
		const float       AxisForward = (Input.bForward ? 1.0f : 0.0f) - (Input.bBackward ? 1.0f : 0.0f);
		const float       AxisRight   = (Input.bRight ? 1.0f : 0.0f) - (Input.bLeft ? 1.0f : 0.0f);
		Maho::FVec3       Wish = Forward * AxisForward + Right * AxisRight;
		if (Wish.LengthSq() > 0.0f)
		{
			const float Speed = KWalkSpeed * (Input.bSprint ? KSprintScale : 1.0f);
			Wish = Wish.Normalized() * Speed;
		}
		MoveInput.WishHorizontalVelocity = Wish;
		MoveInput.bJumpPressed           = Input.bJumpPressed;
		Character = Services.Physics->StepCharacterMovement(Character, MoveInput, MoveConfig);

		// A character that somehow leaves the world (a hole in the imported collision) is re-seated
		// instead of falling forever; the reset is deterministic and counted for the acceptance gate.
		if (Character.FeetPosition.Y < SpawnPosition.Y - 120.0f)
		{
			Character.FeetPosition = SpawnPosition + Maho::FVec3{ 0.0f, 0.2f, 0.0f };
			Character.Velocity     = Maho::FVec3{};
			++FallRecoveries;
		}
		if (Character.bOnGround)
		{
			GroundHeightHint = Character.FeetPosition.Y;
		}
		MinimumFeetHeight = (std::min)(MinimumFeetHeight, Character.FeetPosition.Y);
		MaxAirborneHeight = (std::max)(MaxAirborneHeight, Character.FeetPosition.Y - GroundHeightHint);
	}

	/// @brief The third-person spring arm / first-person camera, written into the primary camera entity.
	void UpdateCameraPose()
	{
		if (Services.World == nullptr || !Services.CameraEntity.IsValid())
		{
			return;
		}
		Maho::FTransformComponent* Pose =
			Services.World->GetComponent<Maho::FTransformComponent>(Services.CameraEntity);
		Maho::FCameraComponent* Lens =
			Services.World->GetComponent<Maho::FCameraComponent>(Services.CameraEntity);
		if (Pose == nullptr || Lens == nullptr)
		{
			return;
		}
		const Maho::FVec3 Head = Character.FeetPosition + Maho::FVec3{ 0.0f, KEyeHeight, 0.0f };
		const float       CosPitch = std::cos(CameraPitch);
		const Maho::FVec3 Forward{ -std::sin(PlayerYaw) * CosPitch, std::sin(CameraPitch),
			-std::cos(PlayerYaw) * CosPitch };
		const Maho::FVec3 TargetPoint = Head + Forward * 100.0f;

		Maho::FVec3 Eye = Head;
		if (!bFirstPerson)
		{
			float ArmLength = KArmLength;
			if (Services.Physics != nullptr)
			{
				// The anti-clip spring arm: a real raycast from the head BACKWARDS along the arm. The
				// camera stops a padding short of whatever it hits, so it can never end up behind a wall.
				Maho::FRaycastHit Hit;
				if (Services.Physics->Raycast(Head, -Forward, KArmLength + KArmWallPadding, Hit) && Hit.bHit)
				{
					ArmLength = (std::max)(0.6f, Hit.Distance - KArmWallPadding);
				}
			}
			Eye = Head - Forward * ArmLength;
		}
		else
		{
			Eye = Head + Forward * 0.08f;
		}
		Pose->Position      = Eye;
		Pose->RotationEuler = Maho::FVec3{};
		Lens->Target        = TargetPoint;
		Lens->Up            = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Lens->FovYRadians   = bFirstPerson ? (0.95f) : (1.02f);
		Lens->NearZ         = 0.05f;
		Lens->FarZ          = 1200.0f;
		Lens->bPrimary      = true;
		LastCameraPosition  = Eye;
		LastCameraTarget    = TargetPoint;
	}

	void PlaceFreeCameraAtStart()
	{
		Maho::FVec3 Position{ 0.0f, 3.0f, 8.0f };
		Maho::FVec3 Target{ 0.0f, 1.0f, 0.0f };
		if (!Manifest.PlayerStarts.empty())
		{
			const FWorldPlayerStartDesc& Start = Manifest.PlayerStarts.front();
			const Maho::FVec3            Forward = FlatForward(Start.YawRadians);
			Position = Start.Position + Maho::FVec3{ 0.0f, 1.7f, 0.0f };
			Target   = Position + Forward * 40.0f;
		}
		else if (!Manifest.BenchmarkCameras.empty())
		{
			Position = Manifest.BenchmarkCameras.front().Position;
			Target   = Manifest.BenchmarkCameras.front().Target;
		}
		ApplyCameraPose(Position, Target, 60.0f * Maho::KDegToRad, 0.1f, 1200.0f);
	}

	// ── beacons ────────────────────────────────────────────────────────────────────────────────

	void SpawnBeacons()
	{
		if (Services.World == nullptr || Services.Physics == nullptr)
		{
			return;
		}
		std::vector<Maho::FVec3> Candidates;
		// The FIRST beacon sits in front of the player, ~4 m away: visible on the very first frame
		// and trivially reachable by the automated walk.
		const Maho::FVec3 Forward = FlatForward(PlayerYaw);
		for (const float Distance : { 4.0f, 4.6f, 3.4f, 5.2f })
		{
			for (const float Angle : { 0.0f, 0.45f, -0.45f, 0.9f, -0.9f, 1.5f, -1.5f })
			{
				Candidates.push_back(Character.FeetPosition + RotateFlat(Forward, Angle) * Distance);
			}
		}
		for (std::size_t Index = 1; Index < Manifest.PlayerStarts.size(); ++Index)
		{
			Candidates.push_back(Manifest.PlayerStarts[Index].Position);
		}
		for (int Step = 0; Step < 12; ++Step)
		{
			const float Angle = static_cast<float>(Step) * (2.0f * Maho::KPi / 12.0f);
			Candidates.push_back(Character.FeetPosition
				+ Maho::FVec3{ std::sin(Angle) * 9.0f, 0.0f, std::cos(Angle) * 9.0f });
		}

		for (const Maho::FVec3& Candidate : Candidates)
		{
			if (Beacons.size() >= KBeaconTargetCount)
			{
				break;
			}
			Maho::FVec3 Feet;
			if (!FindGroundedSpawn(Candidate, Feet, /*bAllowNudge=*/false))
			{
				continue;
			}
			bool bTooClose = false;
			for (const FBeacon& Existing : Beacons)
			{
				if ((Existing.Position - Feet).LengthSq() < 9.0f)
				{
					bTooClose = true;
					break;
				}
			}
			if (bTooClose)
			{
				continue;
			}
			FBeacon Beacon;
			Beacon.Position = Feet;
			Beacons.push_back(Beacon);
			CreateBeaconEntities(Beacons.back());
		}
		Stats.BeaconCount = static_cast<std::uint32_t>(Beacons.size());
		Checks.push_back(FWorldCheck{ Stats.BeaconCount >= 5,
			"relic beacons placed on reachable ground (" + std::to_string(Stats.BeaconCount) + ")" });
		if (!Beacons.empty())
		{
			const Maho::FVec3 Delta = Beacons.front().Position - Character.FeetPosition;
			Checks.push_back(FWorldCheck{ Delta.Length() <= 6.5f,
				"the first beacon is within easy sight / reach of the spawn ("
					+ FormatScalar(Delta.Length()) + " m)" });
		}
	}

	void CreateBeaconEntities(FBeacon& Beacon)
	{
		if (Services.World == nullptr)
		{
			return;
		}
		Maho::FTransformComponent Pose;
		Pose.Position = Beacon.Position + Maho::FVec3{ 0.0f, 1.1f, 0.0f };
		Pose.Scale    = Maho::FVec3{ 0.16f, 2.2f, 0.16f };
		Maho::FMeshRenderComponent Mesh;
		Mesh.MeshId        = Services.Kit->GetBuiltinMeshId(0); // Cube
		Mesh.BaseColor     = Maho::FVec4{ 1.0f, 0.72f, 0.25f, 1.0f };
		Mesh.Roughness     = 0.30f;
		Mesh.EmissiveColor = Maho::FVec4{ 1.0f, 0.62f, 0.18f, 1.35f };
		Beacon.Pillar = Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
			Pose, Mesh);

		Maho::FTransformComponent CorePose;
		CorePose.Position = Beacon.Position + Maho::FVec3{ 0.0f, 2.35f, 0.0f };
		CorePose.Scale    = Maho::FVec3{ 0.34f, 0.34f, 0.34f };
		Maho::FMeshRenderComponent CoreMesh;
		CoreMesh.MeshId        = Services.Kit->GetBuiltinMeshId(2); // Sphere
		CoreMesh.BaseColor     = Maho::FVec4{ 1.0f, 0.85f, 0.45f, 1.0f };
		CoreMesh.Roughness     = 0.15f;
		CoreMesh.EmissiveColor = Maho::FVec4{ 1.0f, 0.78f, 0.30f, 2.0f };
		Beacon.Core = Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
			CorePose, CoreMesh);
	}

	void UpdateBeacons(bool bInteractPressed)
	{
		NearestBeacon           = -1;
		float NearestDistanceSq = KInteractRange * KInteractRange;
		for (std::size_t Index = 0; Index < Beacons.size(); ++Index)
		{
			const Maho::FVec3 Delta      = Beacons[Index].Position - Character.FeetPosition;
			const float       DistanceSq = Delta.X * Delta.X + Delta.Z * Delta.Z;
			if (DistanceSq < NearestDistanceSq)
			{
				NearestDistanceSq = DistanceSq;
				NearestBeacon     = static_cast<int>(Index);
			}
		}
		if (bInteractPressed && NearestBeacon >= 0)
		{
			++InteractionsFired;
			ActivateBeacon(static_cast<std::size_t>(NearestBeacon));
		}
	}

	/// @brief Activates one beacon: the visual flips, the score advances.
	void ActivateBeacon(std::size_t Index)
	{
		if (Index >= Beacons.size() || Beacons[Index].bActivated)
		{
			return;
		}
		FBeacon& Beacon   = Beacons[Index];
		Beacon.bActivated = true;
		++Stats.ActivatedBeacons;

		if (Services.World != nullptr)
		{
			if (Maho::FMeshRenderComponent* Mesh =
					Services.World->GetComponent<Maho::FMeshRenderComponent>(Beacon.Pillar);
				Mesh != nullptr)
			{
				Mesh->BaseColor     = Maho::FVec4{ 0.25f, 1.0f, 0.80f, 1.0f };
				Mesh->EmissiveColor = Maho::FVec4{ 0.15f, 1.0f, 0.75f, 1.35f };
			}
			if (Maho::FMeshRenderComponent* Mesh =
					Services.World->GetComponent<Maho::FMeshRenderComponent>(Beacon.Core);
				Mesh != nullptr)
			{
				Mesh->BaseColor     = Maho::FVec4{ 0.55f, 1.0f, 0.95f, 1.0f };
				Mesh->EmissiveColor = Maho::FVec4{ 0.35f, 1.0f, 0.95f, 2.2f };
			}
		}
		LastActivatedBeacon = static_cast<int>(Index);
		bStageClear         = (Stats.ActivatedBeacons >= Stats.BeaconCount) && (Stats.BeaconCount > 0);
	}

	void UpdateAvatarEntities()
	{
		if (Services.World == nullptr)
		{
			return;
		}
		const bool bVisible = !bFirstPerson;
		const Maho::FVec3 Feet = Character.FeetPosition;
		if (Maho::FTransformComponent* Pose =
				Services.World->GetComponent<Maho::FTransformComponent>(BodyEntity);
			Pose != nullptr)
		{
			Pose->Position      = Feet + Maho::FVec3{ 0.0f, 0.86f, 0.0f };
			Pose->RotationEuler = Maho::FVec3{ 0.0f, PlayerYaw, 0.0f };
			Pose->Scale         = Maho::FVec3{ 0.62f, 1.05f, 0.62f };
		}
		if (Maho::FTransformComponent* Pose =
				Services.World->GetComponent<Maho::FTransformComponent>(HeadEntity);
			Pose != nullptr)
		{
			Pose->Position = Feet + Maho::FVec3{ 0.0f, 1.62f, 0.0f };
			Pose->Scale    = Maho::FVec3{ 0.30f, 0.32f, 0.30f };
		}
		if (Maho::FTransformComponent* Pose =
				Services.World->GetComponent<Maho::FTransformComponent>(HaloEntity);
			Pose != nullptr)
		{
			Pose->Position = Feet + Maho::FVec3{ 0.0f, 0.95f, 0.0f };
			const float Pulse = 0.78f + 0.06f * std::sin(AvatarPulse += 0.08f);
			Pose->Scale       = Maho::FVec3{ Pulse, 0.06f, Pulse };
		}
		for (const Maho::FEntity Entity : { BodyEntity, HeadEntity, HaloEntity })
		{
			if (Maho::FMeshRenderComponent* Mesh =
					Services.World->GetComponent<Maho::FMeshRenderComponent>(Entity);
				Mesh != nullptr)
			{
				Mesh->bVisible = bVisible;
			}
		}
		LastAvatarPosition = Feet;
	}

	// ── the automated acceptance ───────────────────────────────────────────────────────────────

	/// @brief Injects the scripted intent: settle, walk to the first beacon, jump, interact.
	void DriveAutoTest(FWorldInput& Input)
	{
		++AutoTestFrames;
		constexpr std::uint32_t KSettleFrames = 30;
		if (AutoTestFrames <= KSettleFrames)
		{
			bAutoTestPhaseMove = false;
			return;
		}
		bAutoTestPhaseMove = true;
		// Phase 2 (after the beacon): a long diagonal sprint across the factory floor -- several floor
		// panels, corridor seams and a jump -- to prove the two-tier collision bake really covers the
		// whole walkable map, not just the spawn room.
		if (bAutoTestRoam)
		{
			// Patrol rather than a straight line: a factory bay has walls, and a fixed diagonal would
			// stop after a few metres on one level and run 30 m on another. Every 80 frames the strafe
			// direction flips, so the run keeps walking (and crossing seams) in ANY layout.
			const std::uint32_t RoamFrame = AutoTestFrames - RoamStartFrame;
			const std::uint32_t Segment   = RoamFrame / 120u;
			// A square patrol: every 120 frames the yaw turns 90 degrees and the strafe flips, so the walk
			// keeps finding floor in ANY room instead of grinding into one wall for five seconds.
			PlayerYaw     = RoamStartYaw + static_cast<float>(Segment) * 1.5707963f;
			Input.bForward = true;
			Input.bRight   = (Segment % 2u) == 1u;
			Input.bSprint  = true;
			if (RoamFrame == 60u)
			{
				Input.bJumpPressed = true;
			}
			return;
		}
		if (!Beacons.empty())
		{
			// Aim straight at the first beacon (the "camera-relative forward" is the player's yaw).
			const Maho::FVec3 ToBeacon = Beacons.front().Position - Character.FeetPosition;
			if (ToBeacon.LengthSq() > 1.0e-4f)
			{
				PlayerYaw = std::atan2(-ToBeacon.X, -ToBeacon.Z);
			}
		}
		Input.bForward = true;
		Input.bSprint  = (AutoTestFrames > KSettleFrames + 20u);
		// One jump, mid-walk: the acceptance needs an airborne frame AND a safe landing afterwards.
		if (AutoTestFrames == KSettleFrames + 12u)
		{
			Input.bJumpPressed = true;
		}
		// Interaction: fire as soon as the beacon is inside the interaction range AND the body has really
		// walked. The distance guard is deliberate: the acceptance has to prove movement, not "a beacon
		// happened to be under the spawn".
		if (NearestBeacon >= 0 && !Beacons[static_cast<std::size_t>(NearestBeacon)].bActivated)
		{
			const Maho::FVec3 Walked = Character.FeetPosition - GateFeetAfterSettle;
			if (Walked.Length() > 1.5f || AutoTestFrames > 600u)
			{
				Input.bInteractPressed = true;
			}
		}
	}

	/// @brief The falsifiable gates of the automated run, evaluated at their own frame numbers.
	void RunAutoTestGates(float DeltaSeconds)
	{
		(void)DeltaSeconds;
		constexpr std::uint32_t KSettleFrames = 30;
		if (AutoTestFrames == KSettleFrames)
		{
			Checks.push_back(FWorldCheck{ Character.bOnGround,
				"after 30 settling frames the character reports bOnGround == true" });
			Checks.push_back(FWorldCheck{
				std::fabs(Character.FeetPosition.Y - SpawnPosition.Y) < 2.0f
					&& Character.FeetPosition.Y > SpawnPosition.Y - 3.0f,
				"the character's feet stayed on the imported ground (no fall-through): Y="
					+ FormatScalar(Character.FeetPosition.Y) + " vs spawn "
					+ FormatScalar(SpawnPosition.Y) });
			GateFeetAfterSettle = Character.FeetPosition;
		}

		if (AutoTestFrames == 90u && !bNanoStatsChecked)
		{
			bNanoStatsChecked = true;
			if (Maho::IGPUDrivenService* const Driven = Maho::GetGPUDriven();
				Driven != nullptr && Driven->IsNanoObjectQueueEnabled())
			{
				const Maho::FGPUDrivenNanoObjectStats Nano = Driven->GetNanoObjectQueueStats();
				std::printf("[plan-B] objects=%u visibleClusters=%u nodesPeak=%u clustersPeak=%u "
							"overflow=%u/%u levels=%u\n",
					Nano.NanoObjectCount, Nano.VisibleClustersCount, Nano.CandidateNodesPeak,
					Nano.CandidateClustersPeak, Nano.NodeOverflowCount, Nano.ClusterOverflowCount,
					Nano.BfsLevels);
				Checks.push_back(FWorldCheck{ Nano.bActive && Nano.NanoObjectCount > 0u
						&& Nano.VisibleClustersCount > 0u && Nano.NodeOverflowCount == 0u
						&& Nano.ClusterOverflowCount == 0u,
					"plan-B: 1 object = 1 instance, GPU BFS produced "
						+ std::to_string(Nano.VisibleClustersCount) + " visible cluster(s) from "
						+ std::to_string(Nano.NanoObjectCount) + " object(s), "
						+ std::to_string(Nano.NodeOverflowCount) + " node / "
						+ std::to_string(Nano.ClusterOverflowCount) + " cluster overflow" });
			}
		}

		if (MaxAirborneHeight > 0.30f)
		{
			bJumpObserved = true;
		}
		if (bJumpObserved && Character.bOnGround && !bLandedAfterJump && AutoTestFrames > KSettleFrames + 14u)
		{
			bLandedAfterJump = true;
			Checks.push_back(FWorldCheck{ true,
				"the jump rose off the ground (apex +" + FormatScalar(MaxAirborneHeight)
					+ " m) and landed safely again" });
		}

		if (Stats.ActivatedBeacons >= 1 && !bInteractGateDone)
		{
			bInteractGateDone = true;
			const Maho::FVec3 Displacement = Character.FeetPosition - GateFeetAfterSettle;
			Checks.push_back(FWorldCheck{ Displacement.Length() > 1.5f,
				"the character really walked (> 1.5 m moved: " + FormatScalar(Displacement.Length())
					+ " m)" });
			Checks.push_back(FWorldCheck{ Stats.ActivatedBeacons >= 1,
				"pressing [E] inside 3.5 m activated a relic beacon ("
					+ std::to_string(Stats.ActivatedBeacons) + " / "
					+ std::to_string(Stats.BeaconCount) + ")" });
			Checks.push_back(FWorldCheck{ FallRecoveries == 0,
				"the automated run never fell through the imported collision" });
			// Enter phase 2 instead of ending: patrol > 25 m across floor seams + a jump.
			bAutoTestRoam      = true;
			RoamStartFrame     = AutoTestFrames;
			RoamStartFeet      = Character.FeetPosition;
			RoamLastFeet       = Character.FeetPosition;
			RoamDistanceWalked = 0.0f;
			RoamStartYaw       = PlayerYaw;
		}

		if (bAutoTestRoam && !bAutoTestFinished)
		{
			const Maho::FVec3 Step = Character.FeetPosition - RoamLastFeet;
			RoamDistanceWalked += std::sqrt(Step.X * Step.X + Step.Z * Step.Z);
			RoamLastFeet = Character.FeetPosition;
		}

		if (bAutoTestRoam && AutoTestFrames >= RoamStartFrame + 720u && !bAutoTestFinished)
		{
			Checks.push_back(FWorldCheck{ RoamDistanceWalked >= 25.0f,
				"phase 2: the character walked " + FormatScalar(RoamDistanceWalked)
					+ " m across the factory floor (target >= 25 m, multiple floor seams)" });
			Checks.push_back(FWorldCheck{ FallRecoveries == 0,
				"phase 2: 0 fall-throughs over the 25 m+ floor-seam run (FallRecoveries == 0)" });
			bAutoTestFinished = true;
		}
		if (AutoTestFrames > 1500u && !bAutoTestFinished)
		{
			// A hard stop, so a world that cannot be walked to a beacon still TERMINATES with the
			// gates above recorded as failures instead of hanging the build machine.
			bAutoTestFinished = true;
			Checks.push_back(FWorldCheck{ false,
				"the automated walk reached the first beacon within 1500 frames" });
		}
	}

	// ── HUD ────────────────────────────────────────────────────────────────────────────────────

	void BuildHudNodes(Maho::FUIBuilder& Builder)
	{
		const char* ModeText = bFreeCam ? "FREE CAM" : (bFirstPerson ? "PLAY [1st Person]"
																	: "PLAY [3rd Person]");
		char Line[256] = {};
		std::snprintf(Line, sizeof(Line), "%s  FPS %.1f", ModeText, LastFps);
		Builder.ColoredText("Maho World: " + (Manifest.WorldName.empty() ? std::string("(unnamed)")
																	   : Manifest.WorldName),
			Maho::FVec4{ 0.55f, 0.95f, 0.75f, 1.0f });
		Builder.ColoredText(Line, Maho::FVec4{ 1.0f, 0.88f, 0.42f, 1.0f });

		std::snprintf(Line, sizeof(Line), "Pos (%.1f, %.1f, %.1f)", static_cast<double>(Character.FeetPosition.X),
			static_cast<double>(Character.FeetPosition.Y), static_cast<double>(Character.FeetPosition.Z));
		Builder.Text(Line);
		std::snprintf(Line, sizeof(Line), "Speed %.2f m/s  %s", static_cast<double>(HorizontalSpeed(Character)),
			Character.bOnGround ? "GROUNDED" : "AIRBORNE");
		Builder.Text(Line);
		std::snprintf(Line, sizeof(Line), "WorldPartition: %u registered / %u active cells  entities %zu",
			static_cast<unsigned>(Stats.RegisteredCells), static_cast<unsigned>(Stats.ActiveCells),
			Services.World != nullptr ? Services.World->GetEntityCount() : std::size_t{ 0 });
		Builder.Text(Line);
		std::snprintf(Line, sizeof(Line), "Physics: %u triangle meshes / %llu triangles",
			static_cast<unsigned>(Stats.PhysicsMeshCount),
			static_cast<unsigned long long>(Stats.PhysicsTriangleCount));
		Builder.Text(Line);
		// The multi-material accounting, on screen: how many `.glb` files turned into how many slot meshes,
		// how many objects were split, and the cluster estimate against the GPU-driven arena.
		std::snprintf(Line, sizeof(Line), "SubMesh: %u files / %u slot meshes / %u split  clusters ~%u",
			static_cast<unsigned>(Stats.MeshAssetCount), static_cast<unsigned>(Stats.SubMeshCount),
			static_cast<unsigned>(Stats.MultiSlotMeshCount), static_cast<unsigned>(Stats.ClusterEstimate));
		Builder.Text(Line);
		std::snprintf(Line, sizeof(Line), "Beacons: %u / %u   lights %u",
			static_cast<unsigned>(Stats.ActivatedBeacons), static_cast<unsigned>(Stats.BeaconCount),
			static_cast<unsigned>(Stats.EnvironmentLights));
		Builder.ColoredText(Line, Maho::FVec4{ 0.45f, 0.95f, 1.0f, 1.0f });

		if (NearestBeacon >= 0 && !Beacons[static_cast<std::size_t>(NearestBeacon)].bActivated)
		{
			std::snprintf(Line, sizeof(Line), "[E] Activate Relic Beacon #%d",
				NearestBeacon + 1);
			Builder.ColoredText(Line, Maho::FVec4{ 1.0f, 0.80f, 0.30f, 1.0f });
		}
		else if (bStageClear)
		{
			Builder.ColoredText("STAGE CLEAR", Maho::FVec4{ 0.35f, 1.0f, 0.60f, 1.0f });
		}

		Builder.Separator();
		Maho::FUINode& Stats_Node = Builder.AddCollapsingHeader("Stats", "Controls", true);
		Maho::FUIBuilder(Stats_Node.Children).Text("WASD move  Shift sprint  Space jump  RMB look");
		Maho::FUIBuilder(Stats_Node.Children).Text("V view  Tab free cam  E interact  ESC quit");
	}

	/// @brief |horizontal velocity| (the HUD's "Speed" figure).
	[[nodiscard]] static float HorizontalSpeed(const Maho::FCharacterMovementState& State) noexcept
	{
		return std::sqrt(State.Velocity.X * State.Velocity.X + State.Velocity.Z * State.Velocity.Z);
	}

	// ── capture ────────────────────────────────────────────────────────────────────────────────

	/// @brief Captures one already-posed frame to `OutputPath`, records its statistics + reference diff.
	bool CaptureOnePose(const std::filesystem::path& OutputPath, const FWorldBenchmarkCameraDesc& Camera,
		const std::string& FileName, bool bKeepHud)
	{
		RenderFrames(4, bKeepHud);
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba8;
		if (!Services.Kit->CaptureFrameToRgba8(LastRenderedSlot, Width, Height, Rgba8))
		{
			return false;
		}
		FCaptureReportEntry Entry;
		Entry.Id       = Camera.CameraId;
		Entry.File     = FileName;
		Entry.Position = Camera.Position;
		Entry.Target   = Camera.Target;
		Entry.Stats    = ComputeImageStats(Width, Height,
			std::span<const std::byte>(Rgba8.data(), Rgba8.size()));

		if (!Services.Kit->CaptureFrameToPng(LastRenderedSlot, ToUtf8Text(OutputPath)))
		{
			return false;
		}
		std::error_code ErrorCode;
		if (!std::filesystem::exists(OutputPath, ErrorCode) || ErrorCode)
		{
			return false;
		}

		// The UE ground truth, when the converter paired one with this camera: decode it with the SAME
		// codec the world's own textures used, then compare the two images' aggregate colour.
		if (!Camera.UeReferenceShot.empty())
		{
			std::vector<std::byte> ReferenceBytes;
			if (ReadBinaryFile(Imported.ResolveProjectPath(Camera.UeReferenceShot), ReferenceBytes))
			{
				std::uint32_t          RefWidth  = 0;
				std::uint32_t          RefHeight = 0;
				std::vector<std::byte> RefRgba;
				if (Services.Codecs->DecodeImageBytes(ReferenceBytes, RefWidth, RefHeight, RefRgba))
				{
					Entry.bHasReference = true;
					Entry.ReferencePath = Camera.UeReferenceShot;
					Entry.ReferenceStats = ComputeImageStats(RefWidth, RefHeight,
						std::span<const std::byte>(RefRgba.data(), RefRgba.size()));
					Entry.LumaDelta = Entry.Stats.MeanLuma - Entry.ReferenceStats.MeanLuma;
					Entry.ColorDistance = (std::fabs(Entry.Stats.MeanR - Entry.ReferenceStats.MeanR)
						+ std::fabs(Entry.Stats.MeanG - Entry.ReferenceStats.MeanG)
						+ std::fabs(Entry.Stats.MeanB - Entry.ReferenceStats.MeanB)) / 3.0f;
				}
			}
		}
		CaptureReportEntries.push_back(std::move(Entry));
		return true;
	}

	/// @brief Writes `<captureDir>/benchmark_report.json` (hand-formatted: no JSON writer is linked).
	bool WriteBenchmarkReport(std::string* OutError)
	{
		std::string Json;
		Json.reserve(4096);
		Json += "{\n";
		Json += "  \"worldName\": \"" + EscapeJson(Manifest.WorldName) + "\",\n";
		Json += "  \"manifestPath\": \"" + EscapeJson(Manifest.ManifestPath) + "\",\n";
		Json += "  \"hdrPipelineEnabled\": " + std::string(Stats.bHdrEnabled ? "true" : "false") + ",\n";
		Json += "  \"resolution\": [1280, 720],\n";
		Json += "  \"scene\": {\n";
		Json += "    \"meshes\": " + std::to_string(Stats.MeshAssetCount) + ",\n";
		Json += "    \"textures\": " + std::to_string(Stats.TextureCount) + ",\n";
		Json += "    \"materials\": " + std::to_string(Stats.MaterialCount) + ",\n";
		Json += "    \"instances\": " + std::to_string(Stats.InstanceCount) + ",\n";
		Json += "    \"lights\": " + std::to_string(Stats.LightCount) + ",\n";
		Json += "    \"environmentLights\": " + std::to_string(Stats.EnvironmentLights) + ",\n";
		Json += "    \"physicsTriangleMeshes\": " + std::to_string(Stats.PhysicsMeshCount) + ",\n";
		Json += "    \"physicsTriangles\": "
			+ std::to_string(static_cast<unsigned long long>(Stats.PhysicsTriangleCount)) + ",\n";
		Json += "    \"registeredCells\": " + std::to_string(Stats.RegisteredCells) + ",\n";
		// The multi-SubMesh accounting: one `.glb` file -> N slot meshes -> M per-slot entities, plus the
		// NanoMesh cluster estimate against the GPU-driven arena. Additive fields, so an existing consumer
		// of this report keeps working.
		Json += "    \"subMeshCount\": " + std::to_string(Stats.SubMeshCount) + ",\n";
		Json += "    \"multiSlotMeshCount\": " + std::to_string(Stats.MultiSlotMeshCount) + ",\n";
		Json += "    \"maxMaterialSlots\": " + std::to_string(Stats.MaxMaterialSlots) + ",\n";
		Json += "    \"perSlotMaterialEntities\": " + std::to_string(Stats.PerSlotMaterialEntities) + ",\n";
		Json += "    \"clusterEstimate\": " + std::to_string(Stats.ClusterEstimate) + ",\n";
		// The blend-mode census (additive fields, same contract as the ones above): how many surfaces the
		// renderer really routed to the hardware-alpha-blend bucket and to the alpha-clip path.
		Json += "    \"translucentMaterials\": " + std::to_string(Stats.TranslucentMaterials) + ",\n";
		Json += "    \"maskedMaterials\": " + std::to_string(Stats.MaskedMaterials) + ",\n";
		Json += "    \"translucentEntities\": " + std::to_string(Stats.TranslucentEntities) + ",\n";
		Json += "    \"maskedEntities\": " + std::to_string(Stats.MaskedEntities) + ",\n";
		Json += "    \"clusterBudget\": " + std::to_string(Maho::ProjectImport::KMaxWorldClusters) + ",\n";
		Json += "    \"physicsSkippedTiny\": " + std::to_string(Stats.PhysicsSkippedTiny) + ",\n";
		Json += "    \"physicsSkippedBudget\": " + std::to_string(Stats.PhysicsSkippedBudget) + "\n";
		Json += "  },\n";
		Json += "  \"images\": [\n";
		for (std::size_t Index = 0; Index < CaptureReportEntries.size(); ++Index)
		{
			const FCaptureReportEntry& Entry = CaptureReportEntries[Index];
			Json += "    {\n";
			Json += "      \"id\": \"" + EscapeJson(Entry.Id) + "\",\n";
			Json += "      \"file\": \"" + EscapeJson(Entry.File) + "\",\n";
			Json += "      \"position\": [" + FormatScalarPlain(Entry.Position.X) + ", "
				+ FormatScalarPlain(Entry.Position.Y) + ", " + FormatScalarPlain(Entry.Position.Z) + "],\n";
			Json += "      \"target\": [" + FormatScalarPlain(Entry.Target.X) + ", "
				+ FormatScalarPlain(Entry.Target.Y) + ", " + FormatScalarPlain(Entry.Target.Z) + "],\n";
			Json += "      \"width\": " + std::to_string(Entry.Stats.Width) + ",\n";
			Json += "      \"height\": " + std::to_string(Entry.Stats.Height) + ",\n";
			Json += "      \"meanR\": " + FormatScalarPlain(Entry.Stats.MeanR) + ",\n";
			Json += "      \"meanG\": " + FormatScalarPlain(Entry.Stats.MeanG) + ",\n";
			Json += "      \"meanB\": " + FormatScalarPlain(Entry.Stats.MeanB) + ",\n";
			Json += "      \"meanLuma\": " + FormatScalarPlain(Entry.Stats.MeanLuma) + ",\n";
			Json += "      \"nonBlackRatio\": " + FormatScalarPlain(Entry.Stats.NonBlackRatio) + ",\n";
			Json += "      \"distinctColors\": " + std::to_string(Entry.Stats.DistinctColors) + ",\n";
			Json += "      \"ueReferenceShot\": \""
				+ EscapeJson(Entry.bHasReference ? Entry.ReferencePath : std::string()) + "\",\n";
			Json += "      \"referenceMeanR\": " + FormatScalarPlain(Entry.ReferenceStats.MeanR) + ",\n";
			Json += "      \"referenceMeanG\": " + FormatScalarPlain(Entry.ReferenceStats.MeanG) + ",\n";
			Json += "      \"referenceMeanB\": " + FormatScalarPlain(Entry.ReferenceStats.MeanB) + ",\n";
			Json += "      \"referenceMeanLuma\": " + FormatScalarPlain(Entry.ReferenceStats.MeanLuma)
				+ ",\n";
			Json += "      \"lumaDelta\": " + FormatScalarPlain(Entry.LumaDelta) + ",\n";
			Json += "      \"meanColorDistance\": " + FormatScalarPlain(Entry.ColorDistance) + "\n";
			Json += (Index + 1u < CaptureReportEntries.size()) ? "    },\n" : "    }\n";
		}
		Json += "  ]\n";
		Json += "}\n";

		const std::filesystem::path OutputPath = Config.CaptureDir / std::string("benchmark_report.json");
		std::ofstream               Stream(OutputPath, std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			if (OutError != nullptr)
			{
				*OutError = "benchmark_report.json could not be opened for writing";
			}
			return false;
		}
		Stream.write(Json.data(), static_cast<std::streamsize>(Json.size()));
		if (!Stream)
		{
			if (OutError != nullptr)
			{
				*OutError = "benchmark_report.json could not be written";
			}
			return false;
		}
		return true;
	}

	[[nodiscard]] static std::string EscapeJson(std::string_view Text)
	{
		std::string Result;
		Result.reserve(Text.size() + 8u);
		for (const char Character : Text)
		{
			switch (Character)
			{
			case '"': Result += "\\\""; break;
			case '\\': Result += "\\\\"; break;
			case '\n': Result += "\\n"; break;
			case '\r': Result += "\\r"; break;
			case '\t': Result += "\\t"; break;
			default:
				if (static_cast<unsigned char>(Character) < 0x20u)
				{
					char Buffer[8] = {};
					std::snprintf(Buffer, sizeof(Buffer), "\\u%04x", static_cast<unsigned>(Character));
					Result += Buffer;
				}
				else
				{
					Result.push_back(Character);
				}
				break;
			}
		}
		return Result;
	}

	/// @brief `"%.4f"` (a plain JSON number, never a locale-formatted one).
	[[nodiscard]] static std::string FormatScalarPlain(float Value)
	{
		char Buffer[48] = {};
		std::snprintf(Buffer, sizeof(Buffer), "%.4f", static_cast<double>(Value));
		return std::string(Buffer);
	}

	// ── static helpers ─────────────────────────────────────────────────────────────────────────

	/// @brief The horizontal forward of a yaw (the converter's convention: yaw 0 looks down -Z).
	[[nodiscard]] static Maho::FVec3 FlatForward(float Yaw) noexcept
	{
		return Maho::FVec3{ -std::sin(Yaw), 0.0f, -std::cos(Yaw) };
	}

	/// @brief The horizontal right of a yaw (`Forward x Up`).
	[[nodiscard]] static Maho::FVec3 FlatRight(float Yaw) noexcept
	{
		return Maho::FVec3{ std::cos(Yaw), 0.0f, -std::sin(Yaw) };
	}

	/// @brief Rotates a horizontal vector around +Y by `Angle` radians.
	[[nodiscard]] static Maho::FVec3 RotateFlat(const Maho::FVec3& Vector, float Angle) noexcept
	{
		const float Cos = std::cos(Angle);
		const float Sin = std::sin(Angle);
		return Maho::FVec3{ Vector.X * Cos + Vector.Z * Sin, 0.0f, -Vector.X * Sin + Vector.Z * Cos };
	}

	/// @brief A file-system safe stem for a camera id.
	[[nodiscard]] static std::string SanitizeFileStem(std::string_view Text)
	{
		std::string Result;
		Result.reserve(Text.size());
		for (const char Character : Text)
		{
			const bool bSafe = (Character >= 'a' && Character <= 'z')
				|| (Character >= 'A' && Character <= 'Z') || (Character >= '0' && Character <= '9')
				|| Character == '_' || Character == '-';
			Result.push_back(bSafe ? Character : '_');
		}
		if (Result.empty())
		{
			Result = "camera";
		}
		return Result;
	}

	/// @brief The pixel statistics of one tightly packed RGBA8 image.
	[[nodiscard]] static FImageStats ComputeImageStats(std::uint32_t Width, std::uint32_t Height,
		std::span<const std::byte> Rgba8)
	{
		FImageStats Result;
		Result.Width  = Width;
		Result.Height = Height;
		if (Width == 0 || Height == 0
			|| Rgba8.size() < static_cast<std::size_t>(Width) * Height * 4u)
		{
			return Result;
		}
		const auto* Pixels = reinterpret_cast<const std::uint8_t*>(Rgba8.data());
		double      SumR = 0.0;
		double      SumG = 0.0;
		double      SumB = 0.0;
		double      SumLuma = 0.0;
		std::size_t NonBlack = 0;
		std::unordered_set<std::uint32_t> Colors;
		Colors.reserve(8192);
		const std::size_t PixelCount = static_cast<std::size_t>(Width) * Height;
		for (std::size_t Index = 0; Index < PixelCount; ++Index)
		{
			const std::uint8_t R = Pixels[Index * 4u + 0u];
			const std::uint8_t G = Pixels[Index * 4u + 1u];
			const std::uint8_t B = Pixels[Index * 4u + 2u];
			SumR += static_cast<double>(R);
			SumG += static_cast<double>(G);
			SumB += static_cast<double>(B);
			const double Luma = 0.2126 * static_cast<double>(R) + 0.7152 * static_cast<double>(G)
				+ 0.0722 * static_cast<double>(B);
			SumLuma += Luma;
			if (Luma > 8.0)
			{
				++NonBlack;
			}
			// A saturated counter is enough for the report's "is this a real picture" question, and it
			// bounds the set's memory on a 1280x720 frame with per-pixel noise.
			if (Colors.size() < 100000u)
			{
				Colors.insert((static_cast<std::uint32_t>(R) << 16u)
					| (static_cast<std::uint32_t>(G) << 8u) | static_cast<std::uint32_t>(B));
			}
		}
		const double Count = static_cast<double>(PixelCount);
		Result.MeanR          = static_cast<float>(SumR / Count);
		Result.MeanG          = static_cast<float>(SumG / Count);
		Result.MeanB          = static_cast<float>(SumB / Count);
		Result.MeanLuma       = static_cast<float>(SumLuma / Count);
		Result.NonBlackRatio  = static_cast<float>(static_cast<double>(NonBlack) / Count);
		Result.DistinctColors = static_cast<std::uint32_t>(Colors.size());
		return Result;
	}

	// ── state ──────────────────────────────────────────────────────────────────────────────────

	/// @brief The import's own result: the manifest, the live statistics, the check rows and the handle
	///        maps the demo's gameplay queries.
	///
	/// DECLARATION ORDER IS LOAD-BEARING: `Manifest` and `Stats` are references INTO this object, so it
	/// has to be constructed first and destroyed last.
	Maho::FProjectImportResult Imported{};

	/// @brief The parsed manifest, by the name this host always used (read-only).
	FWorldManifest& Manifest = Imported.Manifest;

	/// @brief The LIVE statistics -- the importer keeps writing `EnvironmentLights` / `ActiveCells` into
	///        the same object after `ImportWorld` returned, so a copy would go stale mid-run.
	FWorldStats& Stats = Imported.Stats;

	/// @brief The anonymous importer handle (`nullptr` when `ProjectImporter.dll` is not installed).
	Maho::IProjectImporter* Importer = nullptr;

	/// @brief The check rows: the importer's own, then this demo's.
	std::vector<FWorldCheck>& Checks = Imported.Checks;

	FWorldServices Services{};
	FWorldConfig   Config{};

	/// @brief The beacon lamps handed to the importer on every light re-rank (reused: no per-frame alloc).
	std::vector<Maho::FProjectSupplementLight> BeaconLights;

	Maho::FCharacterMovementState  Character{};
	Maho::FCharacterMovementConfig MoveConfig{};
	Maho::FVec3                    SpawnPosition{};
	float                          PlayerYaw         = 0.0f;
	float                          CameraPitch       = 0.0f;
	bool                           bFirstPerson      = false;
	bool                           bFreeCam          = false;
	Maho::FEntity                  BodyEntity{};
	Maho::FEntity                  HeadEntity{};
	Maho::FEntity                  HaloEntity{};
	float                          AvatarPulse       = 0.0f;
	float                          GroundHeightHint  = 0.0f;
	float                          MaxAirborneHeight = 0.0f;
	float                          MinimumFeetHeight = 0.0f;
	std::uint32_t                  FallRecoveries    = 0;

	Maho::FVec3 LastCameraPosition{};
	Maho::FVec3 LastCameraTarget{};
	Maho::FVec3 LastAvatarPosition{};

	std::vector<FBeacon> Beacons;
	int                  NearestBeacon       = -1;
	int                  LastActivatedBeacon = -1;
	bool                 bStageClear         = false;

	bool          bLoaded              = false;
	bool          bAutoTestFinished    = false;
	bool          bAutoTestPhaseMove   = false;
	bool          bInteractGateDone    = false;
	bool          bJumpObserved        = false;
	bool          bLandedAfterJump     = false;
	bool          bNanoStatsChecked    = false;
	// A SECOND auto-test phase after the beacon: a 25 m+ sprint across floor seams and a jump landing,
	// asserting zero fall-through. The beacon walk alone stayed inside the spawn room.
	bool          bAutoTestRoam        = false;
	std::uint32_t RoamStartFrame       = 0;
	Maho::FVec3   RoamStartFeet{};
	Maho::FVec3   RoamLastFeet{};
	float         RoamDistanceWalked   = 0.0f;
	float         RoamStartYaw         = 0.0f;
	std::uint32_t AutoTestFrames       = 0;
	Maho::FVec3   GateFeetAfterSettle{};
	std::uint32_t InteractionsFired    = 0;
	float         LastFps              = 0.0f;

	/// @brief Every label of the HUD tree this module last DECLARED (the acceptance greps it).
	std::string LastHudText;

	std::size_t                      LastRenderedSlot = 0;
	std::vector<FCaptureReportEntry> CaptureReportEntries;
};

} // namespace MahoAgentHostWorld