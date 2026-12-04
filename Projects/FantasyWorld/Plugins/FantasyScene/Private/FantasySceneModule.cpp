/// @file
/// @brief `FantasyScene.dll` — 《FantasyWorld》's one project plugin: the 100 %-PCG "Dawn Sanctuary
///        Valley", the bake pipeline that cooks it into the VFS, and the full M1..M4 render graph.
///
/// Structure (why it is shaped this way):
///   - **The world is DATA + one service.** `FantasySceneRecipe.h` holds every number (the eight-layer
///     surface palette, the eight natural PBR sets, the eight PCG hero bakes, the four ecology layers,
///     the road spline, the three time-of-day presets and the four camera key frames). This file turns
///     that data into GPU content and into one frame graph.
///   - **Zero external assets.** Every mesh comes out of `PCGGeom` at run time, is cooked by
///     `PCGScatter::BakePcgMeshToDisk` into a paged `NanoMesh` `.masset` + a `MeshSDF` `.masset`, is
///     written through `IVirtualFileSystem::WriteFile` and is read back through `TAssetCodec`, so the
///     "PCG -> cook -> stream -> GPU -> collision field" loop is closed on real bytes.
///   - **Zero cross-plugin `.lib`.** Every mechanism is a header-only `*.Interfaces` target resolved
///     anonymously with `Maho::GetService<T>()`, which is why `dumpbin /DEPENDENTS FantasyScene.dll`
///     reports `MahoCore.dll + CRT + KERNEL32.dll` and nothing else.
///   - **One frame graph, two features.** The `Setup` feature clears the HDR pair with the physical sky
///     and draws the CDLOD terrain; `GPUDriven`'s own `Scene3D` feature then draws every PCG cluster;
///     the `PostProcess` feature bridges HDR A -> HDR B through the aerial perspective and stacks the
///     grass, the lake, the cloud deck, the particles and the HDR -> LDR chain on top. The pass order is
///     enforced by the renderer's stage walk, not by a comment.
///   - **Nothing blocks per frame.** Every uniform is a `CpuToGpu` ring write, every bake is recorded into
///     the caller's command list, and the one blocking upload in the whole module is the 257^2 grass
///     density mask at `Initialize`.

#include "FantasySceneRecipe.h"

#include <Config/IConfig.h>
#include <Core/Module/Module.h>
#include <GPUDriven/IGPUDriven.h>
#include <GPUDriven/IGPUDrivenStage.h>
#include <Log/ILog.h>
#include <NanoMesh/NanoMeshCodec.h>
#include <Paths/IPaths.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <PCGScatter/IPCGScatter.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <SpatialAccel/ISpatialAccel.h>
#include <VFS/IVFS.h>
#include <VoxelSDF/IVoxelSDF.h>
#include <VoxelSDF/VoxelSDFCodec.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::Fantasy
{

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Small helpers
// ══════════════════════════════════════════════════════════════════════════════════════════════════

constexpr float KPi = 3.14159265358979323846f;

/// @brief The render-graph target names this project owns (one namespace, no collisions).
constexpr const char* KHdrSceneTarget   = "Fantasy.HdrScene";
constexpr const char* KHdrEffectsTarget = "Fantasy.HdrEffects";
constexpr const char* KSceneDepthTarget = "Fantasy.SceneDepth";
constexpr const char* KEffectDepthTarget = "Fantasy.EffectDepth";
constexpr const char* KLdrTarget        = "Fantasy.LdrColor";
constexpr const char* KGrassMaskTarget  = "Fantasy.GrassMask";

/// @brief Near / far of every camera (the Reverse-Z pair the whole graph shares).
constexpr float KNearZ = 0.5f;
constexpr float KFarZ  = 4000.0f;

/// @brief How many frames the tour holds one camera key frame / one time preset.
constexpr std::uint32_t KTourFramesPerCamera = 3;
constexpr std::uint32_t KTourFramesPerTime   = 6;

/// @brief Converts degrees to radians.
[[nodiscard]] constexpr float ToRadians(float Degrees) noexcept
{
	return Degrees * (KPi / 180.0f);
}

/// @brief A debug ablation switch (`MAHO_FX_NO_CLOUD=1` drops one stage of the stack).
///
/// Kept in the shipping build on purpose: an art director bisecting "which stage washed the frame" needs
/// exactly this, and it reads one environment variable at `Initialize` and never per frame.
[[nodiscard]] bool DebugSkip(const char* Name) noexcept
{
	return DebugFlag(Name);
}

/// @brief The `XZ` distance from a world position to a polyline (the grass mask's own road oracle).
[[nodiscard]] float DistanceToPolyline(const std::vector<FVec2>& Points, float WorldX, float WorldZ) noexcept
{
	if (Points.empty())
	{
		return 1.0e30f;
	}
	if (Points.size() == 1u)
	{
		const float Dx = WorldX - Points[0].X;
		const float Dz = WorldZ - Points[0].Y;
		return std::sqrt(Dx * Dx + Dz * Dz);
	}
	float Best = 1.0e30f;
	for (std::size_t Index = 0; (Index + 1u) < Points.size(); ++Index)
	{
		const FVec2& A = Points[Index];
		const FVec2& B = Points[Index + 1u];
		const float  AbX = B.X - A.X;
		const float  AbZ = B.Y - A.Y;
		const float  ApX = WorldX - A.X;
		const float  ApZ = WorldZ - A.Y;
		const float  LengthSq = AbX * AbX + AbZ * AbZ;
		float        T = 0.0f;
		if (LengthSq > 1.0e-12f)
		{
			T = (ApX * AbX + ApZ * AbZ) / LengthSq;
			T = (T < 0.0f) ? 0.0f : ((T > 1.0f) ? 1.0f : T);
		}
		const float Dx = ApX - AbX * T;
		const float Dz = ApZ - AbZ * T;
		Best = (std::min)(Best, std::sqrt(Dx * Dx + Dz * Dz));
	}
	return Best;
}

/// @brief The point at parametric position `T` (0..1) along a polyline, plus its tangent.
[[nodiscard]] FVec2 SamplePolyline(const std::vector<FVec2>& Points, float T, FVec2& OutTangent) noexcept
{
	OutTangent = FVec2{ 1.0f, 0.0f };
	if (Points.empty())
	{
		return FVec2{ 0.0f, 0.0f };
	}
	if (Points.size() < 2u)
	{
		return Points[0];
	}
	const float Clamped = (T < 0.0f) ? 0.0f : ((T > 1.0f) ? 1.0f : T);
	const float Scaled  = Clamped * static_cast<float>(Points.size() - 1u);
	std::size_t Index   = static_cast<std::size_t>(Scaled);
	if (Index >= (Points.size() - 1u))
	{
		Index = Points.size() - 2u;
	}
	const float  Local = Scaled - static_cast<float>(Index);
	const FVec2& A = Points[Index];
	const FVec2& B = Points[Index + 1u];
	OutTangent = FVec2{ B.X - A.X, B.Y - A.Y };
	return FVec2{ A.X + (B.X - A.X) * Local, A.Y + (B.Y - A.Y) * Local };
}

/// @brief The CPU mirror of a baked mesh SDF, used to build the particle collision volume.
struct FSceneSdfProbe
{
	const FMeshSdfAsset* Asset = nullptr;
	FMat4                WorldToLocal{};
	float                MinScale = 1.0f;
};

/// @brief The plain function pointer the sparse volume builder calls (no closure, no ABI heap).
[[nodiscard]] float SceneMeshSdfSampler(const FVec3& WorldPos, void* UserData)
{
	const FSceneSdfProbe* Probe = static_cast<const FSceneSdfProbe*>(UserData);
	if (Probe == nullptr || Probe->Asset == nullptr)
	{
		return 1.0f;
	}
	return Probe->Asset->SampleWorldDistance(WorldPos, Probe->WorldToLocal, Probe->MinScale);
}

/// @brief Gribb-Hartmann plane extraction for `FMat4`'s column-major `M * v` convention.
///
/// `FMat4::Perspective` maps `-Z` view space onto Vulkan's `z in [0, 1]`, so the `z_clip >= 0` plane is
/// row 2 itself and the `z_clip <= w` plane is `row3 - row2`. Under Reverse-Z those are the FAR and NEAR
/// planes respectively: the roles swap, the six half-spaces do not.
void ExtractFrustumPlanes(const FMat4& Matrix, FVec4 OutPlanes[6])
{
	const auto Row = [&Matrix](int Index)
	{
		return FVec4{ Matrix.At(0, Index), Matrix.At(1, Index), Matrix.At(2, Index), Matrix.At(3, Index) };
	};
	const FVec4 R0 = Row(0);
	const FVec4 R1 = Row(1);
	const FVec4 R2 = Row(2);
	const FVec4 R3 = Row(3);

	const auto Normalize = [](const FVec4& Plane)
	{
		const float Length = std::sqrt(Plane.X * Plane.X + Plane.Y * Plane.Y + Plane.Z * Plane.Z);
		if (!(Length > 1.0e-6f))
		{
			return FVec4{ 0.0f, 0.0f, 0.0f, 1.0f }; // admits everything, never a NaN plane
		}
		return FVec4{ Plane.X / Length, Plane.Y / Length, Plane.Z / Length, Plane.W / Length };
	};

	OutPlanes[0] = Normalize(FVec4{ R3.X + R0.X, R3.Y + R0.Y, R3.Z + R0.Z, R3.W + R0.W });
	OutPlanes[1] = Normalize(FVec4{ R3.X - R0.X, R3.Y - R0.Y, R3.Z - R0.Z, R3.W - R0.W });
	OutPlanes[2] = Normalize(FVec4{ R3.X + R1.X, R3.Y + R1.Y, R3.Z + R1.Z, R3.W + R1.W });
	OutPlanes[3] = Normalize(FVec4{ R3.X - R1.X, R3.Y - R1.Y, R3.Z - R1.Z, R3.W - R1.W });
	OutPlanes[4] = Normalize(R2);
	OutPlanes[5] = Normalize(FVec4{ R3.X - R2.X, R3.Y - R2.Y, R3.Z - R2.Z, R3.W - R2.W });
}

/// @brief Builds a persistent render-target descriptor with the usage bits this graph needs.
[[nodiscard]] FRHITextureDesc MakeTargetDesc(std::uint32_t Width, std::uint32_t Height,
	ERHIFormat Format, ERHITextureUsage Usage, const char* DebugName)
{
	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1;
	Desc.Format    = Format;
	Desc.Usage     = Usage;
	Desc.DebugName = DebugName;
	return Desc;
}

/// @brief One persistent render target the project owns.
struct FTarget
{
	FRHITextureHandle Texture{};
	FRHITextureDesc   Desc{};
	std::string       Name;

	[[nodiscard]] bool IsValid() const noexcept { return Texture.IsValid(); }
};

/// @brief One baked hero asset: the cook result, the decoded DAG, its pool handle and its SDF.
struct FBakedHeroAsset
{
	std::string              Name;
	EHeroKind                Kind = EHeroKind::SanctuarySpire;
	std::uint32_t            MaterialIndex = 0;
	FPCGBakeResult           Result{};
	FNanoMeshAsset           Decoded{};
	FMeshSdfAsset            Sdf{};
	FGPUDrivenNanoMeshHandle Handle{};
	float                    BoundsRadius = 1.0f;
};

} // namespace

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The module: `IModule` lifecycle + the whole `IFantasySceneService`
// ══════════════════════════════════════════════════════════════════════════════════════════════════

class FFantasySceneModule;

/// @brief The `Setup`-stage feature: the physical sky, the sky cube and the CDLOD terrain.
class FFantasySetupFeature final : public IRenderFeature
{
public:
	explicit FFantasySetupFeature(FFantasySceneModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "FantasyScene.WorldSetup"; }

	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		return ERenderFeatureStage::Setup;
	}

	bool InitializeResources(IRenderService&, IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FFantasySceneModule& Owner;
};

/// @brief The `PostProcess`-stage feature: aerial perspective + the whole effect stack into the LDR.
class FFantasyEffectFeature final : public IRenderFeature
{
public:
	explicit FFantasyEffectFeature(FFantasySceneModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "FantasyScene.WorldEffects"; }

	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
	{
		return ERenderFeatureStage::PostProcess;
	}

	bool InitializeResources(IRenderService&, IRHI&) override { return true; }
	void ReleaseResources(IRHI&) override {}
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FFantasySceneModule& Owner;
};

