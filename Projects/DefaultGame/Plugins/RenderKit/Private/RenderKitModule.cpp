/// @file
/// @brief Anonymous project-side `RenderKit.dll`: the default game 3D pipeline on top of the pure
///        engine renderer, plus the AI / agent frame-capture eye.
///
/// What this plugin owns (and `Render.dll` deliberately does not):
///   1. the three shared RT names (`"Scene3DColor"`, `"Scene3DDepth"`, `"GameCompositeColor"`) and their
///      per-frame sizing / clearing (`FRenderKitStageFeature`, the `Setup` stage);
///   2. `FLocalVertexFactory` -- the standard 4-stream / position-only vertex-binding policy;
///   3. the three built-in meshes (`Cube` / `Plane` / `Sphere`, ids `0..2`);
///   4. the GPU asset mirrors (upload on first use, then `IAssetService::ReleasePayload`);
///   5. the window backplate colour;
///   6. `CaptureFrameToRgba8` / `CaptureFrameToPng`: the `IRHI::ReadbackTexture` + `stb_image_write`
///      pair that turns a rendered frame into a PNG a human or a multimodal model can look at.
///
/// The engine renderer only correlates a NAME with a per-ring-slot texture: it never learns what any of
/// these names mean, so a different project can install a different kit without touching `Render.dll`.
///
/// Lifetime contract (the host's `StartupModules` order + the sample's explicit calls):
///   `Render->Initialize()` -> `RenderKit->Initialize()` -> frames -> `RenderKit->Shutdown()` ->
///   `Render->Shutdown()`. The kit registers a feature / a factory as raw pointers, so it must unregister
///   them while the renderer is still alive.

#include <Asset/IAsset.h>
#include <Config/IConfig.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <StandardAssets/StandardAssets.h>
#include <VFS/IVFS.h>

#include "BuiltinMeshes.h"
#include "LocalVertexFactory.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Maho::RenderKit
{

namespace
{

/// @brief The ring ceiling this kit sizes its own bookkeeping with (mirrors the RDG's fixed array).
inline constexpr std::size_t KMaxKitSlots = 16;

/// @brief The colour format every kit-managed target (and therefore every feature pipeline) uses.
constexpr ERHIFormat KSceneColorFormat = ERHIFormat::R8G8B8A8_UNorm;

/// @brief The depth format of the 3D target.
constexpr ERHIFormat KSceneDepthFormat = ERHIFormat::D32_SFloat;

/// @brief The asset-mirror cache key: the generation is part of it, so a released-and-recreated asset
///        can never hit the mirror of its predecessor.
[[nodiscard]] std::uint64_t AssetMirrorKey(Maho::FAssetHandle Handle) noexcept
{
	return (static_cast<std::uint64_t>(Handle.Generation) << 32)
		| static_cast<std::uint64_t>(Handle.Index);
}

/// @brief Converts a path string into a native `std::filesystem::path`, WITHOUT ever throwing.
///
/// Two spellings can reach `CaptureFrameToPng` and both must work:
///   - UTF-8 (anything the engine built, e.g. `Paths->GetExecutableDir() / "Saved"`), for which
///     `path(std::string)` would decode the bytes in the process's ANSI code page and produce a
///     mojibake path -- i.e. "the PNG I just wrote does not exist";
///   - the process's own narrow encoding (a destination handed in through `argv`), which is NOT valid
///     UTF-8 and makes MSVC's `u8string` constructor throw `system_error`.
/// So the UTF-8 constructor is tried first and a malformed sequence falls back to the narrow one.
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

/// @brief Descriptor of the 3D colour target (sampled + blittable, because UI and present both read it).
[[nodiscard]] FRHITextureDesc MakeColorTargetDesc(std::string_view DebugName, FRHIExtent2D Extent)
{
	FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(1u, Extent.Width);
	Desc.Height    = (std::max)(1u, Extent.Height);
	Desc.MipLevels = 1;
	Desc.Format    = KSceneColorFormat;
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	Desc.DebugName = DebugName;
	return Desc;
}

/// @brief Descriptor of the 3D depth target.
[[nodiscard]] FRHITextureDesc MakeDepthTargetDesc(std::string_view DebugName, FRHIExtent2D Extent)
{
	FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(1u, Extent.Width);
	Desc.Height    = (std::max)(1u, Extent.Height);
	Desc.MipLevels = 1;
	Desc.Format    = KSceneDepthFormat;
	Desc.Usage     = ERHITextureUsage::DepthStencilAttachment;
	Desc.DebugName = DebugName;
	return Desc;
}

} // namespace

/// @brief The anonymous `RenderKit` module: `IModule` + `IRenderKitService` + the `Setup` feature.
class FRenderKitModule final : public IModule, public IRenderKitService
{
public:
	FRenderKitModule()           = default;
	~FRenderKitModule() override = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override
	{
		if (ICVarRegistry* CVars = GetCVarRegistry())
		{
			(void)CVars->RegisterInt("r.RenderKit.TransientProbe", 1,
				"1 = exercise the RDG transient texture pool with a quarter-resolution probe pass.",
				ECVarFlags::Shipping);
		}

		if (!ModuleContext.Services.Register<IRenderKitService>(static_cast<IRenderKitService*>(this)))
		{
			MAHO_LOG_ERROR("RenderKit", "IRenderKitService registration failed");
			return false;
		}
		MAHO_LOG_INFO("RenderKit", "project-side render kit ready (scene 3D pair + game composite)");
		return true;
	}

	void Shutdown(FModuleContext& ModuleContext) override
	{
		Shutdown();
		ModuleContext.Services.Unregister<IRenderKitService>(static_cast<IRenderKitService*>(this));
		MAHO_LOG_INFO("RenderKit", "project-side render kit shut down");
	}

	// ── IRenderKitService: lifetime ───────────────────────────────────────────────────────

	bool Initialize() override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }

	// ── IRenderKitService: vertex policy / built-in geometry ─────────────────────────────

	[[nodiscard]] const IVertexFactory* GetLocalVertexFactory() const noexcept override
	{
		return LocalVertexFactory.get();
	}

	[[nodiscard]] std::uint32_t GetBuiltinMeshId(std::uint32_t BuiltinMeshIndex) const noexcept override
	{
		return (BuiltinMeshIndex < KBuiltinMeshCount) ? BuiltinMeshIndex : KInvalidMeshId;
	}

	// ── IRenderKitService: GPU asset mirrors ─────────────────────────────────────────────

	[[nodiscard]] FRHITextureHandle ResolveTextureAsset(FAssetHandle Handle) override;
	[[nodiscard]] std::uint32_t     ResolveMeshAsset(FAssetHandle Handle) override;
	[[nodiscard]] std::shared_ptr<const FNanoMeshAsset> GetMeshNanoAsset(
		std::uint32_t MeshId) const noexcept override;
	void                            ReleaseAssetMirror(FAssetHandle Handle) override;
	[[nodiscard]] std::size_t       GetMirroredAssetCount() const noexcept override;
	std::size_t                     SyncAssetMirrors() override;

	// ── IRenderKitService: pipeline control ──────────────────────────────────────────────

	[[nodiscard]] FRHIExtent2D GetRenderExtent() const noexcept override;
	[[nodiscard]] ERHIFormat GetSceneColorFormat() const noexcept override { return KSceneColorFormat; }
	[[nodiscard]] ERHIFormat GetSceneDepthFormat() const noexcept override { return KSceneDepthFormat; }

	[[nodiscard]] FRHITextureHandle GetScene3DColorTexture(std::size_t Slot) const noexcept override;
	[[nodiscard]] FRHITextureHandle GetGameCompositeTexture(std::size_t Slot) const noexcept override;

	void SetSceneClearColor(FRHIClearColor Color) noexcept override;
	[[nodiscard]] FRHIClearColor GetSceneClearColor() const noexcept override;

	[[nodiscard]] std::string_view GetActive3DColorTargetName() const noexcept override
	{
		return KRTScene3DColor;
	}
	[[nodiscard]] std::string_view GetActive3DDepthTargetName() const noexcept override
	{
		return KRTScene3DDepth;
	}

	// ── IRenderKitService: the AI / agent eye ───────────────────────────────────────────

	bool CaptureFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth, std::uint32_t& OutHeight,
		std::vector<std::byte>& OutRgba8) override;
	bool CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath) override;

