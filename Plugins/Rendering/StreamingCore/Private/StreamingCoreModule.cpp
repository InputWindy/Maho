/// @file
/// @brief `StreamingCore` module: registers the anonymous `IStreamingCoreService` and owns the GPU half of
///        the four Wave 1 shared bases.
///
/// GPU OWNERSHIP (one set, process-wide -- never one per consumer):
///   - `StreamingCore.FeedbackProduce`  -- the 1 000 000-thread simulated pixel flood;
///   - `StreamingCore.FeedbackCompact`  -- MurmurMix + open addressing + `atomicCompSwap` (UE port);
///   - `StreamingCore.FeedbackFinalize` -- the compact unique-request emit;
///   - `StreamingCore.InstanceScatter`  -- the delta scatter of the B5 instance table.
/// Plus the resident buffers each one needs and the two 4-deep readback rings that drain them.
///
/// EVERY recorded pass follows the same three rules, which is what makes the "0 blocking uploads /
/// 0 blocking readbacks" gate satisfiable:
///   1. uploads go into a persistent `CpuToGpu` buffer (`IRHI::UploadBuffer` -> `memcpy`, NOT counted as a
///      blocking upload);
///   2. the GPU writes into `GpuOnly` storage buffers owned by this module, never into a staging buffer;
///   3. the drain is a `CopyBuffer` into a persistently mapped `GpuToCpu` ring slot, gated by
///      `IRHI::IsFrameEpochComplete`, so no call ever waits for the device.
///
/// Zero cross-plugin `.lib`: `Render.Interfaces` / `Log.Interfaces` / `Diag.Interfaces` are include-path-only
/// targets, and the two run-time services this module needs are looked up anonymously: `RHI` through
/// `Maho::GetRHI()` and the GLSL -> SPIR-V path through `Maho::GetShaderProgramLibrary()` (the four
/// kernels are acquired from `IShaderProgramLibrary`, never from a renderer entry point).
/// `dumpbin /DEPENDENTS StreamingCore.dll` therefore lists
/// `MahoCore.dll + KERNEL32.dll + MSVC CRT` and nothing else.
#include <Core/Module/Module.h>
#include <Diag/IDiag.h>
#include <Log/ILog.h>
#include <RHI/IRHI.h>
#include <RHI/RHIDeferredDestroy.h>
#include <Render/IRender.h>
#include <Render/ShaderProgramDesc.h>
#include <Shader/IShaderProgramLibrary.h>
#include <StreamingCore/IStreamingCore.h>

// The ONE splice of the generated GPU blocks (`Public/StreamingCore/Shaders/Blocks/*.block` ->
// `GeneratedUboLayout/*.generated.h`) and the compile-time proof that the Set 0 storage run this plugin's
// pipelines declare is the run its shaders declare. Included AFTER the public headers because it pins
// their `offsetof`-based `static_assert`s, and OUTSIDE the anonymous namespace because the generated
// headers are included inside `namespace Maho`.
#include "StreamingCoreShaderBlocks.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU constants
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Threads per workgroup of every kernel in this module (must match `local_size_x` in the GLSL).
constexpr std::uint32_t KStreamingCoreGroupSize = 64u;

/// @brief The four words of the compaction stats block: the CPU mirror of the `StreamingHashStats` SSBO.
///
/// The GPU writes `uStats[0..3]` (`Public/StreamingCore/Shaders/Blocks/StreamingHashStats.block`); this
/// record is what the module creates that buffer for, zeroes with `FillBuffer` and `memcpy`s back out of
/// the readback ring. Sizing every one of those from `sizeof(...)` is what keeps the SSBO, the fill range
/// and the drain copy one number instead of three that can drift apart.
struct FFeedbackStatsGpu
{
	std::uint32_t ProbeOverflow  = 0u; ///< `uStats[0]`: the probe budget ran out this burst
	std::uint32_t ClaimedBuckets = 0u; ///< `uStats[1]`: buckets the compaction actually claimed
	std::uint32_t AcceptedHits   = 0u; ///< `uStats[2]`: accepted request hits (the CPU's twin counter)
	std::uint32_t Reserved       = 0u; ///< `uStats[3]`: reserved, written 0 by the `FillBuffer`
};

static_assert(sizeof(FFeedbackStatsGpu) == 16u,
	"the stats SSBO is four 32-bit words (`uint uStats[]` in StreamingHashStats.block): 3 counters + reserved");
static_assert(std::is_trivially_copyable_v<FFeedbackStatsGpu>
		&& std::is_standard_layout_v<FFeedbackStatsGpu>,
	"the stats record is memcpy'd straight out of the readback ring, so it may carry no padding or vtable");

/// @brief Bytes of the compaction stats block -- `sizeof` of the record the GPU writes and the CPU reads.
constexpr std::uint32_t KFeedbackStatsBytes =
	static_cast<std::uint32_t>(sizeof(FFeedbackStatsGpu));

/// @brief Words of the compact output header (`unique, overflow, totalHits`).
constexpr std::uint32_t KCompactHeaderWords = 3u;

/// @brief Words per unique request in the compact output (`rid, pages, priority, hits, key`).
constexpr std::uint32_t KCompactWordsPerRequest = 5u;

/// @brief The largest bucket count the module will ever allocate (`1 << 20` buckets = 16 MiB).
constexpr std::uint32_t KFeedbackMaxBuckets = 1u << 20u;

/// @brief The largest simulated flood the module accepts (`4 194 304` = 2048 x 2048 pixels).
constexpr std::uint32_t KFeedbackMaxThreads = 1u << 22u;

/// @brief Ring slot size for the feedback drain (`512 KiB`; the compact array is at most ~330 KiB).
constexpr std::uint32_t KFeedbackReadbackBytes = 512u * 1024u;

/// @brief Ring slot size for the instance drain (`2 MiB`: 10 000 x (32 + 64) B with headroom).
constexpr std::uint32_t KInstanceReadbackBytes = 2u * 1024u * 1024u;

/// @brief The default linear-probe budget (UE's `MaxLinearProbingSteps`).
constexpr std::uint32_t KFeedbackDefaultProbeSteps = 32u;

/// @brief One feedback compaction's GPU resources.
struct FFeedbackGpuResources
{
	Maho::FRHIBufferHandle RequestBuffer{};
	Maho::FRHIBufferHandle HashBuffer{};
	Maho::FRHIBufferHandle StatsBuffer{};
	Maho::FRHIBufferHandle CompactBuffer{};

	Maho::FRHIComputePipelineHandle ProducePipeline{};
	Maho::FRHIComputePipelineHandle HashPipeline{};
	Maho::FRHIComputePipelineHandle FinalizePipeline{};

	std::uint32_t RequestCapacity = 0; ///< request records the request buffer holds
	std::uint32_t BucketCount     = 0; ///< buckets in the hash table
	std::uint32_t CompactCapacity = 0; ///< unique requests the compact buffer holds

	Maho::FStreamingReadbackRing Readback;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return RequestBuffer.IsValid() && HashBuffer.IsValid() && StatsBuffer.IsValid()
			&& CompactBuffer.IsValid() && ProducePipeline.IsValid() && HashPipeline.IsValid()
			&& FinalizePipeline.IsValid();
	}
};

/// @brief The instance table's GPU resources.
struct FInstanceGpuResources
{
	Maho::FRHIBufferHandle BoundsBuffer{};
	Maho::FRHIBufferHandle MetaBuffer{};
	Maho::FRHIBufferHandle CustomDataBuffer{};
	Maho::FRHIBufferHandle DeltaBuffer{};

	Maho::FRHIComputePipelineHandle ScatterPipeline{};

	std::uint32_t Capacity = 0; ///< instance slots the resident buffers hold

	Maho::FStreamingReadbackRing Readback;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return BoundsBuffer.IsValid() && MetaBuffer.IsValid() && CustomDataBuffer.IsValid()
			&& DeltaBuffer.IsValid() && ScatterPipeline.IsValid();
	}
};

} // namespace

