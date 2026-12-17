/// @file
/// @brief `Render.dll` module entry: the PURE `IRenderService` implementation — the flat RDG frame
///        (`Render.BeginFrameSlot` -> every feature's passes -> an optional `Render.PresentPass` ->
///        `Render.SubmitFrame`), the named persistent render-target registry, the multi-stream geometry
///        pool, the extensible vertex-factory registry and the content-hashed PSO cache.
///
/// Design invariants enforced here:
///   - The renderer owns NO task graph and NO worker pool: it contributes FLAT tasks to the host's
///     single `FTaskSystem`, and ordering comes from the host's memory access ledger.
///   - **The renderer owns NO shader compiler and NO compile entry point** (M1): GLSL -> SPIR-V is the
///     `IShaderProgramLibrary` / `ShaderProgramCompiler` funnel, so `IRenderService` has no
///     `CompileGlsl*` virtual at all and this DLL names no platform target, no GLSL string and no
///     `shaderc` type. `Shader/IShaderProgramLibrary.h` is not even included here any more.
///   - `Public/Render/IRender.h` never sees a Vulkan or shaderc type.
///   - **The renderer knows NO concrete topology and NO concrete asset.** There is no `SceneColor`, no
///     `ViewportColor`, no `GameCompositeColor`, no clear colour, no built-in mesh and no vertex
///     factory. A project-side feature creates named targets through `CreateOrResizeRenderTarget` and
///     imports them via `IRDGBuilder::ImportRenderTarget`; the engine only correlates a name with a
///     per-ring-slot texture.
///   - A failed static-mesh upload returns `KInvalidMeshId`, never `0`.
///   - `Shutdown()` releases features in REVERSE registration order, then the PSO cache, then the
///     meshes, then the named targets, and finally fences the GPU.
///   - The FEATURE PASS ORDER is the declared `ERenderFeatureStage` order (`Setup` -> `Scene3D` ->
///     `PostProcess` -> `UI`), never the registration order: `InstallBatch` / hot-reload decides when a
///     feature registers, and that must not decide whether the 3D picture is drawn before the UI
///     samples it.

#include <Config/IConfig.h>
#include <Core/Module/Module.h>
#include <Log/ILog.h>
#include <Platform/IPlatform.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include "RDGBuilder.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::Render
{

namespace
{

// R0 single-source note (frame ring depth): there is NO ring ceiling of this module's own any more. The
// depth is `IRHI::GetFramesInFlight()` — the K the device was created with — and `Initialize` below
// REFUSES a caller value that disagrees with it, exactly like the RHI refuses an unusable K
// (`VulkanRHIModule.cpp:516-521`). The previous `KMaxRenderSlots = 16` clamp silently made the renderer's
// ring shallower than the device's, and the three named-target lookups folded every out-of-range slot
// onto ring position 0.

/// @brief Fallback swapchain size for a process that has neither a swapchain nor a Platform window.
inline constexpr std::uint32_t KFallbackTargetWidth  = 960;
inline constexpr std::uint32_t KFallbackTargetHeight = 540;

/// @brief Observations-only name of a render stage (logs / the first-frame pass-order line).
[[nodiscard]] std::string_view StageName(ERenderFeatureStage Stage) noexcept
{
	switch (Stage)
	{
	case ERenderFeatureStage::Setup:       return "Setup";
	case ERenderFeatureStage::Scene3D:     return "Scene3D";
	case ERenderFeatureStage::PostProcess: return "PostProcess";
	case ERenderFeatureStage::UI:          return "UI";
	}
	return "Unknown";
}

/// @brief The stage order `BuildFrame` walks, in the one order the render contract allows.
constexpr std::array<ERenderFeatureStage, 4> KRenderStageOrder{
	ERenderFeatureStage::Setup,
	ERenderFeatureStage::Scene3D,
	ERenderFeatureStage::PostProcess,
	ERenderFeatureStage::UI,
};

/// @brief One cached graphics pipeline (content hash + the handful of scalars it was keyed by).
struct FPipelineCacheEntry
{
	std::uint64_t      Hash                      = 0;
	ERHIFormat         ColorFormat               = ERHIFormat::Unknown;
	ERHIFormat         DepthFormat               = ERHIFormat::Unknown;
	std::uint32_t      PushConstantBytes         = 0;
	std::uint32_t      UniformBindingCount       = 0;
	std::uint32_t      SampledTextureBindingCount = 0;
	std::uint32_t      StorageBufferBindingCount = 0;
	std::uint32_t      StorageImageBindingCount  = 0;
	bool               bAlphaBlend               = false;
	ERHIBlendModeType  BlendMode                 = ERHIBlendModeType::Opaque;
	/// @brief Set 1 Bindless participation: it changes the pipeline LAYOUT, so it is part of the identity.
	bool               bUseBindlessSet1          = false;
	bool               bDepthBias                = false;
	float              DepthBiasConstant         = 0.0f;
	float              DepthBiasSlope            = 0.0f;
	FRHIPipelineHandle Handle{};
};

/// @brief FNV-1a 64-bit over every field that changes the created `VkPipeline`.
[[nodiscard]] std::uint64_t HashPipelineDesc(const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto    Mix  = [&Hash](std::uint64_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 1099511628211ull;
	};
	/// @brief Mixes a float by its EXACT bit pattern, so `0.0f` and `-0.0f` are distinct keys.
	const auto    MixFloat = [&Mix](float Value) noexcept
	{
		std::uint32_t Bits = 0;
		std::memcpy(&Bits, &Value, sizeof(Bits));
		Mix(Bits);
	};

	for (const std::uint32_t Word : Desc.VertexSpirv)
	{
		Mix(Word);
	}
	Mix(0x9E3779B97F4A7C15ull); // stage separator: (A,B) must not hash like (B,A)
	for (const std::uint32_t Word : Desc.FragmentSpirv)
	{
		Mix(Word);
	}
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		Mix(Binding.Binding);
		Mix(Binding.Stride);
		Mix(Binding.bPerInstance ? 1u : 0u);
	}
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		Mix(Attribute.Location);
		Mix(Attribute.Binding);
		Mix(static_cast<std::uint64_t>(Attribute.Format));
		Mix(Attribute.Offset);
	}
	Mix(static_cast<std::uint64_t>(Desc.ColorFormat));
	Mix(static_cast<std::uint64_t>(Desc.DepthFormat));
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	// Every field below changes the created `VkPipeline` (descriptor-set layout, blend state, mip
	// rasterization state), so leaving one out would hand a feature the wrong cached pipeline: an
	// alpha-blended draw silently rendered opaque, an SSBO-declaring pipeline rejected at bind time, a
	// shadow-caster drawn without its depth bias.
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	Mix(Desc.bAlphaBlend ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Desc.BlendMode));
	// `bUseBindlessSet1` adds the Set 1 layout to the pipeline layout, so two otherwise identical
	// descriptors are NOT the same `VkPipeline`: omitting it would hand a plain draw a pipeline whose
	// layout declares a bindless set it never bound (and vice versa).
	Mix(Desc.bUseBindlessSet1 ? 1u : 0u);
	Mix(Desc.bDepthTest ? 1u : 0u);
	Mix(Desc.bDepthWrite ? 1u : 0u);
	Mix(static_cast<std::uint64_t>(Desc.DepthCompareOp));
	Mix(static_cast<std::uint64_t>(Desc.CullMode));
	Mix(static_cast<std::uint64_t>(Desc.FrontFace));
	Mix(Desc.bDepthBias ? 1u : 0u);
	MixFloat(Desc.DepthBiasConstant);
	MixFloat(Desc.DepthBiasSlope);
	// Gap #1 / 1.3: the EXTRA colour attachments are part of the identity. A one-target and a four-target
	// pipeline differ in `VkPipelineRenderingCreateInfo` and in the blend-state array, so a shared hash would
	// hand a capture pass the single-target pipeline it was cached under (a validation error at draw time).
	Mix(static_cast<std::uint64_t>(Desc.ExtraColorFormats.size()));
	for (const ERHIFormat ExtraFormat : Desc.ExtraColorFormats)
	{
		Mix(static_cast<std::uint64_t>(ExtraFormat));
	}
	return Hash;
}