class FFantasySceneModule final
	: public IModule
	, public IFantasySceneService
{
public:
	FFantasySceneModule();
	~FFantasySceneModule() override;

	// ── IModule ──────────────────────────────────────────────────────────────────────────────
	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IFantasySceneService ─────────────────────────────────────────────────────────────────
	bool Initialize(const FFantasySceneConfig& Config) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	bool Resize(std::uint32_t InWidth, std::uint32_t InHeight) override;
	void Tick(float DeltaSecondsIn) override;
	void MoveFreeCamera(float DeltaSecondsIn, const FVec3& LocalMove, float YawDeltaRadians,
		float PitchDeltaRadians) override;
	void SetCameraPreset(EFantasyCameraPreset Preset) override;
	[[nodiscard]] EFantasyCameraPreset GetCameraPreset() const noexcept override { return CameraPreset; }
	void SetTimePreset(EFantasyTimePreset Preset) override;
	[[nodiscard]] EFantasyTimePreset GetTimePreset() const noexcept override { return TimePreset; }
	void CycleTimePreset() override;
	void SetTourEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsTourEnabled() const noexcept override { return bTour; }
	[[nodiscard]] FFantasyCameraPose GetCurrentPose() const override;
	bool CaptureLdrFrameToRgba8(std::uint32_t& OutWidth, std::uint32_t& OutHeight,
		std::vector<std::byte>& OutRgba8) override;
	[[nodiscard]] FFantasySceneStats GetStats() const override;
	[[nodiscard]] std::string_view GetStatusLine() const noexcept override { return StatusLine; }

	// ── The pass bodies (called from the two features above, same translation unit) ──────────
	void RecordSkyAndTerrain(IRDGBuilder& RDG, const FFrameAdvance& Adv);
	void RecordEffectStack(IRDGBuilder& RDG, const FFrameAdvance& Adv);

private:
	// ── Lifecycle helpers ───────────────────────────────────────────────────────────────────
	void ResolveServices();
	[[nodiscard]] bool BakeHeroAssets();
	[[nodiscard]] bool BakeMaterials();
	[[nodiscard]] bool BuildTerrain();
	[[nodiscard]] bool ScatterWorld();
	[[nodiscard]] bool BuildGpuScene();
	[[nodiscard]] bool BuildSpatialIndex();
	[[nodiscard]] bool InitializeRenderServices();
	[[nodiscard]] bool CreateTargets(std::uint32_t Width, std::uint32_t Height);
	void DestroyTargets();
	[[nodiscard]] bool BuildDensityMask();
	[[nodiscard]] bool UploadDensityMask();
	[[nodiscard]] bool BuildParticleCollision();
	[[nodiscard]] bool RunInitialBakes();
	[[nodiscard]] bool SubmitOneShot(const std::function<void(IRHICommandList&)>& Record);

	// ── Per-frame helpers ───────────────────────────────────────────────────────────────────
	void ApplyTimePreset();
	void UpdateCamera();
	void UpdateFrameState(float DeltaSecondsIn);
	void RebuildStatusLine();

	// ── The services (every one resolved anonymously) ───────────────────────────────────────
	IRHI*                       Rhi              = nullptr;
	IRenderService*             Render           = nullptr;
	IAtmosphereService*         Atmos            = nullptr;
	ITerrainService*            Terrain          = nullptr;
	IWaterService*              Water            = nullptr;
	IFoliageService*            Foliage          = nullptr;
	IVolumetricCloudService*    Clouds           = nullptr;
	IGPUParticlesService*       Particles        = nullptr;
	IPostProcessService*        Post             = nullptr;
	IGPUDrivenService*          Driven           = nullptr;
	IGPUDrivenMaterialRegistry* MaterialRegistry = nullptr;
	ISurfaceCacheService*       SurfaceCache     = nullptr;
	IVirtualTextureService*     VirtualTexture   = nullptr;
	IVoxelSDFService*           Voxel            = nullptr;
	ISpatialAccelService*       Spatial          = nullptr;
	IPCGGeomService*            Geom             = nullptr;
	IPCGMaterialService*        MaterialBakery   = nullptr;
	IPCGScatterService*         Scatter          = nullptr;
	IVirtualFileSystem*         Vfs              = nullptr;

	// ── The cooked world ───────────────────────────────────────────────────────────────────
	std::array<FBakedHeroAsset, static_cast<std::size_t>(EHeroKind::Count)> Assets{};
	std::array<FPCGMaterialSet, 8>         MaterialSets{};
	std::array<std::uint32_t, 8>           MaterialIds{};
	std::vector<FPCGScatterInstance>       Layout;
	std::vector<FGPUDrivenInstanceDesc>    GpuInstances;
	std::vector<FVec2>                     RoadPoints;
	FPCGScatterSurfaceView                 Surface{};
	std::span<const float>                 Heights{};
	FVirtualTextureId                      RvtId{};
	FVFSMountHandle                        Mount{};
	std::uint32_t                          RvtPageCount = 0;

	// ── The landmarks (composed, never scattered) ──────────────────────────────────────────
	FVec3                SpirePos{ 36.0f, 0.0f, 96.0f };
	float                SpireYaw   = 0.55f;
	float                SpireScale = 1.15f;
	FVec3                ArchPos{ -8.0f, 0.0f, 4.0f };
	float                ArchYaw    = 0.0f;
	float                ArchScale  = 2.35f;
	std::array<FVec3, 3> IslandPositions{};

	// ── The particle collision field (built from the archway's baked SDF) ──────────────────
	FSceneSdfProbe                    SdfProbe{};
	FSparseVoxelVolume                CollisionVolume{};
	FSparseVolumeBuildDesc            CollisionVolumeDesc{};
	FParticlesSdfBinding              ParticleSdf{};
	FParticleSimParams                ParticleSim{};
	std::vector<FParticleEmitterDesc> Emitters;

	// ── The sky / lighting state ───────────────────────────────────────────────────────────
	FFantasySceneConfig  Config{};
	FAtmosphereFrameDesc AtmosFrame{};
	FHeightFogParams     HeightFog{};
	FSkyDomeParams       SkyDome{};
	FTimeRecipe          Time{};
	FVec3                SunDirection{ 0.55f, 0.28f, 0.79f };
	FVec3                SunIlluminance{ 17.0f, 13.2f, 9.4f };
	float                SunIntensity = 4.6f;
	FCsmCascadeData      Cascades[KCsmMaxCascades]{};
	std::uint32_t        CsmCascadeCount = 0;

	// ── The camera ─────────────────────────────────────────────────────────────────────────
	EFantasyCameraPreset CameraPreset = EFantasyCameraPreset::Vista;
	EFantasyTimePreset   TimePreset   = EFantasyTimePreset::Golden;
	float                FovYRadians  = ToRadians(58.0f);
	bool                 bFreeCamera  = false;
	FVec3                FreePosition{ 0.0f, 0.0f, 0.0f };
	float                FreeYaw      = 0.0f;
	float                FreePitch    = 0.0f;
	bool                 bTour        = false;

	FMat4 ViewProj{};
	FMat4 PrevViewProj{};
	FMat4 InvViewProj{};
	FVec3 CameraPos{};
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	FVec3 CameraForward{ 0.0f, 0.0f, -1.0f };

	// ── Targets + the grass mask ───────────────────────────────────────────────────────────
	FTarget           HdrScene{};
	FTarget           HdrEffects{};
	FTarget           SceneDepth{};
	FTarget           EffectDepth{};
	FTarget           LdrColor{};
	FTarget           GrassMask{};
	std::vector<std::byte> DensityMaskBytes;

	// ── The two features (owned by this module, unregistered before the DLL unloads) ───────
	FFantasySetupFeature*  SetupFeature  = nullptr;
	FFantasyEffectFeature* EffectFeature = nullptr;

	// ── Per-frame state ────────────────────────────────────────────────────────────────────
	std::uint32_t Width        = 1280;
	std::uint32_t Height       = 720;
	std::uint32_t FrameIndex   = 0;
	std::uint32_t FrameSlot    = 0;
	float         TimeSeconds  = 0.0f;
	float         DeltaSeconds = 1.0f / 60.0f;
	bool          bBakeSkyCubeThisFrame = true;
	bool          bInitialized = false;
	bool          bSceneServicesReady = false;
	bool          bSafetyShutdown = false;
	std::string   StatusLine;
	FFantasySceneStats Stats{};
};

FFantasySetupFeature::FFantasySetupFeature(FFantasySceneModule& InOwner) noexcept
	: Owner(InOwner)
{
}

FFantasyEffectFeature::FFantasyEffectFeature(FFantasySceneModule& InOwner) noexcept
	: Owner(InOwner)
{
}

