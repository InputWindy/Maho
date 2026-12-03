/// @file
/// @brief Private shared state of `JimaoWorld.dll`: every value type, every content table and the one
///        `FJimaoWorldModule` object that the four implementation translation units build together.
///
/// Why one big internal header instead of a plugin-per-feature layout: the harbour builder, the weapon
/// builder, the enemy AI and the mission/HUD renderer all mutate the SAME live world (a mesh id must be
/// spawned by the builder and referenced by the AI; a collider the builder adds is what the weapon's
/// hit-scan and the enemy's line of sight query). Splitting the state behind four pimpl interfaces would
/// only add indirection to every one of those accesses. The translation units are still separated by
/// responsibility, and each one is documented at its own top.
///
/// Naming rule (engine-wide): every category enum and every category field is a `...Type`, never `Kind`.
#pragma once

#include <JimaoWorld/IJimaoWorld.h>

#include <Core/Module/Module.h>
#include <JimaoRender/IJimaoRender.h>
#include <Math/IMath.h>
#include <PCGAudio/IPCGAudio.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <PCGTex2D/IPCGTex2D.h>
#include <Paths/IPaths.h>
#include <Physics/IPhysics.h>
#include <Platform/IPlatform.h>
#include <Render/IRender.h> // `KInvalidMeshId` (the canonical "no mesh" value of the render service)
#include <Script/IScript.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::Jimao
{

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Tuning (the Lua-overridable balance block)
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Every gameplay number the Lua balance script (`Scripts/jimao_balance.lua`) may override.
///
/// The C++ defaults are the shipped values, so the game is fully playable with NO script present: a
/// missing / broken `jimao_balance.lua` only means "the shipped balance", never a broken mission.
struct FJimaoTuning
{
	float         PlayerSpeed         = 5.4f;   ///< Walk speed, m/s.
	float         PlayerSprintSpeed   = 8.6f;   ///< Sprint speed, m/s.
	float         PlayerCrouchSpeed   = 2.7f;   ///< Crouch-walk speed, m/s.
	float         PlayerHealth        = 100.0f;
	float         PlayerJumpSpeed     = 5.4f;
	float         WeaponDamage        = 26.0f;  ///< PAC-9 body damage (weak point doubles it).
	float         WeaponRpm           = 720.0f;
	float         WeaponReloadSeconds = 2.1f;
	float         WeaponAdsFovDegrees = 44.0f;
	float         WeaponHipFovDegrees  = 65.0f;
	float         EnemyHealthHound    = 120.0f;
	float         EnemyHealthGull     = 70.0f;
	float         EnemyFireInterval   = 1.90f;  ///< Seconds between burst attacks of one attacker.
	float         EnemyTelegraph      = 0.55f;  ///< The wind-up before a burst (the audible warning).
	float         EnemyDamage         = 7.0f;   ///< Damage per enemy bullet.
	std::uint32_t WaveSize            = 2u;     ///< Reinforcements per cut relay.
	float         CutSeconds          = 2.4f;   ///< Hold-E duration that cuts one relay.
	float         AutoplaySpeed       = 9.6f;   ///< The autopilot walks faster to cover ground.
	std::uint32_t LuaEntriesApplied   = 0u;     ///< Diagnostics: how many keys the script overrode.
};

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Content tables
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Every mesh `JimaoHarbourBuilder.cpp` / `JimaoWeaponBuilder.cpp` / `JimaoEnemyAI.cpp` upload.
///
/// `KInvalidMeshId` (0xFFFFFFFF) means "not built"; every draw path skips an invalid id instead of
/// trusting it, so a partially-failed content build still renders the rest of the harbour.
struct FJimaoMeshIds
{
	// ── container yard / quay ────────────────────────────────────────────────────────────────
	std::uint32_t Container20      = KInvalidMeshId;
	std::uint32_t Container40      = KInvalidMeshId;
	std::uint32_t Crate            = KInvalidMeshId;
	std::uint32_t CrateSmall       = KInvalidMeshId;
	std::uint32_t Pallet           = KInvalidMeshId;
	std::uint32_t Drum             = KInvalidMeshId;
	std::uint32_t Bollard          = KInvalidMeshId;
	std::uint32_t JerseyBarrier    = KInvalidMeshId;
	std::uint32_t Sandbag          = KInvalidMeshId;
	std::uint32_t TrafficCone      = KInvalidMeshId;
	std::uint32_t CableReel        = KInvalidMeshId;
	std::uint32_t Forklift         = KInvalidMeshId;
	std::uint32_t Generator        = KInvalidMeshId;
	std::uint32_t Gatehouse        = KInvalidMeshId;
	std::uint32_t FencePanel       = KInvalidMeshId;
	std::uint32_t Pipe             = KInvalidMeshId;
	std::uint32_t Ladder           = KInvalidMeshId;
	std::uint32_t FloodlightPole   = KInvalidMeshId;
	std::uint32_t SignPlate        = KInvalidMeshId;
	std::uint32_t LifeRing         = KInvalidMeshId;
	std::uint32_t Anchor           = KInvalidMeshId;
	std::uint32_t TireStack        = KInvalidMeshId;
	std::uint32_t Plank            = KInvalidMeshId;
	std::uint32_t ToolChest        = KInvalidMeshId;
	std::uint32_t Antenna          = KInvalidMeshId;
	std::uint32_t WaterTank        = KInvalidMeshId;
	std::uint32_t Stair            = KInvalidMeshId;
	std::uint32_t Railing          = KInvalidMeshId;
	std::uint32_t AirVent          = KInvalidMeshId;
	std::uint32_t Capstan          = KInvalidMeshId;
	std::uint32_t BarrelRack       = KInvalidMeshId;
	std::uint32_t FireExtinguisher = KInvalidMeshId;
	std::uint32_t WorkLight        = KInvalidMeshId;

	// ── architecture / backdrop ─────────────────────────────────────────────────────────────
	std::uint32_t WarehouseWall    = KInvalidMeshId;
	std::uint32_t WarehouseRoof    = KInvalidMeshId;
	std::uint32_t WarehouseBeam    = KInvalidMeshId;
	std::uint32_t ConcreteSlab     = KInvalidMeshId;
	std::uint32_t CraneLeg         = KInvalidMeshId;
	std::uint32_t CraneBeam        = KInvalidMeshId;
	std::uint32_t CraneBoom        = KInvalidMeshId;
	std::uint32_t CraneTrolley     = KInvalidMeshId;
	std::uint32_t CraneHook        = KInvalidMeshId;
	std::uint32_t ShipHull         = KInvalidMeshId;
	std::uint32_t ShipBridge       = KInvalidMeshId;
	std::uint32_t ShipRadar        = KInvalidMeshId;
	std::uint32_t BoatHull         = KInvalidMeshId;
	std::uint32_t BoatConsole      = KInvalidMeshId;
	std::uint32_t RelayTower       = KInvalidMeshId;
	std::uint32_t RelayCore        = KInvalidMeshId;
	std::uint32_t WaterPlane       = KInvalidMeshId;
	std::uint32_t JettyDeck        = KInvalidMeshId;
	std::uint32_t QuayParapet      = KInvalidMeshId;

	// ── first-person weapon ─────────────────────────────────────────────────────────────────
	std::uint32_t Pac9Receiver     = KInvalidMeshId;
	std::uint32_t Pac9Rail         = KInvalidMeshId;
	std::uint32_t Pac9Barrel       = KInvalidMeshId;
	std::uint32_t Pac9Muzzle       = KInvalidMeshId;
	std::uint32_t Pac9Magazine     = KInvalidMeshId;
	std::uint32_t Pac9Grip         = KInvalidMeshId;
	std::uint32_t Pac9Stock        = KInvalidMeshId;
	std::uint32_t Pac9SightFrame   = KInvalidMeshId;
	std::uint32_t Pac9Lens         = KInvalidMeshId;
	std::uint32_t GloveLeft        = KInvalidMeshId;
	std::uint32_t GloveRight       = KInvalidMeshId;
	std::uint32_t Sleeve           = KInvalidMeshId;

	// ── enemies ─────────────────────────────────────────────────────────────────────────────
	std::uint32_t HoundMesh        = KInvalidMeshId;
	std::uint32_t GullMesh         = KInvalidMeshId;
};

/// @brief Every material `JimaoRender::RegisterMaterialPreset` bakes before frame 1.
struct FJimaoMaterialIds
{
	std::uint32_t Asphalt         = 0;
	std::uint32_t Concrete        = 0;
	std::uint32_t ConcreteDirty   = 0;
	std::uint32_t PaintRed        = 0;
	std::uint32_t PaintBlue       = 0;
	std::uint32_t PaintTeal       = 0;
	std::uint32_t PaintYellow     = 0;
	std::uint32_t PaintOrange     = 0;
	std::uint32_t PaintWhite      = 0;
	std::uint32_t SteelGalv       = 0;
	std::uint32_t SteelDark       = 0;
	std::uint32_t SteelRust       = 0;
	std::uint32_t DiamondPlate    = 0;
	std::uint32_t Corrugated      = 0;
	std::uint32_t Chainlink       = 0;
	std::uint32_t Hazard          = 0;
	std::uint32_t Gunmetal        = 0;
	std::uint32_t PolymerBlack    = 0;
	std::uint32_t PolymerTan      = 0;
	std::uint32_t Rubber          = 0;
	std::uint32_t Carbon          = 0;
	std::uint32_t GloveFabric     = 0;
	std::uint32_t ArmorWhite      = 0;
	std::uint32_t ArmorOrange     = 0;
	std::uint32_t WoodPallet      = 0;
	std::uint32_t WoodDark        = 0;
	std::uint32_t PlasticBlue     = 0;
	std::uint32_t PlasticRed      = 0;
	std::uint32_t PlasticGrey     = 0;
	std::uint32_t Tarp            = 0;
	std::uint32_t Cardboard       = 0;
	std::uint32_t Rope            = 0;
	std::uint32_t Tire            = 0;
	std::uint32_t GlassDirty      = 0;
	std::uint32_t HullPaint       = 0;
	std::uint32_t HullRed         = 0;
	std::uint32_t WaterDark       = 0;
	std::uint32_t Aluminium       = 0;
	std::uint32_t Brass           = 0;
	std::uint32_t SteelBare       = 0;
	/// @brief The three pure-emission materials (harbour beacons, relay lamps, machine eyes).
	std::uint32_t EmissiveAmber   = 0;
	std::uint32_t EmissiveRed     = 0;
	std::uint32_t EmissiveTeal    = 0;
	std::uint32_t EmissiveWhite   = 0;
};

/// @brief The 33 harbour prop TYPES the level places (the 《几猫》 prop catalogue, one enum, no `Kind`).
enum class EJimaoPropType : std::uint8_t
{
	Container20 = 0,
	Container40,
	Crate,
	CrateSmall,
	Pallet,
	Drum,
	Bollard,
	JerseyBarrier,
	Sandbag,
	TrafficCone,
	CableReel,
	Forklift,
	Generator,
	Gatehouse,
	FencePanel,
	Pipe,
	Ladder,
	FloodlightPole,
	SignPlate,
	LifeRing,
	Anchor,
	TireStack,
	Plank,
	ToolChest,
	Antenna,
	WaterTank,
	Stair,
	Railing,
	AirVent,
	Capstan,
	BarrelRack,
	FireExtinguisher,
	WorkLight,
	Count,
};

/// @brief How many distinct prop types the harbour must place (`Count` is the enum's sentinel).
inline constexpr std::size_t KJimaoPropTypeCount = static_cast<std::size_t>(EJimaoPropType::Count);

/// @brief One prop type's static description (mesh, material, collider half extents).
struct FJimaoPropDesc
{
	std::uint32_t MeshId   = KInvalidMeshId;
	std::uint32_t Material = 0;
	/// @brief Local collider extents (X/Y/Z) around the prop origin; a zero component disables it.
	FVec3         HalfExtents{ 0.0f, 0.0f, 0.0f };
	/// @brief Local collider centre offset (the mesh pivot may be at its bottom face).
	FVec3         CenterOffset{ 0.0f, 0.0f, 0.0f };
	ESurfaceType  SurfaceType = ESurfaceType::Metal;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════
// Live world state
// ══════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One of the three harbour relay towers.
struct FRelayState
{
	FVec3 Position{};
	float Yaw            = 0.0f;
	bool  bCut           = false;
	float CutProgress    = 0.0f; ///< `0 .. 1` while `E` is held next to the tower.
	float CoreAngle      = 0.0f;
	float AlarmPulse     = 0.0f;
	std::uint32_t Index  = 0;
};

/// @brief The enemy classes the harbour spawns, plus the sentinel the spawn tables skip.
enum class EJimaoEnemyClassType : std::uint8_t
{
	Hound = 0, ///< The four-legged machine dog (18-bone rig + four two-bone IK legs).
	Gull  = 1, ///< The quad-rotor drone (body + four rotors + a searchlight turret).
	Count,
};

/// @brief The AI behaviour state (the 《几猫》 patrol -> alert/search -> engage loop).
enum class EJimaoEnemyStateType : std::uint8_t
{
	Patrol = 0,
	Alert,
	Search,
	Engage,
	Dead,
};

/// @brief One live hostile: transform, health, AI state, per-frame IK scratch and skin matrices.
struct FJimaoEnemyState
{
	EJimaoEnemyClassType   ClassType  = EJimaoEnemyClassType::Hound;
	EJimaoEnemyStateType   StateType  = EJimaoEnemyStateType::Patrol;

	FVec3 Position{};      ///< Feet (Hound) / body centre (Gull).
	FVec3 HomePosition{};
	FVec3 Velocity{};
	float Yaw            = 0.0f;
	float Health         = 100.0f;
	float MaxHealth      = 100.0f;
	float GaitPhase      = 0.0f;
	float BodyBob        = 0.0f;
	float RotorPhase     = 0.0f;
	float StateTimer     = 0.0f;
	float FireCooldown   = 0.0f;
	float TelegraphTimer = 0.0f;
	float HitFlash       = 0.0f;
	float DeathTimer     = 0.0f;
	float SearchTimer    = 0.0f;
	bool  bHasToken      = false;
	bool  bAlive         = true;
	FVec3 LastKnownPlayer{};
	/// @brief Per-frame local Euler rotations fed to `ComputeSkinMatrices` (one per bone).
	std::vector<FVec3> BoneRotations;
	/// @brief Per-frame skin matrix table (one per bone; uploaded to the frame scene).
	std::vector<FMat4> SkinMatrices;
};

/// @brief The four-leg IK skeleton description of one Hound rig.
struct FHoundSkeleton
{
	std::int32_t Root   = 0;
	std::int32_t Body   = 1;
	std::int32_t Neck   = 2;
	std::int32_t Head   = 3;
	std::int32_t Turret = 4;
	std::int32_t Gun    = 5;
	std::array<std::int32_t, 4> Abd{};
	std::array<std::int32_t, 4> Thigh{};
	std::array<std::int32_t, 4> Shin{};
	float UpperLen  = 0.30f;
	float LowerLen  = 0.34f;
	float HipOffset = 0.05f;
	/// @brief Body-space bind position of each abduction bone (the IK target reference).
	std::array<FVec3, 4> HipBind{};
};

/// @brief The quad-rotor skeleton description of one Gull rig.
struct FGullSkeleton
{
	std::int32_t Root   = 0;
	std::int32_t Body   = 1;
	std::int32_t Turret = 2;
	std::int32_t Gun    = 3;
	std::array<std::int32_t, 4> Rotor{};
};

/// @brief One skinned enemy rig: the uploaded mesh + the bone array that drives its skin matrices.
struct FJimaoRig
{
	std::uint32_t                MeshId = KInvalidMeshId;
	std::vector<FPCGBoneDef>     Bones;
};

/// @brief One live particle / decal with its own integrator (the frame only sees the baked record).
struct FJimaoEffect
{
	FJimaoParticle Particle{};
	FVec3          Velocity{};
	float          Age        = 0.0f;
	float          Life       = 1.0f;
	float          Gravity    = 0.0f;
	float          Drag       = 0.0f;
	float          StartSize  = 0.1f;
	float          EndSize    = 0.1f;
	float          SpinRate   = 0.0f;
	float          Fade       = 1.0f;
};

/// @brief The FPS input the controller consumes, whether it came from the OS or from the autopilot.
struct FJimaoInputState
{
	bool  bForward  = false;
	bool  bBack     = false;
	bool  bLeft     = false;
	bool  bRight    = false;
	bool  bSprint   = false;
	bool  bCrouch   = false;
	bool  bJump     = false;
	bool  bFire     = false;
	bool  bAds      = false;
	bool  bReload   = false;
	bool  bMelee    = false;
	bool  bUse      = false;

	/// @brief Edge events, cleared after the frame that consumed them.
	bool  bJumpPressed   = false;
	bool  bReloadPressed = false;
	bool  bMeleePressed  = false;
	bool  bStartPressed  = false;
	bool  bRetryPressed  = false;
	bool  bPausePressed  = false;
	bool  bQuitPressed   = false;
	bool  bFirePressed   = false;

	float MouseDeltaX = 0.0f;
	float MouseDeltaY = 0.0f;
};

/// @brief The first-person player: capsule controller, look angles and the camera-derived basis.
struct FJimaoPlayerState
{
	FVec3 Position{ 0.0f, 0.0f, 14.0f }; ///< Feet position.
	FVec3 Velocity{};
	float Yaw          = 0.0f;           ///< `0` faces `-Z` (into the yard).
	float Pitch        = 0.0f;
	float Health       = 100.0f;
	bool  bOnGround    = true;
	bool  bCrouch      = false;
	float ViewBobPhase = 0.0f;
	float ViewBobAmount = 0.0f;
	float LandKick     = 0.0f;
	float LastDamageTimer = 0.0f;
	float DamageFlash  = 0.0f;
	/// @brief World-space direction the last damage came FROM (the HUD's damage arc).
	FVec3 LastDamageDir{ 0.0f, 0.0f, 1.0f };
	float StepPhase    = 0.0f;
};

/// @brief The PAC-9 rifle: ammo, timers, spring-damped sway, recoil and the ADS blend.
struct FJimaoWeaponState
{
	std::uint32_t AmmoInMag       = 30;
	std::uint32_t AmmoReserve     = 150;
	float         FireCooldown    = 0.0f;
	float         ReloadTimer     = 0.0f;
	bool          bReloading      = false;
	float         ReloadStage     = 0.0f;
	float         AdsFactor       = 0.0f;
	float         RecoilPitch     = 0.0f;
	float         RecoilYaw       = 0.0f;
	float         RecoilKick      = 0.0f;
	float         BoltBack        = 0.0f;
	float         SwayX           = 0.0f;
	float         SwayY           = 0.0f;
	float         SwayTargetX     = 0.0f;
	float         SwayTargetY     = 0.0f;
	float         BreathPhase     = 0.0f;
	float         MuzzleFlashTimer = 0.0f;
	float         Spread          = 0.0f;
	float         ShellTimer      = 0.0f;
	float         MeleeTimer      = 0.0f;
	/// @brief Latched edge requests (the substep loop may run many times inside one presented frame).
	bool          bReloadRequested = false;
	bool          bMeleeRequested  = false;
	FVec3         MuzzleWorld{};
	FVec3         MuzzleForward{ 0.0f, 0.0f, -1.0f };
	std::uint32_t ShotsFired      = 0;
	std::uint32_t ShotsHit        = 0;
};

/// @brief The mission flow: relay cuts, extraction, the grade screen and the retry counter.
struct FJimaoMissionState
{
	std::array<FRelayState, 3> Relays{};
	std::uint32_t RelaysCut     = 0;
	float         Elapsed      = 0.0f;
	float         FadeIn       = 1.0f;
	float         AlarmTimer   = 0.0f;
	float         WaveTimer    = 0.0f;
	std::uint32_t WavesSpawned = 0;
	std::uint32_t Retries      = 0;
	std::uint32_t EnemiesKilled = 0;
	bool          bExtractionOpen = false;
	float         CompleteTimer = 0.0f;
	float         DeathTimer    = 0.0f;
	/// @brief The highest mission alarm level ever reached (drives the HUD / music intensity).
	float         ThreatLevel   = 0.0f;
	/// @brief `0 .. 4` pentagon grade index, filled when the mission completes.
	char          Grade         = 'B';
};

// ══════════════════════════════════════════════════════════════════════════════════════════════
// The module
// ══════════════════════════════════════════════════════════════════════════════════════════════

class FJimaoWorldModule final : public IModule, public IJimaoWorldService
{
public:
	FJimaoWorldModule();
	~FJimaoWorldModule() override;

	FJimaoWorldModule(const FJimaoWorldModule&)            = delete;
	FJimaoWorldModule& operator=(const FJimaoWorldModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IJimaoWorldService ────────────────────────────────────────────────────────────────
	bool Initialize(bool bSilentAudio = false, bool bStartImmediately = false) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	void Tick(float Dt, std::span<const FInputFrame> InputFrames, std::uint32_t ViewportWidth,
		std::uint32_t ViewportHeight) override;

	void SetAutoplayEnabled(bool bEnabled) noexcept override;
	void StartNewMission() override;

	/// @brief Respawns the operator after a death WITHOUT repairing the relays that are already down.
	///        Only the player, the weapon and the hostile roster reset; the mission counters, the cut
	///        relays and the elapsed clock survive (dying mid-run must not undo the sabotage).
	void RespawnPlayer();
	[[nodiscard]] FJimaoGameStats GetStats() const noexcept override;
	[[nodiscard]] bool WantsQuit() const noexcept override;

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Content helpers (shared by the four builders)
	// ══════════════════════════════════════════════════════════════════════════════════════

	/// @brief Uploads one procedural mesh and remembers its id for `Shutdown`.
	[[nodiscard]] std::uint32_t UploadMesh(const FPCGMeshData& Mesh, const char* DebugName);

	/// @brief Registers one `PCGMaterial` preset (returns 0 when the name is unknown).
	[[nodiscard]] std::uint32_t RegisterMaterial(const char* PresetName, float UvScaleX = 1.0f,
		float UvScaleY = 1.0f, bool bTriplanar = false, bool bInterior = false);

	/// @brief Adds one static draw item to the level (copied into every frame's `DrawItems`).
	void AddStaticItem(std::uint32_t MeshId, std::uint32_t MaterialId, const FVec3& Position,
		const FVec3& EulerRad, const FVec3& Scale, const FVec4& Tint, bool bCastShadow = true);

	/// @brief Adds one static collision box (world space, metres).
	void AddCollider(const FVec3& Min, const FVec3& Max, ESurfaceType SurfaceType,
		std::uint32_t UserTag = 0);

	/// @brief Adds an axis-aligned collision box centred on `Centre` with `HalfExtents`.
	void AddColliderCentred(const FVec3& Centre, const FVec3& HalfExtents,
		ESurfaceType SurfaceType, std::uint32_t UserTag = 0);

	/// @brief Places one prop TYPE: the static draw item, its tint and its collision box.
	///
	/// The collider is derived from the type's table entry, so every one of the 33 prop types is
	/// guaranteed to be both visible and solid -- a prop can never be one without the other.
	void PlaceProp(EJimaoPropType Type, const FVec3& Position, float Yaw, const FVec4& Tint,
		bool bCollide, const FVec3& Scale = FVec3{ 1.0f, 1.0f, 1.0f });

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Builders (one per implementation file)
	// ══════════════════════════════════════════════════════════════════════════════════════

	/// @brief `JimaoHarbourBuilder.cpp`: the whole procedural berth 04 (meshes, materials, 33 props,
	///        container yard, warehouse, gantry crane, cargo ship, extraction boat, relays, ground set).
	bool BuildHarbour();

	/// @brief `JimaoHarbourBuilder.cpp`: the per-frame motion of the animated landmarks (crane trolley,
	///        ship radar, relay cores, bobbing boat, beacons, extraction light column).
	void BuildLandmarkFrame(std::vector<FJimaoDrawItem>& Out, float TimeSeconds);

	/// @brief `JimaoWeaponBuilder.cpp`: the PAC-9 + tactical gloves view-model meshes.
	bool BuildWeaponContent();

	/// @brief `JimaoWeaponBuilder.cpp`: fires one hit-scan round (world raycast + enemy spheres).
	void FireWeaponRound();

	/// @brief `JimaoWeaponBuilder.cpp`: per-substep weapon state (fire cadence, reload, recoil, sway).
	void UpdateWeapon(float Dt);

	/// @brief `JimaoWeaponBuilder.cpp`: appends the view-model + holosight + muzzle card for one frame.
	void BuildViewModel(FJimaoFrameScene& Scene, const FMat4& ViewInverse);

	/// @brief `JimaoEnemyAI.cpp`: builds the Hound / Gull rigs (bones + merged skinned meshes).
	bool BuildEnemyContent();

	/// @brief `JimaoEnemyAI.cpp`: spawns `Count` hostiles at the harbour's spawn anchors.
	void SpawnReinforcements(std::uint32_t Count, bool bNearPlayer);

	/// @brief `JimaoEnemyAI.cpp`: one substep of the whole hostile simulation.
	void UpdateEnemies(float Dt);

	/// @brief `JimaoEnemyAI.cpp`: the per-frame skinned draw items + skin matrices.
	void BuildEnemyFrame(FJimaoFrameScene& Scene, float Dt);

	/// @brief `JimaoEnemyAI.cpp`: applies `Damage` to one hostile (weak point doubles it).
	void DamageEnemy(std::size_t EnemyIndex, float Damage, const FVec3& HitPoint, bool bWeakPoint);

	/// @brief `JimaoMissionHud.cpp`: mission flow (relay cut progress, alarm waves, extraction, grade).
	void UpdateMission(float Dt);

	/// @brief `JimaoMissionHud.cpp`: the complete 2D vector HUD for the current state.
	void BuildHud(FJimaoFrameScene& Scene, std::uint32_t ViewportWidth, std::uint32_t ViewportHeight);

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Shared per-frame machinery
	// ══════════════════════════════════════════════════════════════════════════════════════

	/// @brief One fixed substep: player capsule, weapon, enemies, mission, particles.
	void StepSimulation(float Dt);

	/// @brief The platform input frames -> `Input` (mouse look, held keys and edge events).
	void ProcessInput(std::span<const FInputFrame> InputFrames);

	/// @brief The deterministic scripted playthrough (`--autoplay`).
	void UpdateAutoplay(float Dt);

	/// @brief The FPS capsule controller (physics slide + step-up + jump).
	void UpdatePlayer(float Dt);

	/// @brief Spawns one particle / decal with an integrator.
	void SpawnEffect(const FJimaoParticle& Particle, const FVec3& Velocity, float Life, float Gravity,
		float Drag, float EndSize, float SpinRate = 0.0f);

	/// @brief Integrates every live effect and appends the surviving ones to `Out`.
	void UpdateEffects(float Dt, std::vector<FJimaoParticle>& Out);

	/// @brief Plays one sound (spatial when `bSpatial`).
	void PlaySfx(EPCGSoundType SoundType, const FVec3& Position, float Gain, float Pitch,
		bool bSpatial = false, float RefDistance = 4.0f, float MaxDistance = 60.0f);

	/// @brief Switches the game state, driving the cursor lock and the audio mix with it.
	void SetState(EJimaoGameStateType NewState);

	/// @brief Rebuilds the camera matrices from the player + weapon recoil (called every frame).
	void UpdateCamera();

	/// @brief Deterministic 0..1 random for FX / AI jitter.
	[[nodiscard]] float Random01();

	/// @brief Loads `Scripts/jimao_balance.lua` through `IScriptService` when it exists.
	void LoadLuaBalance();

	/// @brief Rebuilds `FJimaoGameStats` from the live state.
	[[nodiscard]] FJimaoGameStats BuildStats() const noexcept;

	/// @brief `true` when the player capsule centre is inside a declared interior volume.
	[[nodiscard]] bool IsPlayerIndoors() const noexcept;

	/// @brief The nearest live hostile within `MaxDistance` whose direction is in front of `Forward`.
	[[nodiscard]] std::int32_t FindAimTarget(const FVec3& From, const FVec3& Forward,
		float MaxDistance, float MaxCosAngle) const;

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Services (resolved anonymously in `Startup` / `Initialize`)
	// ══════════════════════════════════════════════════════════════════════════════════════

	IJimaoRenderService*  Jimao    = nullptr;
	IPCGGeomService*      Geom     = nullptr;
	IPCGMaterialService*  Material = nullptr;
	IPCGTex2DService*     Tex2D    = nullptr;
	IPCGAudioService*     Audio    = nullptr;
	IPhysicsService*      Physics  = nullptr;
	IPlatform*            Platform = nullptr;
	IScriptService*       Script   = nullptr;
	IPaths*               Paths    = nullptr;

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Content
	// ══════════════════════════════════════════════════════════════════════════════════════

	FJimaoMeshIds     Meshes{};
	FJimaoMaterialIds Materials{};
	FJimaoRig         HoundRig{};
	FJimaoRig         GullRig{};
	FHoundSkeleton    HoundSkeleton{};
	FGullSkeleton     GullSkeleton{};
	/// @brief Every uploaded mesh id, so `Shutdown` can destroy all of them.
	std::vector<std::uint32_t> UploadedMeshes;
	/// @brief The per-type prop table (33 entries, one per `EJimaoPropType`).
	std::array<FJimaoPropDesc, KJimaoPropTypeCount> PropDescs{};
	/// @brief The static level geometry, copied into every frame's `DrawItems`.
	std::vector<FJimaoDrawItem> StaticItems;

	// ══════════════════════════════════════════════════════════════════════════════════════
	// Live state
	// ══════════════════════════════════════════════════════════════════════════════════════

	FJimaoTuning            Tuning{};
	FJimaoInputState        Input{};
	FJimaoPlayerState       Player{};
	FJimaoWeaponState       Weapon{};
	FJimaoMissionState      Mission{};
	std::vector<FJimaoEnemyState> Enemies{};
	std::vector<FJimaoEffect>     Effects{};

	/// @brief The three interior volumes handed to the renderer (the transit shed / the relay room).
	std::array<FVec3, 3> InteriorMin{};
	std::array<FVec3, 3> InteriorMax{};
	std::uint32_t       InteriorCount = 0;

	/// @brief Reusable per-frame particle scratch (kept out of the hot loop's allocations).
	std::vector<FJimaoParticle> FrameParticles;
	std::vector<FJimaoDrawItem> FrameItems;
	std::vector<FMat4>          FrameSkin;

	// ── Camera ────────────────────────────────────────────────────────────────────────────
	FVec3 CameraPos{ 0.0f, 1.7f, 14.0f };
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	FMat4 ViewMatrix{};
	float CurrentFovDegrees = 65.0f;
	float ViewRoll          = 0.0f;
	float TitleOrbitAngle   = 0.0f;

	// ── Frame bookkeeping ─────────────────────────────────────────────────────────────────
	EJimaoGameStateType StateType      = EJimaoGameStateType::Title;
	std::uint64_t       FrameCounter   = 0;
	float               TimeSeconds    = 0.0f;
	bool                bInitialized   = false;
	bool                bAutoplay      = false;
	bool                bWantsQuit     = false;
	bool                bStartImmediately = false;
	bool                bSilentAudio   = false;
	bool                bCursorLocked  = false;
	float               LastDamageVignette = 0.0f;
	float               LightningTimer = 0.0f;
	/// @brief Deterministic LCG state for FX / AI jitter (no `<random>` anywhere).
	std::uint32_t       RandomState    = 0x9E3779B9u;
	/// @brief The relay the player is currently close enough to cut (-1 = none).
	std::int32_t        ActiveRelay    = -1;
	/// @brief The melee / kill feed timer used by the HUD.
	float               HitMarkerTimer = 0.0f;
	bool                bLastHitWasCrit = false;
	std::uint32_t       KillFeedTimer  = 0;
	/// @brief Audio voices the loops occupy (0-invalid when not playing).
	FPCGAudioVoiceHandle RainVoice{};
	FPCGAudioVoiceHandle SeaVoice{};
	FPCGAudioVoiceHandle WindVoice{};
	FPCGAudioVoiceHandle MusicDroneVoice{};
	FPCGAudioVoiceHandle MusicPulseVoice{};
	std::array<FPCGAudioVoiceHandle, 3> RelayHumVoices{};
	/// @brief `true` once `Scripts/jimao_balance.lua` was applied.
	bool                bLuaApplied    = false;
	/// @brief The key/value pairs the Lua script pushed through the `Jimao.Tuning` native binding.
	std::vector<std::pair<std::string, float>> LuaPendingValues;
	// ── Autopilot (deterministic scripted route) ──────────────────────────────────────────
	std::uint32_t       AutoplayStage      = 0;
	float               AutoplayStuckTimer = 0.0f;
	FVec3               AutoplayLastPos{};
	/// @brief Diagnostics shown on the HUD / printed by the host.
	std::uint32_t       HostileWaveIndex = 0;
	bool                bSuppressHud   = false;
};

} // namespace Maho::Jimao