/// @brief One cached COMPUTE pipeline (content hash + the Set 0 shape it was keyed by).
struct FComputePipelineCacheEntry
{
	std::uint64_t               Hash                 = 0;
	std::uint32_t               PushConstantBytes    = 0;
	std::uint32_t               UniformBindingCount  = 0;
	std::uint32_t               SampledTextureBindingCount = 0;
	std::uint32_t               StorageBufferBindingCount  = 0;
	std::uint32_t               StorageImageBindingCount  = 0;
	/// @brief Set 1 Bindless participation: it changes the pipeline LAYOUT, so it is part of the identity.
	bool                        bUseBindlessSet1     = false;
	FRHIComputePipelineHandle   Handle{};
};

/// @brief FNV-1a 64-bit over every field that changes the created `VkComputePipeline`.
[[nodiscard]] std::uint64_t HashComputePipelineDesc(const FRHIComputePipelineDesc& Desc) noexcept
{
	std::uint64_t Hash = 1469598103934665603ull;
	const auto    Mix  = [&Hash](std::uint64_t Value) noexcept
	{
		Hash ^= Value;
		Hash *= 1099511628211ull;
	};

	for (const std::uint32_t Word : Desc.ComputeSpirv)
	{
		Mix(Word);
	}
	// The Set 0 shape is part of the identity: two shaders with identical bytecode cannot have different
	// counts, but two DIFFERENT shaders can share a prefix, so the counts are mixed after a separator.
	Mix(0x9E3779B97F4A7C15ull);
	Mix(Desc.PushConstantBytes);
	Mix(Desc.UniformBindingCount);
	Mix(Desc.SampledTextureBindingCount);
	Mix(Desc.StorageBufferBindingCount);
	Mix(Desc.StorageImageBindingCount);
	// The Set 1 Bindless table is a pipeline-LAYOUT change, exactly like the four Set 0 counts above.
	Mix(Desc.bUseBindlessSet1 ? 1u : 0u);
	return Hash;
}

/// @brief Two descriptors describe the same per-slot texture set (DebugName excluded on purpose).
[[nodiscard]] bool SameTextureDesc(const FRHITextureDesc& Lhs, const FRHITextureDesc& Rhs) noexcept
{
	return Lhs.Width == Rhs.Width && Lhs.Height == Rhs.Height && Lhs.MipLevels == Rhs.MipLevels
		&& Lhs.Depth == Rhs.Depth && Lhs.Dimension == Rhs.Dimension
		&& Lhs.Format == Rhs.Format && Lhs.Usage == Rhs.Usage;
}

/// @brief One named persistent render target: the name, its descriptor and one texture per ring slot.
struct FNamedRenderTarget
{
	std::string Name;
	FRHITextureDesc Desc{};
	/// @brief Exactly `IRenderService::GetFramesInFlight()` entries, sized at creation: the device's K is
	///        the only ring depth this module knows, so the vector is the depth (there is no compile-time
	///        slot ceiling to clamp against).
	std::vector<FRHITextureHandle> Textures;
};

/// @brief The anonymous `Render` module: `IModule` + `IRenderService`.
class FRenderModule final : public IModule, public IRenderService, public IRenderGraphPlanV1, public IRenderTimingsV1
{
public:
	FRenderModule()           = default;
	~FRenderModule() override = default;

	// ── IModule ────────────────────────────────────────────────────────────────────────────

	bool Startup(FModuleContext& ModuleContext) override;
	void Shutdown(FModuleContext& ModuleContext) override;

	// ── IRenderService: lifetime ───────────────────────────────────────────────────────────

	bool Initialize(FWorkerPool& InPool, std::size_t InFramesInFlight) override;
	void Shutdown() override;

	bool RegisterFeature(IRenderFeature* Feature) override;
	bool UnregisterFeature(IRenderFeature* Feature) override;

	void BuildFrame(FTaskSystem& System, const FFrameAdvance& Adv) override
	{
		BuildPlannedFrame(System, Adv, {});
	}
	void BuildPlannedFrame(FTaskSystem& System, const FFrameAdvance& Adv, FRDGPlan Plan) override;

	// ── IRenderService: resources / shaders ────────────────────────────────────────────────

	std::uint32_t UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc) override;
	[[nodiscard]] FMeshGeometry GetMeshGeometry(std::uint32_t MeshId) const noexcept override;
	bool DestroyMeshGeometry(std::uint32_t MeshId) override;
	[[nodiscard]] std::size_t GetLiveMeshGeometryCount() const noexcept override
	{
		return LiveMeshCount;
	}

	// ── IRenderService: vertex factories ──────────────────────────────────────────────────

	bool RegisterVertexFactory(IVertexFactory* Factory) override;
	bool UnregisterVertexFactory(IVertexFactory* Factory) override;
	[[nodiscard]] const IVertexFactory* FindVertexFactory(const void* TypeId) const noexcept override;
	[[nodiscard]] std::size_t GetVertexFactoryCount() const noexcept override
	{
		return VertexFactories.size();
	}

	// ── IRenderService: named persistent render targets ───────────────────────────────────

	bool CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc) override;
	bool DestroyRenderTarget(std::string_view Name) override;
	[[nodiscard]] bool HasRenderTarget(std::string_view Name) const noexcept override;
	[[nodiscard]] FRHIExtent2D GetRenderTargetExtent(std::string_view Name) const noexcept override;
	[[nodiscard]] ERHIFormat GetRenderTargetFormat(std::string_view Name) const noexcept override;
	[[nodiscard]] FRHITextureHandle GetRenderTargetTexture(std::string_view Name,
		std::size_t Slot) const noexcept override;
	[[nodiscard]] std::size_t GetRenderTargetCount() const noexcept override;

	[[nodiscard]] FRHIPipelineHandle GetOrCreateGraphicsPipeline(
		const FRHIGraphicsPipelineDesc& Desc) override;
	[[nodiscard]] FRHIComputePipelineHandle GetOrCreateComputePipeline(
		const FRHIComputePipelineDesc& Desc) override;
	[[nodiscard]] std::size_t GetCachedComputePipelineCount() const noexcept override
	{
		return ComputePipelineCache.size();
	}

	bool GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const override;
	bool SetTimingView(IRDGBuilder& Graph, std::uint32_t View) override
	{
		return Builder.SetTimingView(Graph, View);
	}
	bool ReadGpuTimings(const FRHIFrameReceipt& Receipt, FRDGTimingSnapshot& Out) override
	{
		return Builder.ReadGpuTimings(Receipt, Out);
	}

	[[nodiscard]] bool GetExecutedPassOrder(std::vector<ERenderPassId>& OutOrder) const override;

	// ── IRenderService: state ──────────────────────────────────────────────────────────────

	[[nodiscard]] FTaskHandle GetLastSubmitTaskHandle() const noexcept override
	{
		return LastSubmitTaskHandle;
	}

	[[nodiscard]] FRHIFrameReceipt GetLastFrameReceipt() const noexcept override
	{
		return LastFrameReceipt;
	}
	[[nodiscard]] bool IsInitialized() const noexcept override { return bInitialized; }
	[[nodiscard]] std::size_t GetFramesInFlight() const noexcept override { return FrameSlotCount; }
	[[nodiscard]] std::size_t GetFeatureCount() const noexcept override { return Features.size(); }
	[[nodiscard]] std::size_t GetCachedPipelineCount() const noexcept override
	{
		return PipelineCache.size();
	}
	[[nodiscard]] FRHIExtent2D GetSwapchainExtent() const noexcept override { return FrameExtent; }