namespace
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The module
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The anonymous `StreamingCore` module: `IModule` lifecycle plus the whole service.
class FStreamingCoreModule final : public Maho::IModule, public Maho::IStreamingCoreService
{
public:
	// ── IModule ───────────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool Startup(Maho::FModuleContext& Context) override;
	void               Shutdown(Maho::FModuleContext& Context) override;

	// ── IStreamingCoreService: B2 ─────────────────────────────────────────────────────────

	[[nodiscard]] Maho::FShaderBindingRegistry& GetBindingRegistry() noexcept override
	{
		return Bindings;
	}
	[[nodiscard]] const Maho::FShaderBindingRegistry& GetBindingRegistry() const noexcept override
	{
		return Bindings;
	}
	[[nodiscard]] std::uint32_t GetAbiVersion() const noexcept override
	{
		return Maho::KStreamingCoreAbiVersion;
	}
	[[nodiscard]] bool BuildSceneGlobalBindings(const Maho::IRHI* RHIReference,
		std::uint64_t SubmitEpoch, Maho::FSceneGlobalBindingsUbo& Out) const override;

	// ── IStreamingCoreService: B3 ─────────────────────────────────────────────────────────

	[[nodiscard]] bool RunFeedbackCompactionBurst(Maho::IRHI& RHIReference, Maho::IRHICommandList& List,
		const Maho::FStreamingFeedbackCompactionDesc& Desc, std::uint64_t SubmitEpoch) override;
	[[nodiscard]] bool LockFeedbackCompaction(Maho::IRHI& RHIReference,
		Maho::FStreamingFeedbackCompactionResult& OutResult) override;

	// ── IStreamingCoreService: B5 ─────────────────────────────────────────────────────────

	[[nodiscard]] bool UploadInstanceTable(Maho::IRHI& RHIReference, Maho::IRHICommandList& List,
		Maho::FUnifiedInstanceTable& Table, std::uint64_t SubmitEpoch) override;
	[[nodiscard]] bool LockInstanceTable(Maho::IRHI& RHIReference,
		Maho::FInstanceTableReadback& OutResult) override;
	[[nodiscard]] Maho::FStreamingCoreGpuHandles GetInstanceGpuHandles() const noexcept override;

	// ── IStreamingCoreService: observation / lifetime ────────────────────────────────────

	[[nodiscard]] const Maho::FStreamingCoreGpuStats& GetGpuStats() const noexcept override
	{
		return GpuStats;
	}
	[[nodiscard]] bool IsGpuReady() const noexcept override { return bGpuReady; }
	std::size_t        ShutdownGpu(Maho::IRHI& RHIReference) override;

private:
	// ── Registration ─────────────────────────────────────────────────────────────────────

	void RegisterEngineAbis();
	void RegisterEngineBindings();

	// ── GPU lifetime ─────────────────────────────────────────────────────────────────────

	[[nodiscard]] bool EnsureGpuReady(Maho::IRHI& RHIReference);
	[[nodiscard]] bool EnsureFeedbackResources(Maho::IRHI& RHIReference, std::uint32_t ThreadCount,
		std::uint32_t BucketCount, std::uint32_t RequiredUnique);
	[[nodiscard]] bool EnsureInstanceResources(Maho::IRHI& RHIReference, std::uint32_t Capacity);
	void               ReleaseFeedbackResources(Maho::IRHI& RHIReference);
	void               ReleaseInstanceResources(Maho::IRHI& RHIReference);

	/// @brief Creates one compute pipeline from `Source`; `false` + a log line on failure.
	///
	/// @param PushConstantBytes the `VkPushConstantRange::size` this kernel's GLSL declares. It is ALWAYS
	///        the generated `K<Prefix>BlockBytes` of the kernel's `.block` (the same constant the dispatch
	///        pushes), never a hand-written number: the range and the push are one fact.
	[[nodiscard]] bool CreateKernel(Maho::IRHI& RHIReference, std::string_view DebugName,
		const std::string& Source, std::uint32_t StorageBufferCount,
		std::uint32_t PushConstantBytes, Maho::FRHIComputePipelineHandle& OutPipeline);

	// ── State ────────────────────────────────────────────────────────────────────────────

	Maho::FShaderBindingRegistry   Bindings;
	Maho::FStreamingCoreGpuStats   GpuStats;
	Maho::FRHIDeferredDestroyQueue DeferredDestroy;

	Maho::IRHI*           RHI    = nullptr;

	FFeedbackGpuResources Feedback;
	FInstanceGpuResources Instance;

	/// @brief The pending bursts, in submission order (the ring drains FIFO, so the descriptors must too).
	std::vector<Maho::FStreamingFeedbackCompactionDesc> PendingBursts;

	/// @brief What the last accepted `UploadInstanceTable` published, for `BuildSceneGlobalBindings`.
	std::uint32_t LastInstanceLiveCount = 0;
	std::uint32_t LastInstanceCapacity  = 0;

	/// @brief `true` when the resident instance buffers were just (re)created, so the next upload is FULL.
	bool bInstanceNeedsFullUpload = false;

	std::uint32_t FeedbackDrainFrames = 0;
	bool          bGpuReady           = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Startup / shutdown
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FStreamingCoreModule::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetStreamingCore() != nullptr)
	{
		MAHO_LOG_ERROR("StreamingCore", "an IStreamingCoreService is already registered; refusing a second");
		return false;
	}

	// Every base in this plugin is HEADER-ONLY, so the service is installable in a CLI / cook process with
	// no device and no renderer: the GPU half simply reports `IsGpuReady() == false` and every consumer
	// keeps using the CPU half.
	RHI    = Maho::GetRHI();

	RegisterEngineAbis();
	RegisterEngineBindings();

	if (!Context.Services.Register<Maho::IStreamingCoreService>(
			static_cast<Maho::IStreamingCoreService*>(this)))
	{
		MAHO_LOG_ERROR("StreamingCore", "the IStreamingCoreService slot was rejected by the service registry");
		return false;
	}

	MAHO_LOG_INFO("StreamingCore",
		"installed (ABI v{}): {} shared binding slot(s) + {} engine ABI contract(s); 4-deep feedback "
		"compaction + pow2 instance delta scatter; GPU half {}",
		Maho::KStreamingCoreAbiVersion, Bindings.GetBindingCount(), Bindings.GetAbiMetaCount(),
		bGpuReady ? "ready" : "deferred (no device yet)");
	return true;
}

void FStreamingCoreModule::Shutdown(Maho::FModuleContext& Context)
{
	if (bGpuReady && RHI != nullptr)
	{
		(void)ShutdownGpu(*RHI);
	}
	if (RHI != nullptr)
	{
		(void)DeferredDestroy.FlushAllAfterWaitIdle(*RHI);
	}

	(void)Context.Services.Unregister<Maho::IStreamingCoreService>(
		static_cast<Maho::IStreamingCoreService*>(this));
	bGpuReady = false;
	MAHO_LOG_INFO("StreamingCore", "shut down ({} GPU buffer(s) / {} pipeline(s) released)",
		static_cast<std::uint32_t>(GpuStats.GpuBuffersReleased),
		static_cast<std::uint32_t>(GpuStats.GpuPipelinesReleased));
}

void FStreamingCoreModule::RegisterEngineAbis()
{
	std::size_t Registered = 0;
	for (const Maho::FEngineShaderAbiDesc& Abi : Maho::KEngineShaderAbis)
	{
		std::string Error;
		if (Bindings.RegisterAbiMeta(Abi.StructName, Maho::KStreamingCoreAbiVersion, Abi.StructByteSize,
				&Error))
		{
			++Registered;
			continue;
		}
		MAHO_LOG_ERROR("StreamingCore", "the shared ABI '{}' was refused: {}", std::string(Abi.StructName),
			Error);
	}
	MAHO_LOG_INFO("StreamingCore", "registered {} of {} engine-wide shared struct ABI(s)", Registered,
		Maho::KEngineShaderAbiCount);
	// `MAHO_LOG_INFO` is a no-op in Shipping, so the counter must still be consumed there (an unused local
	// would be a `/W4` warning, and this plugin builds warning-free in all five configurations).
	(void)Registered;
}