private:
	/// @brief The `Setup`-stage feature: drives `SetupFrame` before every other render stage.
	class FStageFeature final : public IRenderFeature
	{
	public:
		explicit FStageFeature(FRenderKitModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] std::string_view GetName() const noexcept override { return "RenderKit"; }

		[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
		{
			return ERenderFeatureStage::Setup;
		}

		bool InitializeResources(IRenderService& Render, IRHI& RHI) override
		{
			Owner.Render = &Render;
			Owner.RHI    = &RHI;
			return true;
		}

		void ReleaseResources(IRHI&) override {}

		void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance&) override
		{
			// The SPOKE half of the asset chain runs FIRST: a `Unloading` / `Reloaded` event must have
			// destroyed (or rebuilt) the GPU mirror before this frame's passes can bind any of them, so
			// the order inside `SetupPasses` is a correctness requirement, not a convenience.
			(void)Owner.SyncAssetMirrors();
			Owner.SetupFrame(RDG);
		}

	private:
		FRenderKitModule& Owner;
	};

	/// @brief Uploads the three standard meshes and verifies they own ids `0..2`.
	[[nodiscard]] bool UploadBuiltinMeshes();

	/// @brief Sizes / clears the named targets for this frame (the whole `Setup` stage).
	void SetupFrame(IRDGBuilder& RDG);

	/// @brief Adds one clear pass over a colour target (+ optional depth) at `Extent`.
	void AddClearPass(IRDGBuilder& RDG, std::string_view PassName, FRDGTextureHandle Color,
		FRDGTextureHandle Depth, FRHIExtent2D Extent, FRHIClearColor ClearColor);

	/// @brief Uploads one RGBA8 block into a NEW `Sampled | TransferDst` texture (`{}` on failure).
	[[nodiscard]] FRHITextureHandle UploadRgba8Texture(std::string_view DebugName, std::uint32_t Width,
		std::uint32_t Height, std::span<const std::byte> Pixels);

	/// @brief Uploads one asset-layer SoA mesh, generating whatever stream the asset does not carry.
	[[nodiscard]] std::uint32_t UploadMeshAssetPayload(const FStaticMeshAsset& Asset,
		std::string_view DebugName);

	/// @brief Cooks one already-resolved CPU mesh into a `FNanoMeshAsset` and caches it under `MeshId`.
	///
	/// The four streams handed in here are exactly what the GPU mirror was uploaded from (the built-in
	/// generators' own output, or the asset plus its generated fallbacks), so the Cluster-LOD asset and the
	/// drawn mesh are the SAME geometry. A process without `NanoMesh.dll` probes a `nullptr` and this is a
	/// no-op: the kit keeps working with zero behavioural change.
	void CacheNanoAsset(std::uint32_t MeshId, std::span<const FVec3> Positions,
		std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents,
		std::span<const std::uint32_t> Indices, std::string_view DebugName);

	/// @brief Forgets the cached NanoMesh asset of `MeshId` (safe for an id that never had one).
	void DropNanoAsset(std::uint32_t MeshId);

	void ReleaseAssetMirrors();

	/// @brief Destroys the stale GPU objects of a reloaded asset and re-uploads the new payload if resident.
	void ReloadAssetMirror(FAssetHandle Handle);

	/// @brief The texture the frame's FINAL picture lives in for `Slot` (`{}` when neither is live).
	///
	/// The rule mirrors the RDG's own present-source resolution: the composite target exists only when a
	/// UI feature ran this slot, so a process without one still captures the pure 3D image.
	[[nodiscard]] FRHITextureHandle ResolveCaptureTarget(std::size_t Slot) const noexcept;

	IRenderService* Render = nullptr;
	IRHI*           RHI    = nullptr;

	/// @brief The standard factory; owned by this plugin and registered as a RAW pointer with `Render`.
	std::unique_ptr<FLocalVertexFactory> LocalVertexFactory;
	FStageFeature                        StageFeature{ *this };

	bool bInitialized = false;

	/// @brief Guards the control state a non-frame thread may touch (clear colour / render extent).
	mutable std::mutex ControlMutex;
	FRHIExtent2D       RenderExtent{};
	FRHIClearColor     SceneClearColor = KDefaultSceneClearColor;

	/// @brief Transient-pool probe switch (`r.RenderKit.TransientProbe`, on by default).
	bool bTransientProbeEnabled = true;

	/// @brief GPU mirrors of asset payloads, keyed by `(Generation << 32) | Index`.
	mutable std::mutex                                   AssetMirrorMutex;
	std::unordered_map<std::uint64_t, FRHITextureHandle> AssetTextures;
	std::unordered_map<std::uint64_t, std::uint32_t>     AssetMeshes;

	/// @brief The Cluster-LOD asset of every `MeshId` this kit has ever cooked (keyed by `MeshId`).
	///
	/// Separate from the asset-mirror maps on purpose: a BUILT-IN mesh (`0..2`) has no asset handle but
	/// still owns a NanoMesh asset, and an asset mesh outlives its handle because the renderer's geometry
	/// pool keeps the `MeshId` alive until `DestroyMeshGeometry`.
	mutable std::mutex NanoAssetMutex;
	std::unordered_map<std::uint32_t, std::shared_ptr<const FNanoMeshAsset>> MeshNanoAssets;

	/// @brief THIS consumer's position in the asset hub's lifecycle ring (never shared with anyone).
	std::uint64_t AssetEventCursor = 0;
};

