/// @file
/// @brief Private declaration of `FJimaoRenderModule` — the `IModule` + `IRenderFeature` bridge +
///        `IJimaoRenderService` implementation behind `JimaoRender.dll`.
///
/// Design notes (the three non-obvious decisions):
///  1. **ONE feature object per render stage.** `IRenderFeature::GetStage()` is a single value, and
///     《几猫》needs all four (`Setup` -> `Scene3D` -> `PostProcess` -> `UI`), so the module registers
///     four tiny `FJimaoStageFeature` adapters that all tunnel into `SetupPassesForStage`. The
///     renderer's per-stage walk is therefore what orders the frame, never the module install order.
///  2. **Nothing is uploaded from a setup callback.** `Render.BeginFrameSlot` is a TASK, so at
///     `SetupPasses` time the previous frame's GPU reads of this ring slot may still be in flight.
///     The setup phase therefore only builds CPU staging (`FrameScene` / `FrameParticles` / ...);
///     the actual `UploadBuffer` calls happen inside the `Jimao.SetupPass` execute body, which the
///     RDG chains behind the admission task.
///  3. **The material bake never steals ring slot 0.** `RegisterMaterialPreset` bakes immediately with
///     `BakePresetImmediate` only while the plugin is OUTSIDE the frame loop; from the first
///     `SetupPasses` on it goes through `RequestBakePreset`, so `PCGMaterial`'s own `Setup` feature does
///     the work inside the frame graph (see `PrebakeRegisteredMaterials` for the explicit path).
#pragma once

#include "JimaoRenderInternal.h"
#include "JimaoVertexFactory.h"