void FStreamingCoreModule::RegisterEngineBindings()
{
	// The Set 0 contract itself. Six subsystems register their own scopes on top of it, and the plan's W1-1
	// acceptance is exactly that all five of them can do so simultaneously without a conflict.
	struct FEntry
	{
		Maho::EShaderPassScopeType      Scope;
		std::uint32_t                   Set;
		std::uint32_t                   Binding;
		Maho::ERHIBindingDescriptorType Type;
		const char*                     Owner;
		std::uint32_t                   Abi;
		std::uint32_t                   Bytes;
	};
	const FEntry Entries[] = {
		// Set 0 slot 0: the ONE block every 3A pipeline binds (BDA + bindless indices).
		{ Maho::EShaderPassScopeType::Global, 0u, Maho::KSceneGlobalBindingsUboSlot,
			Maho::ERHIBindingDescriptorType::UniformBuffer, "FSceneGlobalBindingsUbo",
			Maho::KStreamingCoreAbiVersion,
			static_cast<std::uint32_t>(sizeof(Maho::FSceneGlobalBindingsUbo)) },
		// Set 0 storage slots 12..15: the four slots the compaction / scatter passes bind (the wave-0
		// group is 12..19, so a later pass can add a fifth / sixth buffer without moving these).
		//
		// Every number below comes from the SHADER side: `K<Prefix>Binding` is generated from the `.block`
		// that declares the block, so the descriptor-set layout reads the very literal the GLSL declares.
		// `Private/StreamingCoreShaderBlocks.h` is what makes that safe for slots that carry MORE than one
		// declaration (one buffer is declared once per access qualifier): its `static_assert`s prove that
		// all declarations of one buffer land on one slot, that the four slots are `base + 0 .. base + 3`,
		// and that they are the contiguous run `BindStorageBuffer(0u .. 3u, ...)` binds.
		//
		// The owner names are the PASS-level names this registry has always published, not block names:
		// slot 0 is the request array (declared `StreamingProduceOutput` / `StreamingHashInput` /
		// `StreamingFinalizeInput`), 1 the hash table, 2 the compact/stats buffer, 3 the scatter pass's
		// custom-data table.
		{ Maho::EShaderPassScopeType::StreamingCore, 0u, Maho::KStreamingProduceOutputBinding,
			Maho::ERHIBindingDescriptorType::StorageBuffer, "StreamingRequests",
			Maho::KStreamingCoreAbiVersion,
			static_cast<std::uint32_t>(sizeof(Maho::FStreamingRequestGpu)) },
		{ Maho::EShaderPassScopeType::StreamingCore, 0u, Maho::KStreamingHashTableBinding,
			Maho::ERHIBindingDescriptorType::StorageBuffer, "StreamingHashTable", 0u, 0u },
		{ Maho::EShaderPassScopeType::StreamingCore, 0u, Maho::KStreamingFinalizeOutputBinding,
			Maho::ERHIBindingDescriptorType::StorageBuffer, "StreamingCompactOut", 0u, 0u },
		// Slot 15 is the scatter pass's FOURTH output, i.e. the resident custom-data table
		// (`BindStorageBuffer(3u, Instance.CustomDataBuffer)`), so its ABI is the 64 B custom-data record
		// -- not the 176 B delta row, which lives at slot 0.
		{ Maho::EShaderPassScopeType::StreamingCore, 0u, Maho::KInstanceCustomTableBinding,
			Maho::ERHIBindingDescriptorType::StorageBuffer, "InstanceCustomData",
			Maho::KStreamingCoreAbiVersion,
			static_cast<std::uint32_t>(sizeof(Maho::FUnifiedInstanceCustomDataGpu)) },
		// Set 1 binding 0: the global Bindless sampled-texture table (HighEnd), for the unified pipeline.
		{ Maho::EShaderPassScopeType::Global, 1u, Maho::KSet1BindlessTableBinding,
			Maho::ERHIBindingDescriptorType::CombinedImageSampler, "GlobalBindlessTable", 0u, 0u },
	};

	for (const FEntry& Entry : Entries)
	{
		Maho::FShaderBindingDesc Desc;
		Desc.PassScope      = Entry.Scope;
		Desc.Set            = Entry.Set;
		Desc.Binding        = Entry.Binding;
		Desc.DescriptorType = Entry.Type;
		Desc.OwnerName      = Entry.Owner;
		Desc.AbiVersion     = Entry.Abi;
		Desc.StructByteSize = Entry.Bytes;
		std::string Error;
		if (!Bindings.RegisterBinding(Desc, &Error))
		{
			MAHO_LOG_ERROR("StreamingCore", "the built-in binding could not be registered: {}", Error);
		}
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B2: the unified Set 0 block
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FStreamingCoreModule::BuildSceneGlobalBindings(const Maho::IRHI* RHIReference,
	std::uint64_t SubmitEpoch, Maho::FSceneGlobalBindingsUbo& Out) const
{
	Out = Maho::FSceneGlobalBindingsUbo{};
	Out.AbiVersion       = Maho::KStreamingCoreAbiVersion;
	Out.InstanceCount    = LastInstanceLiveCount;
	Out.InstanceCapacity = LastInstanceCapacity;
	Out.Reserved         = static_cast<std::uint32_t>(SubmitEpoch & 0xFFFFFFFFull);

	if (!bGpuReady || RHIReference == nullptr)
	{
		// No device: every address stays 0 and every bindless slot stays `KInvalidBindlessIndex`, which is
		// precisely the contract a Desktop-tier consumer already has to handle.
		return false;
	}

	Out.InstanceBoundsBda     = RHIReference->GetBufferDeviceAddress(Instance.BoundsBuffer);
	Out.InstanceMetaBda       = RHIReference->GetBufferDeviceAddress(Instance.MetaBuffer);
	Out.InstanceCustomDataBda = RHIReference->GetBufferDeviceAddress(Instance.CustomDataBuffer);
	Out.MaterialParamBda      = 0; // owned by `Plugins/Rendering/Material`; it fills this slot itself
	Out.FeedbackHashBda       = RHIReference->GetBufferDeviceAddress(Feedback.HashBuffer);

	// The four bindless slots stay invalid until their owner registers a texture: this plugin owns none of
	// those textures, and inventing a slot index would be exactly the silent mismatch W1-1 removes.
	Out.CsmAtlasBindlessSlot             = Maho::KInvalidBindlessIndex;
	Out.SurfaceCacheRadianceBindlessSlot = Maho::KInvalidBindlessIndex;
	Out.SkyCubeBindlessSlot              = Maho::KInvalidBindlessIndex;
	Out.VtAtlasBindlessSlot              = Maho::KInvalidBindlessIndex;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// GPU lifetime
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FStreamingCoreModule::EnsureGpuReady(Maho::IRHI& RHIReference)
{
	if (bGpuReady)
	{
		return true;
	}
	RHI = &RHIReference;
	if (Maho::GetShaderProgramLibrary() == nullptr)
	{
		// No shader-program library -> no GLSL -> SPIR-V path: the CPU half keeps working and the GPU
		// entry points report `false`. This is the ONLY external service the GPU half needs besides the
		// device itself (the four kernels are acquired by the library, not compiled by a renderer).
		return false;
	}
	return true;
}

bool FStreamingCoreModule::CreateKernel(Maho::IRHI& RHIReference, std::string_view DebugName,
	const std::string& Source, std::uint32_t StorageBufferCount, std::uint32_t PushConstantBytes,
	Maho::FRHIComputePipelineHandle& OutPipeline)
{
	std::vector<std::uint32_t> Spirv;
	// `DebugName` is the kernel's own name (`"StreamingCore.FeedbackCompact"`, ...), so it becomes the
	// ShaderDDC label AND the compiler's diagnostic label: one string identifies the stage everywhere.
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(Source, Maho::EShaderStageType::Compute, DebugName, Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("StreamingCore", "the '{}' kernel failed to compile", std::string(DebugName));
		return false;
	}

	Maho::FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = Spirv;
	Desc.PushConstantBytes          = PushConstantBytes;
	Desc.UniformBindingCount        = 0u;
	Desc.SampledTextureBindingCount = 0u;
	Desc.StorageBufferBindingCount  = StorageBufferCount;
	Desc.StorageImageBindingCount   = 0u;
	Desc.bUseBindlessSet1           = false;
	Desc.DebugName                  = DebugName;

	OutPipeline = RHIReference.CreateComputePipeline(Desc);
	if (!OutPipeline.IsValid())
	{
		MAHO_LOG_ERROR("StreamingCore", "the '{}' pipeline could not be created", std::string(DebugName));
		return false;
	}
	++GpuStats.GpuPipelinesCreated;
	return true;
}

bool FStreamingCoreModule::EnsureFeedbackResources(Maho::IRHI& RHIReference, std::uint32_t ThreadCount,
	std::uint32_t BucketCount, std::uint32_t RequiredUnique)
{
	if (!EnsureGpuReady(RHIReference))
	{
		return false;
	}
	if (ThreadCount == 0u || ThreadCount > KFeedbackMaxThreads)
	{
		MAHO_LOG_ERROR("StreamingCore", "the feedback burst asked for {} threads (max {})", ThreadCount,
			KFeedbackMaxThreads);
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}

	// A power-of-two bucket count is what the kernel's `(Home + Step) & BucketMask` requires.
	std::uint32_t EffectiveBuckets = 1u;
	while (EffectiveBuckets < BucketCount)
	{
		EffectiveBuckets <<= 1u;
	}
	EffectiveBuckets = (std::min)(EffectiveBuckets, KFeedbackMaxBuckets);
	// The table must be able to hold every DISTINCT request the burst will produce (the flood size is
	// irrelevant: a million hits over 3969 pages needs 3969 buckets, not a million). A table below that
	// would overflow by DESIGN, so refusing is honest rather than silently losing pages.
	if (EffectiveBuckets < RequiredUnique)
	{
		MAHO_LOG_ERROR("StreamingCore",
			"the feedback hash table ({} buckets) cannot hold the {} distinct requests of the burst",
			EffectiveBuckets, RequiredUnique);
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}

	if (Feedback.RequestCapacity >= ThreadCount && Feedback.BucketCount == EffectiveBuckets
		&& Feedback.CompactCapacity >= EffectiveBuckets && Feedback.IsValid())
	{
		return true;
	}

	// A resize retires the old buffers through the deferred-destroy queue: the previous frame's compaction
	// may still be reading them.
	ReleaseFeedbackResources(RHIReference);

	Maho::FRHIBufferDesc RequestDesc{};
	RequestDesc.SizeBytes = static_cast<std::uint64_t>(ThreadCount)
		* sizeof(Maho::FStreamingRequestGpu);
	RequestDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	RequestDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	RequestDesc.DebugName = "StreamingCore.FeedbackRequests";
	Feedback.RequestBuffer = RHIReference.CreateBuffer(RequestDesc);
	++GpuStats.GpuBuffersCreated;

	Maho::FRHIBufferDesc HashDesc{};
	HashDesc.SizeBytes = static_cast<std::uint64_t>(EffectiveBuckets) * 4u * sizeof(std::uint32_t);
	HashDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst;
	HashDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	HashDesc.DebugName = "StreamingCore.FeedbackHashTable";
	Feedback.HashBuffer = RHIReference.CreateBuffer(HashDesc);
	++GpuStats.GpuBuffersCreated;

	Maho::FRHIBufferDesc StatsDesc{};
	StatsDesc.SizeBytes = KFeedbackStatsBytes;
	// `TransferDst` for the per-burst `FillBuffer`, `TransferSrc` for the copy into the readback ring (the
	// stats block travels in the SAME round as the compact array, right behind it).
	StatsDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferDst
		| Maho::ERHIBufferUsage::TransferSrc;
	StatsDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	StatsDesc.DebugName = "StreamingCore.FeedbackStats";
	Feedback.StatsBuffer = RHIReference.CreateBuffer(StatsDesc);
	++GpuStats.GpuBuffersCreated;

	Maho::FRHIBufferDesc CompactDesc{};
	CompactDesc.SizeBytes = (static_cast<std::uint64_t>(KCompactHeaderWords)
								+ static_cast<std::uint64_t>(EffectiveBuckets) * KCompactWordsPerRequest)
		* sizeof(std::uint32_t);
	// `TransferDst` is required by the `FillBuffer` that zeroes the three header words (the unique /
	// overflow / hit counters), and `TransferSrc` by the copy into the readback ring.
	CompactDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc
		| Maho::ERHIBufferUsage::TransferDst;
	CompactDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	CompactDesc.DebugName = "StreamingCore.FeedbackCompact";
	Feedback.CompactBuffer = RHIReference.CreateBuffer(CompactDesc);
	++GpuStats.GpuBuffersCreated;

	Feedback.RequestCapacity = ThreadCount;
	Feedback.BucketCount     = EffectiveBuckets;
	Feedback.CompactCapacity = EffectiveBuckets;

	// The three kernels: the priority prelude is part of every feedback stage, so the GLSL and the CPU twin
	// share one formula (W1-2's "CPU + GLSL same-source function").
	//
	// Each kernel's block declarations are NOT in its `.glsl`: the file keeps one `//@MAHO_UBO_BLOCK@` line
	// per declaration, exactly where the hand-written
	// `layout(std430, ...) buffer ... { ... };` / `layout(push_constant) uniform ... { ... } uX;` used to
	// sit. Since F2 nothing here searches for that line: the kernel IS a `constexpr FShaderProgramDesc`
	// (`Private/StreamingCoreShaderBlocks.h`, section 3) -- `Preamble` + the priority prelude + each
	// generated declaration at its position -- and `AssembleShaderProgram` is the renderer's ONE place that
	// decides the bytes. `K<Prefix>StorageBlockCount` still describes the pipeline, because it is derived
	// from the same splice list the desc was built from.
	const std::string ProduceSource =
		Maho::AssembleShaderProgram(Maho::StreamingCoreDetail::KProduceProgramDesc);
	const std::string HashSource =
		Maho::AssembleShaderProgram(Maho::StreamingCoreDetail::KCompactionProgramDesc);
	const std::string FinalSource =
		Maho::AssembleShaderProgram(Maho::StreamingCoreDetail::KFinalizeProgramDesc);

	const bool bProduce = CreateKernel(RHIReference, "StreamingCore.FeedbackProduce", ProduceSource,
		Maho::StreamingCoreDetail::KProduceStorageBlockCount, Maho::KStreamingProducePushBlockBytes,
		Feedback.ProducePipeline);
	const bool bHash = CreateKernel(RHIReference, "StreamingCore.FeedbackCompact", HashSource,
		Maho::StreamingCoreDetail::KCompactionStorageBlockCount, Maho::KStreamingCompactionPushBlockBytes,
		Feedback.HashPipeline);
	const bool bFinal = CreateKernel(RHIReference, "StreamingCore.FeedbackFinalize", FinalSource,
		Maho::StreamingCoreDetail::KFinalizeStorageBlockCount, Maho::KStreamingFinalizePushBlockBytes,
		Feedback.FinalizePipeline);
	const bool bRing = Feedback.Readback.Initialize(RHIReference, KFeedbackReadbackBytes);
	if (bRing)
	{
		// The ring owns four persistent slots: counted here so `GpuBufferLeaks` accounts for EVERY buffer
		// this plugin holds, not just the ones the module allocates directly.
		GpuStats.GpuBuffersCreated += Maho::KStreamingReadbackSlotCount;
	}

	if (!bProduce || !bHash || !bFinal || !bRing || !Feedback.IsValid())
	{
		MAHO_LOG_ERROR("StreamingCore", "the feedback GPU resources could not be created");
		ReleaseFeedbackResources(RHIReference);
		return false;
	}

	bGpuReady = true;
	MAHO_LOG_INFO("StreamingCore",
		"GPU feedback resources ready: {} request slot(s), {} bucket(s), {} compact slot(s), 4-deep "
		"readback",
		Feedback.RequestCapacity, Feedback.BucketCount, Feedback.CompactCapacity);
	return true;
}

void FStreamingCoreModule::ReleaseFeedbackResources(Maho::IRHI& RHIReference)
{
	if (Feedback.Readback.IsInitialized())
	{
		Feedback.Readback.Release(RHIReference);
		GpuStats.GpuBuffersReleased += Maho::KStreamingReadbackSlotCount;
	}
	if (Feedback.ProducePipeline.IsValid())
	{
		DeferredDestroy.EnqueueComputePipeline(Feedback.ProducePipeline, 0u, RHIReference);
		Feedback.ProducePipeline = Maho::FRHIComputePipelineHandle{};
		++GpuStats.GpuPipelinesReleased;
	}
	if (Feedback.HashPipeline.IsValid())
	{
		DeferredDestroy.EnqueueComputePipeline(Feedback.HashPipeline, 0u, RHIReference);
		Feedback.HashPipeline = Maho::FRHIComputePipelineHandle{};
		++GpuStats.GpuPipelinesReleased;
	}
	if (Feedback.FinalizePipeline.IsValid())
	{
		DeferredDestroy.EnqueueComputePipeline(Feedback.FinalizePipeline, 0u, RHIReference);
		Feedback.FinalizePipeline = Maho::FRHIComputePipelineHandle{};
		++GpuStats.GpuPipelinesReleased;
	}
	Maho::FRHIBufferHandle* Buffers[] = { &Feedback.RequestBuffer, &Feedback.HashBuffer,
		&Feedback.StatsBuffer, &Feedback.CompactBuffer };
	for (Maho::FRHIBufferHandle* Buffer : Buffers)
	{
		if (Buffer->IsValid())
		{
			DeferredDestroy.EnqueueBuffer(*Buffer, 0u, RHIReference);
			*Buffer = Maho::FRHIBufferHandle{};
			++GpuStats.GpuBuffersReleased;
		}
	}
	Feedback.RequestCapacity = 0;
	Feedback.BucketCount     = 0;
	Feedback.CompactCapacity = 0;
	PendingBursts.clear();
}

bool FStreamingCoreModule::EnsureInstanceResources(Maho::IRHI& RHIReference, std::uint32_t Capacity)
{
	if (!EnsureGpuReady(RHIReference))
	{
		return false;
	}
	if (Capacity == 0u || Capacity > Maho::KInstanceIdMaxCount)
	{
		MAHO_LOG_ERROR("StreamingCore", "the instance table asked for {} slots (max {})", Capacity,
			Maho::KInstanceIdMaxCount);
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}
	if (Instance.Capacity == Capacity && Instance.IsValid())
	{
		return true;
	}

	ReleaseInstanceResources(RHIReference);
	++GpuStats.InstanceGrowthReallocations;

	Maho::FRHIBufferDesc BoundsDesc{};
	BoundsDesc.SizeBytes = static_cast<std::uint64_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceBoundsGpu);
	BoundsDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc;
	BoundsDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	BoundsDesc.DebugName = "StreamingCore.InstanceBounds";
	Instance.BoundsBuffer = RHIReference.CreateBuffer(BoundsDesc);
	++GpuStats.GpuBuffersCreated;

	Maho::FRHIBufferDesc MetaDesc{};
	MetaDesc.SizeBytes = static_cast<std::uint64_t>(Capacity) * sizeof(Maho::FUnifiedInstanceMetaGpu);
	MetaDesc.Usage     = Maho::ERHIBufferUsage::Storage | Maho::ERHIBufferUsage::TransferSrc;
	MetaDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	MetaDesc.DebugName = "StreamingCore.InstanceMeta";
	Instance.MetaBuffer = RHIReference.CreateBuffer(MetaDesc);
	++GpuStats.GpuBuffersCreated;

	Maho::FRHIBufferDesc CustomDesc{};
	CustomDesc.SizeBytes = static_cast<std::uint64_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceCustomDataGpu);
	CustomDesc.Usage     = Maho::ERHIBufferUsage::Storage;
	CustomDesc.Memory    = Maho::ERHIMemoryUsage::GpuOnly;
	CustomDesc.DebugName = "StreamingCore.InstanceCustomData";
	Instance.CustomDataBuffer = RHIReference.CreateBuffer(CustomDesc);
	++GpuStats.GpuBuffersCreated;

	// The delta ring is `CpuToGpu`: every frame's dirty rows are a plain `memcpy`, which is what keeps
	// `IRHI::GetBlockingUploadCount()` at exactly zero across a steady-state frame.
	Maho::FRHIBufferDesc DeltaDesc{};
	DeltaDesc.SizeBytes = static_cast<std::uint64_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceScatterRowGpu);
	DeltaDesc.Usage     = Maho::ERHIBufferUsage::Storage;
	DeltaDesc.Memory    = Maho::ERHIMemoryUsage::CpuToGpu;
	DeltaDesc.DebugName = "StreamingCore.InstanceDelta";
	Instance.DeltaBuffer = RHIReference.CreateBuffer(DeltaDesc);
	++GpuStats.GpuBuffersCreated;

	Instance.Capacity = Capacity;

	// The scatter kernel: no priority prelude (it composes no quantizer), four storage blocks + the push
	// constant, and -- since F2 -- assembled from its `constexpr FShaderProgramDesc` by the renderer's ONE
	// assembler instead of by a marker splice here.
	const std::string ScatterSource =
		Maho::AssembleShaderProgram(Maho::StreamingCoreDetail::KScatterProgramDesc);
	const bool bScatter = CreateKernel(RHIReference, "StreamingCore.InstanceScatter", ScatterSource,
		Maho::StreamingCoreDetail::KScatterStorageBlockCount, Maho::KInstanceScatterPushBlockBytes,
		Instance.ScatterPipeline);
	const bool bRing    = Instance.Readback.Initialize(RHIReference, KInstanceReadbackBytes);
	if (bRing)
	{
		GpuStats.GpuBuffersCreated += Maho::KStreamingReadbackSlotCount;
	}

	if (!bScatter || !bRing || !Instance.IsValid())
	{
		MAHO_LOG_ERROR("StreamingCore", "the instance GPU resources could not be created");
		ReleaseInstanceResources(RHIReference);
		return false;
	}

	// The buffers are new: every live slot's row must be restored, not just the dirty ones.
	bInstanceNeedsFullUpload = true;
	bGpuReady                = true;
	MAHO_LOG_INFO("StreamingCore",
		"GPU instance resources ready: {} slot(s) x {} B resident + a {} B CpuToGpu delta ring",
		Instance.Capacity, Maho::KUnifiedInstanceFullBytesPerSlot,
		static_cast<std::uint64_t>(Instance.Capacity) * sizeof(Maho::FUnifiedInstanceScatterRowGpu));
	return true;
}