FFantasySceneModule::FFantasySceneModule() = default;
FFantasySceneModule::~FFantasySceneModule() = default;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Module lifecycle
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFantasySceneModule::Startup(FModuleContext& Context)
{
	if (GetFantasyScene() != nullptr)
	{
		MAHO_LOG_ERROR("FantasyScene", "an IFantasySceneService is already registered; refusing a second");
		return false;
	}

	// The device / renderer are OPTIONAL here: this module's service is only useful with them, but the
	// batch must never fail because a CLI process installed the world without a device.
	ResolveServices();

	if (!Context.Services.Register<IFantasySceneService>(static_cast<IFantasySceneService*>(this)))
	{
		MAHO_LOG_ERROR("FantasyScene", "the IFantasySceneService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("FantasyScene",
		"installed (100% PCG dawn sanctuary valley: 8 hero bakes, 8 natural PBR sets, 8 terrain layers, "
		"4 ecology layers, 3 time presets, 4 camera key frames)");
	return true;
}

void FFantasySceneModule::ResolveServices()
{
	Rhi              = GetRHI();
	Render           = GetRenderService();
	Atmos            = GetAtmosphere();
	Terrain          = GetTerrain();
	Water            = GetWater();
	Foliage          = GetFoliage();
	Clouds           = GetVolumetricCloud();
	Particles        = GetGPUParticles();
	Post             = GetPostProcess();
	Driven           = GetGPUDriven();
	MaterialRegistry = GetGPUDrivenMaterialRegistry();
	SurfaceCache     = GetSurfaceCache();
	VirtualTexture   = GetVirtualTexture();
	Voxel            = GetVoxelSDF();
	Spatial          = GetSpatialAccel();
	Geom             = GetPCGGeomService();
	MaterialBakery   = GetPCGMaterialService();
	Scatter          = GetPCGScatter();
	Vfs              = GetVFS();
}

void FFantasySceneModule::Shutdown(FModuleContext& Context)
{
	Shutdown();
	(void)Context.Services.Unregister<IFantasySceneService>(static_cast<IFantasySceneService*>(this));
	MAHO_LOG_INFO("FantasyScene", "shut down (every mesh, texture, target and bake released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Initialize: bake the world
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FFantasySceneModule::Initialize(const FFantasySceneConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}

	ResolveServices();

	const bool bHaveScene = Rhi != nullptr && Render != nullptr && Atmos != nullptr && Terrain != nullptr
		&& Water != nullptr && Foliage != nullptr && Clouds != nullptr && Particles != nullptr
		&& Post != nullptr && Driven != nullptr && MaterialRegistry != nullptr && SurfaceCache != nullptr
		&& VirtualTexture != nullptr && Voxel != nullptr && Spatial != nullptr && Geom != nullptr
		&& MaterialBakery != nullptr && Scatter != nullptr && Vfs != nullptr;
	if (!bHaveScene)
	{
		MAHO_LOG_ERROR("FantasyScene",
			"Initialize needs the device, the renderer and every WorldFX / PCG mechanism installed");
		return false;
	}

	Config         = InConfig;
	Width          = (std::max)(320u, Config.Width);
	Height         = (std::max)(240u, Config.Height);
	CameraPreset   = Config.CameraPreset;
	TimePreset     = Config.TimePreset;
	bTour          = Config.bTour;
	FrameIndex     = 0;
	TimeSeconds    = 0.0f;
	Stats.Width    = Width;
	Stats.Height   = Height;
	Stats.FeatureLevel = Rhi->GetFeatureLevel();

	std::printf("[FantasyScene] building the dawn sanctuary valley (tier=%s, %ux%u)\n",
		ToString(Stats.FeatureLevel), Width, Height);

	// ── 1) The VFS the cook writes into (an in-memory `/Game` mount: no disk, no external asset) ──
	Mount = Vfs->MountMemory("/Game");
	if (!Mount.IsValid())
	{
		MAHO_LOG_ERROR("FantasyScene", "the writable in-memory VFS mount at '/Game' was rejected");
		return false;
	}

	// ── 1b) The virtual-texture pool the terrain RVT pages live in ─────────────────────────
	{
		FVirtualTextureConfig VtConfig{};
		VtConfig.PhysicalTilesX         = 16u;
		VtConfig.PhysicalTilesY         = 16u;
		VtConfig.MaxPagesUploadedPerFrame = 16u;
		VtConfig.LayerCount             = 1u;
		if (!VirtualTexture->Initialize(VtConfig) || !VirtualTexture->IsInitialized())
		{
			MAHO_LOG_ERROR("FantasyScene", "VirtualTexture failed to initialize its physical pool");
			return false;
		}
	}

	// ── 2) The whole PCG world, in dependency order ─────────────────────────────────────────
	if (!BakeHeroAssets() || !BakeMaterials() || !BuildTerrain() || !ScatterWorld()
		|| !BuildGpuScene() || !BuildSpatialIndex() || !InitializeRenderServices()
		|| !CreateTargets(Width, Height) || !BuildDensityMask() || !BuildParticleCollision())
	{
		MAHO_LOG_ERROR("FantasyScene", "world construction failed");
		Shutdown();
		return false;
	}

	if (!RunInitialBakes())
	{
		MAHO_LOG_ERROR("FantasyScene", "the one-shot bake submit failed");
		Shutdown();
		return false;
	}

	// ── 3) The opening time of day, then the first camera / cascade block ──────────────────
	ApplyTimePreset();
	UpdateCamera();
	UpdateFrameState(0.0f);

	// ── 4) The two render features ─────────────────────────────────────────────────────────
	SetupFeature  = new FFantasySetupFeature(*this);
	EffectFeature = new FFantasyEffectFeature(*this);
	if (!Render->RegisterFeature(SetupFeature) || !Render->RegisterFeature(EffectFeature))
	{
		MAHO_LOG_ERROR("FantasyScene", "the render features were rejected by the frame graph");
		return false;
	}

	bInitialized = true;
	Stats.HeroArchetypes = 6u;
	Stats.BakedMeshes    = static_cast<std::uint32_t>(Assets.size());
	RebuildStatusLine();

	std::printf("[FantasyScene] world ready: %u archetypes / %u baked meshes / %u materials / "
				"%zu scatter instances / %zu cluster instances\n",
		Stats.HeroArchetypes, Stats.BakedMeshes, Stats.MaterialSets, Layout.size(), GpuInstances.size());
	return true;
}

// ── 1) The six hero archetypes -> eight paged NanoMesh + MeshSDF `.masset` pairs ────────────

bool FFantasySceneModule::BakeHeroAssets()
{
	std::printf("[FantasyScene] cooking the PCG hero assets into '/Game/Cooked/Fantasy'\n");

	for (std::size_t Index = 0; Index < KHeroAssets.size(); ++Index)
	{
		const FHeroAssetRecipe& Recipe = KHeroAssets[Index];
		FBakedHeroAsset&        Asset  = Assets[Index];
		Asset.Name          = std::string(Recipe.BaseName);
		Asset.Kind          = Recipe.Kind;
		Asset.MaterialIndex = Recipe.Material;

		FPCGMeshData Mesh = BuildHeroMesh(*Geom, Recipe.Kind);
		if (!Mesh.IsValid())
		{
			MAHO_LOG_ERROR("FantasyScene", "PCGGeom produced an empty mesh for '{}'", Asset.Name);
			return false;
		}
		// `PCGGeom`'s natural generators write the colour stream as a BAKE TAG (leaf weight, growth
		// phase, ...), not as an albedo -- and a consumer that multiplies a tag into its shading tints
		// every canopy magenta. The surface colour of this world comes from the baked PBR set, so the tag
		// stream is dropped here instead of being shipped to the GPU as if it were a colour.
		Mesh.Colors.clear();

		FPCGBakeRequest Request{};
		Request.SourceMesh        = Mesh;
		Request.VirtualOutputDir  = "/Game/Cooked/Fantasy";
		Request.AssetBaseName     = Asset.Name;
		Request.SdfResolution     = Recipe.SdfResolution;
		Request.NanoOptions.MaxClusterTriangles = 64u;
		Request.NanoOptions.MaxLodLevels        = 4u;

		if (!Scatter->BakePcgMeshToDisk(Request, Asset.Result) || !Asset.Result.bSucceeded
			|| !Asset.Result.bWroteThroughVfs)
		{
			MAHO_LOG_ERROR("FantasyScene", "the bake of '{}' failed", Asset.Name);
			return false;
		}

		// Read the cooked DAG back out of the VFS: the runtime never sees the in-memory mesh again.
		std::vector<std::byte>         NanoBytes;
		std::vector<FNanoMeshPageDesc> Pages;
		if (!Vfs->ReadFile(Asset.Result.NanoMeshVirtualPath, NanoBytes)
			|| !TAssetCodec<FNanoMeshAsset>::DecodePageDirectory(NanoBytes, Pages)
			|| !TAssetCodec<FNanoMeshAsset>::Decode(NanoBytes, Asset.Decoded)
			|| !Asset.Decoded.IsValid())
		{
			MAHO_LOG_ERROR("FantasyScene", "the cooked NanoMesh of '{}' did not decode", Asset.Name);
			return false;
		}

		std::vector<std::byte> SdfBytes;
		if (Vfs->ReadFile(Asset.Result.MeshSdfVirtualPath, SdfBytes)
			&& TAssetCodec<FMeshSdfAsset>::Decode(SdfBytes, Asset.Sdf) && !Asset.Sdf.IsValid())
		{
			Asset.Sdf = FMeshSdfAsset{};
		}

		Asset.BoundsRadius = Asset.Decoded.TotalBounds.Radius;

		std::printf("[FantasyScene] asset %-24s verts=%6u tris=%7u clusters=%4u lods=%u pages=%3u "
					"nano=%7lluB sdf=%7lluB\n",
			Asset.Name.c_str(), Asset.Result.VertexCount, Asset.Result.TriangleCount,
			Asset.Result.ClusterCount, Asset.Result.LodCount, Asset.Result.PageCount,
			static_cast<unsigned long long>(Asset.Result.NanoMeshBytes),
			static_cast<unsigned long long>(Asset.Result.SdfBytes));
	}

	Stats.BakedMeshes = static_cast<std::uint32_t>(KHeroAssets.size());
	return true;
}

// ── 2) The eight natural PBR sets -> GPUDriven bindless materials ──────────────────────────

bool FFantasySceneModule::BakeMaterials()
{
	if (!MaterialBakery->Initialize(256))
	{
		MAHO_LOG_ERROR("FantasyScene", "the GPU material bakery failed to initialize at 256^2");
		return false;
	}

	std::uint32_t Baked = 0;
	for (std::size_t Index = 0; Index < KMaterials.size(); ++Index)
	{
		const FMaterialRecipe& Recipe = KMaterials[Index];
		FPCGMaterialSet        Set{};
		const bool             bBaked = MaterialBakery->BakeSetImmediate(Recipe.SetName, &Set);
		MaterialSets[Index] = Set;
		Baked += bBaked ? 1u : 0u;

		// The bindless PBR record the cluster instances shade with: the baked albedo plus this project's
		// linear tint / roughness. `BaseColor` is what a device without the bindless table (Mobile) still
		// shows, so it is never a placeholder.
		FGPUDrivenMaterialDesc Desc{};
		Desc.BaseColor = FVec4{ Recipe.Tint.X, Recipe.Tint.Y, Recipe.Tint.Z, 1.0f };
		Desc.Roughness = Recipe.Roughness;
		Desc.Metalness = Recipe.Metalness;
		Desc.Albedo    = Set.Albedo;
		Desc.Sampler   = ERHISamplerType::LinearRepeat;
		Desc.DebugName = Recipe.Label;
		MaterialIds[Index] = MaterialRegistry->RegisterMaterial(Desc);

		std::printf("[FantasyScene] material %-14s baked=%d albedo=%d orm=%d normal=%d materialId=%u\n",
			std::string(Recipe.SetName).c_str(), bBaked ? 1 : 0, Set.Albedo.IsValid() ? 1 : 0,
			Set.Orm.IsValid() ? 1 : 0, Set.Normal.IsValid() ? 1 : 0, MaterialIds[Index]);
	}

	if (Baked != KMaterials.size())
	{
		MAHO_LOG_ERROR("FantasyScene", "only {} of the eight natural material sets baked", Baked);
		return false;
	}

	Stats.MaterialSets = Baked;
	for (const std::uint32_t Id : MaterialIds)
	{
		Stats.MaterialBindless += (Id != KGPUDrivenInvalidMaterialId) ? 1u : 0u;
	}
	std::printf("[FantasyScene] materials: %u/%zu sets baked, bindless=%s, registry materials=%zu\n",
		Stats.MaterialSets, KMaterials.size(),
		MaterialRegistry->IsBindlessMaterialsSupported() ? "device" : "flat BaseColor (mobile tier)",
		MaterialRegistry->GetMaterialCount());
	return true;
}

// ── 3) The 512 m valley: height field, eight-layer palette, CDLOD, RVT ─────────────────────

bool FFantasySceneModule::BuildTerrain()
{
	FTerrainConfig TerrainConfig{};
	TerrainConfig.WorldSizeX           = KWorldSizeX;
	TerrainConfig.WorldSizeZ           = KWorldSizeZ;
	TerrainConfig.HeightScale          = KHeightScale;
	TerrainConfig.HeightmapResolution  = KHeightmapResolution;
	TerrainConfig.LodLevels            = 6u;
	TerrainConfig.MorphStartRatio      = 0.7f;
	TerrainConfig.LodSplitRatio        = 2.0f;
	TerrainConfig.BlendDepth           = 0.16f;
	TerrainConfig.SlopeThreshold       = 0.34f;
	TerrainConfig.TriplanarSharpness   = 4.0f;
	TerrainConfig.RvtVirtualResolution = 1024u;
	TerrainConfig.ColorFormat          = ERHIFormat::R16G16B16A16_SFloat;
	TerrainConfig.DepthFormat          = ERHIFormat::D32_SFloat;
	TerrainConfig.RngSeed              = KTerrainSeed;

	if (!Terrain->Initialize(TerrainConfig) || !Terrain->IsGpuReady())
	{
		MAHO_LOG_ERROR("FantasyScene", "Terrain failed to initialize the valley");
		return false;
	}

	// The hand-painted palette is installed AFTER the generator, so the eight splat channels the height
	// field produced are shaded with this project's colours (not the plugin defaults).
	const auto Palette = MakeTerrainPalette();
	Terrain->SetMaterialLayers(std::span<const FTerrainMaterialLayer>(Palette.data(), Palette.size()));

	// A one-line art probe: the CPU surface reference must answer THIS palette (the shader and the CPU
	// evaluate one expression tree), so a washed-out capture can be bisected from the log alone.
	for (const FVec2 Probe : { FVec2{ 0.0f, 0.0f }, FVec2{ 90.0f, 40.0f }, FVec2{ -120.0f, 60.0f } })
	{
		FTerrainSurfaceSample Sample{};
		if (Terrain->EvaluateTerrainSurfaceCpu(Probe.X, Probe.Y, Sample))
		{
			std::printf("[FantasyScene] palette probe (%6.1f,%6.1f): h=%5.1f slope=%.2f albedo=(%.3f,%.3f,"
						"%.3f) weights=[%.2f %.2f %.2f %.2f %.2f %.2f %.2f %.2f]\n",
				static_cast<double>(Probe.X), static_cast<double>(Probe.Y),
				static_cast<double>(Sample.Height), static_cast<double>(Sample.Normal.Y),
				static_cast<double>(Sample.Albedo.X), static_cast<double>(Sample.Albedo.Y),
				static_cast<double>(Sample.Albedo.Z), static_cast<double>(Sample.EffectiveWeights[0]),
				static_cast<double>(Sample.EffectiveWeights[1]),
				static_cast<double>(Sample.EffectiveWeights[2]),
				static_cast<double>(Sample.EffectiveWeights[3]),
				static_cast<double>(Sample.EffectiveWeights[4]),
				static_cast<double>(Sample.EffectiveWeights[5]),
				static_cast<double>(Sample.EffectiveWeights[6]),
				static_cast<double>(Sample.EffectiveWeights[7]));
		}
	}

	Heights = Terrain->GetHeightmap();
	if (Heights.size() != static_cast<std::size_t>(KHeightmapResolution) * KHeightmapResolution)
	{
		MAHO_LOG_ERROR("FantasyScene", "the published height field has an unexpected size");
		return false;
	}

	Surface = FPCGScatterSurfaceView{};
	Surface.WorldOriginX = -KWorldSizeX * 0.5f;
	Surface.WorldOriginZ = -KWorldSizeZ * 0.5f;
	Surface.WorldSizeX   = KWorldSizeX;
	Surface.WorldSizeZ   = KWorldSizeZ;
	Surface.GridWidth    = KHeightmapResolution;
	Surface.GridHeight   = KHeightmapResolution;
	Surface.Heights      = Heights;
	Surface.WaterLevel   = KWaterLevel;
	if (!Surface.IsValid())
	{
		MAHO_LOG_ERROR("FantasyScene", "the terrain height field is not a valid scatter surface");
		return false;
	}

	// The RVT: registered on the `VirtualTexture` pool with the TERRAIN's own bake provider, so the pool
	// bakes every page from the same height / splat data the CDLOD pass draws from.
	{
		FVirtualTextureDesc Desc{};
		Desc.VirtualWidth  = Terrain->GetRvtVirtualResolution();
		Desc.VirtualHeight = Terrain->GetRvtVirtualResolution();
		Desc.SourceType    = EVirtualTextureSourceType::RuntimeBake;
		Desc.BakeProvider  = Terrain->GetRvtBakeProvider();
		Desc.DebugName     = "FantasyScene.TerrainRvt";
		RvtId = VirtualTexture->RegisterVirtualTexture(Desc);
		if (RvtId.IsValid() && Desc.BakeProvider != nullptr)
		{
			const std::uint32_t PagesPerAxis = Desc.VirtualWidth / KVTPageSize;
			RvtPageCount = PagesPerAxis * PagesPerAxis;
			for (std::uint32_t PageY = 0; PageY < PagesPerAxis; ++PageY)
			{
				for (std::uint32_t PageX = 0; PageX < PagesPerAxis; ++PageX)
				{
					VirtualTexture->RequestPage(RvtId, PageX, PageY, 0u);
				}
			}
			std::printf("[FantasyScene] terrain RVT: %u x %u virtual, %u pages requested\n",
				Desc.VirtualWidth, Desc.VirtualHeight, RvtPageCount);
		}
	}

	// The world map, one line per 32 m band: an ASCII height field is the cheapest way to compose a
	// camera against a procedural valley whose shape nobody can see before the first frame.
	{
		constexpr int32_t KCells = 16;
		std::printf("[FantasyScene] valley map (1 cell = 32 m, '~' lake, ',' shore, '-'/+/*/# rising):\n");
		for (int32_t CellZ = 0; CellZ < KCells; ++CellZ)
		{
			std::string Row;
			Row.reserve(static_cast<std::size_t>(KCells) + 8u);
			const float WorldZ = -256.0f + (static_cast<float>(CellZ) + 0.5f) * (512.0f / 32.0f);
			for (int32_t CellX = 0; CellX < KCells; ++CellX)
			{
				const float WorldX = -256.0f + (static_cast<float>(CellX) + 0.5f) * (512.0f / 32.0f);
				const float H = Terrain->SampleHeight(WorldX, WorldZ);
				char Symbol = '.';
				if (H < KWaterLevel)
				{
					Symbol = '~';
				}
				else if (H < KWaterLevel + 4.0f)
				{
					Symbol = ',';
				}
				else if (H < 30.0f)
				{
					Symbol = '-';
				}
				else if (H < 50.0f)
				{
					Symbol = '+';
				}
				else if (H < 70.0f)
				{
					Symbol = '*';
				}
				else
				{
					Symbol = '#';
				}
				Row.push_back(Symbol);
			}
			std::printf("[FantasyScene] |%s|\n", Row.c_str());
		}
	}
	return true;
}

// ── 4) The four blue-noise ecology layers + the road corridor ─────────────────────────────

bool FFantasySceneModule::ScatterWorld()
{
	RoadPoints = MakeRoadPoints();

	const auto Layers = MakeEcologyLayers();

	FPCGScatterWorldDesc Desc{};
	Desc.Surface           = Surface;
	Desc.SlopeSampleRadius = 1.0f;
	Desc.Layers.assign(Layers.begin(), Layers.end());

	FPCGExclusionSpline Road{};
	Road.Points    = RoadPoints;
	Road.HalfWidth = KRoadHalfWidth;
	Road.DebugName = "AncientRoad";
	Desc.ExclusionSplines = { Road };

	FPCGScatterStats ScatterStats{};
	if (!Scatter->ScatterWorld(Desc, Layout, &ScatterStats))
	{
		MAHO_LOG_ERROR("FantasyScene", "PCGScatter::ScatterWorld rejected the valley");
		return false;
	}

	std::array<std::size_t, 5> PerLayer{};
	for (const FPCGScatterInstance& Instance : Layout)
	{
		if (Instance.LayerId < PerLayer.size())
		{
			++PerLayer[Instance.LayerId];
		}
	}

	FPCGScatterAudit Audit{};
	Scatter->AuditScatter(Desc, std::span<const FPCGScatterInstance>(Layout.data(), Layout.size()), Audit);

	std::printf("[FantasyScene] scatter: %zu instances (forest=%zu shore=%zu ridge=%zu under=%zu) "
				"splineRejects=%llu auditClean=%d worstSpacing=%.2f m\n",
		Layout.size(), PerLayer[1], PerLayer[2], PerLayer[3], PerLayer[4],
		static_cast<unsigned long long>(ScatterStats.SplineRejections), Audit.IsClean() ? 1 : 0,
		static_cast<double>(Audit.WorstSpacing));

	if (Layout.size() < 120u || PerLayer[1] < 20u || PerLayer[2] < 5u || PerLayer[4] < 20u
		|| !Audit.IsClean())
	{
		MAHO_LOG_ERROR("FantasyScene", "the ecology layout is empty / illegal ({} instances)", Layout.size());
		return false;
	}

	Stats.ScatterLayers    = static_cast<std::uint32_t>(Desc.Layers.size());
	Stats.ScatterInstances = static_cast<std::uint32_t>(Layout.size());
	return true;
}

// ── 5) The GPU scene: the scatter clusters + the six hand-composed landmarks ───────────────

bool FFantasySceneModule::BuildGpuScene()
{
	if (!Driven->Initialize(65536u, 4096u))
	{
		MAHO_LOG_ERROR("FantasyScene", "GPUDriven failed to initialize its instance pool");
		return false;
	}

	for (FBakedHeroAsset& Asset : Assets)
	{
		Asset.Handle = Driven->RegisterNanoMesh(Asset.Decoded);
		if (!Asset.Handle.IsValid())
		{
			MAHO_LOG_ERROR("FantasyScene", "the cluster DAG of '{}' was rejected by the pool", Asset.Name);
			return false;
		}
	}
	Driven->SetLodErrorThreshold(0.0045f);

	const FBakedHeroAsset& TreeA    = Assets[static_cast<std::size_t>(EHeroKind::AncientCanopyTreeA)];
	const FBakedHeroAsset& TreeB    = Assets[static_cast<std::size_t>(EHeroKind::AncientCanopyTreeB)];
	const FBakedHeroAsset& BoulderA = Assets[static_cast<std::size_t>(EHeroKind::MossyBoulderA)];
	const FBakedHeroAsset& BoulderB = Assets[static_cast<std::size_t>(EHeroKind::MossyBoulderB)];

	const auto MaterialIdOf = [this](std::uint32_t Index) -> std::uint32_t
	{
		const std::uint32_t Id = (Index < MaterialIds.size()) ? MaterialIds[Index] : 0u;
		return (Id == KGPUDrivenInvalidMaterialId) ? 0u : Id;
	};

	// The scatter expands into ONE instance per cluster (a real Cluster-LOD scene): each layer binds the
	// mesh variant and the material of its ecology role.
	const auto AppendLayer = [&](const FBakedHeroAsset& Asset, std::uint32_t LayerId, std::uint32_t Mat,
								  const FVec4& Tint)
	{
		for (const FPCGScatterInstance& Instance : Layout)
		{
			if (Instance.LayerId != LayerId)
			{
				continue;
			}
			FGPUDrivenInstanceDesc InstanceDesc{};
			InstanceDesc.Model        = Instance.ModelMatrix;
			InstanceDesc.Tint         = Tint;
			InstanceDesc.BoundsCenter = Instance.Position;
			InstanceDesc.BoundsRadius = Asset.BoundsRadius * Instance.Scale.X + 0.5f;
			InstanceDesc.UserData     = Instance.SeedHash;
			InstanceDesc.Bucket       = 0u;
			InstanceDesc.MaterialId   = MaterialIdOf(Mat);
			Driven->AppendNanoMeshInstances(Asset.Handle, InstanceDesc, GpuInstances);
		}
	};

	AppendLayer(TreeA, 1u, 0u, FVec4{ 0.72f, 0.94f, 0.62f, 1.0f });
	AppendLayer(BoulderB, 2u, 6u, FVec4{ 1.06f, 0.99f, 0.86f, 1.0f });
	AppendLayer(BoulderA, 3u, 7u, FVec4{ 0.96f, 0.99f, 1.06f, 1.0f });
	AppendLayer(BoulderB, 4u, 0u, FVec4{ 0.74f, 0.96f, 0.62f, 1.0f });

	// Every third forest instance is the SECOND species, interleaved by a deterministic counter, so the
	// canopy is two trees without a second scatter pass.
	{
		std::size_t Counter = 0;
		for (const FPCGScatterInstance& Instance : Layout)
		{
			if (Instance.LayerId != 1u)
			{
				continue;
			}
			++Counter;
			if ((Counter % 3u) != 0u)
			{
				continue;
			}
			FGPUDrivenInstanceDesc InstanceDesc{};
			InstanceDesc.Model        = Instance.ModelMatrix;
			InstanceDesc.Tint         = FVec4{ 0.80f, 0.98f, 0.68f, 1.0f };
			InstanceDesc.BoundsCenter = Instance.Position;
			InstanceDesc.BoundsRadius = TreeB.BoundsRadius * Instance.Scale.X + 0.5f;
			InstanceDesc.UserData     = Instance.SeedHash ^ 0x9E3779B9u;
			InstanceDesc.MaterialId   = MaterialIdOf(0u);
			Driven->AppendNanoMeshInstances(TreeB.Handle, InstanceDesc, GpuInstances);
		}
	}

	const std::size_t ScatterClusters = GpuInstances.size();

	// ── The landmarks: a shrine is composed, never scattered ────────────────────────────────
	const auto Landmark = [&](const FBakedHeroAsset& Asset, const FVec3& Position, float Yaw, float Scale,
							  const FVec4& Tint, float BoundLift)
	{
		FGPUDrivenInstanceDesc InstanceDesc{};
		InstanceDesc.Model = FMat4::MakeTRS(Position, FVec3{ 0.0f, Yaw, 0.0f },
			FVec3{ Scale, Scale, Scale });
		InstanceDesc.Tint         = Tint;
		InstanceDesc.BoundsCenter = Position + FVec3{ 0.0f, BoundLift, 0.0f };
		InstanceDesc.BoundsRadius = Asset.BoundsRadius * Scale + 1.0f;
		InstanceDesc.UserData     = 0x1u;
		InstanceDesc.MaterialId   = MaterialIdOf(Asset.MaterialIndex);
		Driven->AppendNanoMeshInstances(Asset.Handle, InstanceDesc, GpuInstances);
	};

	// The spire: the visual focus, on the highest dry shelf nearest to the shrine anchor.
	{
		float BestScore = -1.0e30f;
		FVec3 Best{ 36.0f, 0.0f, 96.0f };
		for (int32_t Dz = -6; Dz <= 6; ++Dz)
		{
			for (int32_t Dx = -6; Dx <= 6; ++Dx)
			{
				const float X = 36.0f + static_cast<float>(Dx) * 4.0f;
				const float Z = 96.0f + static_cast<float>(Dz) * 4.0f;
				const float H = Terrain->SampleHeight(X, Z);
				if (H < (KWaterLevel + 2.0f))
				{
					continue;
				}
				const float Distance = std::sqrt(static_cast<float>(Dx * Dx + Dz * Dz)) * 4.0f;
				const float Score = (std::min)(H - KWaterLevel, 26.0f) - Distance * 0.35f;
				if (Score > BestScore)
				{
					BestScore = Score;
					Best = FVec3{ X, H, Z };
				}
			}
		}
		SpirePos = Best;
	}
	Landmark(Assets[static_cast<std::size_t>(EHeroKind::SanctuarySpire)], SpirePos, SpireYaw, SpireScale,
		FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, 9.0f);

	// The gothic archway: it straddles the road, ~60 % of the way up the valley toward the shrine.
	{
		FVec2       Tangent{};
		const FVec2 OnRoad = SamplePolyline(RoadPoints, 0.60f, Tangent);
		ArchYaw = std::atan2(Tangent.X, Tangent.Y);
		float X = OnRoad.X;
		float Z = OnRoad.Y;
		float H = Terrain->SampleHeight(X, Z);
		// Nudge up the road until the piers stand above the waterline.
		for (int32_t Step = 0; Step < 24 && H < (KWaterLevel + 1.2f); ++Step)
		{
			const FVec2 Sample = SamplePolyline(RoadPoints,
				0.60f + 0.012f * static_cast<float>(Step), Tangent);
			X = Sample.X;
			Z = Sample.Y;
			H = Terrain->SampleHeight(X, Z);
		}
		ArchPos = FVec3{ X, H, Z };
	}
	Landmark(Assets[static_cast<std::size_t>(EHeroKind::GrandArchway)], ArchPos, ArchYaw, ArchScale,
		FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, 4.0f);

	// The three floating sanctuary islands.
	for (std::size_t Index = 0; Index < KFloatingIslands.size(); ++Index)
	{
		const FFloatingIslandSpot& Spot = KFloatingIslands[Index];
		IslandPositions[Index] = Spot.Position;
		const float Scale = Spot.Scale * 1.65f;
		Landmark(Assets[static_cast<std::size_t>(EHeroKind::FloatingIsland)], Spot.Position, Spot.YawRad,
			Scale, FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }, Spot.Radius * Scale * 0.4f);
	}

	// Twelve waystone pillars line the road (they lead the eye to the spire).
	const FBakedHeroAsset& Waystone = Assets[static_cast<std::size_t>(EHeroKind::WaystonePillar)];
	for (const FWaystoneSpot& Spot : KWaystones)
	{
		FVec2       Tangent{};
		const FVec2 OnRoad = SamplePolyline(RoadPoints, Spot.T, Tangent);
		const FVec2 Normal{ Tangent.Y, -Tangent.X };
		const float Length = std::sqrt(Normal.X * Normal.X + Normal.Y * Normal.Y);
		const float Nx = (Length > 1.0e-5f) ? (Normal.X / Length) : 1.0f;
		const float Nz = (Length > 1.0e-5f) ? (Normal.Y / Length) : 0.0f;
		const float Offset = KRoadHalfWidth + 2.4f;
		const float X = OnRoad.X + Nx * Offset * Spot.Side;
		const float Z = OnRoad.Y + Nz * Offset * Spot.Side;
		const float H = Terrain->SampleHeight(X, Z);
		if (H < (KWaterLevel + 0.6f))
		{
			continue;
		}
		Landmark(Waystone, FVec3{ X, H - 0.15f, Z }, std::atan2(Nx, Nz), Spot.Scale * 1.25f,
			FVec4{ 1.0f, 0.99f, 0.96f, 1.0f }, 0.0f);
	}

	std::printf("[FantasyScene] gpu scene: %zu cluster instances (%zu from the scatter, %zu landmark "
				"clusters), %zu mesh ranges\n",
		GpuInstances.size(), ScatterClusters, GpuInstances.size() - ScatterClusters,
		Driven->GetMeshRangeCount());

	if (GpuInstances.empty() || Driven->GetMeshRangeCount() == 0u)
	{
		MAHO_LOG_ERROR("FantasyScene", "the GPU scene came out empty");
		return false;
	}

	Driven->SetInstances(GpuInstances);

	Stats.PlacementInstances = static_cast<std::uint32_t>(Layout.size());
	Stats.Clusters           = static_cast<std::uint32_t>(GpuInstances.size());
	Stats.MeshRanges         = static_cast<std::uint32_t>(Driven->GetMeshRangeCount());
	return true;
}

// ── 6) The TLAS the cluster bounds feed (`SpatialAccel`) ──────────────────────────────────

bool FFantasySceneModule::BuildSpatialIndex()
{
	std::vector<FSpatialAabb> Bounds;
	Bounds.reserve(GpuInstances.size());
	for (const FGPUDrivenInstanceDesc& Instance : GpuInstances)
	{
		const float R = (std::max)(Instance.BoundsRadius, 0.25f);
		FSpatialAabb Aabb{};
		Aabb.Min = Instance.BoundsCenter - FVec3{ R, R, R };
		Aabb.Max = Instance.BoundsCenter + FVec3{ R, R, R };
		Bounds.push_back(Aabb);
	}

	FSpatialBvh Bvh;
	if (!Spatial->BuildStaticBvh(Bounds, Bvh) || !Bvh.IsValid())
	{
		MAHO_LOG_ERROR("FantasyScene", "SpatialAccel could not build the cluster TLAS");
		return false;
	}

	FRHIBufferHandle NodeBuffer{};
	FRHIBufferHandle PrimBuffer{};
	const bool       bUploaded = Spatial->UploadBvhToGpu(*Rhi, Bvh, NodeBuffer, PrimBuffer);
	Spatial->DestroyGpuBvh(*Rhi, NodeBuffer, PrimBuffer);

	Stats.SpatialNodes = Bvh.GetNodeCount();
	Stats.SpatialPrims = Bvh.GetPrimCount();
	std::printf("[FantasyScene] TLAS: %u nodes over %u cluster bounds (gpu upload=%d)\n",
		Stats.SpatialNodes, Stats.SpatialPrims, bUploaded ? 1 : 0);
	return bUploaded;
}

// ── 7) Every render service ----------------------------------------------------------------

bool FFantasySceneModule::InitializeRenderServices()
{
	const ERHIFeatureLevel Level = Rhi->GetFeatureLevel();

	// ── Atmosphere: the 3 LUTs, the 80x45x64 Froxel volume and the 4-cascade CSM ────────────
	FAtmosphereConfig AtmosConfig{};
	AtmosConfig.Froxel.GridWidth  = KAtmosphereFroxelWidth;
	AtmosConfig.Froxel.GridHeight = KAtmosphereFroxelHeight;
	AtmosConfig.Froxel.GridDepth  = KAtmosphereFroxelDepth;
	AtmosConfig.Froxel.NearMeters = 0.5f;
	AtmosConfig.Froxel.FarMeters  = (Level == ERHIFeatureLevel::Mobile) ? 900.0f : 1600.0f;
	AtmosConfig.Froxel.bEnable    = true;
	AtmosConfig.Csm.CascadeCount        = KCsmMaxCascades;
	AtmosConfig.Csm.ShadowMapResolution = (Level == ERHIFeatureLevel::HighEnd) ? 2048u : 1024u;
	AtmosConfig.Csm.SplitLambda         = 0.72f;
	AtmosConfig.Csm.MaxShadowDistance   = (Level == ERHIFeatureLevel::Mobile) ? 260.0f : 420.0f;
	AtmosConfig.Csm.FadeFraction        = 0.10f;
	if (!Atmos->Initialize(AtmosConfig) || !Atmos->IsInitialized())
	{
		MAHO_LOG_ERROR("FantasyScene", "Atmosphere failed to initialize");
		return false;
	}

	// ── SurfaceCache: the native TextureCube sky + the L2 SH the water reflection eats ──────
	FSurfaceCacheConfig CacheConfig{};
	CacheConfig.AtlasSize      = 512u;
	CacheConfig.SkyCubeSize    = (Level == ERHIFeatureLevel::Mobile) ? 32u : 64u;
	CacheConfig.bEnableSkyCube = true;
	CacheConfig.MaxRelightCardsPerFrame = 8u;
	if (!SurfaceCache->Initialize(CacheConfig))
	{
		MAHO_LOG_ERROR("FantasyScene", "SurfaceCache failed to initialize");
		return false;
	}

	if (SurfaceCache != nullptr)
	{
		const FSurfaceCacheStats CacheStats = SurfaceCache->GetStats();
		std::printf("[FantasyScene] sky cube: valid=%d bakes=%llu cards=%u (the water's Fresnel source)\n",
			SurfaceCache->GetSkyCube().IsValid() ? 1 : 0,
			static_cast<unsigned long long>(CacheStats.SkyBakes), CacheStats.LiveCards);
	}

	// ── Foliage: the GPU grass sea (one blade strip, one compact buffer, two computes) ──────
	FFoliageConfig FoliageConfig{};
	FoliageConfig.WorldSizeX           = KWorldSizeX;
	FoliageConfig.WorldSizeZ           = KWorldSizeZ;
	FoliageConfig.HeightmapResolution  = KHeightmapResolution;
	FoliageConfig.WaterLevel           = KWaterLevel;
	FoliageConfig.WaterClearance       = 0.06f;
	FoliageConfig.SlopeThreshold       = 0.44f;
	FoliageConfig.BladeHeight          = 0.95f;
	FoliageConfig.BladeWidth           = 0.075f;
	FoliageConfig.BendStrength         = 1.05f;
	FoliageConfig.RootTint             = FVec3{ 0.115f, 0.226f, 0.078f };
	FoliageConfig.TipTint              = FVec3{ 0.492f, 0.742f, 0.268f };
	FoliageConfig.TranslucencyColor    = FVec3{ 0.585f, 0.815f, 0.320f };
	FoliageConfig.TranslucencyStrength = 0.95f;
	FoliageConfig.GroundColorBlend     = 0.58f;
	FoliageConfig.MaxVisibleBlades     = MakeFoliageBladeBudget(Level);
	FoliageConfig.ColorFormat          = ERHIFormat::R16G16B16A16_SFloat;
	FoliageConfig.DepthFormat          = ERHIFormat::D32_SFloat;
	FoliageConfig.Wind.Direction  = FVec2{ 1.0f, 0.35f };
	FoliageConfig.Wind.GustAmplitude = 0.32f;
	FoliageConfig.Wind.GustFrequency = 0.36f;
	FoliageConfig.Wind.GustSpeed     = 0.92f;
	FoliageConfig.Wind.SwayAmplitude = 0.062f;
	FoliageConfig.Wind.SwaySpeed     = 3.20f;
	FoliageConfig.Wind.Droop         = 0.44f;
	FoliageConfig.Interaction.WorldSize     = 72.0f;
	FoliageConfig.Interaction.RecoverySpeed = 3.6f;
	FoliageConfig.Interaction.MaxBend       = 1.0f;
	FoliageConfig.Interaction.bEnabled      = true;
	if (!Foliage->Initialize(FoliageConfig) || !Foliage->IsGpuReady())
	{
		MAHO_LOG_ERROR("FantasyScene", "Foliage failed to initialize the meadow");
		return false;
	}

	// ── Water: the 8-train Gerstner lake, Beer-Lambert optics and the shoreline foam ────────
	FWaterConfig WaterConfig{};
	WaterConfig.WaterLevelY     = KWaterLevel;
	WaterConfig.WaveCount       = KWaterMaxGerstnerWaves;
	// The lake is ANCHORED to the valley: one 512 m patch centred on the world origin, i.e. it covers the
	// whole 512 x 512 m basin and does not move with the eye. (The water pass also occludes itself against
	// the scene depth now, so the mesh may safely span the entire terrain: the hills, the shore and every
	// landmark in front of a water fragment discard it.)
	WaterConfig.MeshWorldSize   = 512.0f;
	WaterConfig.MeshResolution  = (Level == ERHIFeatureLevel::Mobile) ? 96u : 160u;
	WaterConfig.AbsorptionRGB   = FVec3{ 0.40f, 0.13f, 0.090f };
	WaterConfig.ScatterColor    = FVec3{ 0.028f, 0.135f, 0.155f };
	WaterConfig.Roughness       = 0.065f;
	// Foam only ever trims the waterline. The shader's depth-source foam saturates at `WaterDepth == 0`,
	// which is exactly "the water plane is over dry land", so a big `FoamIntensity` would paint the whole
	// valley white instead of leaving the shore a thin bright fringe.
	WaterConfig.FoamDepth       = 0.40f;
	WaterConfig.FoamIntensity   = 0.12f;
	WaterConfig.FoamNoiseScale  = 1.6f;
	WaterConfig.CausticsStrength = 0.90f;
	WaterConfig.ColorFormat     = ERHIFormat::R16G16B16A16_SFloat;
	WaterConfig.DepthFormat     = ERHIFormat::D32_SFloat;
	if (!Water->Initialize(WaterConfig) || !Water->IsGpuReady())
	{
		MAHO_LOG_ERROR("FantasyScene", "Water failed to initialize the lake");
		return false;
	}

	// ── VolumetricCloud: the 64^3 / 32^3 native noise cloud sea ─────────────────────────────
	const FCloudBudget Budget = MakeCloudBudget(Level);
	FCloudConfig       CloudConfig{};
	CloudConfig.LayerBottomY        = Budget.LayerBottomY;
	CloudConfig.LayerTopY           = Budget.LayerTopY;
	CloudConfig.PlanetRadius        = 100000.0f;
	CloudConfig.BaseShapeTileMetres = 5200.0f;
	CloudConfig.DetailTileMetres    = 620.0f;
	CloudConfig.WeatherTileMetres   = 26000.0f;
	CloudConfig.DetailErosionStrength = 0.58f;
	CloudConfig.CoverageBias        = Budget.CoverageBias;
	CloudConfig.DensityScale        = Budget.DensityScale;
	CloudConfig.Absorption          = Budget.DensityScale;
	CloudConfig.WindDirection       = FVec2{ 1.0f, 0.42f };
	CloudConfig.WindSpeed           = 5.5f;
	CloudConfig.ScatterColor        = FVec3{ 0.98f, 0.99f, 1.00f };
	CloudConfig.AmbientColor        = FVec3{ 0.36f, 0.46f, 0.66f };
	CloudConfig.AmbientStrength     = 0.44f;
	CloudConfig.PowderStrength      = 1.0f;
	CloudConfig.Exposure            = Budget.Exposure;
	CloudConfig.StepCount           = Budget.StepCount;
	CloudConfig.LightStepCount      = Budget.LightSteps;
	CloudConfig.MaxMarchDistance    = Budget.MaxMarchDistance;
	CloudConfig.bTemporalReconstruction = Budget.bTemporal;
	CloudConfig.bEnableShadowMap    = true;
	CloudConfig.ShadowWorldSize     = 9000.0f;
	CloudConfig.ShadowStepCount     = 18u;
	CloudConfig.ColorFormat         = ERHIFormat::R16G16B16A16_SFloat;
	if (!Clouds->Initialize(CloudConfig) || !Clouds->IsGpuReady())
	{
		MAHO_LOG_ERROR("FantasyScene", "VolumetricCloud failed to initialize the deck");
		return false;
	}

	// ── GPUParticles: the golden fireflies / petal dust ─────────────────────────────────────
	FParticlesConfig ParticleConfig{};
	ParticleConfig.MaxParticles   = (Level == ERHIFeatureLevel::Mobile) ? 3072u : 8192u;
	ParticleConfig.MaxEmitters    = 4u;
	ParticleConfig.ColorFormat    = ERHIFormat::R16G16B16A16_SFloat;
	ParticleConfig.DepthFormat    = ERHIFormat::D32_SFloat;
	ParticleConfig.NearZ          = KNearZ;
	ParticleConfig.FarZ           = KFarZ;
	ParticleConfig.ParticleRadius = 0.05f;
	if (!Particles->Initialize(ParticleConfig) || !Particles->IsGpuReady())
	{
		MAHO_LOG_ERROR("FantasyScene", "GPUParticles failed to initialize");
		return false;
	}

	// ── PostProcess: the 5-level bloom, the 64-bin histogram and every pipeline ────────────
	FPostProcessConfig PostConfig{};
	PostConfig.InitialWidth  = Width;
	PostConfig.InitialHeight = Height;
	PostConfig.Params = MakePostParams(GetTimeRecipes()[static_cast<std::size_t>(TimePreset)], Level);
	if (!Post->Initialize(PostConfig) || !Post->IsInitialized())
	{
		MAHO_LOG_ERROR("FantasyScene", "PostProcess failed to initialize the HDR -> LDR chain");
		return false;
	}

	// ── VoxelSDF: the sparse brick pool the particle collision volume lives in ─────────────
	FVoxelSdfConfig VoxelConfig{};
	VoxelConfig.BricksX     = 16u;
	VoxelConfig.BricksY     = 16u;
	VoxelConfig.BricksZ     = 16u;
	VoxelConfig.VoxelSize   = 0.4f;
	VoxelConfig.MaxDistance = 2.0f;
	if (!Voxel->Initialize(VoxelConfig))
	{
		MAHO_LOG_ERROR("FantasyScene", "VoxelSDF failed to initialize its brick pool");
		return false;
	}

	bSceneServicesReady = true;

	std::printf("[FantasyScene] render services: atmosphere(froxel %ux%ux%u + %u CSM) + "
				"surfacecache(cube %u) + foliage(%u blades) + water(%u waves) + clouds(%u steps) + "
				"particles(%u) + post(AgX)\n",
		KAtmosphereFroxelWidth, KAtmosphereFroxelHeight, KAtmosphereFroxelDepth,
		AtmosConfig.Csm.CascadeCount, CacheConfig.SkyCubeSize, FoliageConfig.MaxVisibleBlades,
		Water->GetConfig().WaveCount, CloudConfig.StepCount, ParticleConfig.MaxParticles);
	return true;
}

// ── 8) The persistent targets ──────────────────────────────────────────────────────────────

bool FFantasySceneModule::CreateTargets(std::uint32_t InWidth, std::uint32_t InHeight)
{
	const ERHITextureUsage ColorUsage = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	const ERHITextureUsage DepthUsage = ERHITextureUsage::DepthStencilAttachment
		| ERHITextureUsage::Sampled;

	HdrScene.Name   = KHdrSceneTarget;
	HdrScene.Desc   = MakeTargetDesc(InWidth, InHeight, ERHIFormat::R16G16B16A16_SFloat, ColorUsage,
		KHdrSceneTarget);
	HdrEffects.Name = KHdrEffectsTarget;
	HdrEffects.Desc = MakeTargetDesc(InWidth, InHeight, ERHIFormat::R16G16B16A16_SFloat, ColorUsage,
		KHdrEffectsTarget);
	SceneDepth.Name = KSceneDepthTarget;
	SceneDepth.Desc = MakeTargetDesc(InWidth, InHeight, ERHIFormat::D32_SFloat, DepthUsage,
		KSceneDepthTarget);
	EffectDepth.Name = KEffectDepthTarget;
	EffectDepth.Desc = MakeTargetDesc(InWidth, InHeight, ERHIFormat::D32_SFloat, DepthUsage,
		KEffectDepthTarget);
	LdrColor.Name   = KLdrTarget;
	LdrColor.Desc   = MakeTargetDesc(InWidth, InHeight, ERHIFormat::R8G8B8A8_UNorm, ColorUsage,
		KLdrTarget);
	// The grass density mask is a named target too, so the whole graph reads NAMED resources and the
	// frame graph's (16 per slot) EXTERNAL budget stays free for the engine mechanisms that need it.
	GrassMask.Name  = KGrassMaskTarget;
	GrassMask.Desc  = MakeTargetDesc(KHeightmapResolution, KHeightmapResolution,
		ERHIFormat::R8_UNorm, ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst,
		KGrassMaskTarget);

	const bool bCreated = Render->CreateOrResizeRenderTarget(HdrScene.Name, HdrScene.Desc)
		&& Render->CreateOrResizeRenderTarget(HdrEffects.Name, HdrEffects.Desc)
		&& Render->CreateOrResizeRenderTarget(SceneDepth.Name, SceneDepth.Desc)
		&& Render->CreateOrResizeRenderTarget(EffectDepth.Name, EffectDepth.Desc)
		&& Render->CreateOrResizeRenderTarget(LdrColor.Name, LdrColor.Desc)
		&& Render->CreateOrResizeRenderTarget(GrassMask.Name, GrassMask.Desc);
	if (!bCreated)
	{
		return false;
	}

	HdrScene.Texture    = Render->GetRenderTargetTexture(HdrScene.Name, 0);
	HdrEffects.Texture  = Render->GetRenderTargetTexture(HdrEffects.Name, 0);
	SceneDepth.Texture  = Render->GetRenderTargetTexture(SceneDepth.Name, 0);
	EffectDepth.Texture = Render->GetRenderTargetTexture(EffectDepth.Name, 0);
	LdrColor.Texture    = Render->GetRenderTargetTexture(LdrColor.Name, 0);
	GrassMask.Texture   = Render->GetRenderTargetTexture(GrassMask.Name, 0);
	return HdrScene.IsValid() && HdrEffects.IsValid() && SceneDepth.IsValid()
		&& EffectDepth.IsValid() && LdrColor.IsValid() && GrassMask.IsValid();
}

void FFantasySceneModule::DestroyTargets()
{
	if (Render == nullptr)
	{
		return;
	}
	(void)Render->DestroyRenderTarget(HdrScene.Name);
	(void)Render->DestroyRenderTarget(HdrEffects.Name);
	(void)Render->DestroyRenderTarget(SceneDepth.Name);
	(void)Render->DestroyRenderTarget(EffectDepth.Name);
	(void)Render->DestroyRenderTarget(LdrColor.Name);
	(void)Render->DestroyRenderTarget(GrassMask.Name);
	HdrScene    = FTarget{};
	HdrEffects  = FTarget{};
	SceneDepth  = FTarget{};
	EffectDepth = FTarget{};
	LdrColor    = FTarget{};
	GrassMask   = FTarget{};
}

bool FFantasySceneModule::Resize(std::uint32_t InWidth, std::uint32_t InHeight)
{
	if (!bInitialized)
	{
		return false;
	}
	if (InWidth == 0u || InHeight == 0u)
	{
		return false;
	}
	if (InWidth == Width && InHeight == Height)
	{
		return true;
	}

	// The window-resize contract: every persistent target is recreated at the new extent, the post chain
	// re-fits its bloom pyramid lazily on the next recorded frame, and the world itself does not change at
	// all (a resize is a target lifetime event, never a rebuild).
	Rhi->WaitIdle();
	DestroyTargets();
	Width  = InWidth;
	Height = InHeight;
	Stats.Width  = Width;
	Stats.Height = Height;

	if (!CreateTargets(Width, Height))
	{
		MAHO_LOG_ERROR("FantasyScene", "the targets could not be recreated at {}x{}", Width, Height);
		return false;
	}
	// The grass mask is extent-independent, but a recreated target holds no data: re-upload it.
	if (!DensityMaskBytes.empty() && !UploadDensityMask())
	{
		MAHO_LOG_ERROR("FantasyScene", "the grass mask could not be re-uploaded after the resize");
		return false;
	}
	std::printf("[FantasyScene] resized to %ux%u (all six targets recreated)\n", Width, Height);
	return true;
}

// ── 9) The grass density mask (dry, flat, off-road) ───────────────────────────────────────

bool FFantasySceneModule::BuildDensityMask()
{
	const std::uint32_t MaskRes = KHeightmapResolution;
	DensityMaskBytes.assign(static_cast<std::size_t>(MaskRes) * MaskRes, std::byte{ 0 });

	for (std::uint32_t Z = 0; Z < MaskRes; ++Z)
	{
		for (std::uint32_t X = 0; X < MaskRes; ++X)
		{
			const float WorldX = Surface.WorldOriginX
				+ (static_cast<float>(X) + 0.5f) * (Surface.WorldSizeX / static_cast<float>(MaskRes));
			const float WorldZ = Surface.WorldOriginZ
				+ (static_cast<float>(Z) + 0.5f) * (Surface.WorldSizeZ / static_cast<float>(MaskRes));

			FPCGScatterSurfaceSample Sample{};
			float                   Density = 0.0f;
			if (Scatter->SampleSurface(Surface, WorldX, WorldZ, Sample))
			{
				// The meadow grows on the dry, flat, off-road part of the valley -- exactly the rules the
				// forest layer used. The shore band keeps a thin sparse fringe so the waterline reads.
				const bool  bDry     = Sample.DistanceFromWater > 1.35f;
				const bool  bFlat    = Sample.SlopeDegrees < 34.0f;
				const float RoadDist = DistanceToPolyline(RoadPoints, WorldX, WorldZ);
				const bool  bOffRoad = RoadDist > (KRoadHalfWidth + 1.6f);
				if (bDry && bFlat && bOffRoad)
				{
					Density = 0.92f;
				}
				else if (Sample.DistanceFromWater > 0.25f && bOffRoad)
				{
					Density = 0.16f;
				}
				else
				{
					Density = 0.04f;
				}
			}
			DensityMaskBytes[static_cast<std::size_t>(Z) * MaskRes + X] = static_cast<std::byte>(
				static_cast<std::uint8_t>(Density * 255.0f));
		}
	}

	if (!UploadDensityMask())
	{
		return false;
	}

	// The same mask drives the CPU fallback of the meadow (the Mobile tier's placement path).
	FFoliageCpuTerrainSource Source{};
	Source.Heightmap = Heights;
	Source.DensityMask = std::span<const std::uint8_t>(
		reinterpret_cast<const std::uint8_t*>(DensityMaskBytes.data()), DensityMaskBytes.size());
	Source.Resolution = MaskRes;
	Foliage->SetCpuTerrainSource(Source);

	std::printf("[FantasyScene] grass mask: %ux%u uploaded (dry + flat + off-road)\n", MaskRes, MaskRes);
	return true;
}

bool FFantasySceneModule::UploadDensityMask()
{
	if (DensityMaskBytes.empty() || !GrassMask.IsValid())
	{
		return false;
	}

	FRHIBufferDesc UploadDesc{};
	UploadDesc.SizeBytes = DensityMaskBytes.size();
	UploadDesc.Usage     = ERHIBufferUsage::TransferSrc;
	UploadDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
	UploadDesc.DebugName = "FantasyScene.GrassMaskUpload";
	const FRHIBufferHandle Upload = Rhi->CreateBuffer(UploadDesc);
	if (!Upload.IsValid()
		|| !Rhi->UploadBuffer(Upload,
			std::span<const std::byte>(DensityMaskBytes.data(), DensityMaskBytes.size())))
	{
		return false;
	}

	// One copy, one barrier pair, then the staging buffer is gone: the mask is a static world asset.
	const FRHITextureHandle MaskTexture = GrassMask.Texture;
	const bool bCopied = SubmitOneShot(
		[this, Upload, MaskTexture](IRHICommandList& List)
		{
			List.TransitionTexture(MaskTexture, ERHITextureState::Undefined,
				ERHITextureState::TransferDst);
			FRHITextureCopyRegion Region{};
			Region.Extent = FRHIExtent3D{ KHeightmapResolution, KHeightmapResolution, 1u };
			List.CopyBufferToTexture(Upload, MaskTexture, Region);
			List.TransitionTexture(MaskTexture, ERHITextureState::TransferDst,
				ERHITextureState::ShaderRead);
		});
	Rhi->DestroyBuffer(Upload);
	return bCopied;
}

// ── 10) The particle collision field: the archway's baked MeshSDF -> a sparse brick volume ─

bool FFantasySceneModule::BuildParticleCollision()
{
	const FBakedHeroAsset& Arch = Assets[static_cast<std::size_t>(EHeroKind::GrandArchway)];
	if (!Arch.Sdf.IsValid())
	{
		MAHO_LOG_ERROR("FantasyScene", "the archway has no baked MeshSDF; the particles could not collide");
		return false;
	}

	SdfProbe.Asset = &Arch.Sdf;
	// The baked block lives in the archway's own object space. `Model = T(pos) * Ry(yaw) * S(scale)`, so
	// world -> local is `S(1/scale) * Ry(-yaw) * T(-pos)`, and a local distance becomes a world distance by
	// multiplying with the uniform scale.
	const float InvScale = 1.0f / (std::max)(ArchScale, 1.0e-3f);
	SdfProbe.WorldToLocal = FMat4::Scale(FVec3{ InvScale, InvScale, InvScale })
		* FMat4::RotationY(-ArchYaw) * FMat4::Translation(FVec3{ -ArchPos.X, -ArchPos.Y, -ArchPos.Z });
	SdfProbe.MinScale = ArchScale;

	CollisionVolumeDesc = FSparseVolumeBuildDesc{};
	CollisionVolumeDesc.WorldOrigin = FVec3{ ArchPos.X - 9.0f, ArchPos.Y - 4.5f, ArchPos.Z - 9.0f };
	CollisionVolumeDesc.VoxelSize   = 0.4f;
	CollisionVolumeDesc.GridDimX    = 45u;
	CollisionVolumeDesc.GridDimY    = 31u;
	CollisionVolumeDesc.GridDimZ    = 45u;
	CollisionVolumeDesc.MaxDistance = 2.0f;
	CollisionVolumeDesc.Sampler     = &SceneMeshSdfSampler;
	CollisionVolumeDesc.UserData    = &SdfProbe;

	if (!Voxel->BuildSparseVolume(CollisionVolumeDesc, CollisionVolume) || !CollisionVolume.IsValid())
	{
		MAHO_LOG_ERROR("FantasyScene", "the sparse collision volume could not be built");
		return false;
	}

	const FSparseVoxelVolumeStats VolumeStats = CollisionVolume.ComputeStats();
	std::printf("[FantasyScene] particle collision: %llu bricks (%llu solid / %llu empty, %.2fx "
				"compression) from the archway's .masset SDF\n",
		static_cast<unsigned long long>(VolumeStats.AllocatedBricks),
		static_cast<unsigned long long>(VolumeStats.SolidCells),
		static_cast<unsigned long long>(VolumeStats.EmptyCells),
		static_cast<double>(VolumeStats.CompressionRatio));

	ParticleSdf.IndirectionTexture = Voxel->GetIndirectionTexture();
	ParticleSdf.BrickPoolTexture   = Voxel->GetBrickPoolTexture();
	ParticleSdf.WorldOrigin = CollisionVolumeDesc.WorldOrigin;
	ParticleSdf.VoxelSize   = CollisionVolumeDesc.VoxelSize;
	ParticleSdf.GridDim     = FVec3{ static_cast<float>(CollisionVolumeDesc.GridDimX),
		static_cast<float>(CollisionVolumeDesc.GridDimY),
		static_cast<float>(CollisionVolumeDesc.GridDimZ) };
	ParticleSdf.MaxDistance = CollisionVolumeDesc.MaxDistance;
	ParticleSdf.BrickDim    = FVec3{
		std::ceil(static_cast<float>(CollisionVolumeDesc.GridDimX) / 6.0f),
		std::ceil(static_cast<float>(CollisionVolumeDesc.GridDimY) / 6.0f),
		std::ceil(static_cast<float>(CollisionVolumeDesc.GridDimZ) / 6.0f) };
	ParticleSdf.CpuSampler  = &SceneMeshSdfSampler;
	ParticleSdf.CpuUserData = &SdfProbe;
	return ParticleSdf.IsGpuBound() && ParticleSdf.IsCpuBound();
}

// ── 11) The one-shot bake: cloud noise + the collision volume upload ──────────────────────

bool FFantasySceneModule::SubmitOneShot(const std::function<void(IRHICommandList&)>& Record)
{
	if (Rhi == nullptr)
	{
		return false;
	}
	Rhi->BeginFrameSlot(0);
	IRHICommandList* List = Rhi->AcquireCommandList(0, 0);
	if (List == nullptr)
	{
		return false;
	}
	List->Begin();
	Record(*List);
	List->End();
	const FRHICommandListHandle Handles[1] = { List->GetHandle() };
	const bool bSubmitted = Rhi->SubmitFrameAndPresent(0,
		std::span<const FRHICommandListHandle>(Handles, 1), FRHITextureHandle{});
	Rhi->WaitIdle();
	return bSubmitted;
}

bool FFantasySceneModule::RunInitialBakes()
{
	const bool bOk = SubmitOneShot(
		[this](IRHICommandList& List)
		{
			(void)Clouds->RecordNoiseBake(*Rhi, List);
			(void)Voxel->UploadSparseVolumeToGpu(*Rhi, CollisionVolume, List);
		});
	if (!bOk || !Clouds->IsNoiseBaked())
	{
		return false;
	}
	std::printf("[FantasyScene] one-shot bake: cloud noise volumes + the %llu-brick collision volume\n",
		static_cast<unsigned long long>(CollisionVolume.ComputeStats().AllocatedBricks));
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Per frame
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FFantasySceneModule::ApplyTimePreset()
{
	const FTimeRecipe& Recipe = GetTimeRecipes()[static_cast<std::size_t>(TimePreset)];
	Time           = Recipe;
	SunDirection   = Recipe.SunDirection;
	SunIlluminance = Recipe.SunIlluminance;
	SunIntensity   = Recipe.SunIntensity;
	SkyDome        = MakeSkyDome(Recipe, 1.0f);

	if (Atmos != nullptr && Atmos->IsInitialized())
	{
		Atmos->SetParams(MakeAtmosphereParams(Recipe));
		Atmos->SetHeightFogParams(MakeHeightFog(Recipe, KWaterLevel));
		HeightFog = Atmos->GetHeightFogParams();
	}
	else
	{
		HeightFog = MakeHeightFog(Recipe, KWaterLevel);
	}

	if (Post != nullptr && Post->IsInitialized())
	{
		Post->SetParams(MakePostParams(Recipe, Stats.FeatureLevel));
	}

	bBakeSkyCubeThisFrame = true;
	Stats.Time            = TimePreset;
}

void FFantasySceneModule::SetCameraPreset(EFantasyCameraPreset Preset)
{
	if (Preset >= EFantasyCameraPreset::Count)
	{
		return;
	}
	CameraPreset = Preset;
	bFreeCamera  = false;
}

void FFantasySceneModule::SetTimePreset(EFantasyTimePreset Preset)
{
	if (Preset >= EFantasyTimePreset::Count || Preset == TimePreset)
	{
		return;
	}
	TimePreset = Preset;
	ApplyTimePreset();
}

void FFantasySceneModule::CycleTimePreset()
{
	const std::uint32_t Next = (static_cast<std::uint32_t>(TimePreset) + 1u)
		% static_cast<std::uint32_t>(KFantasyTimePresetCount);
	SetTimePreset(static_cast<EFantasyTimePreset>(Next));
}

void FFantasySceneModule::SetTourEnabled(bool bEnabled)
{
	bTour = bEnabled;
}

void FFantasySceneModule::MoveFreeCamera(float DeltaSecondsIn, const FVec3& LocalMove,
	float YawDeltaRadians, float PitchDeltaRadians)
{
	if (!bFreeCamera)
	{
		// Entering free flight adopts the current pose, so the first mouse move never teleports.
		bFreeCamera  = true;
		FreePosition = CameraPos;
		FreeYaw      = std::atan2(CameraForward.X, CameraForward.Z);
		FreePitch    = std::asin((std::max)(-1.0f, (std::min)(CameraForward.Y, 1.0f)));
	}

	// The yaw sign is NOT free: `FreeYaw` is the angle of `Forward = (sin, .., cos)`, so its derivative is
	// `(cos, 0, -sin)` == MINUS the screen-right vector `Side == Forward x Up` (see `FMat4::LookAt`). A
	// positive mouse delta means "look right", so the yaw must DECREASE -- adding it turned the view left,
	// which is exactly the reported "the mouse turns the wrong way" bug.
	FreeYaw -= YawDeltaRadians;
	FreePitch = (std::max)(-1.45f, (std::min)(FreePitch + PitchDeltaRadians, 1.45f));

	const FVec3 Forward{ std::sin(FreeYaw) * std::cos(FreePitch), std::sin(FreePitch),
		std::cos(FreeYaw) * std::cos(FreePitch) };
	// The strafe axis is `Forward x Up` -- the SAME expression, in the same order, as `FMat4::LookAt`'s
	// `Side`, i.e. the world vector the projection maps to screen +X. `D` therefore always walks to the
	// right of the image and `A` to the left, for every yaw, every pitch and every key frame.
	FVec3 Right = Forward.Cross(FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
	if (!(Right.LengthSq() > 0.5f))
	{
		Right = FVec3{ 1.0f, 0.0f, 0.0f }; // looking straight up / down: any stable horizontal basis
	}
	// `Q` / `E` rise and fall along the camera's own up vector (the same `Side x Forward` `LookAt` builds),
	// so a pitched eye climbs along its view and not along a world axis it is not looking at.
	FVec3 Up = Right.Cross(Forward).Normalized();
	if (!(Up.LengthSq() > 0.5f))
	{
		Up = FVec3{ 0.0f, 1.0f, 0.0f };
	}

	const float Speed = 16.0f; // m/s; the host multiplies the intent for the 3x sprint
	FreePosition = FreePosition
		+ (Right * LocalMove.X + Up * LocalMove.Y + Forward * LocalMove.Z)
			* (Speed * (std::max)(0.0f, DeltaSecondsIn));

	if (Terrain != nullptr)
	{
		const float Ground = Terrain->SampleHeight(FreePosition.X, FreePosition.Z);
		FreePosition.Y = (std::max)(FreePosition.Y, Ground + 1.5f);
	}
}

void FFantasySceneModule::UpdateCamera()
{
	const FCameraRecipe& Recipe = KCameras[static_cast<std::size_t>(CameraPreset)];
	FovYRadians = ToRadians(Recipe.FovYDegrees);

	FVec3 Eye    = Recipe.Position;
	FVec3 Target = Recipe.Target;

	if (bFreeCamera)
	{
		Eye = FreePosition;
		const FVec3 Forward{ std::sin(FreeYaw) * std::cos(FreePitch), std::sin(FreePitch),
			std::cos(FreeYaw) * std::cos(FreePitch) };
		Target = Eye + Forward;
	}
	else if (Terrain != nullptr)
	{
		// A key frame is composed against the terrain, so its eye can never end up underground.
		const float Ground = Terrain->SampleHeight(Eye.X, Eye.Z);
		Eye.Y = (std::max)(Eye.Y, Ground + 3.0f);
	}

	FVec3 Forward = (Target - Eye).Normalized();
	if (!(Forward.LengthSq() > 0.5f))
	{
		Forward = FVec3{ 0.0f, 0.0f, 1.0f };
	}
	FVec3 Right = Forward.Cross(FVec3{ 0.0f, 1.0f, 0.0f }).Normalized();
	if (!(Right.LengthSq() > 0.5f))
	{
		Right = FVec3{ 1.0f, 0.0f, 0.0f };
	}
	const FVec3 UpVector = Right.Cross(Forward).Normalized();

	CameraPos     = Eye;
	CameraForward = Forward;
	CameraRight   = Right;
	CameraUp      = UpVector;

	const float Aspect = static_cast<float>(Width) / static_cast<float>(Height);
	const FMat4 View   = FMat4::LookAt(Eye, Target, FVec3{ 0.0f, 1.0f, 0.0f });
	const FMat4 Proj   = FMat4::Perspective(FovYRadians, Aspect, KNearZ, KFarZ);
	ViewProj     = Proj * View;
	PrevViewProj = ViewProj;
	if (!WaterInvertMat4(ViewProj, InvViewProj))
	{
		InvViewProj = FMat4::Identity();
	}
}

void FFantasySceneModule::UpdateFrameState(float DeltaSecondsIn)
{
	DeltaSeconds = (std::max)(0.0f, DeltaSecondsIn);

	// ── The CSM split of THIS camera ───────────────────────────────────────────────────────
	if (Atmos != nullptr && Atmos->IsInitialized())
	{
		const FAtmosphereConfig AtmosConfig = Atmos->GetConfig();
		const float             Aspect = static_cast<float>(Width) / static_cast<float>(Height);
		const FMat4 View = FMat4::LookAt(CameraPos, CameraPos + CameraForward, FVec3{ 0.0f, 1.0f, 0.0f });
		std::array<FCsmCascadeData, KCsmMaxCascades> Computed{};
		const bool bCsm = Atmos->ComputeCsmCascades(View, FovYRadians, Aspect, KNearZ, KFarZ,
			SunDirection, AtmosConfig.Csm,
			std::span<FCsmCascadeData>(Computed.data(), Computed.size()));
		CsmCascadeCount = bCsm ? (std::min)(AtmosConfig.Csm.CascadeCount, KCsmMaxCascades) : 0u;
		for (std::uint32_t Index = 0; Index < KCsmMaxCascades; ++Index)
		{
			Cascades[Index] = bCsm ? Computed[Index] : FCsmCascadeData{};
		}
	}

	// ── The atmosphere frame block every sky / fog / froxel pass reads ──────────────────────
	AtmosFrame = FAtmosphereFrameDesc{};
	AtmosFrame.ViewProj       = ViewProj;
	AtmosFrame.CameraPosition = CameraPos;
	AtmosFrame.CameraRight    = CameraRight;
	AtmosFrame.CameraUp       = CameraUp;
	AtmosFrame.CameraForward  = CameraForward;
	AtmosFrame.TanHalfFovY    = std::tan(FovYRadians * 0.5f);
	AtmosFrame.TanHalfFovX    = AtmosFrame.TanHalfFovY
		* (static_cast<float>(Width) / static_cast<float>(Height));
	AtmosFrame.NearZ          = KNearZ;
	AtmosFrame.FarZ           = KFarZ;
	AtmosFrame.ViewportWidth  = Width;
	AtmosFrame.ViewportHeight = Height;
	AtmosFrame.SunDirection   = SunDirection;
	AtmosFrame.SunIlluminance = SunIlluminance;
	AtmosFrame.Fog            = HeightFog;
	AtmosFrame.Fog.SunDirection = SunDirection;
	AtmosFrame.CascadeCount   = CsmCascadeCount;
	for (std::uint32_t Index = 0; Index < KCsmMaxCascades; ++Index)
	{
		AtmosFrame.Cascades[Index] = Cascades[Index];
	}
	if (Atmos != nullptr && Atmos->IsInitialized())
	{
		Atmos->SetFrameDesc(AtmosFrame);
	}

	// ── The GPU scene view (target names + the frustum the cull pass uses) ──────────────────
	if (Driven != nullptr && Driven->IsInitialized())
	{
		FGPUDrivenViewDesc View{};
		View.ViewProj  = ViewProj;
		View.CameraPos = CameraPos;
		View.LightDir  = SunDirection;
		ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
		View.bClearTargets   = false; // the sky pass owns the frame's single clear
		View.ColorTargetName = KHdrSceneTarget;
		View.DepthTargetName = KSceneDepthTarget;
		Driven->SetView(View);
		Driven->SetRenderTargets(KHdrSceneTarget, KSceneDepthTarget);
	}

	// ── The grass interactors: the camera itself plus the drifting sanctuary orb ────────────
	if (Foliage != nullptr && Foliage->IsGpuReady())
	{
		const float OrbX = 26.0f + std::cos(TimeSeconds * 0.42f) * 14.0f;
		const float OrbZ = 58.0f + std::sin(TimeSeconds * 0.35f) * 12.0f;
		const float OrbY = ((Terrain != nullptr) ? Terrain->SampleHeight(OrbX, OrbZ) : KWaterLevel) + 1.4f;
		const std::array<FFoliageInteractor, 2> Interactors{
			FFoliageInteractor{ FVec3{ CameraPos.X, CameraPos.Y - 1.0f, CameraPos.Z }, 4.5f, 0.85f },
			FFoliageInteractor{ FVec3{ OrbX, OrbY, OrbZ }, 6.0f, 1.0f },
		};
		Foliage->SetInteractors(
			std::span<const FFoliageInteractor>(Interactors.data(), Interactors.size()));
	}

	// ── The particle emitters, rebuilt against the current landmark poses ──────────────────
	{
		FParticleEmitterDesc Fireflies{};
		Fireflies.Position     = FVec3{ ArchPos.X, ArchPos.Y + 3.4f, ArchPos.Z };
		Fireflies.Radius       = 6.0f;
		Fireflies.Shape        = static_cast<std::uint32_t>(EParticleEmitterShape::Sphere);
		Fireflies.Direction    = FVec3{ 0.0f, 1.0f, 0.0f };
		Fireflies.ConeAngle    = 3.1f;
		Fireflies.ColorStart   = FVec3{ 5.2f, 3.1f, 1.15f };
		Fireflies.ColorEnd     = FVec3{ 1.1f, 0.55f, 0.18f };
		Fireflies.LifetimeMin  = 3.5f;
		Fireflies.LifetimeMax  = 6.5f;
		Fireflies.SizeStart    = 0.16f;
		Fireflies.SizeEnd      = 0.05f;
		Fireflies.SpeedMin     = 0.25f;
		Fireflies.SpeedMax     = 1.05f;
		Fireflies.GravityScale = 0.02f;
		Fireflies.Turbulence   = 1.5f;
		Fireflies.Restitution  = 0.45f;
		Fireflies.Rate         = 110.0f;
		Fireflies.Seed         = 0x51ED2026u;

		FParticleEmitterDesc Petals{};
		Petals.Position     = FVec3{ 16.0f, KWaterLevel + 9.0f, 30.0f };
		Petals.Radius       = 16.0f;
		Petals.Shape        = static_cast<std::uint32_t>(EParticleEmitterShape::Sphere);
		Petals.Direction    = FVec3{ 0.0f, 1.0f, 0.0f };
		Petals.ConeAngle    = 3.1f;
		Petals.ColorStart   = FVec3{ 3.6f, 1.9f, 1.2f };
		Petals.ColorEnd     = FVec3{ 0.7f, 0.30f, 0.45f };
		Petals.LifetimeMin  = 6.0f;
		Petals.LifetimeMax  = 10.0f;
		Petals.SizeStart    = 0.10f;
		Petals.SizeEnd      = 0.04f;
		Petals.SpeedMin     = 0.35f;
		Petals.SpeedMax     = 1.4f;
		Petals.GravityScale = 0.05f;
		Petals.Turbulence   = 1.2f;
		Petals.Rate         = 70.0f;
		Petals.Seed         = 0xD05E2026u;

		FParticleEmitterDesc SpringDust{};
		SpringDust.Position     = FVec3{ SpirePos.X, SpirePos.Y + 6.0f, SpirePos.Z };
		SpringDust.Radius       = 4.0f;
		SpringDust.Shape        = static_cast<std::uint32_t>(EParticleEmitterShape::Sphere);
		SpringDust.Direction    = FVec3{ 0.0f, 1.0f, 0.0f };
		SpringDust.ConeAngle    = 1.2f;
		SpringDust.ColorStart   = FVec3{ 2.6f, 2.6f, 3.2f };
		SpringDust.ColorEnd     = FVec3{ 0.5f, 0.7f, 1.0f };
		SpringDust.LifetimeMin  = 4.0f;
		SpringDust.LifetimeMax  = 7.0f;
		SpringDust.SizeStart    = 0.09f;
		SpringDust.SizeEnd      = 0.03f;
		SpringDust.SpeedMin     = 0.2f;
		SpringDust.SpeedMax     = 0.8f;
		SpringDust.GravityScale = 0.01f;
		SpringDust.Turbulence   = 1.7f;
		SpringDust.Rate         = 45.0f;
		SpringDust.Seed         = 0xA11CE202u;

		Emitters = { Fireflies, Petals, SpringDust };

		ParticleSim.Gravity          = FVec3{ 0.0f, -9.81f, 0.0f };
		ParticleSim.GlobalWind       = FVec3{ 1.6f, 0.25f, -0.9f };
		ParticleSim.Drag             = 0.24f;
		ParticleSim.CurlFrequency    = 0.55f;
		ParticleSim.CurlAmplitude    = 3.4f;
		ParticleSim.GroundPlaneY     = KWaterLevel;
		ParticleSim.ParticleRadius   = 0.05f;
		ParticleSim.bGroundCollision = true;
	}
}

void FFantasySceneModule::Tick(float DeltaSecondsIn)
{
	if (!bInitialized)
	{
		return;
	}

	DeltaSeconds = (std::max)(0.0f, (std::min)(DeltaSecondsIn, 0.1f));
	if (Config.bAnimateTime)
	{
		TimeSeconds += DeltaSeconds;
	}

	// ── The tour: four camera key frames x three times of day, deterministically scheduled ──
	if (bTour)
	{
		const std::uint32_t CameraIndex = (FrameIndex / KTourFramesPerCamera)
			% static_cast<std::uint32_t>(KFantasyCameraPresetCount);
		const std::uint32_t TimeIndex = (FrameIndex / KTourFramesPerTime)
			% static_cast<std::uint32_t>(KFantasyTimePresetCount);
		CameraPreset = static_cast<EFantasyCameraPreset>(CameraIndex);
		bFreeCamera  = false;
		if (static_cast<EFantasyTimePreset>(TimeIndex) != TimePreset)
		{
			TimePreset = static_cast<EFantasyTimePreset>(TimeIndex);
			ApplyTimePreset();
		}
	}

	UpdateCamera();
	UpdateFrameState(DeltaSeconds);

	++FrameIndex;
	++Stats.Frames;
	Stats.Camera = CameraPreset;
	Stats.Time   = TimePreset;
	Stats.bTour  = bTour;
	if (FrameIndex == 3u && SurfaceCache != nullptr)
	{
		// One line, once: proves the reflection cube the water samples really exists after a bake.
		std::printf("[FantasyScene] sky cube after frame 2: valid=%d bakes=%llu shDC=%.3f,%.3f,%.3f\n",
			SurfaceCache->GetSkyCube().IsValid() ? 1 : 0,
			static_cast<unsigned long long>(SurfaceCache->GetStats().SkyBakes),
			static_cast<double>(SurfaceCache->GetSkySh().Coefficient[0][0]),
			static_cast<double>(SurfaceCache->GetSkySh().Coefficient[0][1]),
			static_cast<double>(SurfaceCache->GetSkySh().Coefficient[0][2]));
	}
	RebuildStatusLine();
}

FFantasyCameraPose FFantasySceneModule::GetCurrentPose() const
{
	FFantasyCameraPose Pose{};
	Pose.Position    = CameraPos;
	Pose.Target      = CameraPos + CameraForward;
	Pose.FovYDegrees = FovYRadians * (180.0f / KPi);
	Pose.Name        = bFreeCamera ? std::string_view("free") : ToString(CameraPreset);
	return Pose;
}

bool FFantasySceneModule::CaptureLdrFrameToRgba8(std::uint32_t& OutWidth, std::uint32_t& OutHeight,
	std::vector<std::byte>& OutRgba8)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (!bInitialized || Rhi == nullptr || !LdrColor.IsValid())
	{
		return false;
	}

	const std::size_t FramesInFlight = (std::max)(static_cast<std::size_t>(1),
		Render->GetFramesInFlight());
	const std::size_t Slot = static_cast<std::size_t>(FrameSlot) % FramesInFlight;
	const FRHITextureHandle Texture = Render->GetRenderTargetTexture(LdrColor.Name, Slot);
	if (!Texture.IsValid())
	{
		return false;
	}

	// The renderer's present pass leaves the present source in `TransferSrc` every frame, which is
	// exactly the state `ReadbackTexture` restores, so a capture never perturbs state tracking.
	return Rhi->ReadbackTexture(Texture, OutWidth, OutHeight, OutRgba8, ERHITextureState::TransferSrc);
}

FFantasySceneStats FFantasySceneModule::GetStats() const
{
	FFantasySceneStats Result = Stats;
	if (VirtualTexture != nullptr && VirtualTexture->IsInitialized())
	{
		Result.RvtPages = static_cast<std::uint32_t>(VirtualTexture->GetStats().RvtBakedPages);
	}
	if (Driven != nullptr && Driven->IsInitialized())
	{
		std::uint32_t Visible = 0;
		if (Driven->GetGpuVisibleCount(0u, Visible))
		{
			Result.VisibleClusters = Visible;
		}
	}
	Result.Width  = Width;
	Result.Height = Height;
	return Result;
}

void FFantasySceneModule::RebuildStatusLine()
{
	char Buffer[512] = {};
	std::snprintf(Buffer, sizeof(Buffer),
		"assets=%u meshes=%u materials=%u scatter=%u clusters=%u ranges=%u visible=%u tlas=%u "
		"rvtPages=%u pass[sky=%u terrain=%u fog=%u grass=%u water=%u clouds=%u fx=%u post=%u] "
		"lut=%u froxel=%u skyBakes=%u csm=%u failures=%u",
		Stats.HeroArchetypes, Stats.BakedMeshes, Stats.MaterialSets, Stats.ScatterInstances,
		Stats.Clusters, Stats.MeshRanges, Stats.VisibleClusters, Stats.SpatialNodes, Stats.RvtPages,
		Stats.SkyPasses, Stats.TerrainPasses, Stats.FogPasses, Stats.FoliagePasses, Stats.WaterPasses,
		Stats.CloudPasses, Stats.ParticlePasses, Stats.PostPasses, Stats.LutBakes, Stats.FroxelUpdates,
		Stats.SkyBakes, Stats.CsmCascades, Stats.SetupFailures);
	StatusLine = Buffer;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Shutdown
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FFantasySceneModule::Shutdown()
{
	if (bSafetyShutdown)
	{
		return;
	}
	bSafetyShutdown = true;

	if (Rhi != nullptr)
	{
		Rhi->WaitIdle();
	}

	// ORDER: the features (which touch every service), then the services in reverse creation order,
	// then the targets, then the content, then the VFS mount.
	if (Render != nullptr)
	{
		if (SetupFeature != nullptr)
		{
			(void)Render->UnregisterFeature(SetupFeature);
		}
		if (EffectFeature != nullptr)
		{
			(void)Render->UnregisterFeature(EffectFeature);
		}
	}
	delete SetupFeature;
	SetupFeature = nullptr;
	delete EffectFeature;
	EffectFeature = nullptr;

	if (Particles != nullptr)
	{
		Particles->Shutdown();
	}
	if (Clouds != nullptr)
	{
		Clouds->Shutdown();
	}
	if (Water != nullptr)
	{
		Water->Shutdown();
	}
	if (Foliage != nullptr)
	{
		Foliage->Shutdown();
	}
	if (Atmos != nullptr)
	{
		Atmos->Shutdown();
	}
	if (SurfaceCache != nullptr)
	{
		SurfaceCache->Shutdown();
	}
	if (Voxel != nullptr)
	{
		Voxel->Shutdown();
	}
	if (Post != nullptr)
	{
		Post->Shutdown();
	}
	// The RVT is unregistered BEFORE its bake provider (owned by `Terrain`) is torn down.
	if (VirtualTexture != nullptr && RvtId.IsValid())
	{
		(void)VirtualTexture->UnregisterVirtualTexture(RvtId);
	}
	RvtId = FVirtualTextureId{};
	if (Terrain != nullptr)
	{
		Terrain->Shutdown();
	}

	DestroyTargets();
	DensityMaskBytes.clear();

	if (MaterialRegistry != nullptr)
	{
		for (const std::uint32_t Id : MaterialIds)
		{
			if (Id != KGPUDrivenInvalidMaterialId)
			{
				MaterialRegistry->UnregisterMaterial(Id);
			}
		}
	}
	MaterialIds.fill(KGPUDrivenInvalidMaterialId);

	if (MaterialBakery != nullptr)
	{
		MaterialBakery->ReleaseAllBakedTextures();
		MaterialBakery->Shutdown();
	}
	if (Driven != nullptr)
	{
		Driven->ClearMeshes();
		Driven->Shutdown();
	}

	if (Vfs != nullptr && Mount.IsValid())
	{
		(void)Vfs->Unmount(Mount);
	}
	Mount = FVFSMountHandle{};

	Assets = decltype(Assets){};
	MaterialSets.fill(FPCGMaterialSet{});
	Layout.clear();
	GpuInstances.clear();
	Emitters.clear();
	CollisionVolume = FSparseVoxelVolume{};

	bInitialized        = false;
	bSceneServicesReady = false;
	StatusLine.clear();
	Stats = FFantasySceneStats{};
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame: the `Setup` stage (physical sky + terrain into HDR A)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FFantasySetupFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.RecordSkyAndTerrain(RDG, Adv);
}

void FFantasySceneModule::RecordSkyAndTerrain(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	if (!bSceneServicesReady || Rhi == nullptr || Atmos == nullptr || Terrain == nullptr)
	{
		++Stats.SetupFailures;
		return;
	}

	// The slot the renderer is filling this frame (a capture must read the SAME slot it drew into).
	{
		const std::size_t FramesInFlight = (std::max)(static_cast<std::size_t>(1),
			Render->GetFramesInFlight());
		FrameSlot = static_cast<std::uint32_t>(Adv.Slot % FramesInFlight);
	}

	const FRDGTextureHandle Scene = RDG.ImportRenderTarget(KHdrSceneTarget);
	const FRDGTextureHandle Depth = RDG.ImportRenderTarget(KSceneDepthTarget);
	if (!Scene.IsValid() || !Depth.IsValid())
	{
		++Stats.SetupFailures;
		return;
	}

	// ── 1) The physical sky: the sky cube + the LUTs + the Froxel volume + the Reverse-Z sky draw ──
	{
		const bool bBakeSky = bBakeSkyCubeThisFrame;
		bBakeSkyCubeThisFrame = false;

		(void)RDG.AddPass("Fantasy.Sky",
			[this, Scene, Depth, bBakeSky](IRDGPassBuilder& Builder) -> FRDGExecuteFn
		{
			Builder.WriteTexture(Scene, ERHITextureState::ColorAttachment);
			Builder.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
			return [this, Scene, Depth, bBakeSky](const FRDGPassContext& Context)
			{
				IRHICommandList&      List     = Context.CommandList;
				const FRHITextureHandle Color  = Context.GetRHITexture(Scene);
				const FRHITextureHandle DstDepth = Context.GetRHITexture(Depth);
				if (!Color.IsValid() || !DstDepth.IsValid())
				{
					return;
				}

				// (a) The native TextureCube sky + its 9-coefficient L2 SH, re-baked only when the time
				//     of day changed (`SurfaceCache` records the six faces into this list).
				if (bBakeSky && SurfaceCache != nullptr)
				{
					FSurfaceCacheSkyDesc SkyDesc{};
					SkyDesc.Params       = SkyDome;
					SkyDesc.AmbientScale = 1.0f;
					FSkySh9 Sh{};
					(void)SurfaceCache->BakeSkyCubeAndSH(SkyDesc, *Rhi, List, Sh);
				}

				// (b) The three Bruneton / Hillaire LUTs (re-baked only when the sun / params changed).
				(void)Atmos->UpdatePrecomputedLuts(*Rhi, List);

				// (c) The 80x45x64 Froxel scatter + integrate.
				(void)Atmos->RenderFroxelVolume(AtmosFrame, *Rhi, List);

				// (d) The frame's ONE clear: the sky pass LOADs its pair, so the clear happens here.
				FRHIRenderingColorAttachment ClearColor{};
				ClearColor.Texture    = Color;
				ClearColor.LoadOp     = ERHILoadOp::Clear;
				ClearColor.StoreOp    = ERHIStoreOp::Store;
				ClearColor.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

				FRHIRenderingDepthAttachment ClearDepth{};
				ClearDepth.Texture    = DstDepth;
				ClearDepth.LoadOp     = ERHILoadOp::Clear;
				ClearDepth.StoreOp    = ERHIStoreOp::Store;
				ClearDepth.ClearDepth = 0.0f; // Reverse-Z: 0.0 is the FAR plane

				FRHIRenderingInfo Info{};
				Info.RenderArea       = FRHIExtent2D{ Width, Height };
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ClearColor, 1);
				Info.DepthAttachment  = &ClearDepth;
				List.BeginRendering(Info);
				List.EndRendering();

				FAtmosphereSkyPassDesc Sky{};
				Sky.Frame        = AtmosFrame;
				Sky.ColorTarget  = Color;
				Sky.DepthTarget  = DstDepth;
				Sky.ColorFormat  = ERHIFormat::R16G16B16A16_SFloat;
				Sky.Frame.ViewportWidth  = Width;
				Sky.Frame.ViewportHeight = Height;
				(void)Atmos->RecordSkyPass(*Rhi, List, Sky);
			};
		});
		++Stats.SkyPasses;
		if (bBakeSky)
		{
			++Stats.SkyBakes;
		}
	}

	// ── 2) The CDLOD terrain over the sky, into the SAME HDR pair ────────────────────────────
	(void)RDG.AddPass("Fantasy.Terrain",
		[this, Scene, Depth](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.WriteTexture(Scene, ERHITextureState::ColorAttachment);
		Builder.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Depth](const FRDGPassContext& Context)
		{
			IRHICommandList&        List     = Context.CommandList;
			const FRHITextureHandle Color    = Context.GetRHITexture(Scene);
			const FRHITextureHandle DstDepth = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid())
			{
				return;
			}

			FTerrainDrawDesc Desc{};
			Desc.ViewProj          = ViewProj;
			Desc.CameraPos         = CameraPos;
			Desc.SunDirection      = SunDirection;
			Desc.ColorTarget       = Color;
			Desc.DepthTarget       = DstDepth;
			Desc.Extent            = FRHIExtent2D{ Width, Height };
			Desc.bClearColor       = false; // the sky pass already cleared the pair
			Desc.bClearDepth       = false;
			Desc.Mode              = ETerrainShadingMode::DirectDraw;
			Desc.ColorCurrentState = ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = ERHITextureState::DepthStencilAttachment;
			(void)Terrain->RecordTerrainPass(*Rhi, List, Desc);
		};
	});
	++Stats.TerrainPasses;

	// ── 3) The RVT pages the `VirtualTexture` feature bakes this frame (a real counter) ──────
	if (VirtualTexture != nullptr && VirtualTexture->IsInitialized())
	{
		Stats.RvtPages = static_cast<std::uint32_t>(VirtualTexture->GetStats().RvtBakedPages);
	}
	if (Atmos != nullptr && Atmos->IsInitialized())
	{
		const FAtmosphereStats AtmosphereStats = Atmos->GetStats();
		Stats.LutBakes      = static_cast<std::uint32_t>(AtmosphereStats.LutUpdateBatches);
		Stats.FroxelUpdates = static_cast<std::uint32_t>(AtmosphereStats.FroxelUpdates);
	}
	Stats.CsmCascades = CsmCascadeCount;
	if (Driven != nullptr && Driven->IsInitialized())
	{
		Stats.Clusters   = static_cast<std::uint32_t>(Driven->GetInstanceCount());
		Stats.MeshRanges = static_cast<std::uint32_t>(Driven->GetMeshRangeCount());
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The frame: the `PostProcess` stage (HDR A -> HDR B -> the effect stack -> LDR)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FFantasyEffectFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.RecordEffectStack(RDG, Adv);
}

void FFantasySceneModule::RecordEffectStack(IRDGBuilder& RDG, const FFrameAdvance& /*Adv*/)
{
	if (!bSceneServicesReady || Rhi == nullptr || Atmos == nullptr)
	{
		++Stats.SetupFailures;
		return;
	}

	const FRDGTextureHandle Scene = RDG.ImportRenderTarget(KHdrSceneTarget);
	const FRDGTextureHandle Fogged = RDG.ImportRenderTarget(KHdrEffectsTarget);
	const FRDGTextureHandle Depth = RDG.ImportRenderTarget(KSceneDepthTarget);
	const FRDGTextureHandle EffectDepthHandle = RDG.ImportRenderTarget(KEffectDepthTarget);
	const FRDGTextureHandle Ldr = RDG.ImportRenderTarget(KLdrTarget);
	const FRDGTextureHandle Density = RDG.ImportRenderTarget(KGrassMaskTarget);
	if (!Scene.IsValid() || !Fogged.IsValid() || !Depth.IsValid() || !EffectDepthHandle.IsValid()
		|| !Ldr.IsValid() || !Density.IsValid())
	{
		++Stats.SetupFailures;
		return;
	}

	// ── 4) The GPU grass sea (+ wind + the interaction bend), into the REAL HDR scene and the REAL
	//       Reverse-Z scene depth, BEFORE the aerial perspective ─────────────────────────────────────
	// Two things depend on this order and neither is cosmetic:
	//   - the blades test against (and write into) the SAME `SceneDepth` the terrain, the rocks, the trunks
	//     and the buildings wrote, so a blade can never be drawn in front of a stone it stands behind;
	//   - the far meadow then walks through `Fantasy.AerialPerspective` exactly like the terrain does, so it
	//     dissolves into the same light-blue haze instead of staying a crisp green band at 110 m.
	const bool bSkipGrass = DebugSkip("MAHO_FX_NO_GRASS");
	if (!bSkipGrass)
	{
	(void)RDG.AddPass("Fantasy.Foliage",
		[this, Scene, Depth, Density](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Density, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Scene, ERHITextureState::ColorAttachment);
		Builder.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Depth, Density](const FRDGPassContext& Context)
		{
			if (Foliage == nullptr || !Foliage->IsGpuReady())
			{
				return;
			}
			const FRHITextureHandle Color    = Context.GetRHITexture(Scene);
			const FRHITextureHandle DstDepth = Context.GetRHITexture(Depth);
			const FRHITextureHandle Mask     = Context.GetRHITexture(Density);
			if (!Color.IsValid() || !DstDepth.IsValid() || !Mask.IsValid())
			{
				return;
			}

			FFoliageDrawDesc Desc{};
			Desc.ViewProj     = ViewProj;
			Desc.CameraPos    = CameraPos;
			Desc.SunDirection = SunDirection;
			// The meadow's shader outputs a display-referred colour (it clamps to [0,1] and gamma-encodes),
			// so its sun gain stays low: the HDR target must not receive a blown-out green.
			Desc.SunIntensity = 0.62f;
			Desc.TimeSeconds  = TimeSeconds;
			Desc.DeltaSeconds = DeltaSeconds;
			Desc.ColorTarget  = Color;
			Desc.DepthTarget  = DstDepth;
			Desc.Extent       = FRHIExtent2D{ Width, Height };
			Desc.bClearColor  = false; // the meadow composites over the terrain
			Desc.bClearDepth  = false; // ... and shares the terrain's hardware Reverse-Z depth
			// The terrain's OWN height map is the meadow's ground: the placement kernel and the terrain
			// surface therefore sample one identical source (no second import, no resample mismatch).
			Desc.HeightmapTexture   = Terrain->GetHeightmapTexture();
			Desc.DensityMaskTexture = Mask;
			Desc.ColorCurrentState  = ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState  = ERHITextureState::DepthStencilAttachment;
			(void)Foliage->RecordFoliagePass(*Rhi, Context.CommandList, Desc);
		};
	});
	++Stats.FoliagePasses;
	}

	// ── 5) Aerial perspective: the assembled HDR scene (terrain + landmarks + meadow) -> HDR B ─────
	// `MAHO_FX_NO_FOG` zeroes the density instead of dropping the pass, so an ablation still produces
	// the target every later stage reads.
	const bool bNoFog = DebugSkip("MAHO_FX_NO_FOG");
	(void)RDG.AddPass("Fantasy.AerialPerspective",
		[this, Scene, Fogged, Depth, bNoFog](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Scene, ERHITextureState::ShaderRead);
		Builder.ReadTexture(Depth, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, ERHITextureState::ColorAttachment);
		return [this, Scene, Fogged, Depth, bNoFog](const FRDGPassContext& Context)
		{
			const FRHITextureHandle Source = Context.GetRHITexture(Scene);
			const FRHITextureHandle Target = Context.GetRHITexture(Fogged);
			const FRHITextureHandle SrcDepth = Context.GetRHITexture(Depth);
			if (!Source.IsValid() || !Target.IsValid() || !SrcDepth.IsValid())
			{
				return;
			}
			FAtmosphereFogPassDesc Fog{};
			Fog.Frame        = AtmosFrame;
			Fog.SceneColor   = Source;
			Fog.DepthTexture = SrcDepth;
			Fog.ColorTarget  = Target;
			Fog.ColorFormat  = ERHIFormat::R16G16B16A16_SFloat;
			Fog.Frame.ViewportWidth  = Width;
			Fog.Frame.ViewportHeight = Height;
			if (bNoFog)
			{
				Fog.Frame.Fog.BaseDensity = 0.0f;
				Fog.Frame.Fog.MaxOpacity  = 0.0f;
				Fog.Frame.CascadeCount    = 0u;
			}
			(void)Atmos->RecordApplyFog(*Rhi, Context.CommandList, Fog);
		};
	});
	++Stats.FogPasses;

	// ── 6) The Gerstner lake: refraction from the unfogged scene, its own depth layer ───────
	// The mesh is ANCHORED at the valley's world origin, so the lake is a fixed piece of geography: the
	// shoreline, the wave pattern and the mesh boundary stay put while the camera flies. The fragment stage
	// discards every pixel the opaque scene already covers (`SceneDepthValue >= gl_FragCoord.z`), which is
	// what keeps the foam and the sky reflection off the dry hills.
	const bool bSkipWater = DebugSkip("MAHO_FX_NO_WATER");
	if (!bSkipWater)
	{
	(void)RDG.AddPass("Fantasy.Water",
		[this, Scene, Fogged, Depth, EffectDepthHandle](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Scene, ERHITextureState::ShaderRead);
		Builder.ReadTexture(Depth, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, ERHITextureState::ColorAttachment);
		Builder.WriteTexture(EffectDepthHandle, ERHITextureState::DepthStencilAttachment);
		return [this, Scene, Fogged, Depth, EffectDepthHandle](const FRDGPassContext& Context)
		{
			if (Water == nullptr || !Water->IsGpuReady())
			{
				return;
			}
			const FRHITextureHandle Color      = Context.GetRHITexture(Fogged);
			const FRHITextureHandle DstDepth   = Context.GetRHITexture(EffectDepthHandle);
			const FRHITextureHandle Refraction = Context.GetRHITexture(Scene);
			const FRHITextureHandle SceneDepthTexture = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid() || !Refraction.IsValid()
				|| !SceneDepthTexture.IsValid())
			{
				return;
			}

			FWaterDrawDesc Desc{};
			Desc.ViewProj     = ViewProj;
			Desc.InvViewProj  = InvViewProj;
			Desc.CameraPos    = CameraPos;
			Desc.SunDirection = SunDirection;
			Desc.TimeSeconds  = TimeSeconds;
			Desc.SunIntensity = 2.2f;
			Desc.ColorTarget  = Color;
			Desc.DepthTarget  = DstDepth;
			Desc.Extent       = FRHIExtent2D{ Width, Height };
			Desc.bClearColor  = false; // the lake is composited over the meadow
			Desc.bClearDepth  = true;
			Desc.ClearDepth   = 0.0f;
			// The lake is a 512 m patch pinned to the valley's own world origin (`KWorldSizeX/Z` is centred
			// there), NOT a patch that follows the eye: `uMeshParams.zw` carries `MeshCenterXZ` straight
			// through, so no vertex of the lake can translate with the camera.
			Desc.bAnchorMeshToWorld = true;
			Desc.MeshCenterXZ       = FVec2{ 0.0f, 0.0f };
			// The refraction source is the PRE-FOG scene buffer: sampling the fogged target this pass
			// writes into would be an attachment feedback loop.
			Desc.SceneColorTexture = Refraction;
			Desc.SceneDepthTexture = SceneDepthTexture;
			// The native TextureCube the `SurfaceCache` baked feeds the Fresnel reflection.
			Desc.SkyReflectionCube = (SurfaceCache != nullptr) ? SurfaceCache->GetSkyCube()
															  : FRHITextureHandle{};
			Desc.ShoreSdfWorldSize = 208.0f;
			Desc.ShoreSdfFoamRange = 5.0f;
			Desc.ColorCurrentState = ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = ERHITextureState::DepthStencilAttachment;
			(void)Water->RecordWaterPass(*Rhi, Context.CommandList, Desc);
		};
	});
	++Stats.WaterPasses;
	}

	// ── 7) The volumetric cloud deck, composited over the same HDR target ───────────────────
	const bool bSkipClouds = DebugSkip("MAHO_FX_NO_CLOUD");
	(void)bSkipClouds;
	if (!bSkipClouds)
	{
	(void)RDG.AddPass("Fantasy.Clouds",
		[this, Fogged, Depth](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Depth, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, ERHITextureState::ColorAttachment);
		return [this, Fogged, Depth](const FRDGPassContext& Context)
		{
			if (Clouds == nullptr || !Clouds->IsGpuReady())
			{
				return;
			}
			const FRHITextureHandle Color = Context.GetRHITexture(Fogged);
			const FRHITextureHandle SceneDepthTexture = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !SceneDepthTexture.IsValid())
			{
				return;
			}

			FCloudRenderDesc Desc{};
			Desc.ViewProj     = ViewProj;
			Desc.InvViewProj  = InvViewProj;
			Desc.PrevViewProj = PrevViewProj;
			Desc.CameraPos    = CameraPos;
			Desc.SunDirection = SunDirection;
			Desc.SunIntensity = 2.4f;
			Desc.TimeSeconds  = TimeSeconds;
			Desc.FrameIndex   = FrameIndex;
			// A static capture (the headless verification) marches every pixel; a live frame uses the
			// 4x4 Bayer temporal schedule and the history reprojection.
			Desc.bFullResolutionThisFrame = !Config.bAnimateTime;
			Desc.ColorTarget      = Color;
			Desc.SceneDepthTexture = SceneDepthTexture;
			Desc.Extent           = FRHIExtent2D{ Width, Height };
			Desc.bClearColor      = false;
			Desc.ColorCurrentState = ERHITextureState::ColorAttachment;
			Desc.ShadowCenter     = FVec2{ CameraPos.X, CameraPos.Z };
			(void)Clouds->RecordCloudPass(*Rhi, Context.CommandList, Desc);
		};
	});
	++Stats.CloudPasses;
	}

	// ── 8) The golden fireflies / petal dust, colliding with the archway's baked SDF ────────
	(void)RDG.AddPass("Fantasy.Particles",
		[this, Fogged, Depth, EffectDepthHandle](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Depth, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Fogged, ERHITextureState::ColorAttachment);
		Builder.WriteTexture(EffectDepthHandle, ERHITextureState::DepthStencilAttachment);
		return [this, Fogged, Depth, EffectDepthHandle](const FRDGPassContext& Context)
		{
			if (Particles == nullptr || !Particles->IsGpuReady() || Emitters.empty())
			{
				return;
			}
			const FRHITextureHandle Color    = Context.GetRHITexture(Fogged);
			const FRHITextureHandle DstDepth = Context.GetRHITexture(EffectDepthHandle);
			const FRHITextureHandle SceneDepthTexture = Context.GetRHITexture(Depth);
			if (!Color.IsValid() || !DstDepth.IsValid() || !SceneDepthTexture.IsValid())
			{
				return;
			}

			FParticlesFrameDesc Desc{};
			Desc.ViewProj       = ViewProj;
			Desc.CameraPos      = CameraPos;
			Desc.CameraRight    = CameraRight;
			Desc.CameraUp       = CameraUp;
			Desc.SunDirection   = SunDirection;
			Desc.SunIntensity   = 1.6f;
			Desc.TimeSeconds    = TimeSeconds;
			Desc.DeltaSeconds   = (std::max)(DeltaSeconds, 1.0f / 60.0f);
			Desc.Emitters      = std::span<const FParticleEmitterDesc>(Emitters.data(), Emitters.size());
			Desc.Sim            = ParticleSim;
			Desc.Sdf            = ParticleSdf;
			Desc.ColorTarget    = Color;
			Desc.DepthTarget    = DstDepth;
			Desc.SceneDepthTexture = SceneDepthTexture;
			Desc.Extent         = FRHIExtent2D{ Width, Height };
			Desc.bClearColor    = false;
			Desc.bClearDepth    = true;
			Desc.ClearDepth     = 0.0f;
			Desc.BlendMode      = EParticleBlendMode::Additive;
			Desc.ColorCurrentState = ERHITextureState::ColorAttachment;
			Desc.DepthCurrentState = ERHITextureState::DepthStencilAttachment;
			(void)Particles->RecordFrame(*Rhi, Context.CommandList, Desc);
		};
	});
	++Stats.ParticlePasses;

	// ── 9) HDR -> LDR: Bloom -> histogram exposure -> AgX -> grade -> FXAA ─────────────────
	// The first two frames SNAP the eye adaptation instead of easing into it: a capture run is only a
	// handful of frames long, and easing from the neutral exposure would grade an unadapted frame.
	const bool bResetExposure = (Stats.PostPasses < 2u);
	(void)RDG.AddPass("Fantasy.PostProcess",
		[this, Fogged, Ldr, bResetExposure](IRDGPassBuilder& Builder) -> FRDGExecuteFn
	{
		Builder.ReadTexture(Fogged, ERHITextureState::ShaderRead);
		Builder.WriteTexture(Ldr, ERHITextureState::ColorAttachment);
		return [this, Fogged, Ldr, bResetExposure](const FRDGPassContext& Context)
		{
			if (Post == nullptr || !Post->IsInitialized())
			{
				return;
			}
			const FRHITextureHandle Source = Context.GetRHITexture(Fogged);
			const FRHITextureHandle Target = Context.GetRHITexture(Ldr);
			if (!Source.IsValid() || !Target.IsValid())
			{
				return;
			}
			FPostProcessFrameDesc Desc{};
			Desc.SceneColor      = Source;
			Desc.LdrColor        = Target;
			Desc.LdrFormat       = ERHIFormat::R8G8B8A8_UNorm;
			Desc.Width           = Width;
			Desc.Height          = Height;
			Desc.DeltaTimeSeconds = (std::max)(DeltaSeconds, 1.0f / 60.0f);
			Desc.bResetExposure  = bResetExposure;
			(void)Post->RecordPostProcess(*Rhi, Context.CommandList, Desc);
		};
	});
	++Stats.PostPasses;

	// The finished LDR image is what the present blit and `CaptureLdrFrameToRgba8` both read.
	RDG.SetPresentSource(Ldr);
}

} // namespace Maho::Fantasy

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The anonymous plugin entry point
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief Everything this module genuinely needs to be installed BEFORE it (topological order).
constexpr const char* KFantasySceneDependencies[] = {
	"Render", "RHI", "Platform", "Log", "Config", "Name", "Paths", "VFS",
	"PCGMaterial", "PCGGeom", "PCGScatter", "NanoMesh", "SpatialAccel", "SurfaceCache",
	"VirtualTexture", "VoxelSDF", "Atmosphere", "Terrain", "Water", "Foliage", "VolumetricCloud",
	"GPUParticles", "PostProcess", "GPUDriven", nullptr,
};

} // namespace

MAHO_IMPLEMENT_MODULE(Maho::Fantasy::FFantasySceneModule, "FantasyScene", ::KFantasySceneDependencies)
