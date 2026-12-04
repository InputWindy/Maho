/// @file
/// @brief Anonymous `VoxelSDF.dll`: the pure-CPU mesh SDF baker, the two-level sparse brick volume and
///        the four-cascade toroidal 3D clipmap with its non-blocking GPU upload.
///
/// Structure (why it is shaped this way):
///   - **The CPU half installs with NO device.** `BakeMeshSdf` / `BuildSparseVolume` /
///     `SampleSparseVolume` run in a CLI / server / cook process that has no `RHI` and no asset hub; the
///     module's `Startup` therefore refuses nothing that does not exist, and `Initialize` (the GPU half)
///     is a separate, explicit step the host performs once its device is up.
///   - **The GPU half is one `IRenderFeature` at `Setup`.** The clipmap scrolling bookkeeping happens
///     before every `Scene3D` pass, so a consumer that samples the ring this frame already sees the
///     slices this frame marked. `ReleaseResources` is the renderer's own "the device is about to go
///     away" window, and it is the SAME idempotent teardown `Shutdown` performs -- that is what makes
///     "0 leaked GPU handles" true no matter which of the two runs first.
///   - **Uploads never synchronize.** A sparse volume travels into a persistently mapped `CpuToGpu`
///     staging buffer (a `memcpy`, which `IRHI` does not count) and then into the two 3D textures through
///     the caller's command list (`CopyBufferToTexture`). There is no `WaitIdle`, no transient staging
///     allocation and therefore no `GetBlockingUploadCount()` movement anywhere on this path.
///   - **Persistence is an OPTIONAL downstream, never a dependency.** `<VoxelSDF/VoxelSDFCodec.h>` gives
///     `FMeshSdfAsset` a native `.masset` codec and `Startup` publishes it into the asset Hub when -- and
///     only when -- `Asset.dll` happens to be installed (`GetAssetService()` is a null-safe registry
///     lookup, not a module dependency). `Shutdown` withdraws it in the same run so the hosted closure
///     never outlives this image.
#include "MeshSdfBaker.h"

#include <Asset/IAsset.h>

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Render/IRender.h>
#include <VoxelSDF/IVoxelSDF.h>
#include <VoxelSDF/VoxelSDFCodec.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace
{

/// @brief How many `CpuToGpu` staging buffers the upload ring owns.
///
/// A ring (not one buffer) because two uploads may be recorded into the same frame's command list: the
/// GPU reads the staging bytes at submit time, so a second upload that reused the same buffer would
/// overwrite the first one's payload before it was ever copied. Four slots cover the deepest recording
/// burst this service can produce (`FramesInFlight` is 2..4 in practice).
constexpr std::size_t KVoxelSdfStagingSlots = 4;

/// @brief Rounds `Value` UP to the next power of two (`1` -> `1`).
[[nodiscard]] std::uint32_t NextPowerOfTwo(std::uint32_t Value) noexcept
{
	std::uint32_t Result = 1u;
	while (Result < Value && Result < (1u << 30))
	{
		Result <<= 1u;
	}
	return Result;
}

class FVoxelSdfModule;

/// @brief The render-feature adapter: the clipmap ring lives in the `Setup` stage.
///
/// The stage is load-bearing rather than cosmetic: `Setup` runs before every `Scene3D` feature, so the
/// boundary slices this frame marked are already part of the ring when a pass samples it.
class FVoxelSdfFeature final : public Maho::IRenderFeature
{
public:
	explicit FVoxelSdfFeature(FVoxelSdfModule& InOwner) noexcept;

	[[nodiscard]] std::string_view GetName() const noexcept override { return "VoxelSDF.Clipmap"; }

	[[nodiscard]] Maho::ERenderFeatureStage GetStage() const noexcept override
	{
		return Maho::ERenderFeatureStage::Setup;
	}

	bool InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI) override;
	void ReleaseResources(Maho::IRHI& RHI) override;
	void SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv) override;

private:
	FVoxelSdfModule& Owner;
};