private:
	/// @brief The swapchain size of THIS frame (the last non-zero one, or the headless fallback).
	[[nodiscard]] FRHIExtent2D ResolveSwapchainExtent();

	/// @brief A snapshot of every named target (with ring slot `Slot`'s texture) under one lock.
	[[nodiscard]] std::vector<FRDGNamedTarget> SnapshotNamedTargets(std::size_t Slot) const;

	/// @brief The lazy resolver context: the owner plus the ring slot being built.
	struct FNamedTargetResolveContext
	{
		const FRenderModule* Module = nullptr;
		std::size_t          Slot   = 0;
	};

	/// @brief `FRDGNamedTargetResolver` implementation (a `Setup` feature created the target mid-frame).
	static bool ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
		FRDGNamedTarget& OutTarget);

	/// @brief Looks `Name` up in the live registry and returns THIS ring slot's binding.
	[[nodiscard]] bool ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
		FRDGNamedTarget& OutTarget) const;

	void ReleasePipelineCache();
	void ReleaseNamedTargets();

	/// @brief Swaps in the retired timing list on the admission worker.
	void PublishGpuTimings(std::vector<FRDGPassGpuTiming>&& Timings);

	[[nodiscard]] FTaskHandle AddPresentPass(FTaskSystem& System, std::size_t Slot);

	IRHI*         RHI      = nullptr;
	FWorkerPool*  Pool     = nullptr;
	/// @brief The device's K (`IRHI::GetFramesInFlight()`, `0` before `Initialize`): the one ring depth
	///        this module publishes and indexes. There is no second depth member to drift from it.
	std::size_t   FrameSlotCount = 0;
	FRHIExtent2D  LastSwapchainExtent{};
	FRHIExtent2D  FrameExtent{};
	std::uint64_t FrameNumber = 0;

	/// @brief Every uploaded mesh, in a REUSABLE slot pool (`KInvalidMeshId` is not a slot).
	///
	/// A released slot keeps its index but holds a default-constructed `FMeshGeometry` (`IsValid()` is
	/// false), and its id goes on `FreeMeshIds` so the next upload recycles it instead of growing the
	/// vector forever. That is what makes the pool a pool rather than an append-only leak.
	std::vector<FMeshGeometry>       Meshes;
	std::vector<std::uint32_t>       FreeMeshIds;
	std::size_t                      LiveMeshCount = 0;

	std::vector<IRenderFeature*>     Features;
	std::vector<FPipelineCacheEntry> PipelineCache;
	std::vector<FComputePipelineCacheEntry> ComputePipelineCache;

	/// @brief The published GPU timings of the last profiled frame (guarded by `TimingMutex`).
	mutable std::mutex              TimingMutex;
	std::vector<FRDGPassGpuTiming>  LastFrameGpuTimings;

	/// @brief The pass-role sequence of the last COMPLETED frame (guarded by `FrameOrderMutex`).
	///
	/// Published at the tail of `BuildFrame` from the RDG's ring, under a lock, because
	/// `GetExecutedPassOrder` is callable from any thread (a diagnostic panel, a CI probe). Only
	/// the ORDER of 1-byte roles is retained -- no pass name, no resource, no handle -- which is what
	/// keeps the read-only view a pure statement about the frame's shape.
	mutable std::mutex               FrameOrderMutex;
	std::vector<ERenderPassId>       LastExecutedPassOrder;

	/// @brief Every registered (non-owned) extension factory; the renderer owns none itself.
	std::vector<IVertexFactory*> VertexFactories;

	/// @brief Named persistent render targets, in creation order. Guarded by `TargetMutex`: a feature's
	///        setup thread creates / queries while the host may observe the count from anywhere.
	mutable std::mutex               TargetMutex;
	std::vector<FNamedRenderTarget>  RenderTargets;

	/// @brief Textures replaced by a resize, kept alive (and RESOLVABLE) until the next frame starts.
	///
	/// A `Setup`-stage feature re-sizes a target while the frame is already open, and a project panel may
	/// have captured the previous handle earlier in the same frame (the editor declares its `Image` during
	/// its tick, before the render kickoff). Destroying that handle immediately would make the recorded
	/// frame reference a stale generation; retiring it for exactly one frame keeps recording valid while
	/// the RHI's own two-cycle deferred destroy still guarantees the GPU never reads freed memory.
	std::vector<std::pair<FRHITextureHandle, std::uint64_t>> RetiredTextures;

	/// @brief Destroys every texture retired by a PREVIOUS frame (called at the start of `BuildFrame`).
	void ReapRetiredTextures(std::uint64_t CurrentFrame);

	FRDGBuilder Builder;
	FTaskHandle LastSubmitTaskHandle{};
	FRHIFrameReceipt LastFrameReceipt{};
	bool bAdmitted = false;
	bool        bInitialized = false;
};

// ── Module lifecycle ─────────────────────────────────────────────────────────────────────

bool FRenderModule::Startup(FModuleContext& ModuleContext)
{
	if (!ModuleContext.Services.Register<IRenderService>(static_cast<IRenderService*>(this)))
	{
		MAHO_LOG_ERROR("Render", "IRenderService service registration failed");
		return false;
	}

	if (!ModuleContext.Services.Register<IRenderGraphPlanV1>(static_cast<IRenderGraphPlanV1*>(this)))
	{
		ModuleContext.Services.Unregister<IRenderService>(static_cast<IRenderService*>(this));
		MAHO_LOG_ERROR("Render", "IRenderGraphPlanV1 service registration failed");
		return false;
	}

	if (!ModuleContext.Services.Register<IRenderTimingsV1>(this))
	{
		ModuleContext.Services.Unregister<IRenderGraphPlanV1>(this);
		ModuleContext.Services.Unregister<IRenderService>(this);
		MAHO_LOG_ERROR("Render", "IRenderTimingsV1 service registration failed");
		return false;
	}

	MAHO_LOG_INFO("Render", "anonymous render plugin ready (flat RDG on the host task system)");
	return true;
}

void FRenderModule::Shutdown(FModuleContext& ModuleContext)
{
	Shutdown();
	ModuleContext.Services.Unregister<IRenderTimingsV1>(this);
	ModuleContext.Services.Unregister<IRenderGraphPlanV1>(static_cast<IRenderGraphPlanV1*>(this));
	ModuleContext.Services.Unregister<IRenderService>(static_cast<IRenderService*>(this));
	MAHO_LOG_INFO("Render", "anonymous render plugin shut down");
}

// ── Render service lifetime ──────────────────────────────────────────────────────────────

bool FRenderModule::Initialize(FWorkerPool& InPool, std::size_t InFramesInFlight)
{
	if (bInitialized)
	{
		return true;
	}

	RHI = GetRHI();
	if (RHI == nullptr || !RHI->IsInitialized())
	{
		MAHO_LOG_ERROR("Render", "Initialize requires an initialized IRHI service");
		RHI = nullptr;
		return false;
	}

	// ── The ring depth is the DEVICE's K, single-sourced ────────────────────────────────────────────
	//
	// `IRHI::GetFramesInFlight()` is the K the device was created with (`IRHI.h:1448-1452`). A caller that
	// resolved a different K — or a device still reporting `0` — is REFUSED: the old code clamped the
	// caller's value to a private 16, which silently made this renderer's ring shallower than the RHI's
	// for exactly the input the RHI rejects (`VulkanRHIModule.cpp:516-521`).
	const std::size_t DeviceRing = RHI->GetFramesInFlight();
	if (DeviceRing == 0)
	{
		MAHO_LOG_ERROR("Render", "Initialize refused: the device reports a ring depth of 0 (not created "
			"yet)");
		RHI = nullptr;
		return false;
	}
	if (InFramesInFlight != DeviceRing)
	{
		MAHO_LOG_ERROR("Render", "Initialize refused: the caller's ring depth {} disagrees with the "
			"device's {}", InFramesInFlight, DeviceRing);
		RHI = nullptr;
		return false;
	}

	Pool           = &InPool;
	FrameSlotCount = DeviceRing;

	if (!Builder.Initialize(*RHI, InPool, FrameSlotCount))
	{
		MAHO_LOG_ERROR("Render", "Initialize refused: the RDG builder could not size its ring to {} slots",
			FrameSlotCount);
		RHI            = nullptr;
		Pool           = nullptr;
		FrameSlotCount = 0;
		return false;
	}

	bInitialized = true;

	// A feature may have registered BEFORE the renderer initialized (e.g. a mesh feature whose module
	// Startup runs during the install batch, while the host still has to call `Initialize`): those are
	// initialized now, exactly once, in registration order.
	for (IRenderFeature* Feature : Features)
	{
		if (Feature != nullptr && !Feature->InitializeResources(*this, *RHI))
		{
			MAHO_LOG_ERROR("Render", "feature '{}' failed to initialize its resources",
				Feature->GetName());
		}
	}

	MAHO_LOG_INFO("Render", "initialized: {} ring slots, features={}", FrameSlotCount, Features.size());

	// The install order is whatever `InstallBatch` resolved; print it WITH each feature's stage so the
	// two are visibly distinct in the log (the stage decides the pass order, the registration order does
	// not). A one-line summary, in registration order.
	{
		std::string Listing;
		for (const IRenderFeature* Feature : Features)
		{
			if (Feature == nullptr)
			{
				continue;
			}
			if (!Listing.empty())
			{
				Listing += ", ";
			}
			Listing += Feature->GetName();
			Listing += "(";
			Listing += StageName(Feature->GetStage());
			Listing += ")";
		}
		MAHO_LOG_INFO("Render", "feature stages (registration order): {}", Listing);
	}
	return true;
}