// ── Lifetime ─────────────────────────────────────────────────────────────────────────────

bool FRenderKitModule::Initialize()
{
	if (bInitialized)
	{
		return true;
	}

	Render = GetRenderService();
	RHI    = GetRHI();
	if (Render == nullptr || RHI == nullptr)
	{
		MAHO_LOG_ERROR("RenderKit", "Initialize requires the Render and RHI services");
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}
	if (!Render->IsInitialized())
	{
		MAHO_LOG_ERROR("RenderKit", "Initialize must run AFTER IRenderService::Initialize");
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}

	if (ICVarRegistry* CVars = GetCVarRegistry())
	{
		if (IConsoleVariable* Variable = CVars->Find("r.RenderKit.TransientProbe"))
		{
			bTransientProbeEnabled = Variable->GetInt() != 0;
		}
	}

	// The vertex-binding policy exists BEFORE any geometry / feature: the built-in meshes are uploaded
	// through it and a feature's `InitializeResources` derives its pipeline layout from it.
	LocalVertexFactory = std::make_unique<FLocalVertexFactory>();
	if (!Render->RegisterVertexFactory(LocalVertexFactory.get()))
	{
		MAHO_LOG_ERROR("RenderKit", "the standard vertex factory registration failed");
		LocalVertexFactory.reset();
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}

	if (!UploadBuiltinMeshes())
	{
		MAHO_LOG_ERROR("RenderKit", "built-in static mesh creation failed");
		(void)Render->UnregisterVertexFactory(LocalVertexFactory.get());
		LocalVertexFactory.reset();
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}

	if (!Render->RegisterFeature(&StageFeature))
	{
		MAHO_LOG_ERROR("RenderKit", "the Setup-stage feature registration failed");
		(void)Render->UnregisterVertexFactory(LocalVertexFactory.get());
		LocalVertexFactory.reset();
		Render = nullptr;
		RHI    = nullptr;
		return false;
	}

	bInitialized = true;

	// The mirror cache is empty right now, so starting the cursor at 0 can only replay events into a
	// no-op -- and it means a hub event published while this kit was not yet initialized (a `Load` that
	// happened during startup) is still seen, rather than silently skipped.
	AssetEventCursor = 0;

	MAHO_LOG_INFO("RenderKit", "initialized: standard factory + 3 built-in meshes + Setup-stage feature");
	return true;
}

void FRenderKitModule::Shutdown()
{
	if (Render != nullptr)
	{
		(void)Render->UnregisterFeature(&StageFeature);
		if (LocalVertexFactory != nullptr)
		{
			(void)Render->UnregisterVertexFactory(LocalVertexFactory.get());
		}

		// The named targets this kit created belong to the renderer's registry; free them while the
		// renderer (and therefore the RHI) is still alive.
		(void)Render->DestroyRenderTarget(KRTScene3DColor);
		(void)Render->DestroyRenderTarget(KRTScene3DDepth);
		(void)Render->DestroyRenderTarget(KRTGameComposite);
	}

	ReleaseAssetMirrors();
	LocalVertexFactory.reset();

	Render       = nullptr;
	RHI          = nullptr;
	bInitialized = false;
	AssetEventCursor = 0;
	{
		const std::lock_guard Lock(ControlMutex);
		RenderExtent = FRHIExtent2D{};
	}
}

// ── Built-in geometry ───────────────────────────────────────────────────────────────────