/// @brief The anonymous `VoxelSDF` module: `IModule` lifecycle plus the whole service.
class FVoxelSdfModule final
	: public Maho::IModule
	, public Maho::IVoxelSDFService
{
public:
	FVoxelSdfModule();
	~FVoxelSdfModule() override;

	FVoxelSdfModule(const FVoxelSdfModule&)            = delete;
	FVoxelSdfModule& operator=(const FVoxelSdfModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────────
	bool Startup(Maho::FModuleContext& Context) override;
	void Shutdown(Maho::FModuleContext& Context) override;

	// ── IVoxelSDFService: the CPU half ────────────────────────────────────────────────────────
	[[nodiscard]] bool BakeMeshSdf(const Maho::FMeshSdfInput& Input,
		Maho::FMeshSdfAsset& OutAsset) override;
	[[nodiscard]] bool BuildSparseVolume(const Maho::FSparseVolumeBuildDesc& Desc,
		Maho::FSparseVoxelVolume& OutVolume) override;
	[[nodiscard]] float SampleSparseVolume(const Maho::FSparseVoxelVolume& Volume,
		const Maho::FVec3& WorldPos) const override;

	// ── IVoxelSDFService: the GPU half ────────────────────────────────────────────────────────
	[[nodiscard]] bool Initialize(const Maho::FVoxelSdfConfig& Config) override;
	void               Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	[[nodiscard]] bool UploadSparseVolumeToGpu(Maho::IRHI& RHI,
		const Maho::FSparseVoxelVolume& Volume, Maho::IRHICommandList& List) override;
	[[nodiscard]] bool RegisterSdfInstance(const Maho::FSdfInstanceDesc& Desc) override;
	[[nodiscard]] std::uint32_t UpdateClipmapCenter(const Maho::FVec3& CameraWorldPos) override;

	[[nodiscard]] Maho::FRHITextureHandle GetIndirectionTexture() const noexcept override
	{
		return IndirectionTexture;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetBrickPoolTexture() const noexcept override
	{
		return BrickPoolTexture;
	}
	[[nodiscard]] Maho::FRHITextureHandle GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept override;
	[[nodiscard]] bool GetClipmapCascade(std::uint32_t CascadeIndex,
		Maho::FVoxelClipmapCascade& OutCascade) const noexcept override;

	[[nodiscard]] Maho::FVoxelSdfStats GetStats() const noexcept override { return Stats; }
	[[nodiscard]] Maho::FVoxelSdfConfig GetConfig() const noexcept override { return Config; }

	/// @brief The SAME teardown the feature performs; idempotent and safe to call at any time.
	void ReleaseGpuResources(Maho::IRHI& InRHI);

private:
	/// @brief Clamps `Config` into every documented hardware / format bound.
	void NormalizeConfig(const Maho::FVoxelSdfConfig& InConfig);

	/// @brief Creates (or re-creates) every 3D texture + staging buffer the current `Config` needs.
	[[nodiscard]] bool EnsureGpuResources();

	/// @brief Re-probes `GetRHI()` / `GetRenderService()` and registers the feature when one appears.
	///
	/// Called from BOTH `Startup` and `Initialize` on purpose: `FModuleManager::InstallBatch`
	/// topologically sorts by each module's DECLARED dependencies, and this module declares none (it must
	/// install in a process with no device at all). Its install position relative to `RHI` / `Render` is
	/// therefore not something it may assume -- and in every real host the DEVICE is created after the
	/// module batch anyway. Resolving lazily makes the service correct in both cases instead of silently
	/// starting with two null pointers.
	void RebindOptionalServices();

	/// @brief Expands the compact CPU pool into the dense, `(Brick.xyz * 8)`-addressable GPU image.
	void BuildDenseUploadImages(const Maho::FSparseVoxelVolume& Volume,
		std::vector<std::uint32_t>& OutIndirection, std::vector<std::uint8_t>& OutPool) const;

	/// @brief The bytes one staging slot must hold (`L1 u32 table` + `L2 R8 pool`).
	[[nodiscard]] std::uint64_t GetStagingBytes() const noexcept;

	// ── State ─────────────────────────────────────────────────────────────────────────────────
	Maho::IRHI*                  RHI    = nullptr;
	Maho::IRenderService*        Render = nullptr;
	Maho::FVoxelSdfConfig        Config{};
	bool                         bInitialized      = false;
	bool                         bFeatureRegistered = false;
	bool                         bCodecRegistered   = false;

	Maho::FRHITextureHandle IndirectionTexture{};
	Maho::FRHITextureHandle BrickPoolTexture{};
	std::array<Maho::FRHITextureHandle, Maho::KVoxelSdfClipmapCascades> ClipmapTextures{};
	std::vector<Maho::FRHIBufferHandle> StagingBuffers;
	std::size_t                         StagingCursor = 0;

	std::array<Maho::FVoxelClipmapCascade, Maho::KVoxelSdfClipmapCascades> Cascades{};
	std::array<bool, Maho::KVoxelSdfClipmapCascades>                       CascadePlaced{};

	std::vector<Maho::FSdfInstanceDesc> Instances;
	Maho::FVoxelSdfStats                Stats{};

	/// @brief Reused dense upload scratch (never grows in steady state, so an upload allocates nothing).
	mutable std::vector<std::uint32_t> IndirectionScratch;
	mutable std::vector<std::uint8_t>  PoolScratch;

	FVoxelSdfFeature Feature;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The feature adapter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FVoxelSdfFeature::FVoxelSdfFeature(FVoxelSdfModule& InOwner) noexcept
	: Owner(InOwner)
{
}

bool FVoxelSdfFeature::InitializeResources(Maho::IRenderService& Render, Maho::IRHI& RHI)
{
	// The module owns every GPU object and creates them in `Initialize` (the caller decides the brick
	// budget and the cascade count), so the feature itself has nothing to allocate here.
	(void)Render;
	(void)RHI;
	return true;
}

void FVoxelSdfFeature::ReleaseResources(Maho::IRHI& RHI)
{
	// Idempotent: the renderer calls this BEFORE the device goes away, which is the only window in which
	// the 3D textures and the staging ring can be destroyed without leaking a GPU handle.
	Owner.ReleaseGpuResources(RHI);
}

void FVoxelSdfFeature::SetupPasses(Maho::IRDGBuilder& RDG, const Maho::FFrameAdvance& Adv)
{
	// The clipmap has no baked GPU work of its own in this slice (the ring is advanced by the host's
	// `UpdateClipmapCenter`, which is a CPU bookkeeping step), so the pass contributes no commands.
	// Keeping the registration is what makes the ordering property real: any pass that samples
	// `GetClipmapTexture()` sits in `Scene3D` and is therefore ordered AFTER this `Setup` feature.
	(void)RDG;
	(void)Adv;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

FVoxelSdfModule::FVoxelSdfModule()
	: Feature(*this)
{
	Instances.reserve(Maho::KVoxelSdfMaxInstances);
	StagingBuffers.reserve(KVoxelSdfStagingSlots);
}

FVoxelSdfModule::~FVoxelSdfModule() = default;

bool FVoxelSdfModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetVoxelSDF() != nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "an IVoxelSDFService is already registered; refusing a second instance");
		return false;
	}

	// The device / renderer are OPTIONAL: a CLI or server process installs this DLL and drives the whole
	// CPU surface (`BakeMeshSdf` / `BuildSparseVolume` / `SampleSparseVolume`) with no GPU at all.
	RebindOptionalServices();

	if (!Context.Services.Register<Maho::IVoxelSDFService>(static_cast<Maho::IVoxelSDFService*>(this)))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the IVoxelSDFService slot was rejected by the service registry");
		return false;
	}

	// ── The OPTIONAL Hub registration ─────────────────────────────────────────────────────────
	//
	// `GetAssetService()` answers `nullptr` in a process that installed no `Asset.dll`, and this module
	// deliberately does not declare `"Asset"` as a dependency. When the Hub IS there, publishing the
	// codec is what makes a `.masset` loadable BY TYPE NAME -- the only thing a dependency-closure
	// `RequestLoadAsync` has -- so a guid-addressed streaming load can materialize an `FMeshSdfAsset`
	// without any call site naming the C++ type. The lambda `RegisterAssetType<T>` builds lives in THIS
	// image, which is exactly why `Shutdown` must withdraw it before the module unloads.
	bCodecRegistered = false;
	if (Maho::IAssetService* Asset = Maho::GetAssetService())
	{
		bCodecRegistered = Asset->RegisterAssetType<Maho::FMeshSdfAsset>();
	}

	MAHO_LOG_INFO("VoxelSDF",
		"installed (2-level sparse bricks: {}^3 usable + 1-texel border = 8^3 physical; exact CPU mesh SDF; "
		"4-cascade toroidal clipmap); '{}' codec {}; clipmap feature {}",
		Maho::KVoxelBrickUsable, Maho::TAssetCodec<Maho::FMeshSdfAsset>::KTypeName,
		bCodecRegistered ? "registered with the asset hub" : "not registered (no asset hub installed)",
		bFeatureRegistered ? "registered (Setup stage)" : "not registered (no renderer installed)");
	return true;
}