void FRenderModule::Shutdown()
{
	if (RHI == nullptr && !bInitialized)
	{
		return;
	}

	if (RHI != nullptr)
	{
		// Reverse registration order: a feature registered later may hold resources of an earlier one.
		for (std::size_t Index = Features.size(); Index > 0; --Index)
		{
			IRenderFeature* Feature = Features[Index - 1];
			if (Feature != nullptr)
			{
				Feature->ReleaseResources(*RHI);
			}
		}
	}
	Features.clear();

	ReleasePipelineCache();
	ReleaseNamedTargets();

	// The mesh pool owns its buffers: release them here, while the RHI is still alive (a `clear()` alone
	// would leak every built-in / asset-mirrored vertex and index buffer).
	if (RHI != nullptr)
	{
		for (FMeshGeometry& Mesh : Meshes)
		{
			for (std::uint32_t Index = 0;
				Index < Mesh.StreamCount && Index < FMeshGeometry::KMaxStreams; ++Index)
			{
				if (Mesh.Streams[Index].Buffer.IsValid())
				{
					RHI->DestroyBuffer(Mesh.Streams[Index].Buffer);
					Mesh.Streams[Index].Buffer = {};
				}
			}
			if (Mesh.IndexBuffer.IsValid())
			{
				RHI->DestroyBuffer(Mesh.IndexBuffer);
				Mesh.IndexBuffer = {};
			}
		}
	}
	Meshes.clear();
	FreeMeshIds.clear();
	LiveMeshCount = 0;
	VertexFactories.clear();
	{
		const std::lock_guard Lock(TimingMutex);
		LastFrameGpuTimings.clear();
	}
	{
		const std::lock_guard Lock(FrameOrderMutex);
		LastExecutedPassOrder.clear();
	}
	Builder.Shutdown();
	LastSubmitTaskHandle = {};
	LastFrameReceipt = {};

	if (RHI != nullptr)
	{
		// The RHI device itself belongs to the host: fence it, never destroy it here.
		RHI->WaitIdle();
	}

	RHI            = nullptr;
	Pool           = nullptr;
	FrameSlotCount = 0;
	LastSwapchainExtent = FRHIExtent2D{};
	FrameExtent    = FRHIExtent2D{};
	bInitialized   = false;
}

// ── Feature hot plug ────────────────────────────────────────────────────────────────────

bool FRenderModule::RegisterFeature(IRenderFeature* Feature)
{
	if (Feature == nullptr)
	{
		return false;
	}
	if (std::find(Features.begin(), Features.end(), Feature) != Features.end())
	{
		return false;
	}

	Features.push_back(Feature);

	// The stage is what orders the passes, so it is printed next to the (irrelevant) install order.
	MAHO_LOG_INFO("Render", "feature '{}' registered (stage={}, features={})", Feature->GetName(),
		StageName(Feature->GetStage()), Features.size());

	// Runtime hot-plug: the renderer is already running, so the new feature must build its GPU objects
	// NOW — before the next frame's SetupPasses could reference them.
	if (bInitialized && RHI != nullptr)
	{
		if (!Feature->InitializeResources(*this, *RHI))
		{
			Features.pop_back();
			MAHO_LOG_ERROR("Render", "feature '{}' failed to initialize on registration",
				Feature->GetName());
			return false;
		}
		MAHO_LOG_INFO("Render", "feature '{}' initialized at runtime (features={})", Feature->GetName(),
			Features.size());
	}
	return true;
}

bool FRenderModule::UnregisterFeature(IRenderFeature* Feature)
{
	const auto It = std::find(Features.begin(), Features.end(), Feature);
	if (It == Features.end())
	{
		return false;
	}

	// Runtime hot-unplug: release the GPU objects BEFORE the feature object leaves the module that owns
	// it (the plugin DLL is about to be unloaded by the module manager).
	if (bInitialized && RHI != nullptr)
	{
		Feature->ReleaseResources(*RHI);
	}
	Features.erase(It);

	MAHO_LOG_INFO("Render", "feature '{}' unregistered (features={})", Feature->GetName(),
		Features.size());
	return true;
}

// ── Named persistent render targets ─────────────────────────────────────────────────────

bool FRenderModule::CreateOrResizeRenderTarget(std::string_view Name, const FRHITextureDesc& Desc)
{
	if (RHI == nullptr || !bInitialized || FrameSlotCount == 0 || Name.empty())
	{
		MAHO_LOG_WARN("Render", "CreateOrResizeRenderTarget('{}') ignored: the renderer is not ready",
			Name);
		return false;
	}
	if (Desc.Width == 0 || Desc.Height == 0)
	{
		MAHO_LOG_ERROR("Render", "CreateOrResizeRenderTarget('{}') rejected a zero extent", Name);
		return false;
	}

	const std::lock_guard Lock(TargetMutex);

	FNamedRenderTarget* Existing = nullptr;
	for (FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			Existing = &Target;
			break;
		}
	}

	if (Existing != nullptr && SameTextureDesc(Existing->Desc, Desc))
	{
		bool bAllValid = true;
		for (std::size_t Slot = 0; Slot < FrameSlotCount; ++Slot)
		{
			bAllValid = bAllValid && Existing->Textures[Slot].IsValid();
		}
		if (bAllValid)
		{
			return true; // O(1) no-op: the descriptor did not change
		}
	}

	// Success first, destruction second: a failed rebuild never leaves the renderer without a target.
	std::vector<FRHITextureHandle> NewTextures(FrameSlotCount);
	FRHITextureDesc                CreateDesc = Desc;
	for (std::size_t Slot = 0; Slot < FrameSlotCount; ++Slot)
	{
		NewTextures[Slot] = RHI->CreateTexture(CreateDesc);
		if (!NewTextures[Slot].IsValid())
		{
			for (std::size_t Rollback = 0; Rollback <= Slot; ++Rollback)
			{
				if (NewTextures[Rollback].IsValid())
				{
					RHI->DestroyTexture(NewTextures[Rollback]);
				}
			}
			MAHO_LOG_ERROR("Render", "render target '{}' creation failed ({}x{})", Name, Desc.Width,
				Desc.Height);
			return false;
		}
	}

	FNamedRenderTarget Created{};
	Created.Name     = std::string(Name);
	Created.Desc     = Desc;
	Created.Desc.DebugName = {};
	Created.Textures = std::move(NewTextures);

	if (Existing != nullptr)
	{
		// RETIRE, never destroy in place: a panel may already hold the previous handle for THIS frame
		// (see `RetiredTextures`). The handles stay resolvable for one more frame and are destroyed at the
		// start of the next one; the RHI still owns the two-cycle deferred destroy for GPU safety.
		for (FRHITextureHandle& Texture : Existing->Textures)
		{
			if (Texture.IsValid())
			{
				RetiredTextures.emplace_back(Texture, FrameNumber);
			}
		}
		*Existing = std::move(Created);
		MAHO_LOG_INFO("Render", "render target '{}' resized to {}x{}", Name, Desc.Width, Desc.Height);
		return true;
	}

	RenderTargets.push_back(std::move(Created));
	MAHO_LOG_INFO("Render", "render target '{}' created ({}x{}, {} ring slots)", Name, Desc.Width,
		Desc.Height, FrameSlotCount);
	return true;
}

bool FRenderModule::DestroyRenderTarget(std::string_view Name)
{
	const std::lock_guard Lock(TargetMutex);

	for (auto It = RenderTargets.begin(); It != RenderTargets.end(); ++It)
	{
		if (It->Name != Name)
		{
			continue;
		}
		if (RHI != nullptr)
		{
			for (FRHITextureHandle& Texture : It->Textures)
			{
				if (Texture.IsValid())
				{
					RHI->DestroyTexture(Texture);
					Texture = {};
				}
			}
		}
		RenderTargets.erase(It);
		MAHO_LOG_INFO("Render", "render target '{}' destroyed", Name);
		return true;
	}
	return false;
}

bool FRenderModule::HasRenderTarget(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return true;
		}
	}
	return false;
}

FRHIExtent2D FRenderModule::GetRenderTargetExtent(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return FRHIExtent2D{ Target.Desc.Width, Target.Desc.Height };
		}
	}
	return FRHIExtent2D{};
}