void FRenderKitModule::CacheNanoAsset(std::uint32_t MeshId, std::span<const FVec3> Positions,
	std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents,
	std::span<const std::uint32_t> Indices, std::string_view DebugName)
{
	// Zero-regression probe: a process that never installed `NanoMesh.dll` still gets every built-in
	// mesh, every asset mirror and every draw exactly as before.
	INanoMeshService* const Nano = GetNanoMesh();
	if (Nano == nullptr || MeshId == KInvalidMeshId || Positions.empty() || Indices.empty())
	{
		return;
	}

	// The tangent stream is optional: `TangentVec4` keeps `xyz` normalized through the collapses and
	// treats `w` (the handedness) as discrete, which is the only correct interpolation for it.
	const std::size_t TangentFloats = Tangents.size() * 4u;
	std::vector<float> TangentData;
	TangentData.reserve(TangentFloats);
	for (const FVec4& Tangent : Tangents)
	{
		TangentData.push_back(Tangent.X);
		TangentData.push_back(Tangent.Y);
		TangentData.push_back(Tangent.Z);
		TangentData.push_back(Tangent.W);
	}

	FNanoAttributeStreamView TangentStream{};
	TangentStream.AttributeType     = ENanoAttributeType::Tangent;
	TangentStream.InterpolationType = ENanoInterpolationType::TangentVec4;
	TangentStream.ComponentCount    = 4;
	TangentStream.Data              = std::span<const float>(TangentData.data(), TangentData.size());

	FNanoMeshBuildInput Input{};
	Input.Positions = Positions;
	Input.Normals   = Normals;
	Input.UV0       = UV0;
	Input.Indices   = Indices;
	Input.DebugName = DebugName;
	// An EMPTY span when there is no tangent stream: the builder then derives nothing extra and the
	// asset simply carries Normal + UV0, exactly like the legacy two-stream form.
	Input.ExtraAttributes = TangentData.empty()
		? std::span<const FNanoAttributeStreamView>{}
		: std::span<const FNanoAttributeStreamView>(&TangentStream, 1);

	const FNanoMeshBuildOptions Options{};
	auto                        Asset = std::make_shared<FNanoMeshAsset>();
	if (!Nano->BuildClusterHierarchy(Input, Options, *Asset) || !Asset->IsValid())
	{
		MAHO_LOG_WARN("RenderKit", "NanoMesh build failed for '{}' ({} vertices / {} indices)",
			DebugName, Positions.size(), Indices.size());
		return;
	}

	// `[[maybe_unused]]`: a Shipping build compiles `MAHO_LOG_INFO` out, and the three diagnostic
// counts exist only for that one line.
	[[maybe_unused]] const std::size_t   ClusterCount = Asset->Clusters.size();
	[[maybe_unused]] const std::uint32_t LodCount     = Asset->LodCount;
	[[maybe_unused]] const bool          bHasTangent  = Asset->HasAttribute(ENanoAttributeType::Tangent);
	{
		const std::lock_guard Lock(NanoAssetMutex);
		MeshNanoAssets[MeshId] = std::move(Asset);
	}
	MAHO_LOG_INFO("RenderKit",
		"NanoMesh asset cached for MeshId {} ('{}': {} clusters / {} LODs, tangent stream {})", MeshId,
		DebugName, ClusterCount, LodCount, bHasTangent);
}

void FRenderKitModule::DropNanoAsset(std::uint32_t MeshId)
{
	const std::lock_guard Lock(NanoAssetMutex);
	MeshNanoAssets.erase(MeshId);
}

std::shared_ptr<const FNanoMeshAsset> FRenderKitModule::GetMeshNanoAsset(
	std::uint32_t MeshId) const noexcept
{
	const std::lock_guard Lock(NanoAssetMutex);
	const auto            Existing = MeshNanoAssets.find(MeshId);
	return (Existing != MeshNanoAssets.end()) ? Existing->second : nullptr;
}

bool FRenderKitModule::UploadBuiltinMeshes()
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}

	// Order matters: `EBuiltinMesh::{Cube, Plane, Sphere}` == 0, 1, 2, so upload in that exact order.
	static const char* const KMeshNames[KBuiltinMeshCount] = { "Cube", "Plane", "Sphere" };

	for (std::uint32_t Index = 0; Index < KBuiltinMeshCount; ++Index)
	{
		const FBuiltinMeshData Data = MakeBuiltinMesh(Index);
		if (!Data.IsValid())
		{
			MAHO_LOG_ERROR("RenderKit", "built-in mesh {} generation failed", Index);
			return false;
		}

		// Four SoA streams, each uploaded as its own `GpuOnly` buffer: Position (12 B), Normal (12 B),
		// Tangent (16 B), UV0 (8 B). The generator already derived the tangent, so nothing is repaired
		// on the way to the GPU.
		const std::array<FVertexStreamUploadDesc, 4> Streams{ {
			{ std::as_bytes(std::span<const FVec3>(Data.Positions)), sizeof(FVec3), false },
			{ std::as_bytes(std::span<const FVec3>(Data.Normals)), sizeof(FVec3), false },
			{ std::as_bytes(std::span<const FVec4>(Data.Tangents)), sizeof(FVec4), false },
			{ std::as_bytes(std::span<const FVec2>(Data.UV0)), sizeof(FVec2), false },
		} };
		const std::array<FVertexStreamElement, 4> Elements{ {
			{ EVertexAttributeType::Position, 0, ERHIVertexFormat::Float3, 0 },
			{ EVertexAttributeType::Normal, 1, ERHIVertexFormat::Float3, 0 },
			{ EVertexAttributeType::Tangent, 2, ERHIVertexFormat::Float4, 0 },
			{ EVertexAttributeType::UV0, 3, ERHIVertexFormat::Float2, 0 },
		} };

		FMeshGeometryUploadDesc Desc{};
		Desc.Streams     = Streams;
		Desc.Elements    = Elements;
		Desc.Indices     = Data.Indices;
		Desc.VertexCount = static_cast<std::uint32_t>(Data.Positions.size());
		Desc.DebugName   = KMeshNames[Index];

		const std::uint32_t MeshId = Render->UploadMeshGeometry(Desc);
		if (MeshId != Index)
		{
			MAHO_LOG_ERROR("RenderKit", "built-in mesh {} upload returned MeshId {}", Index, MeshId);
			return false;
		}

		// The CPU streams are still in hand here, which is the ONLY moment a Cluster-LOD asset can be
		// cooked without re-reading the generator: the GPU mirror has no CPU copy to build from.
		CacheNanoAsset(MeshId, std::span<const FVec3>(Data.Positions), std::span<const FVec3>(Data.Normals),
			std::span<const FVec2>(Data.UV0), std::span<const FVec4>(Data.Tangents),
			std::span<const std::uint32_t>(Data.Indices), KMeshNames[Index]);
	}
	return true;
}

// ── Pipeline control ────────────────────────────────────────────────────────────────────

FRHIExtent2D FRenderKitModule::GetRenderExtent() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return RenderExtent;
}

void FRenderKitModule::SetSceneClearColor(FRHIClearColor Color) noexcept
{
	const std::lock_guard Lock(ControlMutex);
	SceneClearColor = Color;
}

FRHIClearColor FRenderKitModule::GetSceneClearColor() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return SceneClearColor;
}

FRHITextureHandle FRenderKitModule::GetScene3DColorTexture(std::size_t Slot) const noexcept
{
	return (Render != nullptr) ? Render->GetRenderTargetTexture(KRTScene3DColor, Slot)
							   : FRHITextureHandle{};
}

FRHITextureHandle FRenderKitModule::GetGameCompositeTexture(std::size_t Slot) const noexcept
{
	return (Render != nullptr) ? Render->GetRenderTargetTexture(KRTGameComposite, Slot)
							   : FRHITextureHandle{};
}