void FVoxelSdfModule::RebindOptionalServices()
{
	if (RHI == nullptr)
	{
		RHI = Maho::GetRHI();
	}
	if (Render == nullptr)
	{
		Render = Maho::GetRenderService();
	}
	// The clipmap feature is only registered when a renderer really exists (its `Setup` stage ordering is
	// meaningless without one, and a CLI process must stay install-clean).
	if (!bFeatureRegistered && Render != nullptr)
	{
		bFeatureRegistered = Render->RegisterFeature(&Feature);
		if (!bFeatureRegistered)
		{
			MAHO_LOG_ERROR("VoxelSDF", "RegisterFeature('{}') was rejected", Feature.GetName());
		}
	}
}

void FVoxelSdfModule::Shutdown(Maho::FModuleContext& Context)
{
	// ORDER: the GPU objects, then the two hosted registrations (the feature reaches back into this
	// module, the codec into this image), then the service slot itself.
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}

	if (bFeatureRegistered)
	{
		if (Maho::IRenderService* RenderService = Maho::GetRenderService())
		{
			(void)RenderService->UnregisterFeature(&Feature);
		}
		bFeatureRegistered = false;
	}

	if (bCodecRegistered)
	{
		if (Maho::IAssetService* Asset = Maho::GetAssetService())
		{
			(void)Asset->UnregisterAssetType(Maho::TAssetCodec<Maho::FMeshSdfAsset>::KTypeName);
		}
		bCodecRegistered = false;
	}

	(void)Context.Services.Unregister<Maho::IVoxelSDFService>(static_cast<Maho::IVoxelSDFService*>(this));
	MAHO_LOG_INFO("VoxelSDF", "shut down (every 3D texture and staging buffer released)");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU half
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVoxelSdfModule::BakeMeshSdf(const Maho::FMeshSdfInput& Input, Maho::FMeshSdfAsset& OutAsset)
{
	const bool bBaked = Maho::VoxelSdfDetail::FMeshSdfBaker::Bake(Input, OutAsset);
	if (!bBaked)
	{
		MAHO_LOG_ERROR("VoxelSDF", "the mesh SDF bake was refused ({} positions / {} indices)",
			Input.Positions.size(), Input.Indices.size());
		return false;
	}
	MAHO_LOG_INFO("VoxelSDF", "baked '{}': {}^3 voxels, range +/-{:.4f} m, AABB [{:.3f},{:.3f}]",
		(Input.DebugName != nullptr) ? Input.DebugName : "mesh", OutAsset.ResolutionX,
		OutAsset.MaxDistance, OutAsset.BoundsMin.X, OutAsset.BoundsMax.X);
	return true;
}