ERHIFormat FRenderModule::GetRenderTargetFormat(std::string_view Name) const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return Target.Desc.Format;
		}
	}
	return ERHIFormat::Unknown;
}

FRHITextureHandle FRenderModule::GetRenderTargetTexture(std::string_view Name,
	std::size_t Slot) const noexcept
{
	// An out-of-range slot is a REFUSAL (`{}`), never a fold onto ring position 0: the old `? Slot : 0`
	// handed a caller with a stale K another frame's texture — the exact "silent rewrite of the input"
	// that `IRHI.h:1444` forbids for a ring slot.
	if (FrameSlotCount == 0 || Slot >= FrameSlotCount)
	{
		MAHO_LOG_ERROR("Render", "GetRenderTargetTexture('{}') refused ring slot {} (this renderer serves "
			"{} slots)", Name, Slot, FrameSlotCount);
		return {};
	}

	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name == Name)
		{
			return Target.Textures[Slot];
		}
	}
	return {};
}

std::size_t FRenderModule::GetRenderTargetCount() const noexcept
{
	const std::lock_guard Lock(TargetMutex);
	return RenderTargets.size();
}

void FRenderModule::ReapRetiredTextures(std::uint64_t CurrentFrame)
{
	const std::lock_guard Lock(TargetMutex);
	if (RHI == nullptr)
	{
		RetiredTextures.clear();
		return;
	}

	for (auto It = RetiredTextures.begin(); It != RetiredTextures.end();)
	{
		if (It->second < CurrentFrame)
		{
			if (It->first.IsValid())
			{
				RHI->DestroyTexture(It->first);
			}
			It = RetiredTextures.erase(It);
		}
		else
		{
			++It;
		}
	}
}

void FRenderModule::ReleaseNamedTargets()
{
	const std::lock_guard Lock(TargetMutex);
	if (RHI != nullptr)
	{
		for (FNamedRenderTarget& Target : RenderTargets)
		{
			for (FRHITextureHandle& Texture : Target.Textures)
			{
				if (Texture.IsValid())
				{
					RHI->DestroyTexture(Texture);
					Texture = {};
				}
			}
		}
	}
	for (const auto& Retired : RetiredTextures)
	{
		if (RHI != nullptr && Retired.first.IsValid())
		{
			RHI->DestroyTexture(Retired.first);
		}
	}
	RetiredTextures.clear();
	RenderTargets.clear();
}

bool FRenderModule::ResolveNamedTargetCallback(const void* UserData, std::string_view Name,
	FRDGNamedTarget& OutTarget)
{
	const auto* Context = static_cast<const FNamedTargetResolveContext*>(UserData);
	if (Context == nullptr || Context->Module == nullptr)
	{
		return false;
	}
	return Context->Module->ResolveNamedTargetForSlot(Context->Slot, Name, OutTarget);
}

bool FRenderModule::ResolveNamedTargetForSlot(std::size_t Slot, std::string_view Name,
	FRDGNamedTarget& OutTarget) const
{
	// Same rule as `GetRenderTargetTexture`: an out-of-range slot resolves NOTHING and says so, instead of
	// being folded onto slot 0 and silently importing another frame's texture into this frame's graph.
	if (FrameSlotCount == 0 || Slot >= FrameSlotCount)
	{
		MAHO_LOG_ERROR("Render", "ResolveNamedTargetForSlot('{}') refused ring slot {} (this renderer "
			"serves {} slots)", Name, Slot, FrameSlotCount);
		return false;
	}

	const std::lock_guard Lock(TargetMutex);
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		if (Target.Name != Name || !Target.Textures[Slot].IsValid())
		{
			continue;
		}
		OutTarget.Name    = Target.Name;
		OutTarget.Texture = Target.Textures[Slot];
		OutTarget.Desc    = Target.Desc;
		return true;
	}
	return false;
}

std::vector<FRDGNamedTarget> FRenderModule::SnapshotNamedTargets(std::size_t Slot) const
{
	// And again: a snapshot is OF a ring slot. An out-of-range slot yields an EMPTY snapshot plus one error
	// line, never a snapshot of slot 0 (which would make the whole frame sample the previous round).
	if (FrameSlotCount == 0 || Slot >= FrameSlotCount)
	{
		MAHO_LOG_ERROR("Render", "SnapshotNamedTargets refused ring slot {} (this renderer serves {} "
			"slots)", Slot, FrameSlotCount);
		return {};
	}

	const std::lock_guard Lock(TargetMutex);
	std::vector<FRDGNamedTarget> Snapshot;
	Snapshot.reserve(RenderTargets.size());
	for (const FNamedRenderTarget& Target : RenderTargets)
	{
		FRDGNamedTarget Entry{};
		Entry.Name    = Target.Name;
		Entry.Texture = Target.Textures[Slot];
		Entry.Desc    = Target.Desc;
		Snapshot.push_back(std::move(Entry));
	}
	return Snapshot;
}

// ── Mesh geometry (multi-stream) ────────────────────────────────────────────────────────

std::uint32_t FRenderModule::UploadMeshGeometry(const FMeshGeometryUploadDesc& Desc)
{
	if (RHI == nullptr || Desc.Streams.empty() || Desc.Elements.empty() || Desc.Indices.empty()
		|| Desc.VertexCount == 0)
	{
		MAHO_LOG_ERROR("Render", "UploadMeshGeometry rejected an empty mesh ('{}')", Desc.DebugName);
		return KInvalidMeshId;
	}
	if (Desc.Streams.size() > FMeshGeometry::KMaxStreams
		|| Desc.Elements.size() > FMeshGeometry::KMaxElements)
	{
		MAHO_LOG_ERROR("Render", "UploadMeshGeometry rejected '{}': {} streams / {} elements exceed "
			"the {}/{} ceiling", Desc.DebugName, Desc.Streams.size(), Desc.Elements.size(),
			FMeshGeometry::KMaxStreams, FMeshGeometry::KMaxElements);
		return KInvalidMeshId;
	}
	for (const FVertexStreamElement& Element : Desc.Elements)
	{
		if (Element.StreamIndex >= Desc.Streams.size())
		{
			MAHO_LOG_ERROR("Render", "UploadMeshGeometry rejected '{}': an element names stream {} but "
				"only {} were provided", Desc.DebugName, Element.StreamIndex, Desc.Streams.size());
			return KInvalidMeshId;
		}
	}

	// Every stream is created first and released as a unit on ANY failure, so a rejected mesh never
	// leaves a half-uploaded buffer set behind.
	std::array<FRHIBufferHandle, FMeshGeometry::KMaxStreams> StreamBuffers{};
	FRHIBufferHandle IndexBuffer{};
	const auto ReleaseCreated = [this, &StreamBuffers, &IndexBuffer]()
	{
		for (FRHIBufferHandle& Buffer : StreamBuffers)
		{
			if (Buffer.IsValid())
			{
				RHI->DestroyBuffer(Buffer);
				Buffer = {};
			}
		}
		if (IndexBuffer.IsValid())
		{
			RHI->DestroyBuffer(IndexBuffer);
			IndexBuffer = {};
		}
	};

	for (std::size_t Index = 0; Index < Desc.Streams.size(); ++Index)
	{
		const FVertexStreamUploadDesc& Stream = Desc.Streams[Index];
		if (Stream.Stride == 0 || Stream.Data.empty()
			|| Stream.Data.size() != static_cast<std::size_t>(Desc.VertexCount) * Stream.Stride)
		{
			MAHO_LOG_ERROR("Render", "UploadMeshGeometry rejected '{}': stream {} holds {} bytes, "
				"which is not {} vertices of stride {}", Desc.DebugName, Index, Stream.Data.size(),
				Desc.VertexCount, Stream.Stride);
			ReleaseCreated();
			return KInvalidMeshId;
		}

		FRHIBufferDesc StreamDesc{};
		StreamDesc.SizeBytes = static_cast<std::uint64_t>(Stream.Data.size());
		StreamDesc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst;
		StreamDesc.Memory    = ERHIMemoryUsage::GpuOnly;
		StreamDesc.DebugName = Desc.DebugName;
		StreamBuffers[Index] = RHI->CreateBuffer(StreamDesc);
		if (!StreamBuffers[Index].IsValid())
		{
			MAHO_LOG_ERROR("Render", "vertex stream {} buffer creation failed ('{}')", Index,
				Desc.DebugName);
			ReleaseCreated();
			return KInvalidMeshId;
		}
		if (!RHI->UploadBuffer(StreamBuffers[Index], Stream.Data))
		{
			MAHO_LOG_ERROR("Render", "vertex stream {} upload failed ('{}')", Index, Desc.DebugName);
			ReleaseCreated();
			return KInvalidMeshId;
		}
	}

	FRHIBufferDesc IndexDesc{};
	IndexDesc.SizeBytes = static_cast<std::uint64_t>(Desc.Indices.size()) * sizeof(std::uint32_t);
	IndexDesc.Usage     = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
	IndexDesc.Memory    = ERHIMemoryUsage::GpuOnly;
	IndexDesc.DebugName = Desc.DebugName;
	IndexBuffer = RHI->CreateBuffer(IndexDesc);
	if (!IndexBuffer.IsValid())
	{
		MAHO_LOG_ERROR("Render", "index buffer creation failed ('{}')", Desc.DebugName);
		ReleaseCreated();
		return KInvalidMeshId;
	}
	if (!RHI->UploadBuffer(IndexBuffer, std::as_bytes(Desc.Indices)))
	{
		MAHO_LOG_ERROR("Render", "index buffer upload failed ('{}')", Desc.DebugName);
		ReleaseCreated();
		return KInvalidMeshId;
	}

	FMeshGeometry Geometry{};
	Geometry.StreamCount = static_cast<std::uint32_t>(Desc.Streams.size());
	for (std::size_t Index = 0; Index < Desc.Streams.size(); ++Index)
	{
		Geometry.Streams[Index] = FVertexStream{ StreamBuffers[Index], 0, Desc.Streams[Index].Stride,
			Desc.Streams[Index].bPerInstance };
	}
	Geometry.ElementCount = static_cast<std::uint32_t>(Desc.Elements.size());
	for (std::size_t Index = 0; Index < Desc.Elements.size(); ++Index)
	{
		Geometry.Elements[Index] = Desc.Elements[Index];
	}
	Geometry.IndexBuffer = IndexBuffer;
	Geometry.IndexCount  = static_cast<std::uint32_t>(Desc.Indices.size());
	Geometry.VertexCount = Desc.VertexCount;
	Geometry.bIndex32    = true;

	// Slot reuse: a released id (whose buffers are gone) is handed out again before the vector grows,
	// so a streaming workload settles at a high-water mark instead of allocating a new slot per mesh.
	std::uint32_t MeshId = 0;
	if (!FreeMeshIds.empty())
	{
		MeshId = FreeMeshIds.back();
		FreeMeshIds.pop_back();
		Meshes[MeshId] = Geometry;
	}
	else
	{
		Meshes.push_back(Geometry);
		MeshId = static_cast<std::uint32_t>(Meshes.size() - 1u);
	}
	++LiveMeshCount;
	return MeshId;
}