void FStreamingCoreModule::ReleaseInstanceResources(Maho::IRHI& RHIReference)
{
	if (Instance.Readback.IsInitialized())
	{
		Instance.Readback.Release(RHIReference);
		GpuStats.GpuBuffersReleased += Maho::KStreamingReadbackSlotCount;
	}
	if (Instance.ScatterPipeline.IsValid())
	{
		DeferredDestroy.EnqueueComputePipeline(Instance.ScatterPipeline, 0u, RHIReference);
		Instance.ScatterPipeline = Maho::FRHIComputePipelineHandle{};
		++GpuStats.GpuPipelinesReleased;
	}
	Maho::FRHIBufferHandle* Buffers[] = { &Instance.BoundsBuffer, &Instance.MetaBuffer,
		&Instance.CustomDataBuffer, &Instance.DeltaBuffer };
	for (Maho::FRHIBufferHandle* Buffer : Buffers)
	{
		if (Buffer->IsValid())
		{
			DeferredDestroy.EnqueueBuffer(*Buffer, 0u, RHIReference);
			*Buffer = Maho::FRHIBufferHandle{};
			++GpuStats.GpuBuffersReleased;
		}
	}
	Instance.Capacity         = 0;
	bInstanceNeedsFullUpload  = true;
}

std::size_t FStreamingCoreModule::ShutdownGpu(Maho::IRHI& RHIReference)
{
	const std::uint64_t BuffersBefore   = GpuStats.GpuBuffersReleased;
	const std::uint64_t PipelinesBefore = GpuStats.GpuPipelinesReleased;

	// ORDER MATTERS: wait the device FIRST, so every epoch gate is open and both the module's queue and the
	// readback rings' own queues can release their handles immediately instead of deferring a handle whose
	// owner is about to disappear. That is what makes "0 leaked GPU handles" a proof instead of a hope.
	RHIReference.WaitIdle();

	// The rings own four persistent slots each and their `Release` path is the DEFERRED one (correct while
	// frames are in flight, wrong at shutdown, where the slack epochs would never be reached again): force
	// them here, after the wait.
	if (Feedback.Readback.IsInitialized())
	{
		(void)Feedback.Readback.ReleaseAllAfterWaitIdle(RHIReference);
		GpuStats.GpuBuffersReleased += Maho::KStreamingReadbackSlotCount;
	}
	if (Instance.Readback.IsInitialized())
	{
		(void)Instance.Readback.ReleaseAllAfterWaitIdle(RHIReference);
		GpuStats.GpuBuffersReleased += Maho::KStreamingReadbackSlotCount;
	}
	ReleaseFeedbackResources(RHIReference);
	ReleaseInstanceResources(RHIReference);
	(void)DeferredDestroy.FlushAllAfterWaitIdle(RHIReference);
	bGpuReady = false;

	GpuStats.GpuBufferLeaks = static_cast<std::uint32_t>(
		(GpuStats.GpuBuffersCreated > GpuStats.GpuBuffersReleased)
			? (GpuStats.GpuBuffersCreated - GpuStats.GpuBuffersReleased) : 0u);
	GpuStats.GpuPipelineLeaks = static_cast<std::uint32_t>(
		(GpuStats.GpuPipelinesCreated > GpuStats.GpuPipelinesReleased)
			? (GpuStats.GpuPipelinesCreated - GpuStats.GpuPipelinesReleased) : 0u);

	const std::size_t Released = static_cast<std::size_t>(
		(GpuStats.GpuBuffersReleased - BuffersBefore) + (GpuStats.GpuPipelinesReleased - PipelinesBefore));
	MAHO_LOG_INFO("StreamingCore",
		"GPU shut down: {} handle(s) retired, {} buffer(s) / {} pipeline(s) still owned", Released,
		GpuStats.GpuBufferLeaks, GpuStats.GpuPipelineLeaks);
	return Released;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B3: the feedback compaction burst
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FStreamingCoreModule::RunFeedbackCompactionBurst(Maho::IRHI& RHIReference,
	Maho::IRHICommandList& List, const Maho::FStreamingFeedbackCompactionDesc& Desc,
	std::uint64_t SubmitEpoch)
{
	if (!Desc.Simulation.IsValid())
	{
		MAHO_LOG_ERROR("StreamingCore", "the feedback simulation description is not usable");
		++GpuStats.FeedbackOverflow;
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}
	if (PendingBursts.size() >= Maho::KStreamingReadbackSlotCount)
	{
		// The ring has four slots, so four bursts may be in flight; a fifth would have to block or drop.
		MAHO_LOG_WARN("StreamingCore", "a {}th feedback burst was refused (ring full)",
			static_cast<std::uint32_t>(Maho::KStreamingReadbackSlotCount));
		++GpuStats.FeedbackOverflow;
		return false;
	}
	if (!EnsureFeedbackResources(RHIReference, Desc.Simulation.ThreadCount, Desc.BucketCount,
			Desc.Simulation.GetUniqueRequestCount()))
	{
		return false;
	}

	const std::uint32_t ProbeSteps = (Desc.MaxProbeSteps > 0u) ? Desc.MaxProbeSteps
															   : KFeedbackDefaultProbeSteps;

	// ── 1) Clear the table, the stats block and the compact header ───────────────────────────────────
	// The hash table MUST be zeroed: `0` is the "empty bucket" key the claim CAS depends on.
	const std::uint64_t HashBytes = static_cast<std::uint64_t>(Feedback.BucketCount) * 4u
		* sizeof(std::uint32_t);
	const std::uint64_t CompactBytes = (static_cast<std::uint64_t>(KCompactHeaderWords)
										   + static_cast<std::uint64_t>(Feedback.CompactCapacity)
											   * KCompactWordsPerRequest)
		* sizeof(std::uint32_t);

	List.BufferBarrier(Feedback.HashBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::TransferDst);
	List.FillBuffer(Feedback.HashBuffer, 0u, HashBytes, 0u);
	List.BufferBarrier(Feedback.HashBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::StorageReadWrite);

	List.BufferBarrier(Feedback.StatsBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::TransferDst);
	List.FillBuffer(Feedback.StatsBuffer, 0u, KFeedbackStatsBytes, 0u);
	List.BufferBarrier(Feedback.StatsBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::StorageReadWrite);

	List.BufferBarrier(Feedback.CompactBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::TransferDst);
	List.FillBuffer(Feedback.CompactBuffer, 0u, KCompactHeaderWords * sizeof(std::uint32_t), 0u);
	List.BufferBarrier(Feedback.CompactBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::StorageReadWrite);

	// ── 2) Pass 1: the producer (N simulated pixels -> N request records) ────────────────────────────
	const std::uint32_t Groups = (Desc.Simulation.ThreadCount + KStreamingCoreGroupSize - 1u)
		/ KStreamingCoreGroupSize;
	Maho::FFeedbackProducePushConstants ProducePush{};
	ProducePush.ThreadCount    = Desc.Simulation.ThreadCount;
	ProducePush.SimulatedWidth = Desc.Simulation.SimulatedWidth;
	ProducePush.TileShift      = Desc.Simulation.TileShift;
	ProducePush.CategoryCount  = Desc.Simulation.CategoryCount;

	List.BufferBarrier(Feedback.RequestBuffer, Maho::ERHIBufferState::TransferDst,
		Maho::ERHIBufferState::StorageReadWrite);
	List.BindComputePipeline(Feedback.ProducePipeline);
	List.BindStorageBuffer(0u, Feedback.RequestBuffer);
	List.PushComputeConstants(Feedback.ProducePipeline, 0u, Maho::KStreamingProducePushBlockBytes,
		&ProducePush);
	List.Dispatch(Groups, 1u, 1u);
	++GpuStats.FeedbackDispatches;

	// ── 3) Pass 2: the hash build (a read -> write hazard across dispatches, explicitly ordered) ────
	List.BufferBarrier(Feedback.RequestBuffer, Maho::ERHIBufferState::StorageReadWrite,
		Maho::ERHIBufferState::StorageReadWrite);
	Maho::FFeedbackCompactionPushConstants HashPush{};
	HashPush.ThreadCount   = Desc.Simulation.ThreadCount;
	HashPush.BucketCount   = Feedback.BucketCount;
	HashPush.BucketMask    = Feedback.BucketCount - 1u;
	HashPush.MaxProbeSteps = ProbeSteps;

	List.BindComputePipeline(Feedback.HashPipeline);
	List.BindStorageBuffer(0u, Feedback.RequestBuffer);
	List.BindStorageBuffer(1u, Feedback.HashBuffer);
	List.BindStorageBuffer(2u, Feedback.StatsBuffer);
	List.PushComputeConstants(Feedback.HashPipeline, 0u, Maho::KStreamingCompactionPushBlockBytes,
		&HashPush);
	List.Dispatch(Groups, 1u, 1u);
	++GpuStats.FeedbackDispatches;

	// ── 4) Pass 3: the compact emit (one bucket per thread) ─────────────────────────────────────────
	List.BufferBarrier(Feedback.HashBuffer, Maho::ERHIBufferState::StorageReadWrite,
		Maho::ERHIBufferState::StorageReadWrite);
	List.BufferBarrier(Feedback.CompactBuffer, Maho::ERHIBufferState::StorageReadWrite,
		Maho::ERHIBufferState::StorageReadWrite);
	const std::uint32_t FinalGroups = (Feedback.BucketCount + KStreamingCoreGroupSize - 1u)
		/ KStreamingCoreGroupSize;
	Maho::FFeedbackFinalizePushConstants FinalPush{};
	FinalPush.BucketCount = Feedback.BucketCount;
	FinalPush.MaxRequests = Feedback.CompactCapacity;

	List.BindComputePipeline(Feedback.FinalizePipeline);
	List.BindStorageBuffer(0u, Feedback.RequestBuffer);
	List.BindStorageBuffer(1u, Feedback.HashBuffer);
	List.BindStorageBuffer(2u, Feedback.CompactBuffer);
	List.PushComputeConstants(Feedback.FinalizePipeline, 0u, Maho::KStreamingFinalizePushBlockBytes,
		&FinalPush);
	List.Dispatch(FinalGroups, 1u, 1u);
	++GpuStats.FeedbackDispatches;

	// ── 5) Queue the non-blocking drain (the ring barriers the copy source itself) ───────────────────
	const std::uint64_t DrainEpoch = (SubmitEpoch != 0u) ? SubmitEpoch
														 : (RHIReference.GetCurrentFrameEpoch() + 1u);
	// ONE round, TWO copies: the compact array (at offset 0) and the stats block (right after it). The
	// stats carry the probe-budget overflow and the claimed-bucket count, which the CPU cannot infer from
	// the compact array alone -- reading both is what makes "LostPages == 0, Overflow == 0" provable.
	const std::uint32_t RoundSlot = Feedback.Readback.BeginRound();
	bool                bRoundOk  = (RoundSlot != Maho::KStreamingReadbackInvalidSlot);
	if (bRoundOk)
	{
		bRoundOk = Feedback.Readback.QueueReadbackInto(List, RoundSlot, Feedback.CompactBuffer,
			CompactBytes, 0u, DrainEpoch);
	}
	if (bRoundOk)
	{
		bRoundOk = Feedback.Readback.QueueReadbackInto(List, RoundSlot, Feedback.StatsBuffer,
			KFeedbackStatsBytes, CompactBytes, DrainEpoch);
	}
	if (!bRoundOk)
	{
		if (RoundSlot != Maho::KStreamingReadbackInvalidSlot)
		{
			Feedback.Readback.CancelRound(RoundSlot);
		}
		MAHO_LOG_ERROR("StreamingCore", "the feedback drain could not be queued ({} bytes)", CompactBytes);
		++GpuStats.FeedbackOverflow;
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}

	PendingBursts.push_back(Desc);
	++GpuStats.FeedbackBursts;
	// NOTE: `FeedbackRequestsProduced` / `FeedbackUniqueRequests` are published on the DRAIN, because this
	// call only RECORDS: the numbers become real once the GPU has run.
	return true;
}

bool FStreamingCoreModule::LockFeedbackCompaction(Maho::IRHI& RHIReference,
	Maho::FStreamingFeedbackCompactionResult& OutResult)
{
	OutResult = Maho::FStreamingFeedbackCompactionResult{};
	if (PendingBursts.empty() || !bGpuReady)
	{
		return false;
	}

	std::vector<std::byte> Raw;
	std::uint64_t          Epoch = 0;
	if (!Feedback.Readback.LockLatest(RHIReference, Raw, Epoch))
	{
		// Not an error: the epoch gate refused the read. Count it and let the caller retry next frame.
		++FeedbackDrainFrames;
		++GpuStats.ReadbackDeferred;
		return false;
	}
	++GpuStats.ReadbackDrained;
	GpuStats.ReadbackBytesDrained += Raw.size();

	if (Raw.size() < KCompactHeaderWords * sizeof(std::uint32_t))
	{
		MAHO_LOG_ERROR("StreamingCore", "the feedback drain returned {} bytes (too small)", Raw.size());
		PendingBursts.erase(PendingBursts.begin());
		++GpuStats.FeedbackOverflow;
		return false;
	}

	// The ring hands out bytes, and `std::vector<std::byte>` is only 1-byte aligned: a `memcpy` into a
	// word-aligned buffer is the only portable way to read the compact array back.
	const std::uint64_t CompactBytes = (static_cast<std::uint64_t>(KCompactHeaderWords)
										   + static_cast<std::uint64_t>(Feedback.CompactCapacity)
											   * KCompactWordsPerRequest)
		* sizeof(std::uint32_t);
	const std::size_t       WordCount = Raw.size() / sizeof(std::uint32_t);
	std::vector<std::uint32_t> Words(WordCount, 0u);
	std::memcpy(Words.data(), Raw.data(), WordCount * sizeof(std::uint32_t));

	const std::uint32_t UniqueCount = Words[0];
	const std::uint32_t SlotOverflow = Words[1];
	std::uint32_t       TotalHits   = Words[2];
	// The stats block follows the compact array in the SAME round: `[0]` probe-budget overflow,
	// `[1]` claimed buckets, `[2]` accepted hits (the GPU-side twin of `[2]` above).
	std::uint32_t ProbeOverflow  = 0u;
	std::uint32_t ClaimedBuckets = 0u;
	if (CompactBytes + KFeedbackStatsBytes <= Raw.size())
	{
		FFeedbackStatsGpu Stats{};
		std::memcpy(&Stats, Raw.data() + CompactBytes, KFeedbackStatsBytes);
		ProbeOverflow  = Stats.ProbeOverflow;
		ClaimedBuckets = Stats.ClaimedBuckets;
		TotalHits      = (std::max)(TotalHits, Stats.AcceptedHits);
	}
	const std::size_t   Available   = (WordCount - KCompactHeaderWords) / KCompactWordsPerRequest;
	const std::uint32_t MaxUnique   = static_cast<std::uint32_t>(
		(std::min)(static_cast<std::size_t>(UniqueCount), Available));

	OutResult.Requests.reserve(MaxUnique);
	OutResult.RequestKeys.reserve(MaxUnique);
	for (std::uint32_t Index = 0; Index < MaxUnique; ++Index)
	{
		const std::size_t Base = KCompactHeaderWords + static_cast<std::size_t>(Index)
			* KCompactWordsPerRequest;
		Maho::FStreamingRequestGpu Request;
		Request.ResourceId_Category = Words[Base + 0u];
		Request.PageStart_NumPages  = Words[Base + 1u];
		Request.QuantizedPriority   = Words[Base + 2u];
		Request.Reserved            = Words[Base + 3u]; // the hit count, kept for the CPU-side audit
		OutResult.Requests.push_back(Request);
		OutResult.RequestKeys.push_back(Words[Base + 4u]);
	}

	const Maho::FStreamingFeedbackCompactionDesc Desc = PendingBursts.front();
	PendingBursts.erase(PendingBursts.begin());

	OutResult.TotalHits           = TotalHits;
	OutResult.OverflowCount       = ProbeOverflow + SlotOverflow
		+ ((UniqueCount > MaxUnique) ? (UniqueCount - MaxUnique) : 0u);
	OutResult.ClaimedBuckets      = (ClaimedBuckets != 0u) ? ClaimedBuckets : UniqueCount;
	OutResult.ExpectedUniqueCount = Desc.Simulation.GetUniqueRequestCount();
	OutResult.Epoch               = Epoch;
	OutResult.DrainFrames         = FeedbackDrainFrames;

	// "Lost pages" is the ONE number that must never move: a request the GPU accepted but did not account
	// for (a probe-budget overflow, a bucket collision, a truncated readback) shows up here.
	const std::uint64_t ExpectedHits = Desc.Simulation.ThreadCount;
	OutResult.LostPages = (ExpectedHits > TotalHits)
		? static_cast<std::uint32_t>(ExpectedHits - TotalHits) : 0u;

	GpuStats.FeedbackRequestsProduced += ExpectedHits;
	GpuStats.FeedbackUniqueRequests += UniqueCount;
	GpuStats.FeedbackOverflow += OutResult.OverflowCount;
	GpuStats.FeedbackLostPages += OutResult.LostPages;
	FeedbackDrainFrames = 0;
	return true;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B5: the instance delta scatter
// ══════════════════════════════════════════════════════════════════════════════════════════════════

bool FStreamingCoreModule::UploadInstanceTable(Maho::IRHI& RHIReference, Maho::IRHICommandList& List,
	Maho::FUnifiedInstanceTable& Table, std::uint64_t SubmitEpoch)
{
	const std::uint32_t Capacity = Table.GetCapacity();
	if (!EnsureInstanceResources(RHIReference, Capacity))
	{
		return false;
	}

	const bool bFullUpload = bInstanceNeedsFullUpload;
	bInstanceNeedsFullUpload = false;

	std::vector<Maho::FUnifiedInstanceScatterRowGpu> Rows;
	(void)Table.BuildScatterRows(Rows, bFullUpload);
	if (Rows.empty())
	{
		// Nothing moved: recording an empty dispatch would cost a barrier pair for no reason.
		Table.ClearDirty();
		LastInstanceLiveCount = Table.GetLiveCount();
		LastInstanceCapacity  = Capacity;
		return true;
	}

	const std::uint64_t RowBytes = static_cast<std::uint64_t>(Rows.size())
		* sizeof(Maho::FUnifiedInstanceScatterRowGpu);
	const std::span<const std::byte> Payload = std::as_bytes(
		std::span<const Maho::FUnifiedInstanceScatterRowGpu>(Rows.data(), Rows.size()));
	// `CpuToGpu` -> a plain `memcpy` + flush: NOT a blocking upload (that is the whole point of the ring).
	if (!RHIReference.UploadBuffer(Instance.DeltaBuffer, Payload, 0u))
	{
		MAHO_LOG_ERROR("StreamingCore", "the instance delta upload failed ({} bytes)", RowBytes);
		++GpuStats.InstanceOverflowRows;
		Maho::MahoDiagAdd("StreamingCore", Maho::EDiagCounterType::Overflow, 1u);
		return false;
	}

	const std::uint32_t Groups = (static_cast<std::uint32_t>(Rows.size()) + KStreamingCoreGroupSize - 1u)
		/ KStreamingCoreGroupSize;
	Maho::FInstanceScatterPushConstants Push{};
	Push.RowCount         = static_cast<std::uint32_t>(Rows.size());
	Push.InstanceCapacity = Capacity;
	Push.bFullUpload      = bFullUpload ? 1u : 0u;
	Push.FrameEpochLow    = static_cast<std::uint32_t>(SubmitEpoch & 0xFFFFFFFFull);

	List.BufferBarrier(Instance.DeltaBuffer, Maho::ERHIBufferState::StorageReadWrite,
		Maho::ERHIBufferState::StorageReadWrite);
	List.BindComputePipeline(Instance.ScatterPipeline);
	List.BindStorageBuffer(0u, Instance.DeltaBuffer);
	List.BindStorageBuffer(1u, Instance.BoundsBuffer);
	List.BindStorageBuffer(2u, Instance.MetaBuffer);
	List.BindStorageBuffer(3u, Instance.CustomDataBuffer);
	List.PushComputeConstants(Instance.ScatterPipeline, 0u, Maho::KInstanceScatterPushBlockBytes, &Push);
	List.Dispatch(Groups, 1u, 1u);

	// ── The spot-check drain: bounds (offset 0) then meta (offset Capacity * 32) into ONE ring slot ──
	const std::uint64_t InstanceDrainEpoch = (SubmitEpoch != 0u) ? SubmitEpoch
																 : (RHIReference.GetCurrentFrameEpoch() + 1u);
	const std::uint64_t BoundsBytes = static_cast<std::uint64_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceBoundsGpu);
	const std::uint64_t MetaBytes = static_cast<std::uint64_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceMetaGpu);
	const std::uint64_t RoundBytes = BoundsBytes + MetaBytes;
	if (RoundBytes <= KInstanceReadbackBytes)
	{
		const std::uint32_t Slot = Instance.Readback.BeginRound();
		if (Slot != Maho::KStreamingReadbackInvalidSlot)
		{
			const bool bBoundsQueued = Instance.Readback.QueueReadbackInto(List, Slot,
				Instance.BoundsBuffer, BoundsBytes, 0u, InstanceDrainEpoch);
			const bool bMetaQueued = Instance.Readback.QueueReadbackInto(List, Slot, Instance.MetaBuffer,
				MetaBytes, BoundsBytes, InstanceDrainEpoch);
			if (!bBoundsQueued || !bMetaQueued)
			{
				Instance.Readback.CancelRound(Slot);
				MAHO_LOG_ERROR("StreamingCore", "the instance spot-check drain could not be queued");
			}
		}
	}
	else
	{
		MAHO_LOG_WARN("StreamingCore",
			"the instance table ({} slots) is too large for the {} B spot-check ring", Capacity,
			KInstanceReadbackBytes);
	}

	Table.ClearDirty();
	LastInstanceLiveCount = Table.GetLiveCount();
	LastInstanceCapacity  = Capacity;

	++GpuStats.InstanceScatterPasses;
	GpuStats.InstanceRowsScattered += Rows.size();
	GpuStats.InstanceDeltaBytes += RowBytes;
	GpuStats.InstanceFullBytes += static_cast<std::uint64_t>(Capacity)
		* Maho::KUnifiedInstanceFullBytesPerSlot;
	return true;
}