bool FVoxelSdfModule::BuildSparseVolume(const Maho::FSparseVolumeBuildDesc& Desc,
	Maho::FSparseVoxelVolume& OutVolume)
{
	OutVolume = Maho::FSparseVoxelVolume{};
	if (Desc.Sampler == nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume needs a sampler (a plain function pointer)");
		return false;
	}
	if (Desc.GridDimX == 0u || Desc.GridDimY == 0u || Desc.GridDimZ == 0u || !(Desc.VoxelSize > 0.0f)
		|| !(Desc.MaxDistance > 0.0f))
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume refused a degenerate grid / range");
		return false;
	}

	OutVolume.WorldOrigin = Desc.WorldOrigin;
	OutVolume.VoxelSize   = Desc.VoxelSize;
	OutVolume.MaxDistance = Desc.MaxDistance;
	OutVolume.GridDimX    = Desc.GridDimX;
	OutVolume.GridDimY    = Desc.GridDimY;
	OutVolume.GridDimZ    = Desc.GridDimZ;

	const std::uint32_t Usable = Maho::KVoxelBrickUsable;
	OutVolume.BricksX = (Desc.GridDimX + Usable - 1u) / Usable;
	OutVolume.BricksY = (Desc.GridDimY + Usable - 1u) / Usable;
	OutVolume.BricksZ = (Desc.GridDimZ + Usable - 1u) / Usable;
	if (OutVolume.BricksX > Maho::KVoxelBrickCoordMax || OutVolume.BricksY > Maho::KVoxelBrickCoordMax
		|| OutVolume.BricksZ > Maho::KVoxelBrickCoordMax)
	{
		MAHO_LOG_ERROR("VoxelSDF", "BuildSparseVolume refused a grid that exceeds the 10-bit brick field");
		OutVolume = Maho::FSparseVoxelVolume{};
		return false;
	}
	OutVolume.Reset();

	// One reusable 8^3 block per brick: sampled ONCE, classified from the SAME bytes that are stored, so
	// classification and content can never disagree.
	constexpr std::uint32_t KPhysical = Maho::KVoxelBrickPhysical;
	std::array<std::uint8_t, Maho::KVoxelBrickTexels> Block{};

	for (std::uint32_t BrickZ = 0; BrickZ < OutVolume.BricksZ; ++BrickZ)
	{
		for (std::uint32_t BrickY = 0; BrickY < OutVolume.BricksY; ++BrickY)
		{
			for (std::uint32_t BrickX = 0; BrickX < OutVolume.BricksX; ++BrickX)
			{
				bool bAllEmpty = true;
				bool bAllSolid = true;
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					// Physical texel `t` is the CENTRE of world voxel `Brick * 6 + t - 1`: texels 1..6 are
					// the six usable voxels and the two borders duplicate the ADJACENT brick's edge
					// voxel (texel 0 == the previous brick's last usable voxel, texel 7 == the next
					// brick's first), which is what makes a trilinear fetch seamless across the seam.
					const std::int32_t VoxelZ = static_cast<std::int32_t>(BrickZ * Usable)
						+ static_cast<std::int32_t>(PhysicalZ) - static_cast<std::int32_t>(
							Maho::KVoxelBrickBorder);
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						const std::int32_t VoxelY = static_cast<std::int32_t>(BrickY * Usable)
							+ static_cast<std::int32_t>(PhysicalY) - static_cast<std::int32_t>(
								Maho::KVoxelBrickBorder);
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							const std::int32_t VoxelX = static_cast<std::int32_t>(BrickX * Usable)
								+ static_cast<std::int32_t>(PhysicalX) - static_cast<std::int32_t>(
									Maho::KVoxelBrickBorder);
							const Maho::FVec3 WorldPos{
								Desc.WorldOrigin.X + (static_cast<float>(VoxelX) + 0.5f) * Desc.VoxelSize,
								Desc.WorldOrigin.Y + (static_cast<float>(VoxelY) + 0.5f) * Desc.VoxelSize,
								Desc.WorldOrigin.Z + (static_cast<float>(VoxelZ) + 0.5f) * Desc.VoxelSize };
							const float Distance = Desc.Sampler(WorldPos, Desc.UserData);
							const std::uint8_t Byte =
								Maho::QuantizeVoxelSdfDistance(Distance, Desc.MaxDistance);
							const std::uint32_t Texel =
								(PhysicalZ * KPhysical + PhysicalY) * KPhysical + PhysicalX;
							Block[Texel] = Byte;
							// `255` is exactly `+MaxDistance` and `0` is exactly `-MaxDistance`, so an
							// extreme block provably needs no level-2 storage: a trilinear interpolation
							// of values that are ALL >= MaxDistance is still >= MaxDistance, which is what
							// makes the short-circuit CONSERVATIVE (a trace can never step past a surface).
							bAllEmpty = bAllEmpty && (Byte == 255u);
							bAllSolid = bAllSolid && (Byte == 0u);
						}
					}
				}

				if (bAllEmpty)
				{
					(void)OutVolume.FreeBrick(BrickX, BrickY, BrickZ, Maho::EVoxelBrickState::Empty);
					continue;
				}
				if (bAllSolid)
				{
					(void)OutVolume.FreeBrick(BrickX, BrickY, BrickZ, Maho::EVoxelBrickState::Solid);
					continue;
				}
				if (!OutVolume.AllocateBrick(BrickX, BrickY, BrickZ))
				{
					OutVolume = Maho::FSparseVoxelVolume{};
					return false;
				}
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							const std::uint32_t Texel =
								(PhysicalZ * KPhysical + PhysicalY) * KPhysical + PhysicalX;
							(void)OutVolume.SetBrickTexel(BrickX, BrickY, BrickZ, PhysicalX, PhysicalY,
								PhysicalZ, Block[Texel]);
						}
					}
				}
			}
		}
	}

	if (!OutVolume.IsValid())
	{
		OutVolume = Maho::FSparseVoxelVolume{};
		return false;
	}

	const Maho::FSparseVoxelVolumeStats Built = OutVolume.ComputeStats();
	MAHO_LOG_INFO("VoxelSDF",
		"sparse volume {}x{}x{} voxels: {} bricks ({} empty / {} solid / {} allocated), {:.1f}x compression",
		Desc.GridDimX, Desc.GridDimY, Desc.GridDimZ, Built.TotalIndirectionCells, Built.EmptyCells,
		Built.SolidCells, Built.AllocatedBricks, static_cast<double>(Built.CompressionRatio));
	return true;
}