bool FRenderModule::DestroyMeshGeometry(std::uint32_t MeshId)
{
	if (MeshId >= Meshes.size() || !Meshes[MeshId].IsValid())
	{
		return false; // out of range, or already released: never destroy a slot twice
	}

	// Every buffer the slot owns goes through the RHI's deferred destroy, so a frame in flight can never
	// read freed memory even though the slot is recycled immediately.
	if (RHI != nullptr)
	{
		FMeshGeometry& Mesh = Meshes[MeshId];
		for (std::uint32_t Index = 0; Index < Mesh.StreamCount && Index < FMeshGeometry::KMaxStreams;
			++Index)
		{
			if (Mesh.Streams[Index].Buffer.IsValid())
			{
				RHI->DestroyBuffer(Mesh.Streams[Index].Buffer);
			}
		}
		if (Mesh.IndexBuffer.IsValid())
		{
			RHI->DestroyBuffer(Mesh.IndexBuffer);
		}
	}

	Meshes[MeshId] = FMeshGeometry{};
	FreeMeshIds.push_back(MeshId);
	--LiveMeshCount;
	return true;
}

FMeshGeometry FRenderModule::GetMeshGeometry(std::uint32_t MeshId) const noexcept
{
	if (MeshId >= Meshes.size() || !Meshes[MeshId].IsValid())
	{
		return FMeshGeometry{}; // a released slot answers "nothing", never a stale buffer
	}
	return Meshes[MeshId];
}

// ── Vertex factories ────────────────────────────────────────────────────────────────────

bool FRenderModule::RegisterVertexFactory(IVertexFactory* Factory)
{
	if (Factory == nullptr || Factory->GetTypeId() == nullptr)
	{
		return false;
	}
	if (std::find(VertexFactories.begin(), VertexFactories.end(), Factory) != VertexFactories.end())
	{
		return false;
	}

	VertexFactories.push_back(Factory);
	MAHO_LOG_INFO("Render", "vertex factory '{}' registered (factories={})", Factory->GetName(),
		VertexFactories.size());
	return true;
}

bool FRenderModule::UnregisterVertexFactory(IVertexFactory* Factory)
{
	const auto It = std::find(VertexFactories.begin(), VertexFactories.end(), Factory);
	if (It == VertexFactories.end())
	{
		return false;
	}

	const std::string_view Name = (*It)->GetName();
	VertexFactories.erase(It);
	MAHO_LOG_INFO("Render", "vertex factory '{}' unregistered (factories={})", Name,
		VertexFactories.size());
	return true;
}

const IVertexFactory* FRenderModule::FindVertexFactory(const void* TypeId) const noexcept
{
	if (TypeId == nullptr)
	{
		return nullptr;
	}
	for (const IVertexFactory* Factory : VertexFactories)
	{
		if (Factory != nullptr && Factory->GetTypeId() == TypeId)
		{
			return Factory;
		}
	}
	return nullptr;
}

// ---- PSO cache ---------------------------------------------------------------------------

FRHIPipelineHandle FRenderModule::GetOrCreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc)
{
	if (RHI == nullptr)
	{
		return {};
	}

	const std::uint64_t Hash = HashPipelineDesc(Desc);
	for (const FPipelineCacheEntry& Entry : PipelineCache)
	{
		if (Entry.Hash == Hash && Entry.ColorFormat == Desc.ColorFormat
			&& Entry.DepthFormat == Desc.DepthFormat
			&& Entry.PushConstantBytes == Desc.PushConstantBytes
			&& Entry.UniformBindingCount == Desc.UniformBindingCount
			&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
			&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
			&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
			&& Entry.bAlphaBlend == Desc.bAlphaBlend && Entry.BlendMode == Desc.BlendMode
			&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1
			&& Entry.bDepthBias == Desc.bDepthBias
			&& Entry.DepthBiasConstant == Desc.DepthBiasConstant
			&& Entry.DepthBiasSlope == Desc.DepthBiasSlope && Entry.Handle.IsValid())
		{
			return Entry.Handle;
		}
	}

	const FRHIPipelineHandle Created = RHI->CreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("Render", "graphics pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FPipelineCacheEntry Entry{};
	Entry.Hash                      = Hash;
	Entry.ColorFormat               = Desc.ColorFormat;
	Entry.DepthFormat               = Desc.DepthFormat;
	Entry.PushConstantBytes         = Desc.PushConstantBytes;
	Entry.UniformBindingCount       = Desc.UniformBindingCount;
	Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
	Entry.StorageBufferBindingCount = Desc.StorageBufferBindingCount;
	Entry.StorageImageBindingCount  = Desc.StorageImageBindingCount;
	Entry.bAlphaBlend               = Desc.bAlphaBlend;
	Entry.BlendMode                 = Desc.BlendMode;
	Entry.bUseBindlessSet1          = Desc.bUseBindlessSet1;
	Entry.bDepthBias                = Desc.bDepthBias;
	Entry.DepthBiasConstant         = Desc.DepthBiasConstant;
	Entry.DepthBiasSlope            = Desc.DepthBiasSlope;
	Entry.Handle                    = Created;
	PipelineCache.push_back(Entry);

	MAHO_LOG_INFO("Render", "PSO cache miss -> created pipeline '{}' (cached={})", Desc.DebugName,
		PipelineCache.size());
	return Created;
}

void FRenderModule::ReleasePipelineCache()
{
	if (RHI != nullptr)
	{
		for (FPipelineCacheEntry& Entry : PipelineCache)
		{
			if (Entry.Handle.IsValid())
			{
				RHI->DestroyPipeline(Entry.Handle);
			}
		}
		for (FComputePipelineCacheEntry& Entry : ComputePipelineCache)
		{
			if (Entry.Handle.IsValid())
			{
				RHI->DestroyComputePipeline(Entry.Handle);
			}
		}
	}
	PipelineCache.clear();
	ComputePipelineCache.clear();
}

FRHIComputePipelineHandle FRenderModule::GetOrCreateComputePipeline(
	const FRHIComputePipelineDesc& Desc)
{
	if (RHI == nullptr)
	{
		return {};
	}

	const std::uint64_t Hash = HashComputePipelineDesc(Desc);
	for (const FComputePipelineCacheEntry& Entry : ComputePipelineCache)
	{
		if (Entry.Hash == Hash && Entry.PushConstantBytes == Desc.PushConstantBytes
			&& Entry.UniformBindingCount == Desc.UniformBindingCount
			&& Entry.SampledTextureBindingCount == Desc.SampledTextureBindingCount
			&& Entry.StorageBufferBindingCount == Desc.StorageBufferBindingCount
			&& Entry.StorageImageBindingCount == Desc.StorageImageBindingCount
			&& Entry.bUseBindlessSet1 == Desc.bUseBindlessSet1
			&& Entry.Handle.IsValid())
		{
			return Entry.Handle;
		}
	}

	const FRHIComputePipelineHandle Created = RHI->CreateComputePipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("Render", "compute pipeline creation failed ('{}')", Desc.DebugName);
		return {};
	}

	FComputePipelineCacheEntry Entry{};
	Entry.Hash                      = Hash;
	Entry.PushConstantBytes         = Desc.PushConstantBytes;
	Entry.UniformBindingCount       = Desc.UniformBindingCount;
	Entry.SampledTextureBindingCount = Desc.SampledTextureBindingCount;
	Entry.StorageBufferBindingCount  = Desc.StorageBufferBindingCount;
	Entry.StorageImageBindingCount   = Desc.StorageImageBindingCount;
	Entry.bUseBindlessSet1           = Desc.bUseBindlessSet1;
	Entry.Handle                    = Created;
	ComputePipelineCache.push_back(Entry);

	MAHO_LOG_INFO("Render", "compute PSO cache miss -> created pipeline '{}' (cached={})",
		Desc.DebugName, ComputePipelineCache.size());
	return Created;
}