#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGMaterial/IPCGMaterial.h>
#include <PCGTex2D/IPCGTex2D.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::JimaoRender
{

class FJimaoRenderModule;

/// @brief A per-stage `IRenderFeature` adapter (see note 1 in the file header).
class FJimaoStageFeature final : public IRenderFeature
{
public:
	FJimaoStageFeature(FJimaoRenderModule& InOwner, ERenderFeatureStage InStage, std::string_view InName);

	[[nodiscard]] std::string_view GetName() const noexcept override { return Name; }
	[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override { return Stage; }

	bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
	void ReleaseResources(IRHI& RHI) override;
	void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv) override;

private:
	FJimaoRenderModule& Owner;
	ERenderFeatureStage Stage;
	std::string         Name;
};

/// @brief The 《几猫》 render pipeline: module + render feature + service, one object.
class FJimaoRenderModule final : public IModule, public IJimaoRenderService
{
public:
	FJimaoRenderModule();
	~FJimaoRenderModule() override;

	FJimaoRenderModule(const FJimaoRenderModule&)            = delete;
	FJimaoRenderModule& operator=(const FJimaoRenderModule&) = delete;

	// ── IModule ───────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& Context) override;
	void Shutdown(FModuleContext& Context) override;

	// ── IJimaoRenderService ───────────────────────────────────────────────────────────────

	bool Initialize(std::uint32_t ShadowMapSize = 2048, std::uint32_t MaterialBakeRes = 512) override;
	void Shutdown() override;
	[[nodiscard]] bool IsInitialized() const noexcept override;

	std::uint32_t UploadPCGMesh(const FPCGMeshData& Mesh, std::string_view DebugName) override;
	bool          DestroyPCGMesh(std::uint32_t MeshId) override;

	std::uint32_t RegisterMaterialPreset(std::string_view PCGPresetName, float UvScaleX = 1.0f,
		float UvScaleY = 1.0f, bool bTriplanar = false, bool bInterior = false) override;
	std::uint32_t RegisterEmissiveMaterial(const FVec3& EmissiveRgb, float Intensity) override;
	std::uint32_t RegisterSignMaterial(const FPCGImage2D& Image, float Roughness = 0.65f,
		bool bDoubleSided = false) override;
	bool          PrebakeRegisteredMaterials() override;

	void SubmitFrameScene(const FJimaoFrameScene& Scene) override;
	bool ConfigureGroundTextures(const FPCGImage2D& Mask, const FPCGImage2D& Marks,
		const FPCGGroundDetailPair& DetailPair) override;

	bool CaptureLdrFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth, std::uint32_t& OutHeight,
		std::vector<std::byte>& OutRgba8) override;

	[[nodiscard]] std::size_t GetLastFramePassCount() const noexcept override { return LastFramePassCount; }
	[[nodiscard]] std::size_t GetMaterialCount() const noexcept override { return Materials.size(); }
	[[nodiscard]] std::size_t GetMeshCount() const noexcept override { return Meshes.size(); }
	[[nodiscard]] std::size_t GetLastHudInstanceCount() const noexcept override { return LastHudInstanceCount; }

	// ── Called by the stage adapters ──────────────────────────────────────────────────────

	bool EnsureGpuResources(IRenderService& Render, IRHI& RHI);
	void ReleaseGpuResources(IRHI& RHI);
	void SetupPassesForStage(IRDGBuilder& RDG, const FFrameAdvance& Adv, ERenderFeatureStage Stage);

private:
	friend class FJimaoStageFeature;

	// ── Resource construction ─────────────────────────────────────────────────────────────
	bool CreatePipelines();
	bool CreateFallbackTextures();
	bool CreatePerSlotBuffers(std::size_t SlotCount);
	bool CreateComputePipelines();
	bool CreateQuadMesh();
	bool UploadRgba8(const FPCGImage2D& Image, ERHISamplerType Sampler, bool bGenerateMips,
		FRHITextureHandle& OutTexture);

	// ── Frame preparation (serial setup phase) ────────────────────────────────────────────
	bool PrepareFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv);
	void BuildFrameStaging();
	void BuildHudInstances();
	void BuildParticleStaging();
	void ComputeShadowMatrix();

	// ── Pass bodies ───────────────────────────────────────────────────────────────────────
	void AddSetupPass(IRDGBuilder& RDG, FTaskHandle& OutSetupTask);
	void AddEnvBakePass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddShadowPass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddOpaquePass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddSkyPass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddVfxPass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddViewModelPass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddSsaoVolumePass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddBloomPasses(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddToneMapPass(IRDGBuilder& RDG, FTaskHandle SetupTask);
	void AddHudPass(IRDGBuilder& RDG, FTaskHandle SetupTask);

	/// @brief Uploads this frame's staging into ring slot `Slot` (called from the setup pass body).
	void UploadFrameStaging(std::size_t Slot);

	/// @brief Binds the `Count` sampled slots a pipeline declares, from `Sources`.
	void BindSceneTextures(IRHICommandList& Commands, std::uint32_t Count,
		const FRHITextureHandle* Sources) const;

	/// @brief Binds the four Set 0 storage buffers at `Slot` (skin / material / particle / HUD).
	void BindSceneStorage(IRHICommandList& Commands, std::size_t Slot) const;

	// ── Services ──────────────────────────────────────────────────────────────────────────
	IRenderService*       Render   = nullptr;
	IRHI*                 RHI      = nullptr;
	IPCGGeomService*      Geom     = nullptr;
	IPCGMaterialService*  Material = nullptr;
	IPCGTex2DService*     Tex2D    = nullptr;

	FJimaoVertexFactory   VertexFactory;

	// ── Pipelines / shaders ───────────────────────────────────────────────────────────────
	std::array<FRHIPipelineHandle, static_cast<std::size_t>(EPipelineType::Count)> Pipelines{};
	FRHIComputePipelineHandle EnvBakePipeline{};
	std::array<std::vector<std::uint32_t>, static_cast<std::size_t>(EPipelineType::Count)> Spirv;

	// ── Textures the plugin owns ──────────────────────────────────────────────────────────
	FRHITextureHandle WhiteTexture{};
	FRHITextureHandle NoiseTexture{};
	FRHITextureHandle FontAtlas{};
	FRHITextureHandle EnvTexture{};
	FRHITextureHandle GroundMask{};
	FRHITextureHandle GroundMarks{};
	FRHITextureHandle GroundDetail{};
	FRHITextureHandle GroundDetailN{};
	std::vector<FRHITextureHandle> SignTextures;

	// ── Ring-slot buffers ─────────────────────────────────────────────────────────────────
	static constexpr std::size_t KMaxSlots = 16;
	std::array<FRHIBufferHandle, KMaxSlots> SceneUniformBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> SkinBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> MaterialBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> ParticleBuffers{};
	std::array<FRHIBufferHandle, KMaxSlots> HudBuffers{};
	std::size_t                 SlotCount = 0;

	// ── Registries ────────────────────────────────────────────────────────────────────────
	std::vector<FMeshEntry>     Meshes;
	std::vector<FMaterialEntry> Materials;
	/// @brief Preset names whose bake is still pending (`RequestBakePreset` path).
	std::vector<std::string>    PendingBakePresets;
	/// @brief The unit XY quad (holosight / muzzle card) that also seeds every pipeline's vertex layout.
	std::uint32_t               QuadMeshId   = KInvalidMeshId;
	/// @brief The 220 m harbour apron (the wet-ground shader's carrier geometry).
	std::uint32_t               GroundMeshId = KInvalidMeshId;
	/// @brief The 800 m Gerstner sea plane (double-sided, 64x64 segments).
	std::uint32_t               SeaMeshId    = KInvalidMeshId;

	// ── Frame staging (built in the serial setup phase, consumed by the setup pass body) ───
	FJimaoFrameScene                  Scene{};
	bool                              bHasScene = false;
	FSceneUniform                     FrameUniform{};
	std::vector<FMat4>                FrameSkinMatrices;
	std::vector<FMaterialGpu>         FrameMaterials;
	std::vector<FParticleGpu>         FrameParticles;
	std::vector<FHudInstanceGpu>      FrameHudInstances;
	std::array<std::uint32_t, 4>      ParticleRanges{};   ///< alpha begin/count, additive begin/count
	/// @brief Decal range: `{begin, count}`.
	std::array<std::uint32_t, 2>      DecalRange{};

	// ── Per-frame bookkeeping ─────────────────────────────────────────────────────────────
	std::uint32_t ShadowMapSize      = 2048;
	std::uint32_t MaterialBakeRes    = 512;
	bool          bResourcesReady    = false;
	bool          bInFrameLoop       = false;
	bool          bEnvBakeDone       = false;
	bool          bFrameReady        = false;
	std::size_t   LastFramePassCount = 0;
	std::size_t   LastHudInstanceCount = 0;
	std::uint32_t FrameCounter       = 0;
	FRHIExtent2D  LastExtent{};

	/// @brief This frame's imported RDG handles (valid once `PrepareFrame` succeeded).
	FRDGTextureHandle FrameHdrHandle{};
	FRDGTextureHandle FrameDepthHandle{};
	FRDGTextureHandle FrameShadowHandle{};
	FRDGTextureHandle FrameLdrHandle{};
	FRDGTextureHandle FrameEnvHandle{};
	/// @brief The post chain's transients, created by the `PostProcess` stage and consumed in order.
	FRDGTextureHandle FrameAoVolHandle{};
	FRDGTextureHandle FrameBloomHandle{};
	FRDGTextureHandle FramePostColorHandle{};
	/// @brief The `Jimao.SetupPass` task, used as an explicit predecessor by every later pass.
	FTaskHandle       LastSetupTask{};

	// ── Stage adapters (one per render stage) ─────────────────────────────────────────────
	std::array<std::unique_ptr<FJimaoStageFeature>, 4> StageFeatures;
	bool                                               bFeaturesRegistered = false;
};

} // namespace Maho::JimaoRender