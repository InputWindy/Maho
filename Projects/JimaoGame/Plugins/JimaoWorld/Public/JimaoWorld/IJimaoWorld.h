/// @file
/// @brief 《几猫》(JimaoGame) GAMEPLAY ABI: the pure-value contract between `JimaoWorld.dll` (the whole
///        harbour level + PAC-9 weapon + Hound/Gull enemy AI + the three-relay mission + the 2D vector
///        HUD) and the shipping host above it (`Jimao3A.exe` in S3.3).
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **Pure values only.** Every struct is trivially constructible / copyable data; no GPU handle, no
///     entity id, no Vulkan type and no pointer ever crosses this boundary. The host only ever reads
///     `FJimaoGameStats` and pushes `FInputFrame`s in.
///   - **Zero render / PCG knowledge.** This header never mentions `IJimaoRenderService`, a mesh, a
///     material or a particle: `JimaoWorld.dll` owns all of that internally and hands the finished
///     `FJimaoFrameScene` to the render plugin itself. The host therefore links one interface target and
///     knows nothing about the pipeline behind it.
///   - **Zero `DefaultGame` dependency.** Nothing here names a `Projects/DefaultGame/` type.
///   - **Every category enum and every category field is called `Type`**, never `Kind`.
///   - **Frozen `std::uint8_t` ordinals** for the state enum: the shipping host and any script binding
///     pack the ordinal into a number, so reordering a value is an ABI break.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <Platform/IPlatform.h>

#include <cstdint>
#include <span>

namespace Maho
{

/// @brief Which screen the 《几猫》 mission is on. The ordinal is a frozen script ABI value.
enum class EJimaoGameStateType : std::uint8_t
{
	Title    = 0, ///< Title screen: a live orbit over berth 04 + title / deploy prompt / key hints.
	Playing  = 1, ///< In action: FPS control, locked cursor, combat and relay cutting.
	Paused   = 2, ///< Paused: cursor unlocked, resume / restart / quit prompt.
	Dead     = 3, ///< Killed in action: signal lost, press R / ENTER to retry.
	Complete = 4, ///< Extracted: the mission briefing with the grade and the statistics.
};

/// @brief One frame's worth of player-visible game state (the host's only read-out).
struct FJimaoGameStats
{
	/// @brief Which screen the mission is on right now.
	EJimaoGameStateType StateType       = EJimaoGameStateType::Title;
	/// @brief Seconds of simulated mission time (`Playing` only).
	float               ElapsedSeconds  = 0.0f;
	/// @brief Current health, `0 .. 100`.
	float               PlayerHealth    = 100.0f;
	/// @brief Rounds left in the PAC-9 magazine.
	std::uint32_t       AmmoInMag       = 30;
	/// @brief Rounds left in reserve.
	std::uint32_t       AmmoReserve     = 150;
	/// @brief How many of the three harbour relays have been cut.
	std::uint32_t       RelaysCut       = 0;
	/// @brief How many relays the mission asks for (always 3).
	std::uint32_t       RelaysTotal     = 3;
	/// @brief Hostiles still alive.
	std::uint32_t       EnemiesAlive    = 0;
	/// @brief Hostiles destroyed so far.
	std::uint32_t       EnemiesKilled   = 0;
	/// @brief Rounds fired.
	std::uint32_t       ShotsFired      = 0;
	/// @brief Rounds that hit a hostile.
	std::uint32_t       ShotsHit        = 0;
	/// @brief How many times the player has respawned.
	std::uint32_t       Retries         = 0;
	/// @brief `true` once all three relays are down and the boat beacon is lit.
	bool                bExtractionOpen = false;
	/// @brief The player's feet position (world metres) -- diagnostics / autoplay progress.
	FVec3               PlayerPos{};
};

/// @brief The 《几猫》 gameplay service (implemented by `JimaoWorld.dll`).
///
/// Threading contract: every method is a FRAME-THREAD call. `Tick` consumes the platform's published
/// input frames, advances the whole game one frame and submits the finished `FJimaoFrameScene` to
/// `IJimaoRenderService`; the host then calls `IRenderService::BuildFrame` exactly like any other
/// render-pipeline consumer.
class IJimaoWorldService
{
public:
	virtual ~IJimaoWorldService() = default;

	/// @brief Builds the entire procedural harbour level, props, weapons, enemies, physics colliders,
	///        ground textures and audio loops. Optionally loads Lua mission tuning from VFS/disk.
	///
	/// @param bSilentAudio       Run the whole PCG audio synthesiser / mixer with no hardware output.
	/// @param bStartImmediately  Skip the title screen and deploy straight into `Playing`.
	/// @return `false` when a required service (`JimaoRender` / `PCGGeom` / `PCGMaterial` / `PCGTex2D`)
	///         is missing or one of the procedural builds failed; nothing is left half-initialized.
	virtual bool Initialize(bool bSilentAudio = false, bool bStartImmediately = false) = 0;

	/// @brief Releases every uploaded mesh, every audio voice and every physics collider.
	///        Idempotent and safe after a failed `Initialize`.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Advances one frame: consumes platform input frames, runs the FPS controller / weapon /
	///        enemy AI / IK / particles / mission / audio, and submits the frame to
	///        `IJimaoRenderService::SubmitFrameScene`.
	///
	/// A large `Dt` is split into fixed internal substeps (never more than 1/60 s each), so an automated
	/// `--autoplay` host may advance many simulated seconds per presented frame without the capsule
	/// controller or the hit-scan ever tunnelling.
	virtual void Tick(float Dt, std::span<const FInputFrame> InputFrames,
		std::uint32_t ViewportWidth, std::uint32_t ViewportHeight) = 0;

	/// @brief Enables deterministic scripted autopilot (moves, aims, fires, cuts relays) for automated
	///        playthrough / stress verification without human input.
	virtual void SetAutoplayEnabled(bool bEnabled) noexcept = 0;

	/// @brief Restarts the mission from the spawn point (also leaves `Dead` / `Complete`).
	virtual void StartNewMission() = 0;

	[[nodiscard]] virtual FJimaoGameStats GetStats() const noexcept = 0;

	/// @brief `true` when the player asked to leave (ESC on the title, Q in the pause menu).
	[[nodiscard]] virtual bool WantsQuit() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the 《几猫》 gameplay service (`nullptr` when not installed).
[[nodiscard]] inline IJimaoWorldService* GetJimaoWorld() noexcept
{
	return GetService<IJimaoWorldService>();
}

static_assert(sizeof(EJimaoGameStateType) == 1, "EJimaoGameStateType is a frozen std::uint8_t ordinal");

} // namespace Maho