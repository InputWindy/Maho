/// @file
/// @brief Pure interface of 《FantasyWorld》's project plugin (`IFantasySceneService`, `FantasyScene.dll`).
///
/// The header is the ENTIRE contract between the thin host (`FantasyWorld.exe`) and the fantasy world:
/// the host owns the process, the OS window, the Vulkan device and the frame loop, and knows nothing
/// about terrain, PCG assets, presets or render passes. The plugin owns the world.
///
/// Zero link dependency on `FantasyScene.dll`: a consumer links the header-only `FantasyScene.Interfaces`
/// target (include paths only) and resolves the service anonymously with `GetFantasyScene()`.
///
/// ## The world the plugin builds (100 % procedural, zero imported model / texture)
///
/// "Dawn Sanctuary Valley" — a 512 m x 512 m emerald lake valley with a hand-painted eight-layer
/// height-lerp / triplanar surface, a `VirtualTexture` RVT bake, six PCG hero archetypes (spire, gothic
/// archway, three floating sanctuary islands, two ancient canopy trees, two mossy boulders and the
/// beveled waystone pillars) cooked into paged `NanoMesh` + `MeshSDF` `.masset` files, eight baked
/// natural PBR material sets, a five-metre road exclusion spline and four blue-noise ecology layers.
///
/// ## The frame the plugin records (one RDG graph, HDR A -> HDR B -> LDR)
///
/// `Atmosphere` (3 LUTs + 80x45x64 Froxel + 4 CSM) + `SurfaceCache` (native `TextureCube` sky + L2 SH)
/// -> `Terrain` -> `GPUDriven` (PCG landmarks + scatter clusters) -> `Atmosphere` aerial perspective
/// (HDR A -> HDR B) -> `Foliage` -> `Water` -> `VolumetricCloud` -> `GPUParticles` -> `PostProcess`
/// (5-level Bloom + 64-bin auto exposure + AgX + colour grading + FXAA) -> LDR present.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The camera / time-of-day presets (the host's `1-4` and `T` keys, and the CLI's `--camera` /
//    `--time`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The four hand-composed key frames of the valley.
enum class EFantasyCameraPreset : std::uint8_t
{
	/// @brief The classic fantasy key-art wide shot: the spire, the archway, the lake and the islands.
	Vista = 0,
	/// @brief A low camera in the lakeshore grass: the wind sea, the shallows and the deep reflection.
	Lake = 1,
	/// @brief The gothic archway close-up: carved voussoirs plus the SDF-collided light dust.
	Arch = 2,
	/// @brief A high orbit above the valley: the island group and the cloud deck.
	Sky = 3,
	Count = 4,
};

/// @brief The three one-key time-of-day presets.
enum class EFantasyTimePreset : std::uint8_t
{
	/// @brief Fantasy golden dawn: a low warm sun, ozone-blue zenith, gold aerial perspective.
	Golden = 0,
	/// @brief Clear noon: a high sun, a saturated zenith and a crisp long view.
	Noon = 1,
	/// @brief Fantasy twilight: a very low sun, a pink-violet / cyan horizon and dense warm glow.
	Twilight = 2,
	Count = 3,
};

inline constexpr std::uint32_t KFantasyCameraPresetCount = 4;
inline constexpr std::uint32_t KFantasyTimePresetCount   = 3;

/// @brief Lower-case wire name of a camera preset (`"vista"`, `"lake"`, `"arch"`, `"sky"`).
[[nodiscard]] inline std::string_view ToString(EFantasyCameraPreset Preset) noexcept
{
	switch (Preset)
	{
	case EFantasyCameraPreset::Vista:
		return "vista";
	case EFantasyCameraPreset::Lake:
		return "lake";
	case EFantasyCameraPreset::Arch:
		return "arch";
	case EFantasyCameraPreset::Sky:
		return "sky";
	case EFantasyCameraPreset::Count:
		break;
	}
	return "vista";
}

/// @brief Lower-case wire name of a time preset (`"golden"`, `"noon"`, `"twilight"`).
[[nodiscard]] inline std::string_view ToString(EFantasyTimePreset Preset) noexcept
{
	switch (Preset)
	{
	case EFantasyTimePreset::Golden:
		return "golden";
	case EFantasyTimePreset::Noon:
		return "noon";
	case EFantasyTimePreset::Twilight:
		return "twilight";
	case EFantasyTimePreset::Count:
		break;
	}
	return "golden";
}