float FVoxelSdfModule::SampleSparseVolume(const Maho::FSparseVoxelVolume& Volume,
	const Maho::FVec3& WorldPos) const
{
	return Volume.SampleTrilinear(WorldPos);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVoxelSdfModule::NormalizeConfig(const Maho::FVoxelSdfConfig& InConfig)
{
	Config = InConfig;
	// The level-1 field is 10-bit per axis, and the level-2 address is `Brick * 8`, so a 64-brick axis is
	// a 512-texel pool axis -- the largest 3D texture a Mobile-tier device is guaranteed to accept.
	Config.BricksX = (std::max)(1u, (std::min)(InConfig.BricksX, 64u));
	Config.BricksY = (std::max)(1u, (std::min)(InConfig.BricksY, 64u));
	Config.BricksZ = (std::max)(1u, (std::min)(InConfig.BricksZ, 64u));
	Config.VoxelSize   = (InConfig.VoxelSize > 0.0f) ? InConfig.VoxelSize : 0.25f;
	Config.MaxDistance = (InConfig.MaxDistance > 0.0f) ? InConfig.MaxDistance : 1.0f;
	Config.ClipmapCascadeCount = (std::max)(1u,
		(std::min)(InConfig.ClipmapCascadeCount, Maho::KVoxelSdfClipmapCascades));
	// A toroidal ring is addressed modulo its resolution, so the resolution must be a power of two: that
	// is what keeps the wrap a mask instead of a division AND what keeps the seam texel-aligned.
	Config.ClipmapResolution = NextPowerOfTwo((std::max)(8u, (std::min)(InConfig.ClipmapResolution, 128u)));

	float PreviousRadius = 0.0f;
	for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapCascades; ++Cascade)
	{
		float Radius = (InConfig.ClipmapRadius[Cascade] > 0.0f) ? InConfig.ClipmapRadius[Cascade]
															   : (16.0f * static_cast<float>(
																	 1u << (2u * Cascade)));
		// Strictly increasing: a nested clipmap whose outer ring were not larger would cover nothing new.
		Radius = (std::max)(Radius, PreviousRadius * 1.5f + 1.0f);
		Config.ClipmapRadius[Cascade] = Radius;
		PreviousRadius                = Radius;
	}
}

std::uint64_t FVoxelSdfModule::GetStagingBytes() const noexcept
{
	const std::uint64_t IndirectionBytes = static_cast<std::uint64_t>(Config.BricksX) * Config.BricksY
		* Config.BricksZ * sizeof(std::uint32_t);
	const std::uint64_t PoolBytes = static_cast<std::uint64_t>(Config.BricksX * Maho::KVoxelBrickPhysical)
		* (Config.BricksY * Maho::KVoxelBrickPhysical) * (Config.BricksZ * Maho::KVoxelBrickPhysical);
	return IndirectionBytes + PoolBytes;
}

bool FVoxelSdfModule::EnsureGpuResources()
{
	if (RHI == nullptr)
	{
		return false;
	}

	if (!IndirectionTexture.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Config.BricksX;
		Desc.Height    = Config.BricksY;
		Desc.Depth     = Config.BricksZ;
		Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
		Desc.Format    = Maho::ERHIFormat::R32_UInt;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "VoxelSDF.Indirection";
		IndirectionTexture = RHI->CreateTexture(Desc);
		if (!IndirectionTexture.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the L1 indirection 3D texture creation failed");
			return false;
		}
	}

	if (!BrickPoolTexture.IsValid())
	{
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Config.BricksX * Maho::KVoxelBrickPhysical;
		Desc.Height    = Config.BricksY * Maho::KVoxelBrickPhysical;
		Desc.Depth     = Config.BricksZ * Maho::KVoxelBrickPhysical;
		Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
		Desc.Format    = Maho::ERHIFormat::R8_UNorm;
		// `Storage` is the usage a future GPU bake / edit pass needs; `TransferDst` what the non-blocking
		// upload needs; `Sampled` what every consumer needs. One texture, three mechanisms.
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
			| Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "VoxelSDF.BrickPool";
		BrickPoolTexture = RHI->CreateTexture(Desc);
		if (!BrickPoolTexture.IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "the L2 brick-pool 3D texture creation failed");
			return false;
		}
	}

	for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
	{
		if (ClipmapTextures[Cascade].IsValid())
		{
			continue;
		}
		Maho::FRHITextureDesc Desc{};
		Desc.Width     = Config.ClipmapResolution;
		Desc.Height    = Config.ClipmapResolution;
		Desc.Depth     = Config.ClipmapResolution;
		Desc.Dimension = Maho::ERHITextureDimension::Texture3D;
		Desc.Format    = Maho::ERHIFormat::R8_UNorm;
		Desc.Usage     = Maho::ERHITextureUsage::Sampled | Maho::ERHITextureUsage::Storage
			| Maho::ERHITextureUsage::TransferDst;
		Desc.DebugName = "VoxelSDF.Clipmap";
		ClipmapTextures[Cascade] = RHI->CreateTexture(Desc);
		if (!ClipmapTextures[Cascade].IsValid())
		{
			MAHO_LOG_ERROR("VoxelSDF", "clipmap cascade {} creation failed", Cascade);
			return false;
		}
	}

	if (StagingBuffers.empty())
	{
		const std::uint64_t StagingBytes = GetStagingBytes();
		for (std::size_t Slot = 0; Slot < KVoxelSdfStagingSlots; ++Slot)
		{
			Maho::FRHIBufferDesc Desc{};
			Desc.SizeBytes = StagingBytes;
			Desc.Usage     = Maho::ERHIBufferUsage::TransferSrc;
			// PERSISTENTLY MAPPED: writing a volume into staging is a `memcpy` + flush, never a staged
			// upload, so a streaming frame never increments `GetBlockingUploadCount()`.
			Desc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "VoxelSDF.Staging";
			StagingBuffers.push_back(RHI->CreateBuffer(Desc));
			if (!StagingBuffers.back().IsValid())
			{
				MAHO_LOG_ERROR("VoxelSDF", "staging buffer {} creation failed", Slot);
				return false;
			}
		}
	}
	return true;
}