bool FRenderModule::GetLastFrameGpuTimings(std::vector<FRDGPassGpuTiming>& OutTimings) const
{
	const std::lock_guard Lock(TimingMutex);
	OutTimings = LastFrameGpuTimings;
	return !OutTimings.empty();
}

bool FRenderModule::GetExecutedPassOrder(std::vector<ERenderPassId>& OutOrder) const
{
	// The PUBLISHED copy is the read-only view: `BuildFrame` refreshes it at the tail of every frame from
	// the RDG's own ring entry, so one lock and one copy answer for any thread -- a diagnostic panel, a
	// CI probe, a future replay validator. A Shipping build never publishes (the RDG's recording is
	// compiled out), so it answers `false` with an empty vector rather than a stale sequence.
	const std::lock_guard Lock(FrameOrderMutex);
	OutOrder = LastExecutedPassOrder;
	return !OutOrder.empty();
}

void FRenderModule::PublishGpuTimings(std::vector<FRDGPassGpuTiming>&& Timings)
{
	const std::lock_guard Lock(TimingMutex);
	LastFrameGpuTimings = std::move(Timings);
}

// ── Frame construction ──────────────────────────────────────────────────────────────────

FRHIExtent2D FRenderModule::ResolveSwapchainExtent()
{
	const FRHIExtent2D Fallback{ KFallbackTargetWidth, KFallbackTargetHeight };
	if (RHI == nullptr)
	{
		return Fallback;
	}

	const FRHIExtent2D SwapchainExtent = RHI->GetSwapchainExtent();
	if (SwapchainExtent.Width > 0 && SwapchainExtent.Height > 0)
	{
		LastSwapchainExtent = SwapchainExtent;
		return SwapchainExtent;
	}

	if (RHI->IsHeadless())
	{
		if (IPlatform* Platform = GetPlatform())
		{
			if (Platform->GetWidth() > 0 && Platform->GetHeight() > 0)
			{
				LastSwapchainExtent = FRHIExtent2D{ Platform->GetWidth(), Platform->GetHeight() };
				return LastSwapchainExtent;
			}
		}
	}

	// Windowed but minimized (0x0): keep the last off-screen size and keep rendering. The submit then
	// takes its no-present branch, so a minimized window costs nothing and crashes nothing.
	if (LastSwapchainExtent.Width > 0 && LastSwapchainExtent.Height > 0)
	{
		return LastSwapchainExtent;
	}
	LastSwapchainExtent = Fallback;
	return LastSwapchainExtent;
}

FTaskHandle FRenderModule::AddPresentPass(FTaskSystem& System, std::size_t Slot)
{
	IRHI* const Rhi = RHI;

	// DYNAMIC present source (never a hard-coded target): the frame starts with NO source, and a
	// project-side stage that owns the final picture names it during setup (the game composite pass
	// names its output, the editor shell pass names its canvas). A frame whose owner named none is
	// still SUBMITTED below — only the present is skipped, which is the legal headless / off-screen
	// behaviour instead of presenting an arbitrary image.
	const FRDGTextureHandle PresentSourceHandle = Builder.GetPresentSource();
	const FRHITextureHandle  PresentSrcTexture  =
		Builder.ResolveActiveTexture(PresentSourceHandle);

	const std::uint32_t                          RecordedPassCount = Builder.GetPassCount();
	const std::span<const FRHICommandListHandle> RecordedHandles   = Builder.GetPassCommandHandles();

	FTaskHandle PresentHandle{};
	if (PresentSourceHandle.IsValid())
	{
		// 1) Present: the ONLY thing this pass records is the final `ColorAttachment -> TransferSrc`
		//    transition (derived by the RDG from the declared read state); it must happen before the
		//    RHI's present blit, which is why it lives in its own command list ordered last.
		PresentHandle = Builder.AddPass("Render.PresentPass",
			[this, PresentSourceHandle, RecordedPassCount,
				RecordedHandles](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				(void)Pass.ReadTexture(PresentSourceHandle, ERHITextureState::TransferSrc);

				FTaskBuilder& TaskBuilder = Pass.GetTaskBuilder();
				for (std::uint32_t Index = 0; Index < RecordedPassCount; ++Index)
				{
					TaskBuilder.DependsOn(Builder.GetPassTaskHandle(Index));
				}
				(void)TaskBuilder.ReadSpan(RecordedHandles);

				return [](const FRDGPassContext& Context)
				{
					// Nothing to record beyond the derived barrier: `AcquireCommandList`/`Begin`/`End`
					// and the barrier are handled by the RDG execute wrapper.
					(void)Context;
				};
			},
			ERenderPassId::Present);
	}

	// Seal setup before a worker can publish the result. Every pass, including
	// a failed producer, participates in this join. Empty graphs still submit
	// an empty batch and own a real fence.
	Builder.EndFrame();
	const auto AllHandles = Builder.GetPassCommandHandles();
	const bool bReady = Builder.IsSetupValid()
		&& (!PresentSourceHandle.IsValid() || (PresentHandle.IsValid() && PresentSrcTexture.IsValid()));
	LastSubmitTaskHandle = System.AddTask("Render.SubmitFrame",
		[this, Rhi, Slot, PresentSrcTexture, AllHandles, bReady](FTaskBuilder& TaskBuilder)
		{
			auto CommandHandles = TaskBuilder.ReadSpan(AllHandles);
			for (std::uint32_t Index = 0; Index < Builder.GetPassCount(); ++Index)
			{
				TaskBuilder.DependsOn(Builder.GetPassTaskHandle(Index));
			}
			return [this, Rhi, Slot, PresentSrcTexture, CommandHandles, bReady]()
			{
				bool bComplete = bReady;
				for (std::uint32_t Index = 0; Index < CommandHandles.size(); ++Index)
				{
					if (!CommandHandles[Index].IsValid())
					{
						MAHO_LOG_ERROR("Render", "rejecting frame: pass '{}' failed (slot={})",
							Builder.GetPassName(Index), Slot);
						bComplete = false;
						break;
					}
				}
				try
				{
					if (bComplete && !Rhi->SubmitFrameAndPresent(Slot, CommandHandles.View(),
						PresentSrcTexture, &LastFrameReceipt))
					{
						MAHO_LOG_ERROR("Render", "frame submit/present failed (slot={}, submitted epoch={})",
							Slot, LastFrameReceipt.Epoch);
					}
				}
				catch (...)
				{
					MAHO_LOG_ERROR("Render", "submission threw (slot={})", Slot);
				}
				Builder.ResolveSubmission(LastFrameReceipt);
#if MAHO_DO_CHECK
				const std::lock_guard Lock(FrameOrderMutex);
				if (LastFrameReceipt.Epoch != 0)
				{
					(void)Builder.GetLastCompletedPassOrder(LastExecutedPassOrder);
				}
#endif
			};
		});
	if (!LastSubmitTaskHandle.IsValid())
	{
		for (std::uint32_t Index = 0; Index < Builder.GetPassCount(); ++Index)
		{
			const auto Task = Builder.GetPassTaskHandle(Index);
			if (Task.IsValid()) System.Wait(Task);
		}
		Builder.ResolveSubmission({});
	}

	return LastSubmitTaskHandle;
}