/// @brief Parses `--camera=` (`"vista"` / `"lake"` / `"arch"` / `"sky"`, case-insensitive).
[[nodiscard]] inline bool ParseFantasyCameraPreset(std::string_view Text,
	EFantasyCameraPreset& OutPreset) noexcept
{
	for (std::uint32_t Index = 0; Index < KFantasyCameraPresetCount; ++Index)
	{
		const auto Candidate = static_cast<EFantasyCameraPreset>(Index);
		const std::string_view Name = ToString(Candidate);
		if (Name.size() != Text.size())
		{
			continue;
		}
		bool bEqual = true;
		for (std::size_t Char = 0; Char < Name.size() && bEqual; ++Char)
		{
			unsigned char Left  = static_cast<unsigned char>(Name[Char]);
			unsigned char Right = static_cast<unsigned char>(Text[Char]);
			Left  = (Left >= 'A' && Left <= 'Z') ? static_cast<unsigned char>(Left + 32) : Left;
			Right = (Right >= 'A' && Right <= 'Z') ? static_cast<unsigned char>(Right + 32) : Right;
			bEqual = (Left == Right);
		}
		if (bEqual)
		{
			OutPreset = Candidate;
			return true;
		}
	}
	return false;
}

/// @brief Parses `--time=` (`"golden"` / `"noon"` / `"twilight"`, case-insensitive).
[[nodiscard]] inline bool ParseFantasyTimePreset(std::string_view Text,
	EFantasyTimePreset& OutPreset) noexcept
{
	for (std::uint32_t Index = 0; Index < KFantasyTimePresetCount; ++Index)
	{
		const auto Candidate = static_cast<EFantasyTimePreset>(Index);
		const std::string_view Name = ToString(Candidate);
		if (Name.size() != Text.size())
		{
			continue;
		}
		bool bEqual = true;
		for (std::size_t Char = 0; Char < Name.size() && bEqual; ++Char)
		{
			unsigned char Left  = static_cast<unsigned char>(Name[Char]);
			unsigned char Right = static_cast<unsigned char>(Text[Char]);
			Left  = (Left >= 'A' && Left <= 'Z') ? static_cast<unsigned char>(Left + 32) : Left;
			Right = (Right >= 'A' && Right <= 'Z') ? static_cast<unsigned char>(Right + 32) : Right;
			bEqual = (Left == Right);
		}
		if (bEqual)
		{
			OutPreset = Candidate;
			return true;
		}
	}
	return false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The host-facing configuration / statistics
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything the host hands the world at startup.
struct FFantasySceneConfig
{
	/// @brief Render extent (the rescale path recreates every target from the new one).
	std::uint32_t Width  = 1280;
	std::uint32_t Height = 720;

	/// @brief The device tier the world builds its budget for (never re-derived by the plugin).
	ERHIFeatureLevel FeatureLevel = ERHIFeatureLevel::HighEnd;

	/// @brief The opening camera key frame.
	EFantasyCameraPreset CameraPreset = EFantasyCameraPreset::Vista;

	/// @brief The opening time of day. `Noon` is the shipped default: a clean white sun, a neutral grade
	///        and a light blue aerial perspective (the `T` key still cycles golden -> noon -> twilight).
	EFantasyTimePreset TimePreset = EFantasyTimePreset::Noon;

	/// @brief The tour schedule (the plugin cycles all four camera presets and all three time presets).
	bool bTour = false;

	/// @brief Vertical field of view of every preset camera, in degrees.
	float FieldOfViewDegrees = 58.0f;

	/// @brief Animate the wind / waves / cloud advection / particle field (the capture path freezes it).
	bool bAnimateTime = true;
};

/// @brief One composed camera key frame (reported so the host can print a real pose).
struct FFantasyCameraPose
{
	FVec3       Position{ 0.0f, 0.0f, 0.0f };
	FVec3       Target{ 0.0f, 0.0f, 0.0f };
	float       FovYDegrees = 58.0f;
	std::string_view Name   = "vista";
};

/// @brief What the world actually did (every field is a counter a reviewer can assert on).
struct FFantasySceneStats
{
	// ── Content ──────────────────────────────────────────────────────────────────────────────
	std::uint32_t HeroArchetypes     = 0; ///< six hero asset CLASSES
	std::uint32_t BakedMeshes        = 0; ///< the `.masset` pairs really written (8: 6 classes + variants)
	std::uint32_t MaterialSets       = 0; ///< the natural PBR sets baked on the GPU (8)
	std::uint32_t MaterialBindless   = 0; ///< of those, the ones with a live bindless albedo slot
	std::uint32_t ScatterLayers      = 0; ///< the ecology layers (4)
	std::uint32_t ScatterInstances   = 0; ///< accepted scatter instances
	std::uint32_t PlacementInstances = 0; ///< scatter + the hand-authored landmark objects
	std::uint32_t Clusters           = 0; ///< the expanded `NanoMesh` cluster instances (the GPU scene)
	std::uint32_t MeshRanges         = 0; ///< registered cluster mesh ranges in the geometry pool
	std::uint32_t VisibleClusters    = 0; ///< what the GPU cull really kept last frame
	std::uint32_t RvtPages           = 0; ///< RVT pages the `VirtualTexture` pool really baked
	std::uint32_t SpatialNodes       = 0; ///< BVH nodes of the TLAS built from the cluster bounds
	std::uint32_t SpatialPrims       = 0; ///< primitives (cluster bounds) the TLAS addresses

	// ── Per-frame pass counters (cumulative over the run) ────────────────────────────────────
	std::uint32_t Frames             = 0;
	std::uint32_t SkyPasses          = 0;
	std::uint32_t TerrainPasses      = 0;
	std::uint32_t FogPasses          = 0;
	std::uint32_t FoliagePasses      = 0;
	std::uint32_t WaterPasses        = 0;
	std::uint32_t CloudPasses        = 0;
	std::uint32_t ParticlePasses     = 0;
	std::uint32_t PostPasses         = 0;
	std::uint32_t LutBakes           = 0;
	std::uint32_t FroxelUpdates      = 0;
	std::uint32_t SkyBakes           = 0;
	std::uint32_t CsmCascades        = 0;
	std::uint32_t SetupFailures      = 0;

	// ── State ───────────────────────────────────────────────────────────────────────────────
	std::uint32_t           Width  = 0;
	std::uint32_t           Height = 0;
	EFantasyCameraPreset    Camera = EFantasyCameraPreset::Vista;
	EFantasyTimePreset      Time   = EFantasyTimePreset::Noon;
	bool                    bTour  = false;
	ERHIFeatureLevel        FeatureLevel = ERHIFeatureLevel::HighEnd;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The fantasy world: build it once, then drive one frame per `Tick`.
///
/// Lifecycle: `Initialize` (bake every asset / material, build the terrain and the scatter, create every
/// render target and register the two render features) -> `Tick` once per frame -> `Shutdown` (release
/// every GPU object: 0 leaked handles).
class IFantasySceneService
{
public:
	virtual ~IFantasySceneService() = default;

	/// @brief Builds the whole valley and registers the render features.
	/// @note The device and the renderer must be up first (the host calls it after `Render.Initialize`).
	[[nodiscard]] virtual bool Initialize(const FFantasySceneConfig& Config) = 0;

	/// @brief Releases every GPU object, unregisters the features and unmounts the bake VFS.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Recreates every render target at a new extent (the window-resize contract).
	///
	/// Called at a frame boundary; the next `Tick` composes into the new targets. Returns `false` only for
	/// a zero extent (the minimised-window case, which is then simply skipped).
	[[nodiscard]] virtual bool Resize(std::uint32_t Width, std::uint32_t Height) = 0;

	/// @brief Advances the world by one frame: preset / tour / free camera, sun, and the frame counters.
	virtual void Tick(float DeltaSeconds) = 0;

	/// @brief Moves the free camera (`LocalMove` = right / up / forward intent in `[-1, 1]`).
	///
	/// Pressing a move key or turning the mouse leaves the preset ("free flight") until `1-4` is pressed
	/// again, which is what makes `WASD` feel like a camera rather than a nudge.
	virtual void MoveFreeCamera(float DeltaSeconds, const FVec3& LocalMove, float YawDeltaRadians,
		float PitchDeltaRadians) = 0;

	/// @brief Switches to a camera key frame (and leaves free flight).
	virtual void SetCameraPreset(EFantasyCameraPreset Preset) = 0;
	[[nodiscard]] virtual EFantasyCameraPreset GetCameraPreset() const noexcept = 0;

	/// @brief Switches the time of day (re-bakes the sky LUTs / the sky cube on the next frame).
	virtual void SetTimePreset(EFantasyTimePreset Preset) = 0;
	[[nodiscard]] virtual EFantasyTimePreset GetTimePreset() const noexcept = 0;

	/// @brief `golden -> noon -> twilight -> golden`.
	virtual void CycleTimePreset() = 0;

	/// @brief Enables / disables the automatic tour (4 camera key frames x 3 times of day).
	virtual void SetTourEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsTourEnabled() const noexcept = 0;

	/// @brief The pose the world rendered last frame.
	[[nodiscard]] virtual FFantasyCameraPose GetCurrentPose() const = 0;

	/// @brief The finished LDR image of the most recent frame (`RGBA8`, `Width * Height * 4` bytes).
	///
	/// The texture is read in the layout the renderer's own present pass left it in, so a capture never
	/// perturbs the frame graph's state tracking. The host calls it after `FTaskSystem::Wait`.
	[[nodiscard]] virtual bool CaptureLdrFrameToRgba8(std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) = 0;

	[[nodiscard]] virtual FFantasySceneStats GetStats() const = 0;

	/// @brief The one-line status the host prints (asset / scatter / cluster / pass counters).
	[[nodiscard]] virtual std::string_view GetStatusLine() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the world (`nullptr` when `FantasyScene.dll` is not installed).
[[nodiscard]] inline IFantasySceneService* GetFantasyScene() noexcept
{
	return GetService<IFantasySceneService>();
}

} // namespace Maho