bool FVoxelSdfModule::Initialize(const Maho::FVoxelSdfConfig& InConfig)
{
	if (bInitialized)
	{
		return true;
	}
	// The host creates its DEVICE after the module batch is installed, so this is where an `IRHI` /
	// `IRenderService` that appeared in the meantime is picked up.
	RebindOptionalServices();
	if (RHI == nullptr)
	{
		MAHO_LOG_ERROR("VoxelSDF", "Initialize needs an IRHI (the CPU surface is available without one)");
		return false;
	}

	NormalizeConfig(InConfig);
	Instances.clear();
	Stats = Maho::FVoxelSdfStats{};
	StagingCursor = 0;

	const std::uint32_t Resolution = Config.ClipmapResolution;
	for (std::uint32_t Cascade = 0; Cascade < Maho::KVoxelSdfClipmapCascades; ++Cascade)
	{
		Maho::FVoxelClipmapCascade& Info = Cascades[Cascade];
		Info = Maho::FVoxelClipmapCascade{};
		Info.Radius    = Config.ClipmapRadius[Cascade];
		Info.VoxelSize = (2.0f * Info.Radius) / static_cast<float>(Resolution);
		Info.Origin    = Maho::FVec3{};
		Info.OriginVoxels[0] = 0;
		Info.OriginVoxels[1] = 0;
		Info.OriginVoxels[2] = 0;
		CascadePlaced[Cascade] = false;
	}

	if (!EnsureGpuResources())
	{
		ReleaseGpuResources(*RHI);
		return false;
	}

	Stats.ClipmapCascadeCount = Config.ClipmapCascadeCount;
	Stats.GpuIndirectionTexels = static_cast<std::uint64_t>(Config.BricksX) * Config.BricksY * Config.BricksZ;
	Stats.GpuPoolTexels = static_cast<std::uint64_t>(Config.BricksX * Maho::KVoxelBrickPhysical)
		* (Config.BricksY * Maho::KVoxelBrickPhysical) * (Config.BricksZ * Maho::KVoxelBrickPhysical);
	Stats.GpuClipmapTexels = static_cast<std::uint64_t>(Config.ClipmapCascadeCount) * Resolution
		* Resolution * Resolution;

	bInitialized = true;
	MAHO_LOG_INFO("VoxelSDF",
		"GPU initialized: L1 {}x{}x{} R32_UInt, L2 {}^3 R8_UNorm, {} clipmap cascade(s) of {}^3 R8_UNorm",
		Config.BricksX, Config.BricksY, Config.BricksZ, Config.BricksX * Maho::KVoxelBrickPhysical,
		Config.ClipmapCascadeCount, Resolution);
	return true;
}

void FVoxelSdfModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	bInitialized = false;
}

bool FVoxelSdfModule::IsInitialized() const noexcept
{
	return bInitialized;
}