// ── The AI / agent eye: frame capture ──────────────────────────────────────────────────

FRHITextureHandle FRenderKitModule::ResolveCaptureTarget(std::size_t Slot) const noexcept
{
	if (Render == nullptr)
	{
		return {};
	}
	// The composite target is written by the UI pass and is therefore the frame's FINAL picture when it
	// exists; with no UI feature this slot's composite was never created and the 3D image IS the picture.
	const FRHITextureHandle Composite = Render->GetRenderTargetTexture(KRTGameComposite, Slot);
	if (Composite.IsValid())
	{
		return Composite;
	}
	return Render->GetRenderTargetTexture(KRTScene3DColor, Slot);
}

bool FRenderKitModule::CaptureFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth,
	std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8)
{
	OutWidth  = 0;
	OutHeight = 0;
	OutRgba8.clear();

	if (RHI == nullptr || !RHI->IsInitialized())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToRgba8 requires an initialized RHI");
		return false;
	}

	const FRHITextureHandle Target = ResolveCaptureTarget(Slot);
	if (!Target.IsValid())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToRgba8: no live capture target in ring slot {}", Slot);
		return false;
	}

	// `Render.PresentPass` leaves its source image in `TransferSrc`, and both kit targets are created
	// with that usage bit. Passing the state explicitly is what keeps the readback from re-transitioning
	// an image that is already there (a mismatched Vulkan barrier is a validation error).
	if (!RHI->ReadbackTexture(Target, OutWidth, OutHeight, OutRgba8,
			ERHITextureState::TransferSrc))
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToRgba8: the device readback of slot {} failed", Slot);
		return false;
	}
	return true;
}

bool FRenderKitModule::CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath)
{
	if (OutputPath.empty())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng rejected an empty destination path");
		return false;
	}

	IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
	if (Codecs == nullptr)
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng requires StandardAssets (the PNG encoder)");
		return false;
	}

	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Rgba8;
	if (!CaptureFrameToRgba8(Slot, Width, Height, Rgba8))
	{
		return false;
	}

	std::vector<std::byte> Png;
	if (!Codecs->EncodePngBytes(Width, Height, Rgba8, Png) || Png.empty())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng: the PNG encoder produced no bytes");
		return false;
	}

	// The path rule is the asset layer's own: a leading '/' is a VFS path, anything else is physical.
	if (OutputPath.front() == '/')
	{
		IVirtualFileSystem* Vfs = GetVFS();
		if (Vfs == nullptr)
		{
			MAHO_LOG_ERROR("RenderKit",
				"CaptureFrameToPng: VFS path '{}' needs VFS.dll (not installed)", OutputPath);
			return false;
		}
		if (!Vfs->WriteFile(OutputPath, Png))
		{
			MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng: VFS write of '{}' failed", OutputPath);
			return false;
		}
		MAHO_LOG_INFO("RenderKit", "captured {}x{} frame -> VFS '{}' ({} bytes)", Width, Height,
			OutputPath, Png.size());
		return true;
	}

	const std::filesystem::path Destination = PathFromUtf8(OutputPath);
	std::error_code             ErrorCode;
	if (Destination.has_parent_path())
	{
		// A capture is usually the first write into a fresh folder: creating the parents here is what
		// makes `CaptureFrameToPng(slot, "<exe>/Saved/Captures/f.png")` a one-liner for an agent host.
		std::filesystem::create_directories(Destination.parent_path(), ErrorCode);
	}

	std::ofstream File(Destination, std::ios::binary | std::ios::trunc);
	if (!File.is_open())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng: cannot open '{}' for writing", OutputPath);
		return false;
	}
	File.write(reinterpret_cast<const char*>(Png.data()), static_cast<std::streamsize>(Png.size()));
	File.close();
	if (File.fail())
	{
		MAHO_LOG_ERROR("RenderKit", "CaptureFrameToPng: writing '{}' failed", OutputPath);
		return false;
	}

	MAHO_LOG_INFO("RenderKit", "captured {}x{} frame -> '{}' ({} bytes)", Width, Height, OutputPath,
		Png.size());
	return true;
}

// ── GPU asset mirrors (the DOWNSTREAM half of the asset chain) ─────────────────────────

FRHITextureHandle FRenderKitModule::UploadRgba8Texture(std::string_view DebugName,
	std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Pixels)
{
	if (RHI == nullptr || Width == 0 || Height == 0 || Pixels.empty())
	{
		return {};
	}
	if (Pixels.size() != static_cast<std::size_t>(Width) * Height * 4u)
	{
		MAHO_LOG_ERROR("RenderKit", "texture upload '{}' rejected: {} bytes for {}x{} RGBA8", DebugName,
			Pixels.size(), Width, Height);
		return {};
	}

	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = DebugName;

	const FRHITextureHandle Texture = RHI->CreateTexture(Desc);
	if (!Texture.IsValid())
	{
		MAHO_LOG_ERROR("RenderKit", "texture creation failed ('{}', {}x{})", DebugName, Width, Height);
		return {};
	}

	// The default `FRHITextureCopyRegion{}` has `Extent {0,0,0}` == THE WHOLE MIP, so a 256x256 upload
	// really uploads 256x256 and never one texel.
	if (!RHI->UploadTexture(Texture, Pixels))
	{
		MAHO_LOG_ERROR("RenderKit", "texture upload failed ('{}', {}x{})", DebugName, Width, Height);
		RHI->DestroyTexture(Texture);
		return {};
	}
	return Texture;
}