bool FStreamingCoreModule::LockInstanceTable(Maho::IRHI& RHIReference,
	Maho::FInstanceTableReadback& OutResult)
{
	OutResult = Maho::FInstanceTableReadback{};
	if (!bGpuReady)
	{
		return false;
	}

	std::vector<std::byte> Raw;
	std::uint64_t          Epoch = 0;
	if (!Instance.Readback.LockLatest(RHIReference, Raw, Epoch))
	{
		++GpuStats.ReadbackDeferred;
		return false;
	}
	++GpuStats.ReadbackDrained;
	GpuStats.ReadbackBytesDrained += Raw.size();

	const std::uint32_t Capacity   = Instance.Capacity;
	const std::size_t   BoundsBytes = static_cast<std::size_t>(Capacity)
		* sizeof(Maho::FUnifiedInstanceBoundsGpu);
	const std::size_t MetaBytes = static_cast<std::size_t>(Capacity) * sizeof(Maho::FUnifiedInstanceMetaGpu);
	if (Raw.size() < BoundsBytes + MetaBytes)
	{
		MAHO_LOG_ERROR("StreamingCore", "the instance drain returned {} bytes (expected {})", Raw.size(),
			BoundsBytes + MetaBytes);
		return false;
	}

	OutResult.Bounds.resize(Capacity);
	OutResult.Meta.resize(Capacity);
	std::memcpy(OutResult.Bounds.data(), Raw.data(), BoundsBytes);
	std::memcpy(OutResult.Meta.data(), Raw.data() + BoundsBytes, MetaBytes);
	OutResult.Capacity    = Capacity;
	OutResult.LiveCount   = LastInstanceLiveCount;
	OutResult.Epoch       = Epoch;
	OutResult.DrainFrames = 0;
	return true;
}

Maho::FStreamingCoreGpuHandles FStreamingCoreModule::GetInstanceGpuHandles() const noexcept
{
	Maho::FStreamingCoreGpuHandles Handles;
	Handles.InstanceBoundsBuffer     = Instance.BoundsBuffer;
	Handles.InstanceMetaBuffer       = Instance.MetaBuffer;
	Handles.InstanceCustomDataBuffer = Instance.CustomDataBuffer;
	Handles.InstanceDeltaBuffer      = Instance.DeltaBuffer;
	Handles.InstanceCapacity         = Instance.Capacity;
	return Handles;
}

} // namespace

// The CPU half is pure value plumbing and the GPU objects are created only when a consumer records a pass,
// so nothing here needs `RHI` / `Render` / `Diag` / `Log` to be installed.
static constexpr const char* KStreamingCoreDependencies[] = { nullptr };

MAHO_IMPLEMENT_MODULE(FStreamingCoreModule, "StreamingCore", KStreamingCoreDependencies)