void FVoxelSdfModule::ReleaseGpuResources(Maho::IRHI& InRHI)
{
	// IDEMPOTENT: every handle is checked, destroyed once and cleared, so the renderer's
	// `ReleaseResources` and this module's `Shutdown` can both call it in either order.
	if (IndirectionTexture.IsValid())
	{
		InRHI.DestroyTexture(IndirectionTexture);
	}
	IndirectionTexture = {};
	if (BrickPoolTexture.IsValid())
	{
		InRHI.DestroyTexture(BrickPoolTexture);
	}
	BrickPoolTexture = {};
	for (Maho::FRHITextureHandle& Clipmap : ClipmapTextures)
	{
		if (Clipmap.IsValid())
		{
			InRHI.DestroyTexture(Clipmap);
		}
		Clipmap = {};
	}
	for (Maho::FRHIBufferHandle& Staging : StagingBuffers)
	{
		if (Staging.IsValid())
		{
			InRHI.DestroyBuffer(Staging);
		}
		Staging = {};
	}
	StagingBuffers.clear();
	StagingCursor = 0;
	Instances.clear();
	IndirectionScratch.clear();
	IndirectionScratch.shrink_to_fit();
	PoolScratch.clear();
	PoolScratch.shrink_to_fit();
	Stats = Maho::FVoxelSdfStats{};
	bInitialized = false;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU sparse volume upload (non-blocking)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void FVoxelSdfModule::BuildDenseUploadImages(const Maho::FSparseVoxelVolume& Volume,
	std::vector<std::uint32_t>& OutIndirection, std::vector<std::uint8_t>& OutPool) const
{
	const std::uint32_t BricksX = Config.BricksX;
	const std::uint32_t BricksY = Config.BricksY;
	const std::uint32_t BricksZ = Config.BricksZ;
	constexpr std::uint32_t KPhysical = Maho::KVoxelBrickPhysical;
	const std::uint32_t PoolX = BricksX * KPhysical;
	const std::uint32_t PoolY = BricksY * KPhysical;

	OutIndirection.assign(static_cast<std::size_t>(BricksX) * BricksY * BricksZ, 0u);
	OutPool.assign(static_cast<std::size_t>(PoolX) * PoolY * (BricksZ * KPhysical), std::uint8_t{ 0 });

	for (std::uint32_t BrickZ = 0; BrickZ < BricksZ; ++BrickZ)
	{
		for (std::uint32_t BrickY = 0; BrickY < BricksY; ++BrickY)
		{
			for (std::uint32_t BrickX = 0; BrickX < BricksX; ++BrickX)
			{
				const std::uint32_t Index = (BrickZ * BricksY + BrickY) * BricksX + BrickX;
				const bool          bInside = BrickX < Volume.BricksX && BrickY < Volume.BricksY
					&& BrickZ < Volume.BricksZ;
				if (!bInside)
				{
					// A cell outside the source volume stays `Empty` (0): it decodes to `+MaxDistance`,
					// i.e. "no surface here", never to a garbage byte from an uninitialised pool.
					OutIndirection[Index] = 0u;
					continue;
				}
				const std::uint32_t SourceIndex =
					(BrickZ * Volume.BricksY + BrickY) * Volume.BricksX + BrickX;
				const std::uint32_t Entry = Volume.Indirection[SourceIndex];
				OutIndirection[Index]     = Entry;
				if (Maho::GetVoxelBrickState(Entry) != Maho::EVoxelBrickState::Allocated)
				{
					continue;
				}
				const std::uint32_t Slot = Volume.BrickPoolIndex[SourceIndex];
				if (Slot == Maho::FSparseVoxelVolume::KInvalidPoolSlot)
				{
					continue;
				}
				const std::uint8_t* BlockBytes = Volume.BrickPool.data()
					+ static_cast<std::size_t>(Slot) * Maho::KVoxelBrickTexels;
				for (std::uint32_t PhysicalZ = 0; PhysicalZ < KPhysical; ++PhysicalZ)
				{
					for (std::uint32_t PhysicalY = 0; PhysicalY < KPhysical; ++PhysicalY)
					{
						// The dense pool address is `(Brick.xyz * 8)`: the SAME coordinate the level-1
						// entry carries, which is why the shader needs no second indirection level.
						const std::size_t DestinationRow =
							(static_cast<std::size_t>(BrickZ * KPhysical + PhysicalZ) * PoolY
								+ (BrickY * KPhysical + PhysicalY))
							* PoolX
							+ BrickX * KPhysical;
						const std::size_t SourceRow =
							(static_cast<std::size_t>(PhysicalZ) * KPhysical + PhysicalY) * KPhysical;
						for (std::uint32_t PhysicalX = 0; PhysicalX < KPhysical; ++PhysicalX)
						{
							OutPool[DestinationRow + PhysicalX] = BlockBytes[SourceRow + PhysicalX];
						}
					}
				}
			}
		}
	}
}

bool FVoxelSdfModule::UploadSparseVolumeToGpu(Maho::IRHI& Rhi, const Maho::FSparseVoxelVolume& Volume,
	Maho::IRHICommandList& List)
{
	if (!bInitialized || !IndirectionTexture.IsValid() || !BrickPoolTexture.IsValid()
		|| StagingBuffers.empty())
	{
		MAHO_LOG_ERROR("VoxelSDF", "UploadSparseVolumeToGpu before Initialize");
		return false;
	}
	if (!Volume.IsValid() || Volume.BricksX > Config.BricksX || Volume.BricksY > Config.BricksY
		|| Volume.BricksZ > Config.BricksZ)
	{
		MAHO_LOG_ERROR("VoxelSDF",
			"the volume's {}x{}x{} bricks do not fit the configured {}x{}x{} budget", Volume.BricksX,
			Volume.BricksY, Volume.BricksZ, Config.BricksX, Config.BricksY, Config.BricksZ);
		return false;
	}

	BuildDenseUploadImages(Volume, IndirectionScratch, PoolScratch);
	const std::uint64_t IndirectionBytes =
		static_cast<std::uint64_t>(IndirectionScratch.size()) * sizeof(std::uint32_t);
	const std::uint64_t PoolBytes = static_cast<std::uint64_t>(PoolScratch.size());

	Maho::FRHIBufferHandle Staging = StagingBuffers[StagingCursor % StagingBuffers.size()];
	++StagingCursor;
	if (!Staging.IsValid())
	{
		return false;
	}

	// A persistently mapped memcpy -- NOT a blocking upload, and never counted as one.
	if (!Rhi.UploadBuffer(Staging,
			std::as_bytes(std::span<const std::uint32_t>(IndirectionScratch.data(),
				IndirectionScratch.size())),
			0u))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the L1 staging write failed");
		return false;
	}
	if (!PoolScratch.empty()
		&& !Rhi.UploadBuffer(Staging,
			std::as_bytes(std::span<const std::uint8_t>(PoolScratch.data(), PoolScratch.size())),
			IndirectionBytes))
	{
		MAHO_LOG_ERROR("VoxelSDF", "the L2 staging write failed");
		return false;
	}

	const Maho::FRHITextureCopyRegion WholeMip{}; // `{0,0,0}` == the FULL mip of a 3D texture

	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferDst);
	List.CopyBufferToTexture(Staging, IndirectionTexture, WholeMip, 0u);
	List.TransitionTexture(IndirectionTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);

	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::Undefined,
		Maho::ERHITextureState::TransferDst);
	List.CopyBufferToTexture(Staging, BrickPoolTexture, WholeMip, IndirectionBytes);
	List.TransitionTexture(BrickPoolTexture, Maho::ERHITextureState::TransferDst,
		Maho::ERHITextureState::ShaderRead);

	++Stats.UploadCount;
	const Maho::FSparseVoxelVolumeStats Built = Volume.ComputeStats();
	Stats.AllocatedBricks       = Built.AllocatedBricks;
	Stats.EmptyCells            = Built.EmptyCells;
	Stats.SolidCells            = Built.SolidCells;
	Stats.TotalIndirectionCells = Built.TotalIndirectionCells;
	(void)PoolBytes;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Instances + the toroidal clipmap ring
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FVoxelSdfModule::RegisterSdfInstance(const Maho::FSdfInstanceDesc& Desc)
{
	if (Instances.size() >= Maho::KVoxelSdfMaxInstances)
	{
		MAHO_LOG_ERROR("VoxelSDF", "the SDF instance budget ({} entries) is exhausted",
			Maho::KVoxelSdfMaxInstances);
		return false;
	}
	if (!(Desc.LocalBoundsMax.X > Desc.LocalBoundsMin.X) || !(Desc.LocalBoundsMax.Y > Desc.LocalBoundsMin.Y)
		|| !(Desc.LocalBoundsMax.Z > Desc.LocalBoundsMin.Z) || Desc.MaxDrawDistance < 0.0f)
	{
		return false;
	}
	Instances.push_back(Desc);
	Stats.InstanceCount = Instances.size();
	return true;
}