FRHITextureHandle FRenderKitModule::ResolveTextureAsset(FAssetHandle Handle)
{
	if (!Handle.IsValid() || RHI == nullptr)
	{
		return {};
	}

	// The whole resolve runs under the mirror lock: it serializes a one-time upload (and guarantees two
	// threads cannot both create a texture for the same handle, which would leak one of them).
	std::lock_guard Lock(AssetMirrorMutex);

	const std::uint64_t Key = AssetMirrorKey(Handle);
	if (const auto Existing = AssetTextures.find(Key); Existing != AssetTextures.end())
	{
		return Existing->second;
	}

	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr)
	{
		return {};
	}

	// `Get<FTexture2DAsset>` is type-safe by token: a mesh handle, a stale handle and a released payload
	// all answer `nullptr` here instead of being reinterpreted.
	const std::shared_ptr<const FTexture2DAsset> Source = Asset->Get<FTexture2DAsset>(Handle);
	if (Source == nullptr || !Source->IsValid())
	{
		return {};
	}

	const FRHITextureHandle Mirror = UploadRgba8Texture("RenderKit.AssetTexture", Source->Width,
		Source->Height, Source->Rgba8);
	if (!Mirror.IsValid())
	{
		return {};
	}
	AssetTextures.emplace(Key, Mirror);

	// The device owns a copy now: drop the CPU bulk while the catalog entry, the path and the handle
	// stay valid. This is the memory win the whole generic asset chain exists for.
	(void)Asset->ReleasePayload(Handle);
	MAHO_LOG_INFO("RenderKit", "asset texture mirror uploaded ({}x{}, {} bytes of CPU payload released)",
		Source->Width, Source->Height, Source->Rgba8.size());
	return Mirror;
}

std::uint32_t FRenderKitModule::ResolveMeshAsset(FAssetHandle Handle)
{
	if (!Handle.IsValid() || Render == nullptr || RHI == nullptr)
	{
		return KInvalidMeshId;
	}

	std::lock_guard Lock(AssetMirrorMutex);

	const std::uint64_t Key = AssetMirrorKey(Handle);
	if (const auto Existing = AssetMeshes.find(Key); Existing != AssetMeshes.end())
	{
		return Existing->second;
	}

	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr)
	{
		return KInvalidMeshId;
	}

	const std::shared_ptr<const FStaticMeshAsset> Source = Asset->Get<FStaticMeshAsset>(Handle);
	if (Source == nullptr || !Source->IsValid())
	{
		return KInvalidMeshId;
	}

	const std::uint32_t MeshId = UploadMeshAssetPayload(*Source, "RenderKit.AssetMesh");
	if (MeshId == KInvalidMeshId)
	{
		return KInvalidMeshId;
	}
	AssetMeshes.emplace(Key, MeshId);

	// Same contract as the texture path: the GPU buffers exist, so the CPU streams can go.
	(void)Asset->ReleasePayload(Handle);
	MAHO_LOG_INFO("RenderKit", "asset mesh mirror uploaded ({} vertices / {} indices / 4 streams)",
		Source->Positions.size(), Source->Indices.size());
	return MeshId;
}

std::uint32_t FRenderKitModule::UploadMeshAssetPayload(const FStaticMeshAsset& Asset,
	std::string_view DebugName)
{
	const std::size_t VertexCount = Asset.Positions.size();
	if (VertexCount == 0 || Asset.Indices.empty())
	{
		return KInvalidMeshId;
	}

	// A stream the asset omits is generated HERE, not tolerated downstream: the four-stream `Default`
	// contract is a property of the uploader, so a mesh feature can bind `location = 0..3`
	// unconditionally.
	std::vector<FVec3> FallbackNormals;
	std::vector<FVec4> FallbackTangents;
	std::vector<FVec2> FallbackUv0;

	if (Asset.Normals.empty())
	{
		FallbackNormals.assign(VertexCount, FVec3{ 0.0f, 1.0f, 0.0f });
	}
	const std::vector<FVec3>& Normals = Asset.Normals.empty() ? FallbackNormals : Asset.Normals;

	if (Asset.Tangents.empty())
	{
		// The orthogonal default projected onto each vertex's tangent plane, so the fallback is a legal
		// frame (a tangent parallel to its normal would make a normal-mapped shader produce a zero TBN).
		FallbackTangents.resize(VertexCount);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			const FVec3& Normal = Normals[Index];
			const FVec3  Axis   = (std::abs(Normal.Y) > 0.9f) ? FVec3{ 1.0f, 0.0f, 0.0f }
															  : FVec3{ 0.0f, 1.0f, 0.0f };
			FVec3 Tangent = Axis.Cross(Normal).Normalized();
			if (!(Tangent.LengthSq() > KMathEpsilonSq))
			{
				Tangent = FVec3{ 1.0f, 0.0f, 0.0f };
			}
			FallbackTangents[Index] = FVec4{ Tangent, 1.0f };
		}
	}
	const std::vector<FVec4>& Tangents = Asset.Tangents.empty() ? FallbackTangents : Asset.Tangents;

	if (Asset.UV0.empty())
	{
		FallbackUv0.assign(VertexCount, FVec2{ 0.0f, 0.0f });
	}
	const std::vector<FVec2>& Uv0 = Asset.UV0.empty() ? FallbackUv0 : Asset.UV0;

	// Position -> stream 0, Normal -> stream 1, Tangent -> stream 2, UV0 -> stream 3: straight from the
	// asset's own SoA arrays, byte for byte, with no per-vertex loop anywhere.
	const std::array<FVertexStreamUploadDesc, 4> Streams{ {
		{ std::as_bytes(std::span<const FVec3>(Asset.Positions)), sizeof(FVec3), false },
		{ std::as_bytes(std::span<const FVec3>(Normals)), sizeof(FVec3), false },
		{ std::as_bytes(std::span<const FVec4>(Tangents)), sizeof(FVec4), false },
		{ std::as_bytes(std::span<const FVec2>(Uv0)), sizeof(FVec2), false },
	} };
	const std::array<FVertexStreamElement, 4> Elements{ {
		{ EVertexAttributeType::Position, 0, ERHIVertexFormat::Float3, 0 },
		{ EVertexAttributeType::Normal, 1, ERHIVertexFormat::Float3, 0 },
		{ EVertexAttributeType::Tangent, 2, ERHIVertexFormat::Float4, 0 },
		{ EVertexAttributeType::UV0, 3, ERHIVertexFormat::Float2, 0 },
	} };

	FMeshGeometryUploadDesc Desc{};
	Desc.Streams     = Streams;
	Desc.Elements    = Elements;
	Desc.Indices     = Asset.Indices;
	Desc.VertexCount = static_cast<std::uint32_t>(VertexCount);
	Desc.DebugName   = DebugName;
	const std::uint32_t MeshId = Render->UploadMeshGeometry(Desc);

	// The resolved streams (asset + generated fallbacks) are exactly what the Cluster-LOD asset must be
	// cooked from, so the field-by-field `Normals` / `Tangents` / `Uv0` selections above are reused
	// verbatim instead of being recomputed with a second, divergent fallback rule.
	if (MeshId != KInvalidMeshId)
	{
		CacheNanoAsset(MeshId, std::span<const FVec3>(Asset.Positions), std::span<const FVec3>(Normals),
			std::span<const FVec2>(Uv0), std::span<const FVec4>(Tangents),
			std::span<const std::uint32_t>(Asset.Indices), DebugName);
	}
	return MeshId;
}

