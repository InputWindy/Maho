/// @file
/// @brief `JimaoWorld.dll` lifetime, frame orchestration, FPS capsule controller, the deterministic
///        autopilot, the particle integrator and the audio/Lua wiring.
///
/// The four builders (`JimaoHarbourBuilder.cpp`, `JimaoWeaponBuilder.cpp`, `JimaoEnemyAI.cpp`,
/// `JimaoMissionHud.cpp`) own the CONTENT; this translation unit owns the CLOCK: it consumes the
/// platform's published `FInputFrame`s, splits a (possibly large) frame delta into fixed 1/60 s
/// substeps, and submits exactly one `FJimaoFrameScene` per presented frame. That split is what lets an
/// automated `--autoplay --frames=120` host simulate a whole mission without the capsule tunnelling.
#include "JimaoWorldInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

namespace Maho::Jimao
{

namespace
{

/// @brief World-space boundary the capsule can never leave (the harbour apron + the jetty).
constexpr float KWorldMinX = -37.0f;
constexpr float KWorldMaxX = 29.5f;
constexpr float KWorldMinZ = -31.0f;
constexpr float KWorldMaxZ = 27.2f;

/// @brief The spawn point: the south apron, facing the container yard (`-Z`).
constexpr FVec3 KSpawnPoint{ 0.0f, 0.0f, 15.0f };

/// @brief Eye height above the feet, and the crouched variant.
constexpr float KStandEyeHeight  = 1.62f;
constexpr float KCrouchEyeHeight = 1.06f;

/// @brief Vertical shock absorber for the camera (a small spring on landing).
constexpr float KLandSpringDamping = 9.0f;

/// @brief How far the autopilot may stray before it counts as stuck (metres) and how long it waits.
constexpr float KAutoplayStuckDistance = 0.55f;
constexpr float KAutoplayStuckSeconds  = 2.6f;

/// @brief The extraction landing (the head of the jetty).
constexpr FVec3 KExtractionPoint{ 26.0f, 0.2f, 26.2f };

[[nodiscard]] float Clamp01(float Value) noexcept
{
	return (std::max)(0.0f, (std::min)(1.0f, Value));
}

[[nodiscard]] float MoveTowards(float Current, float Target, float MaxStep) noexcept
{
	if (Current < Target)
	{
		return (std::min)(Current + MaxStep, Target);
	}
	return (std::max)(Current - MaxStep, Target);
}

/// @brief Shortest signed angular difference, in radians, wrapped into `[-pi, pi]`.
[[nodiscard]] float WrapAngle(float Radians) noexcept
{
	while (Radians > KPi)
	{
		Radians -= KTwoPi;
	}
	while (Radians < -KPi)
	{
		Radians += KTwoPi;
	}
	return Radians;
}

/// @brief The autopilot's waypoint script: one stage of the deterministic playthrough.
struct FAutoplayStage
{
	/// @brief Where to walk (XZ; Y is the ground height of that point).
	FVec3 Target;
	/// @brief Stand still and hold `E` when within `UseRadius` of this point.
	bool  bHoldUse    = false;
	/// @brief The stage advances when the player is within this radius.
	float AdvanceRadius = 1.9f;
	/// @brief Skip the stage when this relay index is already cut (-1 = never).
	std::int32_t SkipWhenRelayCut = -1;
};

/// @brief The scripted route: it only uses the aisles the harbour deliberately leaves open, so the
///        autopilot can never wedge itself into a container stack (there is no navmesh in this slice).
const FAutoplayStage KAutoplayRoute[] = {
	{ { -22.0f, 0.0f, 8.0f }, false, 2.2f, -1 },   // west along the open apron
	{ { -27.4f, 0.0f, 6.4f }, true, 2.2f, 0 },     // relay A
	{ { -16.0f, 0.0f, 4.0f }, false, 2.4f, -1 },   // back east through the apron aisle
	{ { -4.8f, 0.0f, 2.0f }, false, 2.4f, -1 },    // the north-south aisle mouth
	{ { -4.8f, 0.0f, -10.0f }, false, 2.6f, -1 },  // into the yard aisle
	{ { -2.4f, 0.0f, -26.4f }, true, 2.2f, 1 },    // relay B (walk up to the tower from the aisle)
	{ { -4.8f, 0.0f, -8.0f }, false, 2.6f, -1 },   // back out of the aisle
	{ { 12.0f, 0.0f, -2.0f }, false, 2.6f, -1 },   // the east cross aisle
	{ { 20.6f, 0.0f, -7.2f }, true, 2.2f, 2 },     // relay C
	{ { 17.0f, 0.0f, 8.0f }, false, 2.6f, -1 },    // south-east apron
	{ { 25.6f, 0.0f, 19.0f }, false, 2.2f, -1 },   // the jetty approach
	{ { 26.0f, 0.0f, 25.8f }, false, 1.7f, -1 },   // the extraction point
};

constexpr std::size_t KAutoplayStageCount = sizeof(KAutoplayRoute) / sizeof(KAutoplayRoute[0]);

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════

FJimaoWorldModule::FJimaoWorldModule()
{
	// `0` is the "no voice" handle, and its `IsValid()` must stay false so a stopped loop is inert.
	RainVoice      = FPCGAudioVoiceHandle{};
	SeaVoice       = FPCGAudioVoiceHandle{};
	WindVoice      = FPCGAudioVoiceHandle{};
	MusicDroneVoice = FPCGAudioVoiceHandle{};
	MusicPulseVoice = FPCGAudioVoiceHandle{};
	Effects.reserve(512);
	FrameParticles.reserve(1024);
	FrameItems.reserve(512);
	FrameSkin.reserve(256);
}

FJimaoWorldModule::~FJimaoWorldModule() = default;

bool FJimaoWorldModule::Startup(FModuleContext& Context)
{
	Jimao    = GetJimaoRender();
	Geom     = GetPCGGeomService();
	Material = GetPCGMaterialService();
	Tex2D    = GetPCGTex2DService();
	Audio    = GetPCGAudioService();
	Physics  = GetPhysicsService();
	Platform = GetPlatform();
	Script   = GetScriptService();
	Paths    = GetPaths();

	if (Jimao == nullptr)
	{
		MAHO_LOG_ERROR("JimaoWorld", "IJimaoRenderService is absent (JimaoRender must be installed first)");
		return false;
	}
	if (Geom == nullptr || Material == nullptr || Tex2D == nullptr)
	{
		MAHO_LOG_ERROR("JimaoWorld", "a PCG content factory (Geom/Material/Tex2D) is absent");
		return false;
	}
	if (Physics == nullptr)
	{
		MAHO_LOG_ERROR("JimaoWorld", "IPhysicsService is absent (the capsule controller needs it)");
		return false;
	}

	if (!Context.Services.Register<IJimaoWorldService>(static_cast<IJimaoWorldService*>(this)))
	{
		MAHO_LOG_ERROR("JimaoWorld", "the IJimaoWorldService slot was already taken");
		return false;
	}

	MAHO_LOG_INFO("JimaoWorld",
		"installed: playback service registered (audio={} script={} platform={})", Audio != nullptr,
		Script != nullptr, Platform != nullptr);
	return true;
}

void FJimaoWorldModule::Shutdown(FModuleContext& Context)
{
	// `IModule::Shutdown` must release the game content BEFORE the services it used disappear.
	Shutdown();
	(void)Context.Services.Unregister<IJimaoWorldService>(static_cast<IJimaoWorldService*>(this));
	MAHO_LOG_INFO("JimaoWorld", "shut down");
}

bool FJimaoWorldModule::IsInitialized() const noexcept
{
	return bInitialized;
}

bool FJimaoWorldModule::Initialize(bool bSilentAudioIn, bool bStartImmediatelyIn)
{
	if (bInitialized)
	{
		return true;
	}
	if (Jimao == nullptr || Geom == nullptr || Material == nullptr || Tex2D == nullptr
		|| Physics == nullptr)
	{
		MAHO_LOG_ERROR("JimaoWorld", "Initialize before the module was installed");
		return false;
	}
	if (!Jimao->IsInitialized())
	{
		MAHO_LOG_ERROR("JimaoWorld", "Initialize before IJimaoRenderService::Initialize");
		return false;
	}
	if (!Material->IsInitialized())
	{
		MAHO_LOG_ERROR("JimaoWorld", "Initialize before IPCGMaterialService::Initialize");
		return false;
	}

	bSilentAudio      = bSilentAudioIn;
	bStartImmediately = bStartImmediatelyIn;

	// ── audio: a missing device is NOT a failure (the service degrades to silent mode itself) ──
	if (Audio != nullptr && !Audio->IsInitialized())
	{
		(void)Audio->Initialize(bSilentAudio);
		Audio->SetMasterVolume(0.85f);
	}

	// ── the Lua balance script (optional: the C++ defaults are the shipped balance) ──────────
	LoadLuaBalance();

	// ── every collider of a previous run must be gone before the level is rebuilt ────────────
	Physics->Clear();
	UploadedMeshes.clear();
	StaticItems.clear();
	Enemies.clear();
	Effects.clear();

	if (!BuildHarbour())
	{
		MAHO_LOG_ERROR("JimaoWorld", "the harbour build failed");
		Shutdown();
		return false;
	}
	if (!BuildWeaponContent())
	{
		MAHO_LOG_ERROR("JimaoWorld", "the PAC-9 content build failed");
		Shutdown();
		return false;
	}
	if (!BuildEnemyContent())
	{
		MAHO_LOG_ERROR("JimaoWorld", "the Hound / Gull rig build failed");
		Shutdown();
		return false;
	}

	// EVERY material is registered by now, so one call guarantees a live texture triple before frame 1
	// -- the first presented frame can never sample an unbaked material fallback.
	if (!Jimao->PrebakeRegisteredMaterials())
	{
		MAHO_LOG_WARN("JimaoWorld",
			"PrebakeRegisteredMaterials reported a failed preset (the neutral fallback is used)");
	}

	// ── the ambient loops (silent mode still runs the whole mixer) ──────────────────────────
	if (Audio != nullptr && Audio->IsInitialized())
	{
		FPCGAudioPlayDesc Desc{};
		Desc.bSpatial = false;
		Desc.bLoop    = true;

		Desc.SoundType = EPCGSoundType::RainLoop;
		Desc.Gain      = 0.55f;
		RainVoice      = Audio->Play(Desc);

		Desc.SoundType = EPCGSoundType::SeaLoop;
		Desc.Gain      = 0.32f;
		Desc.Pitch     = 0.92f;
		SeaVoice       = Audio->Play(Desc);

		Desc.SoundType = EPCGSoundType::WindLoop;
		Desc.Gain      = 0.20f;
		WindVoice      = Audio->Play(Desc);

		Desc.SoundType = EPCGSoundType::MusicDrone;
		Desc.Gain      = 0.26f;
		MusicDroneVoice = Audio->Play(Desc);

		Desc.SoundType = EPCGSoundType::MusicPulse;
		Desc.Gain      = 0.0f;
		MusicPulseVoice = Audio->Play(Desc);
	}

	bInitialized = true;
	bWantsQuit   = false;
	TimeSeconds  = 0.0f;
	FrameCounter = 0;

	StartNewMission();
	if (!bStartImmediately)
	{
		// The title screen is NOT a deploy transition: it shows the live harbour immediately, and the
		// fade belongs to the deploy (`StartNewMission` re-arms it).
		StateType      = EJimaoGameStateType::Title;
		Mission.FadeIn = 0.0f;
	}
	SetState(StateType);

	MAHO_LOG_INFO("JimaoWorld",
		"berth 04 online: props={} colliders={} meshes={} materials={} enemies={} props33={}",
		KJimaoPropTypeCount, Physics->GetBoxCount(), Jimao->GetMeshCount(), Jimao->GetMaterialCount(),
		Enemies.size(), KJimaoPropTypeCount);
	return true;
}

void FJimaoWorldModule::Shutdown()
{
	if (Audio != nullptr && Audio->IsInitialized())
	{
		Audio->StopAll();
	}

	// Every uploaded mesh is destroyed through the render plugin, so no GPU buffer survives the game.
	for (const std::uint32_t MeshId : UploadedMeshes)
	{
		if (MeshId != KInvalidMeshId)
		{
			(void)Jimao->DestroyPCGMesh(MeshId);
		}
	}
	UploadedMeshes.clear();

	if (Physics != nullptr)
	{
		Physics->Clear();
	}
	if (Script != nullptr)
	{
		Script->UnregisterNativeModule("Jimao");
	}

	Enemies.clear();
	Effects.clear();
	StaticItems.clear();
	FrameParticles.clear();
	FrameItems.clear();
	FrameSkin.clear();

	if (Platform != nullptr && bCursorLocked)
	{
		Platform->SetCursorLocked(false);
		bCursorLocked = false;
	}

	bInitialized = false;
	StateType    = EJimaoGameStateType::Title;
	MAHO_LOG_INFO("JimaoWorld", "content released (meshes destroyed, audio stopped, colliders cleared)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Content helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════

std::uint32_t FJimaoWorldModule::UploadMesh(const FPCGMeshData& Mesh, const char* DebugName)
{
	if (Jimao == nullptr || !Mesh.IsValid())
	{
		return KInvalidMeshId;
	}
	const std::uint32_t MeshId = Jimao->UploadPCGMesh(Mesh, DebugName != nullptr ? DebugName : "Jimao");
	if (MeshId != KInvalidMeshId)
	{
		UploadedMeshes.push_back(MeshId);
	}
	return MeshId;
}

std::uint32_t FJimaoWorldModule::RegisterMaterial(const char* PresetName, float UvScaleX, float UvScaleY,
	bool bTriplanar, bool bInterior)
{
	if (Jimao == nullptr || PresetName == nullptr)
	{
		return 0;
	}
	const std::uint32_t MaterialId =
		Jimao->RegisterMaterialPreset(PresetName, UvScaleX, UvScaleY, bTriplanar, bInterior);
	if (MaterialId == 0)
	{
		MAHO_LOG_WARN("JimaoWorld", "PCGMaterial preset '{}' could not be registered", PresetName);
	}
	return MaterialId;
}

void FJimaoWorldModule::AddStaticItem(std::uint32_t MeshId, std::uint32_t MaterialId,
	const FVec3& Position, const FVec3& EulerRad, const FVec3& Scale, const FVec4& Tint,
	bool bCastShadow)
{
	if (MeshId == KInvalidMeshId)
	{
		return;
	}
	FJimaoDrawItem Item{};
	Item.MeshId      = MeshId;
	Item.MaterialId  = MaterialId;
	Item.Model       = FMat4::MakeTRS(Position, EulerRad, Scale);
	Item.ColorTint   = Tint;
	Item.bCastShadow = bCastShadow;
	StaticItems.push_back(Item);
}

void FJimaoWorldModule::AddCollider(const FVec3& Min, const FVec3& Max, ESurfaceType SurfaceType,
	std::uint32_t UserTag)
{
	if (Physics == nullptr)
	{
		return;
	}
	FPhysicsBoxDesc Desc{};
	Desc.Min         = Min;
	Desc.Max         = Max;
	Desc.SurfaceType = SurfaceType;
	Desc.UserTag     = UserTag;
	Desc.LayerMask   = 0xFFFFFFFFu;
	Desc.bBlockNav   = true;
	(void)Physics->AddStaticBox(Desc);
}

void FJimaoWorldModule::AddColliderCentred(const FVec3& Centre, const FVec3& HalfExtents,
	ESurfaceType SurfaceType, std::uint32_t UserTag)
{
	AddCollider(FVec3{ Centre.X - HalfExtents.X, Centre.Y - HalfExtents.Y, Centre.Z - HalfExtents.Z },
		FVec3{ Centre.X + HalfExtents.X, Centre.Y + HalfExtents.Y, Centre.Z + HalfExtents.Z },
		SurfaceType, UserTag);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Frame orchestration
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::Tick(float Dt, std::span<const FInputFrame> InputFrames,
	std::uint32_t ViewportWidth, std::uint32_t ViewportHeight)
{
	if (!bInitialized || Jimao == nullptr)
	{
		return;
	}
	++FrameCounter;

	ProcessInput(InputFrames);
	if (bAutoplay)
	{
		UpdateAutoplay(Dt);
	}

	// A presented frame may carry many simulated seconds (`--autoplay` accelerates time on purpose):
	// the delta is split into fixed 1/60 s substeps so the capsule and the hit-scans stay stable.
	const float Clamped = (std::max)(0.0f, (std::min)(Dt, 4.0f));
	float       Remaining = Clamped;
	int         Guard     = 0;
	while (Remaining > 1.0e-5f && Guard < 64)
	{
		const float Step = (std::min)(Remaining, 1.0f / 60.0f);
		StepSimulation(Step);
		Remaining -= Step;
		++Guard;
	}
	if (Guard == 0)
	{
		StepSimulation(0.0f);
	}

	UpdateCamera();

	// ── the frame scene ────────────────────────────────────────────────────────────────────
	FJimaoFrameScene Scene{};

	Scene.ViewMatrix    = ViewMatrix;
	Scene.CameraPos     = CameraPos;
	Scene.CameraForward = CameraForward;
	Scene.CameraRight   = CameraRight;
	Scene.CameraUp      = CameraUp;
	Scene.FovYRadians   = CurrentFovDegrees * KDegToRad;
	Scene.NearZ         = 0.05f;
	Scene.FarZ          = 900.0f;

	Scene.TimeSeconds   = TimeSeconds;
	Scene.RainLevel     = 0.82f;
	Scene.Wetness       = 1.0f;
	Scene.SunDir        = FVec3{ -0.68f, 0.145f, -0.718f }.Normalized();
	Scene.SunColor      = FVec3{ 1.0f, 0.66f, 0.36f };
	// A deterministic sheet-lightning pulse every few seconds: the harbour's own storm rhythm.
	LightningTimer += (std::max)(0.0f, Dt);
	if (LightningTimer > 8.7f)
	{
		LightningTimer = 0.0f;
	}
	Scene.LightningFlash = (LightningTimer < 0.13f) ? 1.15f : 0.0f;
	Scene.Exposure       = 0.88f;
	Scene.DamageVignette = Player.DamageFlash * 0.85f;
	Scene.LowHealth      = Clamp01(1.0f - (Player.Health / 38.0f));
	Scene.AdsFactor      = Weapon.AdsFactor * 0.35f;
	Scene.ScreenFade     = Clamp01(Mission.FadeIn);

	Scene.MuzzleFlashIntensity = (Weapon.MuzzleFlashTimer > 0.0f) ? 1.0f : 0.0f;
	Scene.MuzzleWorldPos       = Weapon.MuzzleWorld;
	Scene.MuzzleFlashSeed      = static_cast<float>(FrameCounter % 17u) * 0.061f;

	Scene.InteriorBoxCount = InteriorCount;
	for (std::uint32_t Index = 0; Index < InteriorCount && Index < KJimaoMaxInteriorBoxes; ++Index)
	{
		Scene.InteriorBoxMin[Index] = InteriorMin[Index];
		Scene.InteriorBoxMax[Index] = InteriorMax[Index];
	}

	// ── geometry: the static level, the animated landmarks, the hostiles, the weapon ────────
	FrameItems.clear();
	FrameItems.reserve(StaticItems.size() + 96u);
	FrameItems.insert(FrameItems.end(), StaticItems.begin(), StaticItems.end());
	BuildLandmarkFrame(FrameItems, TimeSeconds);
	Scene.DrawItems = FrameItems;

	BuildEnemyFrame(Scene, Dt);

	{
		const FMat4 ViewInverse = [this]
		{
			FMat4 Result = FMat4::Identity();
			Result.At(0, 0) = CameraRight.X;
			Result.At(0, 1) = CameraRight.Y;
			Result.At(0, 2) = CameraRight.Z;
			Result.At(1, 0) = CameraUp.X;
			Result.At(1, 1) = CameraUp.Y;
			Result.At(1, 2) = CameraUp.Z;
			Result.At(2, 0) = -CameraForward.X;
			Result.At(2, 1) = -CameraForward.Y;
			Result.At(2, 2) = -CameraForward.Z;
			Result.At(3, 0) = CameraPos.X;
			Result.At(3, 1) = CameraPos.Y;
			Result.At(3, 2) = CameraPos.Z;
			return Result;
		}();
		BuildViewModel(Scene, ViewInverse);
	}

	Scene.Particles.clear();
	UpdateEffects(0.0f, Scene.Particles);

	if (!bSuppressHud)
	{
		BuildHud(Scene, (std::max)(ViewportWidth, 320u), (std::max)(ViewportHeight, 240u));
	}

	// ── audio: the listener follows the camera, the mix follows the room ────────────────────
	if (Audio != nullptr && Audio->IsInitialized())
	{
		Audio->SetListener(CameraPos, CameraForward, CameraUp);
		Audio->SetInteriorBlend(IsPlayerIndoors() ? 1.0f : 0.0f);
		const bool bCombat = (StateType == EJimaoGameStateType::Playing);
		const float Intensity = bCombat
			? Clamp01(0.25f + 0.75f * (static_cast<float>(Enemies.size()) / 4.0f)
				+ Mission.ThreatLevel * 0.35f)
			: 0.0f;
		Audio->SetCombatIntensity(Intensity);
		if (MusicPulseVoice.IsValid())
		{
			(void)Audio->UpdateVoice(MusicPulseVoice, FVec3{}, 0.10f + 0.26f * Intensity, 1.0f);
		}
	}

	Jimao->SubmitFrameScene(Scene);
}

void FJimaoWorldModule::StepSimulation(float Dt)
{
	TimeSeconds += Dt;

	// Edge events are consumed once per SIMULATED substep, but they were latched by `ProcessInput`
	// for the whole presented frame: the first substep handles them, later ones see them cleared.
	const bool bJump   = Input.bJumpPressed;
	const bool bReload = Input.bReloadPressed;
	const bool bMelee  = Input.bMeleePressed;
	Input.bJumpPressed   = false;
	Input.bReloadPressed = false;
	Input.bMeleePressed  = false;

	// A reload / melee request is LATCHED into the weapon: the substep loop may run many times inside one
	// presented frame, and the request must survive until `UpdateWeapon` services it exactly once.
	Weapon.bReloadRequested = Weapon.bReloadRequested || bReload;
	Weapon.bMeleeRequested  = Weapon.bMeleeRequested || bMelee;

	switch (StateType)
	{
	case EJimaoGameStateType::Playing:
	{
		Player.bCrouch = Input.bCrouch;
		if (bJump && Player.bOnGround)
		{
			Player.Velocity.Y = Tuning.PlayerJumpSpeed;
			Player.bOnGround  = false;
			PlaySfx(EPCGSoundType::Jump, Player.Position, 0.55f, 1.0f, false);
		}
		UpdatePlayer(Dt);
		UpdateWeapon(Dt);
		UpdateEnemies(Dt);
		UpdateMission(Dt);
		Mission.Elapsed += Dt;
		break;
	}
	case EJimaoGameStateType::Dead:
	{
		Mission.DeathTimer += Dt;
		UpdateEnemies(Dt);
		break;
	}
	case EJimaoGameStateType::Complete:
	{
		Mission.CompleteTimer += Dt;
		UpdateEnemies(Dt);
		break;
	}
	default:
	{
		// Title / Paused: the world keeps breathing (the crane sways, the boat bobs) but nothing moves
		// the mission forward, and the player is frozen exactly where they were.
		break;
	}
	}

	(void)bReload;
	(void)bMelee;

	// Particles integrate in every state so a paused frame still shows the last explosion fading.
	std::vector<FJimaoParticle> Scratch;
	UpdateEffects(Dt, Scratch);

	// Fades: the deploy transition and the death / extraction fade-out.
	Mission.FadeIn = (std::max)(0.0f, Mission.FadeIn - Dt * 1.6f);
	Player.DamageFlash = (std::max)(0.0f, Player.DamageFlash - Dt * 2.4f);
	Player.LastDamageTimer = (std::max)(0.0f, Player.LastDamageTimer - Dt);

	// The suit's trauma regulator: five seconds without a hit and the operator recovers 4 HP/s. Without
	// it a single long firefight is unrecoverable, which makes the mission unwinnable for anyone who
	// does not clear the harbour perfectly.
	if (StateType == EJimaoGameStateType::Playing && Player.LastDamageTimer <= 0.0f
		&& Player.Health > 0.0f && Player.Health < Tuning.PlayerHealth)
	{
		Player.Health = (std::min)(Tuning.PlayerHealth, Player.Health + Dt * 4.0f);
	}
	Weapon.MuzzleFlashTimer = (std::max)(0.0f, Weapon.MuzzleFlashTimer - Dt);
	Weapon.MeleeTimer = (std::max)(0.0f, Weapon.MeleeTimer - Dt);
	HitMarkerTimer = (std::max)(0.0f, HitMarkerTimer - Dt);
	if (KillFeedTimer > 0)
	{
		--KillFeedTimer;
	}
}

void FJimaoWorldModule::UpdatePlayer(float Dt)
{
	if (Physics == nullptr || Dt <= 0.0f)
	{
		return;
	}

	// ── wish direction in the yaw frame ─────────────────────────────────────────────────────
	const FVec3 Forward{ std::sin(Player.Yaw), 0.0f, -std::cos(Player.Yaw) };
	const FVec3 Right{ std::cos(Player.Yaw), 0.0f, std::sin(Player.Yaw) };
	FVec3       Wish{};
	if (Input.bForward)
	{
		Wish += Forward;
	}
	if (Input.bBack)
	{
		Wish -= Forward;
	}
	if (Input.bRight)
	{
		Wish += Right;
	}
	if (Input.bLeft)
	{
		Wish -= Right;
	}
	if (Wish.LengthSq() > 1.0e-6f)
	{
		Wish = Wish.Normalized();
	}

	float Speed = Tuning.PlayerSpeed;
	if (Player.bCrouch)
	{
		Speed = Tuning.PlayerCrouchSpeed;
	}
	else if (Input.bSprint && !Weapon.bReloading)
	{
		Speed = Tuning.PlayerSprintSpeed;
	}
	else if (Weapon.AdsFactor > 0.5f)
	{
		Speed = Tuning.PlayerSpeed * 0.55f;
	}
	if (bAutoplay)
	{
		Speed = (std::max)(Speed, Tuning.AutoplaySpeed);
	}

	const bool  bWasOnGround = Player.bOnGround;
	FVec3       Velocity{ Wish.X * Speed, Player.Velocity.Y, Wish.Z * Speed };
	const float Height = Player.bCrouch ? 1.15f : 1.80f;
	const FCapsuleMoveResult Move = Physics->MoveCapsule(Player.Position, Velocity, 0.36f, Height, Dt,
		0.45f, 0xFFFFFFFFu);

	// The controller integrates the horizontal wish itself, so an authored speed is not damped by the
	// slide solver: a wall simply keeps the tangential component (the physics contract).
	Player.Position = Move.FinalPosition;
	Player.Velocity = Move.Velocity;
	Player.bOnGround = Move.bOnGround;

	if (!bWasOnGround && Move.bOnGround)
	{
		Player.LandKick = (std::min)(0.10f, 0.02f + std::fabs(Player.Velocity.Y) * 0.006f);
		PlaySfx(Move.GroundSurface == ESurfaceType::Metal ? EPCGSoundType::StepMetal
				: Move.GroundSurface == ESurfaceType::Water ? EPCGSoundType::StepWater
															: EPCGSoundType::Land,
			Player.Position, 0.7f, 1.0f, false);
	}
	Player.LandKick = (std::max)(0.0f, Player.LandKick - Dt * 0.6f);

	// ── footstep rhythm: one step every 2.1 m of ground travel, surface-dependent ───────────
	if (Move.bOnGround)
	{
		const float HorizontalSpeed = std::sqrt(Player.Velocity.X * Player.Velocity.X
			+ Player.Velocity.Z * Player.Velocity.Z);
		Player.StepPhase += HorizontalSpeed * Dt;
		if (Player.StepPhase > 2.1f)
		{
			Player.StepPhase = 0.0f;
			EPCGSoundType StepType = EPCGSoundType::StepConcrete;
			if (Move.GroundSurface == ESurfaceType::Metal)
			{
				StepType = EPCGSoundType::StepMetal;
			}
			else if (Move.GroundSurface == ESurfaceType::Water)
			{
				StepType = EPCGSoundType::StepWater;
			}
			PlaySfx(StepType, Player.Position, Player.bCrouch ? 0.22f : 0.38f,
				0.92f + Random01() * 0.16f, false);
		}
		Player.ViewBobPhase += HorizontalSpeed * Dt * 2.6f;
		Player.ViewBobAmount = (std::min)(0.045f, HorizontalSpeed * 0.006f);
	}
	else
	{
		Player.ViewBobAmount *= (1.0f - (std::min)(1.0f, Dt * 4.0f));
	}

	// ── the harbour is a bowl: a capsule that somehow escapes is put back on the apron ─────
	if (Player.Position.Y < -6.0f || Player.Position.X < KWorldMinX - 4.0f
		|| Player.Position.X > KWorldMaxX + 4.0f || Player.Position.Z < KWorldMinZ - 4.0f
		|| Player.Position.Z > KWorldMaxZ + 6.0f)
	{
		if (Player.Position.Y < -6.0f)
		{
			Player.Health -= 100.0f;
			Player.DamageFlash = 1.0f;
		}
		Player.Position = FVec3{ (std::max)(KWorldMinX, (std::min)(KWorldMaxX, Player.Position.X)), 1.2f,
			(std::max)(KWorldMinZ, (std::min)(KWorldMaxZ, Player.Position.Z)) };
		Player.Velocity = FVec3{};
	}
}

void FJimaoWorldModule::UpdateCamera()
{
	if (StateType == EJimaoGameStateType::Title)
	{
		// A slow crane-side orbit over the berth, framing the container yard, the gantry crane and the
		// moored ship: the title screen is never a static image, and never a dark rectangle either.
		TitleOrbitAngle += 0.0022f;
		const float Radius = 22.0f;
		const float Angle  = TitleOrbitAngle + 0.55f;
		const FVec3 Eye{ -6.0f + std::sin(Angle) * Radius, 7.6f + std::sin(Angle * 0.7f) * 1.6f,
			16.0f + std::cos(Angle) * Radius * 0.55f };
		const FVec3 Target{ 2.0f, 4.2f, -8.0f };
		CameraPos     = Eye;
		CameraForward = (Target - Eye).Normalized();
		CameraRight   = CameraForward.Cross(FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
		CameraUp      = CameraRight.Cross(CameraForward);
		ViewMatrix    = FMat4::LookAt(Eye, Target, FVec3{ 0.0f, 1.0f, 0.0f });
		CurrentFovDegrees = 58.0f;
		return;
	}

	const float Pitch = (std::max)(-1.50f, (std::min)(1.50f, Player.Pitch));
	CameraForward = FVec3{ std::sin(Player.Yaw) * std::cos(Pitch), std::sin(Pitch),
		-cos(Player.Yaw) * std::cos(Pitch) };
	CameraRight = FVec3{ std::cos(Player.Yaw), 0.0f, std::sin(Player.Yaw) };
	CameraUp    = CameraRight.Cross(CameraForward);

	const float EyeHeight = Player.bCrouch ? KCrouchEyeHeight : KStandEyeHeight;
	const float Bob = std::sin(Player.ViewBobPhase) * Player.ViewBobAmount;
	const FVec3 Eye = Player.Position + FVec3{ 0.0f, EyeHeight - Player.LandKick + Bob, 0.0f }
		+ CameraRight * (Weapon.SwayX * 0.045f) + CameraUp * (Weapon.SwayY * 0.035f);

	CameraPos  = Eye;
	ViewMatrix = FMat4::LookAt(Eye, Eye + CameraForward, CameraUp);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Input
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::ProcessInput(std::span<const FInputFrame> InputFrames)
{
	if (InputFrames.empty())
	{
		return;
	}

	// Only the newest snapshot's relative deltas matter; the earlier ones were accumulated into it.
	const FInputFrame& Newest = InputFrames.back();
	Input.MouseDeltaX = Newest.MouseDeltaX;
	Input.MouseDeltaY = Newest.MouseDeltaY;

	constexpr std::uint32_t KVkEscape = 0x1Bu;
	constexpr std::uint32_t KVkReturn = 0x0Du;
	constexpr std::uint32_t KVkSpace  = 0x20u;
	constexpr std::uint32_t KVkShift  = 0x10u;
	constexpr std::uint32_t KVkControl = 0x11u;

	const auto IsKey = [](std::uint32_t KeyCode, char Upper)
	{
		return KeyCode == static_cast<std::uint32_t>(Upper)
			|| KeyCode == static_cast<std::uint32_t>(Upper + 32);
	};

	for (const FInputFrame& Frame : InputFrames)
	{
		for (const FInputEvent& Event : Frame.Events)
		{
			switch (Event.Type)
			{
			case EInputEventType::KeyDown:
			{
				const std::uint32_t Key = Event.KeyCode;
				if (IsKey(Key, 'W'))
				{
					Input.bForward = true;
				}
				else if (IsKey(Key, 'S'))
				{
					Input.bBack = true;
				}
				else if (IsKey(Key, 'A'))
				{
					Input.bLeft = true;
				}
				else if (IsKey(Key, 'D'))
				{
					Input.bRight = true;
				}
				else if (IsKey(Key, 'E'))
				{
					Input.bUse = true;
				}
				else if (IsKey(Key, 'R'))
				{
					Input.bReload = true;
					Input.bReloadPressed = true;
					Input.bRetryPressed  = true;
				}
				else if (IsKey(Key, 'F'))
				{
					Input.bMelee = true;
					Input.bMeleePressed = true;
				}
				else if (IsKey(Key, 'C') || Key == KVkControl)
				{
					Input.bCrouch = true;
				}
				else if (IsKey(Key, 'P'))
				{
					Input.bPausePressed = true;
				}
				else if (IsKey(Key, 'Q'))
				{
					Input.bQuitPressed = true;
				}
				else if (Key == KVkShift)
				{
					Input.bSprint = true;
				}
				else if (Key == KVkSpace)
				{
					Input.bJump = true;
					Input.bJumpPressed = true;
					Input.bStartPressed = true;
				}
				else if (Key == KVkReturn)
				{
					Input.bStartPressed = true;
					Input.bRetryPressed = true;
				}
				else if (Key == KVkEscape)
				{
					Input.bPausePressed = true;
				}
				break;
			}
			case EInputEventType::KeyUp:
			{
				const std::uint32_t Key = Event.KeyCode;
				if (IsKey(Key, 'W'))
				{
					Input.bForward = false;
				}
				else if (IsKey(Key, 'S'))
				{
					Input.bBack = false;
				}
				else if (IsKey(Key, 'A'))
				{
					Input.bLeft = false;
				}
				else if (IsKey(Key, 'D'))
				{
					Input.bRight = false;
				}
				else if (IsKey(Key, 'E'))
				{
					Input.bUse = false;
				}
				else if (IsKey(Key, 'F'))
				{
					Input.bMelee = false;
				}
				else if (Key == KVkShift)
				{
					Input.bSprint = false;
				}
				else if (Key == KVkSpace)
				{
					Input.bJump = false;
				}
				break;
			}
			case EInputEventType::MouseMove:
			{
				// Per-event motion is ignored on purpose: `FInputFrame::MouseDeltaX/Y` is the frame's
				// accumulated RAW relative delta (applied once, below), which is the only value that stays
				// correct while the cursor is locked and the pointer is re-centred every pump.
				break;
			}
			case EInputEventType::MouseButtonDown:
			{
				if (Event.Button == 0)
				{
					Input.bFire = true;
					Input.bFirePressed = true;
					Input.bStartPressed = true;
				}
				else if (Event.Button == 1)
				{
					Input.bAds = true;
				}
				break;
			}
			case EInputEventType::MouseButtonUp:
			{
				if (Event.Button == 0)
				{
					Input.bFire = false;
				}
				else if (Event.Button == 1)
				{
					Input.bAds = false;
				}
				break;
			}
			default:
				break;
			}
		}
	}

	// ── mouse look: the frame's accumulated RAW delta, applied exactly once ────────────────
	if (StateType == EJimaoGameStateType::Playing)
	{
		const float Sensitivity = 0.0023f * (1.0f - Weapon.AdsFactor * 0.45f);
		// `Forward = (sin(Yaw), 0, -cos(Yaw))`, so Yaw GROWS towards +X: a raw delta of +X (mouse to the
		// RIGHT) must turn the view to the right, i.e. INCREASE Yaw. The sign used to be `-=`, which made
		// the whole look axis run backwards.
		Player.Yaw += Input.MouseDeltaX * Sensitivity;
		Player.Pitch -= Input.MouseDeltaY * Sensitivity;
		Player.Yaw = WrapAngle(Player.Yaw);
		Player.Pitch = (std::max)(-1.50f, (std::min)(1.50f, Player.Pitch));
	}

	// ── the state machine the raw input drives ─────────────────────────────────────────────
	switch (StateType)
	{
	case EJimaoGameStateType::Title:
	{
		if (Input.bStartPressed)
		{
			StartNewMission();
			Mission.FadeIn = 1.0f;
			PlaySfx(EPCGSoundType::UiClick, Player.Position, 0.7f, 1.0f, false);
		}
		else if (Input.bPausePressed || Input.bQuitPressed)
		{
			bWantsQuit = true;
		}
		break;
	}
	case EJimaoGameStateType::Playing:
	{
		if (Input.bPausePressed)
		{
			SetState(EJimaoGameStateType::Paused);
			PlaySfx(EPCGSoundType::UiClick, Player.Position, 0.6f, 1.0f, false);
		}
		break;
	}
	case EJimaoGameStateType::Paused:
	{
		if (Input.bPausePressed || Input.bStartPressed)
		{
			SetState(EJimaoGameStateType::Playing);
			PlaySfx(EPCGSoundType::UiClick, Player.Position, 0.6f, 1.05f, false);
		}
		else if (Input.bRetryPressed)
		{
			StartNewMission();
		}
		else if (Input.bQuitPressed)
		{
			bWantsQuit = true;
		}
		break;
	}
	case EJimaoGameStateType::Dead:
	case EJimaoGameStateType::Complete:
	{
		if (Input.bRetryPressed)
		{
			if (StateType == EJimaoGameStateType::Complete)
			{
				SetState(EJimaoGameStateType::Title);
			}
			else
			{
				RespawnPlayer();
			}
		}
		else if (Input.bPausePressed)
		{
			bWantsQuit = true;
		}
		break;
	}
	}

	Input.bStartPressed  = false;
	Input.bRetryPressed  = false;
	Input.bPausePressed  = false;
	Input.bQuitPressed   = false;
	Input.bFirePressed   = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Autopilot
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::UpdateAutoplay(float Dt)
{
	if (!bAutoplay)
	{
		return;
	}

	// A dead or finished run restarts itself, so a long automated soak keeps exercising every system.
	// A death RESPAWNS (the cut relays stay down); only the title screen starts a fresh mission.
	if (StateType == EJimaoGameStateType::Dead && Mission.DeathTimer > 1.1f)
	{
		RespawnPlayer();
		return;
	}
	if (StateType == EJimaoGameStateType::Title)
	{
		StartNewMission();
		return;
	}
	if (StateType != EJimaoGameStateType::Playing)
	{
		return;
	}

	// ── advance the scripted route ──────────────────────────────────────────────────────────
	while (AutoplayStage < KAutoplayStageCount)
	{
		const FAutoplayStage& Stage = KAutoplayRoute[AutoplayStage];
		if (Stage.SkipWhenRelayCut >= 0
			&& Mission.Relays[static_cast<std::size_t>(Stage.SkipWhenRelayCut)].bCut)
		{
			++AutoplayStage;
			continue;
		}
		break;
	}
	if (AutoplayStage >= KAutoplayStageCount)
	{
		AutoplayStage = KAutoplayStageCount - 1;
	}

	const FAutoplayStage& Stage = KAutoplayRoute[AutoplayStage];
	const FVec3 ToTarget{ Stage.Target.X - Player.Position.X, 0.0f, Stage.Target.Z - Player.Position.Z };
	const float Distance = ToTarget.Length();

	// A plain waypoint is CONSUMED the moment the autopilot stands inside its advance radius. A relay
	// stage is NOT: it stays until the relay itself reports cut (the skip above moves the route on).
	if (Stage.SkipWhenRelayCut < 0 && Distance <= Stage.AdvanceRadius
		&& AutoplayStage + 1u < KAutoplayStageCount)
	{
		++AutoplayStage;
		return;
	}

	// Stuck detection: there is no navmesh, so a wedged autopilot skips to the next waypoint. The timer is
	// reset by real movement or by the skip itself.
	if (Distance > Stage.AdvanceRadius)
	{
		const float Moved = (Player.Position - AutoplayLastPos).Length();
		if (Moved < KAutoplayStuckDistance * (std::max)(0.05f, Dt))
		{
			AutoplayStuckTimer += Dt;
			if (AutoplayStuckTimer > KAutoplayStuckSeconds)
			{
				AutoplayStage = static_cast<std::uint32_t>(
					(std::min)(static_cast<std::size_t>(AutoplayStage) + 1u, KAutoplayStageCount - 1u));
				AutoplayStuckTimer = 0.0f;
			}
		}
		else
		{
			AutoplayStuckTimer = 0.0f;
		}
	}
	AutoplayLastPos = Player.Position;

	// ── 1) AIM FIRST. A hostile in front wins, otherwise the waypoint / the relay head. ────
	// The yaw the movement keys are expressed in must be the FINAL yaw of this frame, so the aim is
	// resolved before the keys are chosen: aiming while walking backwards used to make the autopilot
	// chase its own crosshair in a two-frame oscillation.
	const float AimPitch = (std::max)(-1.4f, (std::min)(1.4f, Player.Pitch));
	const FVec3 AimForward{ std::sin(Player.Yaw) * std::cos(AimPitch), std::sin(AimPitch),
		-cos(Player.Yaw) * std::cos(AimPitch) };
	const FVec3 Eye = Player.Position + FVec3{ 0.0f, KStandEyeHeight, 0.0f };
	const std::int32_t Target = FindAimTarget(Eye, AimForward, 48.0f, 0.35f);

	FVec3 LookAt{ Stage.Target.X, 1.6f, Stage.Target.Z };
	if (Stage.bHoldUse)
	{
		LookAt = FVec3{ Stage.Target.X, 2.6f, Stage.Target.Z };
	}
	if (Target >= 0)
	{
		const FJimaoEnemyState& Enemy = Enemies[static_cast<std::size_t>(Target)];
		LookAt = Enemy.Position
			+ FVec3{ 0.0f, (Enemy.ClassType == EJimaoEnemyClassType::Gull) ? 0.0f : 0.62f, 0.0f };
	}

	const FVec3 ToLook  = LookAt - Eye;
	const float Flat    = std::sqrt(ToLook.X * ToLook.X + ToLook.Z * ToLook.Z);
	const float LookYaw = std::atan2(ToLook.X, -ToLook.Z);
	const float LookPitch = std::atan2(ToLook.Y, (std::max)(Flat, 1.0e-3f));
	Player.Yaw += WrapAngle(LookYaw - Player.Yaw) * (std::min)(1.0f, Dt * 9.0f);
	Player.Pitch += (LookPitch - Player.Pitch) * (std::min)(1.0f, Dt * 9.0f);
	Player.Pitch = (std::max)(-1.4f, (std::min)(1.4f, Player.Pitch));

	// ── 2) MOVE in the now-current yaw frame ───────────────────────────────────────────────
	Input.bForward = false;
	Input.bBack    = false;
	Input.bLeft    = false;
	Input.bRight   = false;
	Input.bSprint  = false;
	Input.bCrouch  = false;
	Input.bUse     = false;
	Input.bFire    = false;
	Input.bAds     = false;

	// A relay stage stops at the interaction ring (3.2 m) instead of walking into the tower's own
	// collision box, so a blocked approach still cuts it; a plain waypoint is consumed at 1.2 m.
	const float StopRadius = Stage.bHoldUse ? 2.2f : 1.2f;
	if (Distance > StopRadius)
	{
		FVec3 Direction = ToTarget / (std::max)(Distance, 1.0e-3f);
		const float Weave = std::sin(TimeSeconds * 1.7f) * 0.18f;
		const FVec3 Right{ Direction.Z, 0.0f, -Direction.X };
		Direction = (Direction + Right * Weave).Normalized();

		const float Relative = WrapAngle(std::atan2(Direction.X, -Direction.Z) - Player.Yaw);
		const float Along    = std::cos(Relative);
		const float Across   = std::sin(Relative);
		Input.bForward = Along > 0.25f;
		Input.bBack    = Along < -0.25f;
		Input.bRight   = Across > 0.25f;
		Input.bLeft    = Across < -0.25f;
		Input.bSprint  = Distance > 6.0f;
	}
	else if (Stage.bHoldUse)
	{
		// Stand on the relay and hold the interact key: exactly what a human would do.
		Input.bUse = true;
	}

	// ── 3) FIRE ────────────────────────────────────────────────────────────────────────────
	if (Target >= 0)
	{
		const FJimaoEnemyState& Enemy = Enemies[static_cast<std::size_t>(Target)];
		const FVec3 ToEnemy{ Enemy.Position.X - Player.Position.X, 0.0f,
			Enemy.Position.Z - Player.Position.Z };
		const float Alignment = std::fabs(WrapAngle(std::atan2(ToEnemy.X, -ToEnemy.Z) - Player.Yaw));
		if (Alignment < 0.12f)
		{
			Input.bFire = true;
			Input.bAds  = (Random01() > 0.35f);
		}
	}
	else if ((FrameCounter % 97u) < 5u)
	{
		// Periodic suppressive fire, so the muzzle flash / tracers / decals / impact audio are all
		// exercised even when no hostile is in the way.
		Input.bFire = true;
	}

	// Reload whenever the magazine runs dry, plus an occasional tactical reload.
	if (Weapon.AmmoInMag == 0u || (Weapon.AmmoInMag < 10u && (FrameCounter % 53u) == 0u))
	{
		Input.bReload        = true;
		Input.bReloadPressed = true;
	}
	if ((FrameCounter % 211u) == 0u)
	{
		Input.bJumpPressed = true;
	}
}


// ══════════════════════════════════════════════════════════════════════════════════════════════
// Effects / audio / state
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::SpawnEffect(const FJimaoParticle& Particle, const FVec3& Velocity, float Life,
	float Gravity, float Drag, float EndSize, float SpinRate)
{
	if (Effects.size() >= 900u)
	{
		return;
	}
	FJimaoEffect Effect{};
	Effect.Particle  = Particle;
	Effect.Velocity  = Velocity;
	Effect.Life      = (std::max)(0.02f, Life);
	Effect.Gravity   = Gravity;
	Effect.Drag      = Drag;
	Effect.StartSize = Particle.Size;
	Effect.EndSize   = EndSize;
	Effect.SpinRate  = SpinRate;
	Effect.Age       = 0.0f;
	Effects.push_back(Effect);
}

void FJimaoWorldModule::UpdateEffects(float Dt, std::vector<FJimaoParticle>& Out)
{
	if (Dt > 0.0f)
	{
		for (FJimaoEffect& Effect : Effects)
		{
			Effect.Age += Dt;
			const float T = Clamp01(Effect.Age / Effect.Life);
			Effect.Velocity += FVec3{ 0.0f, -Effect.Gravity, 0.0f } * Dt;
			if (Effect.Drag > 0.0f)
			{
				Effect.Velocity *= (std::max)(0.0f, 1.0f - Effect.Drag * Dt);
			}
			Effect.Particle.Pos += Effect.Velocity * Dt;
			Effect.Particle.Size = Effect.StartSize + (Effect.EndSize - Effect.StartSize) * T;
			Effect.Particle.RollRad += Effect.SpinRate * Dt;
			Effect.Particle.Age01 = T;
		}
		Effects.erase(std::remove_if(Effects.begin(), Effects.end(),
						  [](const FJimaoEffect& Effect) { return Effect.Age >= Effect.Life; }),
			Effects.end());
	}

	Out.reserve(Out.size() + Effects.size());
	for (const FJimaoEffect& Effect : Effects)
	{
		FJimaoParticle Particle = Effect.Particle;
		const float     T       = Clamp01(Effect.Age / Effect.Life);
		Particle.Age01          = T;
		Particle.Size           = Effect.StartSize + (Effect.EndSize - Effect.StartSize) * T;
		// A soft alpha ramp: quick attack over the first 12 %, long decay to nothing.
		const float Alpha = (T < 0.12f) ? (T / 0.12f) : (1.0f - (T - 0.12f) / 0.88f);
		Particle.ColorHdr.W *= Clamp01(Alpha);
		Out.push_back(Particle);
	}
}

void FJimaoWorldModule::PlaySfx(EPCGSoundType SoundType, const FVec3& Position, float Gain, float Pitch,
	bool bSpatial, float RefDistance, float MaxDistance)
{
	if (Audio == nullptr || !Audio->IsInitialized())
	{
		return;
	}
	FPCGAudioPlayDesc Desc{};
	Desc.SoundType   = SoundType;
	Desc.Gain        = Gain;
	Desc.Pitch       = Pitch;
	Desc.bSpatial    = bSpatial;
	Desc.Position    = Position;
	Desc.RefDistance = RefDistance;
	Desc.MaxDistance = MaxDistance;
	Desc.Variation   = static_cast<std::uint32_t>(Random01() * 7.0f);
	(void)Audio->Play(Desc);
}

void FJimaoWorldModule::SetState(EJimaoGameStateType NewState)
{
	StateType = NewState;

	// The cursor lock is the ONE OS-visible consequence of the state machine, and it is owned here (not
	// by the host) so a pause / death / extraction can never leave the mouse trapped in the window.
	const bool bWantLock = (NewState == EJimaoGameStateType::Playing);
	if (Platform != nullptr && !Platform->IsHeadless() && Platform->HasWindow())
	{
		if (bWantLock != bCursorLocked)
		{
			Platform->SetCursorLocked(bWantLock);
			bCursorLocked = bWantLock;
		}
	}
	if (NewState != EJimaoGameStateType::Playing)
	{
		Input.bFire  = false;
		Input.bAds   = false;
		Input.bUse   = false;
	}
}

float FJimaoWorldModule::Random01()
{
	// A 32-bit LCG: deterministic, allocation-free and identical on every platform / configuration.
	RandomState = RandomState * 1664525u + 1013904223u;
	return static_cast<float>(RandomState >> 8) / 16777216.0f;
}

bool FJimaoWorldModule::IsPlayerIndoors() const noexcept
{
	const FVec3 Probe = Player.Position + FVec3{ 0.0f, 1.2f, 0.0f };
	for (std::uint32_t Index = 0; Index < InteriorCount; ++Index)
	{
		const FVec3& Min = InteriorMin[Index];
		const FVec3& Max = InteriorMax[Index];
		if (Probe.X > Min.X && Probe.X < Max.X && Probe.Y > Min.Y && Probe.Y < Max.Y && Probe.Z > Min.Z
			&& Probe.Z < Max.Z)
		{
			return true;
		}
	}
	return false;
}

std::int32_t FJimaoWorldModule::FindAimTarget(const FVec3& From, const FVec3& Forward, float MaxDistance,
	float MaxCosAngle) const
{
	std::int32_t Best     = -1;
	float        BestDist = MaxDistance;
	for (std::size_t Index = 0; Index < Enemies.size(); ++Index)
	{
		const FJimaoEnemyState& Enemy = Enemies[Index];
		if (!Enemy.bAlive)
		{
			continue;
		}
		const FVec3 Centre = Enemy.Position
			+ FVec3{ 0.0f, (Enemy.ClassType == EJimaoEnemyClassType::Gull) ? 0.0f : 0.62f, 0.0f };
		const FVec3 ToEnemy = Centre - From;
		const float Distance = ToEnemy.Length();
		if (Distance < 0.2f || Distance > BestDist)
		{
			continue;
		}
		const float Cos = ToEnemy.Normalized().Dot(Forward);
		if (Cos < MaxCosAngle)
		{
			continue;
		}
		if (Physics != nullptr && !Physics->LineOfSight(From, Centre, 0xFFFFFFFFu))
		{
			continue;
		}
		Best     = static_cast<std::int32_t>(Index);
		BestDist = Distance;
	}
	return Best;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Mission lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::StartNewMission()
{
	Player.Position        = KSpawnPoint;
	Player.Velocity        = FVec3{};
	Player.Yaw             = 0.0f;
	Player.Pitch           = -0.03f;
	Player.Health          = Tuning.PlayerHealth;
	Player.bCrouch         = false;
	Player.bOnGround       = true;
	Player.ViewBobPhase    = 0.0f;
	Player.ViewBobAmount   = 0.0f;
	Player.LandKick        = 0.0f;
	Player.DamageFlash     = 0.0f;
	Player.LastDamageTimer = 0.0f;
	Player.StepPhase       = 0.0f;

	Weapon.AmmoInMag    = 30;
	Weapon.AmmoReserve  = 150;
	Weapon.bReloading   = false;
	Weapon.ReloadTimer  = 0.0f;
	Weapon.RecoilPitch  = 0.0f;
	Weapon.RecoilYaw    = 0.0f;
	Weapon.RecoilKick   = 0.0f;
	Weapon.AdsFactor    = 0.0f;
	Weapon.SwayX        = 0.0f;
	Weapon.SwayY        = 0.0f;
	Weapon.MuzzleFlashTimer = 0.0f;
	Weapon.ShotsFired   = 0;
	Weapon.ShotsHit     = 0;
	Weapon.MeleeTimer   = 0.0f;

	Mission.RelaysCut     = 0;
	Mission.Elapsed       = 0.0f;
	Mission.FadeIn        = 1.0f;
	Mission.AlarmTimer    = 0.0f;
	Mission.WaveTimer     = 0.0f;
	Mission.WavesSpawned  = 0;
	Mission.EnemiesKilled = 0;
	Mission.bExtractionOpen = false;
	Mission.CompleteTimer = 0.0f;
	Mission.DeathTimer    = 0.0f;
	Mission.ThreatLevel   = 0.0f;
	Mission.Grade         = 'B';
	Mission.Retries       = (StateType == EJimaoGameStateType::Dead) ? (Mission.Retries + 1) : Mission.Retries;

	for (std::size_t Index = 0; Index < Mission.Relays.size(); ++Index)
	{
		Mission.Relays[Index].bCut        = false;
		Mission.Relays[Index].CutProgress = 0.0f;
		Mission.Relays[Index].AlarmPulse  = 0.0f;
		Mission.Relays[Index].Index       = static_cast<std::uint32_t>(Index);
	}

	ActiveRelay = -1;
	Enemies.clear();
	Effects.clear();
	HitMarkerTimer = 0.0f;
	KillFeedTimer  = 0;
	AutoplayStage  = 0;
	AutoplayStuckTimer = 0.0f;
	AutoplayLastPos    = KSpawnPoint;

	// The opening garrison: three patrolling machines (two Hounds and one Gull) far enough away that the
	// first few seconds are calm.
	SpawnReinforcements(2u, true);
	SpawnReinforcements(1u, false);

	SetState(EJimaoGameStateType::Playing);
	Mission.FadeIn = 1.0f;
}

void FJimaoWorldModule::RespawnPlayer()
{
	// The operator comes back; the sabotage does NOT. Everything the mission counts (the cut relays, the
	// kill tally, the shot tally, the clock) survives a death, which is both better design than a full
	// reset and what keeps a long automated soak's statistics meaningful.
	const std::uint32_t        Retries       = Mission.Retries + 1u;
	const std::uint32_t        RelaysCut     = Mission.RelaysCut;
	const std::uint32_t        EnemiesKilled = Mission.EnemiesKilled;
	const float                Elapsed       = Mission.Elapsed;
	const bool                 bExtraction   = Mission.bExtractionOpen;
	const std::uint32_t        ShotsFired    = Weapon.ShotsFired;
	const std::uint32_t        ShotsHit      = Weapon.ShotsHit;
	const std::array<FRelayState, 3> Relays = Mission.Relays;

	StartNewMission();

	Mission.Relays          = Relays;
	Mission.RelaysCut       = RelaysCut;
	Mission.EnemiesKilled   = EnemiesKilled;
	Mission.Elapsed         = Elapsed;
	Mission.bExtractionOpen = bExtraction;
	Mission.Retries         = Retries;
	Mission.ThreatLevel     = (std::min)(1.2f, 0.3f + static_cast<float>(RelaysCut) * 0.25f);
	Mission.DeathTimer      = 0.0f;
	Weapon.ShotsFired       = ShotsFired;
	Weapon.ShotsHit         = ShotsHit;
	Mission.FadeIn          = 1.0f;
	SetState(EJimaoGameStateType::Playing);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Stats
// ══════════════════════════════════════════════════════════════════════════════════════════════

FJimaoGameStats FJimaoWorldModule::BuildStats() const noexcept
{
	FJimaoGameStats Stats{};
	Stats.StateType       = StateType;
	Stats.ElapsedSeconds  = Mission.Elapsed;
	Stats.PlayerHealth    = Player.Health;
	Stats.AmmoInMag       = Weapon.AmmoInMag;
	Stats.AmmoReserve     = Weapon.AmmoReserve;
	Stats.RelaysCut       = Mission.RelaysCut;
	Stats.RelaysTotal     = 3;
	Stats.EnemiesKilled   = Mission.EnemiesKilled;
	Stats.ShotsFired      = Weapon.ShotsFired;
	Stats.ShotsHit        = Weapon.ShotsHit;
	Stats.Retries         = Mission.Retries;
	Stats.bExtractionOpen = Mission.bExtractionOpen;
	Stats.PlayerPos       = Player.Position;
	std::uint32_t Alive   = 0;
	for (const FJimaoEnemyState& Enemy : Enemies)
	{
		if (Enemy.bAlive)
		{
			++Alive;
		}
	}
	Stats.EnemiesAlive = Alive;
	return Stats;
}

FJimaoGameStats FJimaoWorldModule::GetStats() const noexcept
{
	return BuildStats();
}

bool FJimaoWorldModule::WantsQuit() const noexcept
{
	return bWantsQuit;
}

void FJimaoWorldModule::SetAutoplayEnabled(bool bEnabled) noexcept
{
	bAutoplay = bEnabled;
	if (bEnabled)
	{
		AutoplayStage      = 0;
		AutoplayStuckTimer = 0.0f;
		AutoplayLastPos    = Player.Position;
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Lua balance
// ══════════════════════════════════════════════════════════════════════════════════════════════

void FJimaoWorldModule::LoadLuaBalance()
{
	bLuaApplied = false;
	if (Script == nullptr || Paths == nullptr)
	{
		return;
	}

	std::filesystem::path ScriptPath = Paths->GetExecutableDir() / "Scripts" / "jimao_balance.lua";
	std::error_code       ErrorCode;
	if (!std::filesystem::exists(ScriptPath, ErrorCode) || ErrorCode)
	{
		MAHO_LOG_INFO("JimaoWorld", "Scripts/jimao_balance.lua not found: using the shipped balance");
		return;
	}

	// The script backend consumes UTF-8 paths (`std::filesystem::path::string()` would hand it the
	// Windows ANSI code page, which mangles any non-ASCII install path and makes the backend throw).
	const auto ToUtf8 = [](const std::filesystem::path& Path) -> std::string
	{
		const std::u8string Utf8 = Path.u8string();
		return std::string(reinterpret_cast<const char*>(Utf8.data()), Utf8.size());
	};

	// The script service's module search path is re-pointed at the EXECUTABLE's Scripts directory, so
	// every `require` resolves identically no matter which working directory the process was started in.
	const std::filesystem::path ScriptsDir = Paths->GetExecutableDir() / "Scripts";
	(void)Script->Initialize(ToUtf8(ScriptsDir));

	LuaPendingValues.clear();
	if (!Script->RegisterNativeFunction("Jimao", "Tuning",
			FScriptNativeFn([this](std::span<const FScriptValue> Args) -> FScriptValue
			{
				if (Args.size() >= 2 && Args[0].Type == EScriptValueType::String && Args[1].IsNumber())
				{
					LuaPendingValues.emplace_back(Args[0].StringValue, static_cast<float>(Args[1].AsNumber()));
				}
				return FScriptValue::MakeNil();
			})))
	{
		MAHO_LOG_WARN("JimaoWorld", "the Lua 'Jimao.Tuning' binding could not be registered");
	}

	// A script failure is never fatal: the C++ defaults ARE the shipped balance.
	FScriptCallResult Result{};
	try
	{
		Result = Script->ExecuteFile(ToUtf8(ScriptPath));
	}
	catch (const std::exception& Exception)
	{
		// `MAHO_LOG_WARN` compiles to `((void)0)` in Shipping, so the caught message is consumed here to
		// keep the Shipping build at zero warnings.
		(void)Exception;
		MAHO_LOG_WARN("JimaoWorld", "Scripts/jimao_balance.lua threw: {}", Exception.what());
		Script->UnregisterNativeModule("Jimao");
		return;
	}
	catch (...)
	{
		MAHO_LOG_WARN("JimaoWorld", "Scripts/jimao_balance.lua threw an unknown exception");
		Script->UnregisterNativeModule("Jimao");
		return;
	}
	if (!Result.bSucceeded)
	{
		MAHO_LOG_WARN("JimaoWorld", "Scripts/jimao_balance.lua failed: {}", Result.ErrorMessage);
		return;
	}

	// Apply the collected key/value pairs. An unknown key is ignored (never a fatal error): the script is
	// a TUNING surface, not a plugin ABI.
	for (const std::pair<std::string, float>& Entry : LuaPendingValues)
	{
		const std::string& Key   = Entry.first;
		const float        Value = Entry.second;
		bool               bApplied = true;
		if (Key == "player_speed")
		{
			Tuning.PlayerSpeed = Value;
		}
		else if (Key == "player_sprint_speed")
		{
			Tuning.PlayerSprintSpeed = Value;
		}
		else if (Key == "player_crouch_speed")
		{
			Tuning.PlayerCrouchSpeed = Value;
		}
		else if (Key == "player_health")
		{
			Tuning.PlayerHealth = Value;
		}
		else if (Key == "player_jump_speed")
		{
			Tuning.PlayerJumpSpeed = Value;
		}
		else if (Key == "weapon_damage")
		{
			Tuning.WeaponDamage = Value;
		}
		else if (Key == "weapon_rpm")
		{
			Tuning.WeaponRpm = (std::max)(60.0f, Value);
		}
		else if (Key == "weapon_reload_seconds")
		{
			Tuning.WeaponReloadSeconds = (std::max)(0.2f, Value);
		}
		else if (Key == "weapon_hip_fov")
		{
			Tuning.WeaponHipFovDegrees = Value;
		}
		else if (Key == "weapon_ads_fov")
		{
			Tuning.WeaponAdsFovDegrees = Value;
		}
		else if (Key == "enemy_health_hound")
		{
			Tuning.EnemyHealthHound = Value;
		}
		else if (Key == "enemy_health_gull")
		{
			Tuning.EnemyHealthGull = Value;
		}
		else if (Key == "enemy_fire_interval")
		{
			Tuning.EnemyFireInterval = (std::max)(0.2f, Value);
		}
		else if (Key == "enemy_telegraph")
		{
			Tuning.EnemyTelegraph = (std::max)(0.05f, Value);
		}
		else if (Key == "enemy_damage")
		{
			Tuning.EnemyDamage = Value;
		}
		else if (Key == "wave_size")
		{
			Tuning.WaveSize = static_cast<std::uint32_t>((std::max)(0.0f, Value));
		}
		else if (Key == "cut_seconds")
		{
			Tuning.CutSeconds = (std::max)(0.4f, Value);
		}
		else if (Key == "autoplay_speed")
		{
			Tuning.AutoplaySpeed = Value;
		}
		else
		{
			bApplied = false;
		}
		if (bApplied)
		{
			++Tuning.LuaEntriesApplied;
		}
	}

	bLuaApplied = true;
	MAHO_LOG_INFO("JimaoWorld", "jimao_balance.lua applied: {} tuning entries", Tuning.LuaEntriesApplied);
}

} // namespace Maho::Jimao

/// @brief The plugins `JimaoWorld.dll` asks for: every one is resolved through `GetService<T>()`, so the
///        list is a START-ORDER requirement, never a link dependency.
static constexpr const char* KJimaoWorldDependencies[] = { "JimaoRender", "PCGGeom", "PCGMaterial",
	"PCGTex2D", "PCGAudio", "Physics", "Platform", "Script", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::Jimao::FJimaoWorldModule, "JimaoWorld", KJimaoWorldDependencies)