std::uint32_t FVoxelSdfModule::UpdateClipmapCenter(const Maho::FVec3& CameraWorldPos)
{
	if (!bInitialized)
	{
		return 0u;
	}

	const std::int32_t Resolution = static_cast<std::int32_t>(Config.ClipmapResolution);
	std::uint32_t      DirtySlices = 0u;

	for (std::uint32_t Cascade = 0; Cascade < Config.ClipmapCascadeCount; ++Cascade)
	{
		Maho::FVoxelClipmapCascade& Info = Cascades[Cascade];
		if (!(Info.VoxelSize > 0.0f))
		{
			continue;
		}

		// The ring is moved in WHOLE VOXEL units: `Desired` is the absolute voxel index the ring's texel
		// `0` must sit on, so a sub-voxel camera move changes nothing (which is exactly why a clipmap does
		// not shimmer, and why the dirty count stays at zero for a stationary camera).
		std::int32_t Desired[3] = { 0, 0, 0 };
		Desired[0] = static_cast<std::int32_t>(
			std::floor(CameraWorldPos.X / Info.VoxelSize)) - Resolution / 2;
		Desired[1] = static_cast<std::int32_t>(
			std::floor(CameraWorldPos.Y / Info.VoxelSize)) - Resolution / 2;
		Desired[2] = static_cast<std::int32_t>(
			std::floor(CameraWorldPos.Z / Info.VoxelSize)) - Resolution / 2;

		if (!CascadePlaced[Cascade])
		{
			// The FIRST placement has no previous ring to preserve, so it is an initial bake rather than a
			// scroll: it is counted in `ClipmapUpdates` but contributes no boundary slices.
			Info.OriginVoxels[0] = Desired[0];
			Info.OriginVoxels[1] = Desired[1];
			Info.OriginVoxels[2] = Desired[2];
			Info.Origin = Maho::FVec3{ static_cast<float>(Desired[0]) * Info.VoxelSize,
				static_cast<float>(Desired[1]) * Info.VoxelSize,
				static_cast<float>(Desired[2]) * Info.VoxelSize };
			CascadePlaced[Cascade] = true;
			++Stats.ClipmapUpdates;
			continue;
		}

		bool bMoved = false;
		for (int Axis = 0; Axis < 3; ++Axis)
		{
			std::int32_t Delta = Desired[Axis] - Info.OriginVoxels[Axis];
			if (Delta == 0)
			{
				continue;
			}
			// A jump larger than the ring itself replaces everything; clamp it so the statistic stays a
			// truthful slice count instead of an unbounded number.
			Delta = (std::max)(-Resolution, (std::min)(Delta, Resolution));
			// Only the slices that ENTER the ring are re-baked: one axis step == one `Resolution^2` slab.
			const std::int64_t Slices = static_cast<std::int64_t>(Delta < 0 ? -Delta : Delta)
				* static_cast<std::int64_t>(Resolution) * Resolution;
			DirtySlices += static_cast<std::uint32_t>(Slices);
			Info.OriginVoxels[Axis] += Delta;
			bMoved = true;
		}
		if (bMoved)
		{
			Info.Origin = Maho::FVec3{ static_cast<float>(Info.OriginVoxels[0]) * Info.VoxelSize,
				static_cast<float>(Info.OriginVoxels[1]) * Info.VoxelSize,
				static_cast<float>(Info.OriginVoxels[2]) * Info.VoxelSize };
			++Stats.ClipmapUpdates;
		}
	}

	if (Config.ClipmapCascadeCount > 0u)
	{
		Stats.ClipmapOriginVoxels[0] = Cascades[0].OriginVoxels[0];
		Stats.ClipmapOriginVoxels[1] = Cascades[0].OriginVoxels[1];
		Stats.ClipmapOriginVoxels[2] = Cascades[0].OriginVoxels[2];
	}
	Stats.TotalDirtySlices += DirtySlices;
	return DirtySlices;
}

Maho::FRHITextureHandle FVoxelSdfModule::GetClipmapTexture(std::uint32_t CascadeIndex) const noexcept
{
	return (CascadeIndex < Maho::KVoxelSdfClipmapCascades) ? ClipmapTextures[CascadeIndex]
														  : Maho::FRHITextureHandle{};
}

bool FVoxelSdfModule::GetClipmapCascade(std::uint32_t CascadeIndex,
	Maho::FVoxelClipmapCascade& OutCascade) const noexcept
{
	if (CascadeIndex >= Config.ClipmapCascadeCount || CascadeIndex >= Maho::KVoxelSdfClipmapCascades)
	{
		OutCascade = Maho::FVoxelClipmapCascade{};
		return false;
	}
	OutCascade = Cascades[CascadeIndex];
	return true;
}

} // namespace

// No runtime dependency: the CPU surface is pure value plumbing and the GPU objects are created only
// when the host calls `Initialize`, so nothing here needs `RHI` / `Render` / `Asset` to be installed.
static constexpr const char* KVoxelSdfDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FVoxelSdfModule, "VoxelSDF", KVoxelSdfDependencies)