void FRenderKitModule::ReleaseAssetMirror(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}

	std::lock_guard Lock(AssetMirrorMutex);
	const std::uint64_t Key = AssetMirrorKey(Handle);

	if (const auto Existing = AssetTextures.find(Key); Existing != AssetTextures.end())
	{
		if (RHI != nullptr && Existing->second.IsValid())
		{
			RHI->DestroyTexture(Existing->second);
		}
		AssetTextures.erase(Existing);
	}

	// A mesh mirror's buffers belong to the renderer's geometry pool, which now has a real release path
	// (`IRenderService::DestroyMeshGeometry`): dropping the mapping WITHOUT it was the last place where a
	// released asset kept its VRAM alive until process shutdown. The built-in meshes (`0 .. 2`, owned by
	// `UploadBuiltinMeshes` and never mirrored from an asset) are protected: releasing the mirror of an
	// asset that happens to alias one of those ids must never free a built-in mesh.
	if (const auto Existing = AssetMeshes.find(Key); Existing != AssetMeshes.end())
	{
		const std::uint32_t MeshId = Existing->second;
		if (Render != nullptr && MeshId >= KBuiltinMeshCount)
		{
			(void)Render->DestroyMeshGeometry(MeshId);
		}
		// The cooked Cluster-LOD asset belongs to the mesh that just went away: keeping it would hand a
		// downstream `RegisterNanoMesh` a window whose `MeshId` the renderer has already recycled.
		DropNanoAsset(MeshId);
		AssetMeshes.erase(Existing);
	}
}

std::size_t FRenderKitModule::GetMirroredAssetCount() const noexcept
{
	const std::lock_guard Lock(AssetMirrorMutex);
	return AssetTextures.size() + AssetMeshes.size();
}

void FRenderKitModule::ReloadAssetMirror(FAssetHandle Handle)
{
	if (!Handle.IsValid())
	{
		return;
	}

	// The handle and its reference count are stable across a hot reload, so the cache KEY is unchanged --
	// only the bytes behind it are new. Destroying the stale object first is what keeps the same key from
	// pointing at a texture nobody will ever sample again.
	ReleaseAssetMirror(Handle);

	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr)
	{
		return; // the hub went away: dropping the stale mirror is still the correct outcome
	}

	// Re-upload the new payload when it is resident. Both resolvers are idempotent and safe to call on a
	// released payload (they answer "nothing"), so a reload that arrives before the bytes did simply
	// leaves the mirror absent -- the next `Resolve*` rebuilds it on demand.
	const void* const TypeId = Asset->GetTypeId(Handle);
	if (TypeId == TypeToken<FTexture2DAsset>())
	{
		(void)ResolveTextureAsset(Handle);
	}
	else if (TypeId == TypeToken<FStaticMeshAsset>())
	{
		(void)ResolveMeshAsset(Handle);
	}
}

std::size_t FRenderKitModule::SyncAssetMirrors()
{
	IAssetService* Asset = GetAssetService();
	if (Asset == nullptr)
	{
		return 0;
	}

	// The cursor belongs to THIS consumer: `ReadLifecycleEvents` advances only the reference it is given,
	// so a second spoke reading the same ring sees exactly the same events and neither one steals.
	std::vector<FAssetLifecycleEvent> Events;
	Asset->ReadLifecycleEvents(AssetEventCursor, Events);

	std::size_t Changed = 0;
	for (const FAssetLifecycleEvent& Event : Events)
	{
		switch (Event.Type)
		{
		case EAssetLifecycleEventType::Unloading:
			// The hub has ALREADY destroyed the slot: the GPU bytes must go now, or the renderer would
			// keep sampling a mirror whose owning asset no longer exists.
			ReleaseAssetMirror(Event.Handle);
			++Changed;
			break;

		case EAssetLifecycleEventType::Reloaded:
			ReloadAssetMirror(Event.Handle);
			++Changed;
			break;

		case EAssetLifecycleEventType::Loaded:
		case EAssetLifecycleEventType::Failed:
		default:
			// A load is consumed lazily by `Resolve*Asset` (the GPU object is created on first use, not
			// on load), and a failure has no mirror to fix.
			break;
		}
	}

	if (Changed > 0)
	{
		MAHO_LOG_INFO("RenderKit", "asset lifecycle sync: {} mirror(s) updated, {} live", Changed,
			GetMirroredAssetCount());
	}
	return Changed;
}

void FRenderKitModule::ReleaseAssetMirrors()
{
	const std::lock_guard Lock(AssetMirrorMutex);
	if (RHI != nullptr)
	{
		for (const auto& Entry : AssetTextures)
		{
			if (Entry.second.IsValid())
			{
				RHI->DestroyTexture(Entry.second);
			}
		}
	}
	// Same contract as `ReleaseAssetMirror`: the mesh buffers are the RENDERER's, so they are released
	// through its pool (built-in ids are never mirrored, so nothing here can free a built-in mesh).
	if (Render != nullptr)
	{
		for (const auto& Entry : AssetMeshes)
		{
			if (Entry.second >= KBuiltinMeshCount)
			{
				(void)Render->DestroyMeshGeometry(Entry.second);
			}
		}
	}
	AssetTextures.clear();
	AssetMeshes.clear();
	// Every cooked Cluster-LOD asset goes with the meshes it was built from (the built-ins are released
	// by the renderer's own pool shutdown, which happens after this kit goes down).
	{
		const std::lock_guard NanoLock(NanoAssetMutex);
		MeshNanoAssets.clear();
	}
}

// ── Setup stage ─────────────────────────────────────────────────────────────────────────