void FRenderModule::BuildPlannedFrame(FTaskSystem& System, const FFrameAdvance& Adv, FRDGPlan Plan)
try
{
	// A rejected frame has no join. Never expose a completed task from an earlier frame.
	LastSubmitTaskHandle = {};
	LastFrameReceipt = {};
	if (!bInitialized || RHI == nullptr || FrameSlotCount == 0)
	{
		return;
	}

	if (Adv.Frame == 0 || Adv.Frame != System.Frame() || Adv.Slot != System.Slot()
		|| Adv.Slot >= FrameSlotCount || System.FramesInFlight() != FrameSlotCount)
	{
		MAHO_LOG_ERROR("Render", "frame advance did not match the active task system and device ring");
		return;
	}
	const std::size_t Slot = Adv.Slot;
	FrameNumber            = Adv.Frame;
	FrameExtent            = ResolveSwapchainExtent();

	// The previous frame was waited by the host before this call, so textures it retired can go now.
	ReapRetiredTextures(FrameNumber);

	// 1) Ring admission. EVERY pass depends on this task, so no pass can acquire a command list from a
	//    pool that is still about to be reset for this ring position.
	IRHI* const       Rhi       = RHI;
	bAdmitted = false;
	const FTaskHandle Admission = System.AddTask("Render.BeginFrameSlot",
		[this, Rhi, Slot](FTaskBuilder&)
		{
			return [this, Rhi, Slot]()
			{
				bAdmitted = Rhi->BeginFrameSlot(Slot);
				// This task owns the outgoing slot until the existing admission join. Publish
				// the legacy view before resizing or reusing any of its records or queries.
				if (bAdmitted) PublishGpuTimings(Builder.RetiredGpuTimings(Slot));
			};
		});
	if (!Admission.IsValid()) return;

	// 2) This frame's named-target snapshot. Each entry carries THIS ring slot's texture, so the RDG's
	//    `ImportRenderTarget(Name)` never has to consult a second owner. An out-of-range slot snapshots
	//    nothing and logs; that cannot happen for a slot this module computed, and it is refused rather
	//    than folded onto another ring position.
	std::vector<FRDGNamedTarget> NamedTargets = SnapshotNamedTargets(Slot);

	// The eager snapshot covers targets that already existed; the lazy resolver covers the ones this
	// frame's `Setup` stage creates (they are created while the frame is open, by definition).
	FNamedTargetResolveContext ResolveContext{ this, Slot };

	FRDGFrameDesc FrameDesc{};
	FrameDesc.Plan                = Plan;
	FrameDesc.SwapchainExtent     = FrameExtent;
	FrameDesc.NamedTargets        = NamedTargets;
	FrameDesc.NamedTargetUserData = &ResolveContext;
	FrameDesc.ResolveNamedTarget  = &FRenderModule::ResolveNamedTargetCallback;

	// A feature may populate this slot's mapped upload range during setup.
	// Complete only this slot's fence before allowing any such CPU writes.
	System.Wait(Admission);
	if (!bAdmitted || !Builder.BeginFrame(System, Slot, FrameDesc, Admission, Adv.Frame))
	{
		// The RDG refused the ring position (it already logged why): do NOT contribute passes to a frame
		// that is not open, and do not submit one either. The ring position is simply skipped this frame.
		MAHO_LOG_ERROR("Render", "frame {} skipped: the RDG refused ring slot {} of {}",
			Adv.Frame, Slot, FrameSlotCount);
		return;
	}

	// 3) Every registered feature contributes its own passes to the SAME flat task system — in a
	//    DECLARED STAGE order, never in registration order. A copy of the count is used so a feature
	//    registering during setup cannot invalidate the scan.
	const std::size_t FeatureCount = Features.size();
	for (const ERenderFeatureStage Stage : KRenderStageOrder)
	{
		for (std::size_t Index = 0; Index < FeatureCount; ++Index)
		{
			IRenderFeature* Feature = Features[Index];
			if (Feature != nullptr && Feature->GetStage() == Stage)
			{
				Feature->SetupPasses(Builder, Adv);
			}
		}
	}

	// 4) Optional present barrier + submit.
	(void)AddPresentPass(System, Slot);

	// First-frame observable: the SUBMISSION order of every pass of frame 1, as one line, so
	// "3D before UI" is verifiable by eye and a stage regression names itself.
	if (Adv.Frame == 1)
	{
		std::string Order;
		for (std::uint32_t Index = 0; Index < Builder.GetPassCount(); ++Index)
		{
			if (!Order.empty())
			{
				Order += " -> ";
			}
			Order += Builder.GetPassName(Index);
		}
		MAHO_LOG_INFO("Render", "frame 1 pass order: {}", Order);
	}

#if MAHO_DO_CHECK
	if (Adv.Frame == 1)
	{
		// The first frame reports the contract's own verdict next to the pass-order line: "the contract
		// saw this sequence and it is legal" is what makes a green log mean something.
		MAHO_LOG_INFO("Render", "frame 1 frame-order contract: {} (recorded passes={}, violations={})",
			ToString(Builder.GetFirstFrameOrderViolation()), Builder.GetPassCount(),
			Builder.GetFrameOrderViolationCount());
	}
#endif

	// One-shot pool report: from the second frame on, the transient pool must be serving from already
	// allocated images (created stays at K, reused grows), which is the observable "no vkCreateImage in
	// steady state" property.
	if (Adv.Frame == 2 || Adv.Frame == 20)
	{
		MAHO_LOG_INFO("Render",
			"flat RDG frame: passes={} transientTextures={} transientCreated={} transientReused={} "
			"bufferCreated={} bufferReused={}",
			Builder.GetPassCount(), Builder.GetTransientTextureCount(),
			Builder.GetTransientCreateCount(), Builder.GetTransientReuseCount(),
			Builder.GetTransientBufferCreateCount(), Builder.GetTransientBufferReuseCount());
	}
}
catch (...)
{
	// A task registration can throw after enqueueing work but before delivering
	// its handle. Only this exceptional boundary needs a whole CPU graph join.
	System.Wait();
	Builder.ResolveSubmission(LastFrameReceipt);
	MAHO_LOG_ERROR("Render", "graph setup failed (slot={}, epoch={})", Adv.Slot, LastFrameReceipt.Epoch);
}

} // namespace

} // namespace Maho::Render

// F3-F7 / M0: `ShaderProgram` stays a Runtime dependency (Runtime -> Runtime, legal) because
// `Public/Render/ShaderProgramDesc.h` takes its stage / platform enumerations from
// `<Shader/ShaderPlatform.h>`, and `Public/Render/GpuSkinning.h` acquires its kernel through
// `IShaderProgramLibrary::AcquireProgramForDevice`. Since M1 this module owns NO `CompileGlsl*` bridge:
// `IRenderService` has no compile entry point at all, so nothing here forwards to the fallback compiler.
// `ShaderProgramCompiler` is DELIBERATELY absent: it is a `TYPE Compiler` plugin, it registers itself
// INTO `ShaderProgram` at its own `Startup()`, and a link / include / dependency edge from this DLL to it
// would make a shipped build impossible to produce. `maho_finalize_module_manifest()` enforces that at
// configure time.
static constexpr const char* KRenderDependencies[] = { "RHI", "Platform", "Log", "ShaderProgram", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::Render::FRenderModule, "Render", KRenderDependencies)