void FRenderKitModule::AddClearPass(IRDGBuilder& RDG, std::string_view PassName,
	FRDGTextureHandle Color, FRDGTextureHandle Depth, FRHIExtent2D Extent, FRHIClearColor ClearColor)
{
	if (!Color.IsValid())
	{
		return;
	}

	(void)RDG.AddPass(PassName,
		[Color, Depth, Extent, ClearColor](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.WriteTexture(Color, ERHITextureState::ColorAttachment);
			if (Depth.IsValid())
			{
				Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);
			}

			return [Color, Depth, Extent, ClearColor](const FRDGPassContext& Context)
			{
				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture    = Context.GetRHITexture(Color);
				ColorAttachment.LoadOp     = ERHILoadOp::Clear;
				ColorAttachment.StoreOp    = ERHIStoreOp::Store;
				ColorAttachment.ClearValue = ClearColor;

				FRHIRenderingDepthAttachment DepthAttachment{};
				FRHIRenderingInfo            Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);

				if (Depth.IsValid())
				{
					DepthAttachment.Texture    = Context.GetRHITexture(Depth);
					DepthAttachment.LoadOp     = ERHILoadOp::Clear;
					DepthAttachment.StoreOp    = ERHIStoreOp::Store;
					// Reverse-Z: 0.0 is the FAR plane (the whole engine clears depth to 0.0).
					DepthAttachment.ClearDepth = 0.0f;
					Info.DepthAttachment       = &DepthAttachment;
				}

				Context.CommandList.BeginRendering(Info);
				Context.CommandList.EndRendering();
			};
		});
}

void FRenderKitModule::SetupFrame(IRDGBuilder& RDG)
{
	if (Render == nullptr)
	{
		return;
	}

	const FRHIExtent2D SwapchainExtent = RDG.GetSwapchainExtent();
	if (SwapchainExtent.Width == 0 || SwapchainExtent.Height == 0)
	{
		return;
	}

	FRHIClearColor Backplate{};
	{
		const std::lock_guard Lock(ControlMutex);
		RenderExtent = SwapchainExtent;
		Backplate    = SceneClearColor;
	}

	// The whole topology lives HERE (and only here): the pure 3D pair, and the game composite sized to the
	// very image it samples. `GameCompositeColor` is the ONLY other colour target, which is what makes
	// "the 3D scene is sampled, never drawn twice" a property of the target set itself.
	if (!Render->CreateOrResizeRenderTarget(KRTScene3DColor,
			MakeColorTargetDesc(KRTScene3DColor, SwapchainExtent))
		|| !Render->CreateOrResizeRenderTarget(KRTScene3DDepth,
			MakeDepthTargetDesc(KRTScene3DDepth, SwapchainExtent))
		|| !Render->CreateOrResizeRenderTarget(KRTGameComposite,
			MakeColorTargetDesc(KRTGameComposite, SwapchainExtent)))
	{
		MAHO_LOG_ERROR("RenderKit", "the named render targets could not be sized for this frame");
		return;
	}

	const FRDGTextureHandle SceneColor    = RDG.ImportRenderTarget(KRTScene3DColor);
	const FRDGTextureHandle SceneDepth    = RDG.ImportRenderTarget(KRTScene3DDepth);
	const FRDGTextureHandle GameComposite = RDG.ImportRenderTarget(KRTGameComposite);
	if (!SceneColor.IsValid() || !SceneDepth.IsValid())
	{
		MAHO_LOG_ERROR("RenderKit", "the 3D targets could not be imported into this frame's RDG");
		return;
	}

	// One clear pass owns the 3D pair: the window backplate IS the 3D image in a game process.
	AddClearPass(RDG, "Render.SceneClearPass", SceneColor, SceneDepth, SwapchainExtent, Backplate);

	// Optional transient-pool probe: an INDEPENDENT pass (it touches no scene target), so the host ledger
	// runs it in parallel with the clear / feature passes and the pool's reuse is proven every frame.
	if (bTransientProbeEnabled)
	{
		FRHITextureDesc ProbeDesc{};
		ProbeDesc.Width     = (std::max)(1u, SwapchainExtent.Width / 4u);
		ProbeDesc.Height    = (std::max)(1u, SwapchainExtent.Height / 4u);
		ProbeDesc.MipLevels = 1;
		ProbeDesc.Format    = KSceneColorFormat;
		ProbeDesc.Usage     = ERHITextureUsage::ColorAttachment;
		ProbeDesc.DebugName = "RenderKit.TransientProbe";

		const FRDGTextureHandle Probe = RDG.CreateTransientTexture(ProbeDesc);
		if (Probe.IsValid())
		{
			const FRHIExtent2D ProbeExtent{ ProbeDesc.Width, ProbeDesc.Height };
			(void)RDG.AddPass("RenderKit.TransientProbe",
				[Probe, ProbeExtent](IRDGPassBuilder& Pass) -> FRDGExecuteFn
				{
					Pass.WriteTexture(Probe, ERHITextureState::ColorAttachment);
					return [Probe, ProbeExtent](const FRDGPassContext& Context)
					{
						FRHIRenderingColorAttachment ColorAttachment{};
						ColorAttachment.Texture    = Context.GetRHITexture(Probe);
						ColorAttachment.LoadOp     = ERHILoadOp::Clear;
						ColorAttachment.StoreOp    = ERHIStoreOp::Store;
						ColorAttachment.ClearValue = FRHIClearColor{ 0.02f, 0.02f, 0.03f, 1.0f };

						FRHIRenderingInfo Info{};
						Info.RenderArea       = ProbeExtent;
						Info.ColorAttachments =
							std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);

						Context.CommandList.BeginRendering(Info);
						Context.CommandList.EndRendering();
					};
				});
		}
	}

	// Default present source: the PURE 3D picture. A process whose UI feature was just hot-unloaded
	// therefore still presents the 3D image instead of a black window; the game UI stage renames it to
	// `GameCompositeColor` during its own setup when it runs.
	RDG.SetPresentSource(SceneColor);

	// `GameComposite` is imported (and therefore cleared / composited by the UI stage) even when this
	// frame's UI feature does not run: importing it is what keeps the handle stable for the frame.
	(void)GameComposite;
}

} // namespace Maho::RenderKit

static constexpr const char* KRenderKitDependencies[] = { "Render", "Asset", "StandardAssets", "RHI",
	"Config", "Log", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::RenderKit::FRenderKitModule, "RenderKit", KRenderKitDependencies)