/// @file
// ----------------------------------------------------------------------------------------------
///        `Scene3D` draw feature.
///
/// This file is **stage 2a** of the Step 2 plan (`docs/GPU_DRIVEN_STEP2_PLAN.md`): the plugin, the public
/// ABI, the real GPU pool buffers and the per-slot instance buffers are in place and installable, and
/// the `Scene3D` feature is registered with the renderer. The cull compute pass and the MDI draw land in
/// stage 2b (`SetupPassesForFrame` currently records nothing), which is why `GetGpuVisibleCount` still
/// answers `false`: there is no count buffer to read back yet.
///
/// Why the pool is four SEPARATE buffers instead of one interleaved vertex struct: the renderer's whole
/// vertex pipeline is SoA (`VertexFactory.h`), so a position-only consumer pays 12 B per vertex instead
/// of 32, and a mesh append is a `push_back` into four vectors with no repacking at upload time.
#include "GPUDrivenInternal.h"
#include "GPUDrivenShaders.h"

#include <Core/Base/TypeToken.h>
#include <GPUDriven/Hzb.h>
#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{

namespace
{

/// @brief Bytes reserved on the first pool growth (a few hundred props without a second re-upload).
constexpr std::size_t KInitialVertexCapacity = 8192;
constexpr std::size_t KInitialIndexCapacity  = 24576;

/// @brief Rounds a required size up to the next power-of-two-ish capacity (amortized appends).
[[nodiscard]] std::size_t GrowCapacity(std::size_t Current, std::size_t Required) noexcept
{
	std::size_t Capacity = (Current == 0) ? KInitialVertexCapacity : Current;
	while (Capacity < Required)
	{
		Capacity *= 2;
	}
	return Capacity;
}

/// @brief Object-space AABB of a position stream, as the `(min, extent)` pair the quantizer needs.
void ComputeExtent(std::span<const FVec3> Positions, FVec3& OutMin, FVec3& OutExtent) noexcept
{
	OutMin    = FVec3{};
	OutExtent = FVec3{ 1.0f, 1.0f, 1.0f };
	if (Positions.empty())
	{
		return;
	}
	FVec3 Minimum = Positions[0];
	FVec3 Maximum = Positions[0];
	for (const FVec3& Position : Positions)
	{
		Minimum = FVec3{ (std::min)(Minimum.X, Position.X), (std::min)(Minimum.Y, Position.Y),
			(std::min)(Minimum.Z, Position.Z) };
		Maximum = FVec3{ (std::max)(Maximum.X, Position.X), (std::max)(Maximum.Y, Position.Y),
			(std::max)(Maximum.Z, Position.Z) };
	}
	OutMin = Minimum;
	// A flat/degenerate axis must never divide by zero: an extent of 0 collapses to 1 m of range, which the
	// quantizer then maps to 0 (a constant), so the decode is still exact for a planar mesh.
	OutExtent = FVec3{ (std::max)(Maximum.X - Minimum.X, 0.0f),
		(std::max)(Maximum.Y - Minimum.Y, 0.0f), (std::max)(Maximum.Z - Minimum.Z, 0.0f) };
}

/// @brief Assembles the DEFAULT vertex stage for one stream mask (`#version` first, then the defines).
[[nodiscard]] std::string BuildVertexShaderSource(std::uint32_t StreamMask)
{
	std::string Source;
	Source.reserve(Detail::KVertexShaderHeader.size() + Detail::KVertexShaderBody.size() + 64u);
	Source.append(Detail::KVertexShaderHeader);
	if ((StreamMask & KStreamMaskTangent) != 0u)
	{
		Source.append("#define GD_VERTEX_TANGENT 1\n");
	}
	if ((StreamMask & KStreamMaskColor) != 0u)
	{
		Source.append("#define GD_VERTEX_COLOR 1\n");
	}
	Source.append(Detail::KVertexShaderBody);
	return Source;
}

/// @brief Assembles the fragment stage: the bindless / plain header, then the same stream defines + body.
[[nodiscard]] std::string BuildFragmentShaderSource(bool bBindless, std::uint32_t StreamMask)
{
	std::string Source;
	Source.reserve(Detail::KFragmentShaderHeaderBindless.size() + Detail::KFragmentShaderBody.size() + 64u);
	Source.append(bBindless ? Detail::KFragmentShaderHeaderBindless
							: Detail::KFragmentShaderHeaderPlain);
	if ((StreamMask & KStreamMaskTangent) != 0u)
	{
		// The matching input for the vertex stage's `location = 6` tangent output: the two stages must
		// declare the same interface for the variant, or the frame's interfaces disagree per stage.
		Source.append("#define GD_VERTEX_TANGENT 1\n");
	}
	if ((StreamMask & KStreamMaskColor) != 0u)
	{
		// AFTER `#version` / the `#extension` line (both headers put them first), BEFORE any token.
		Source.append("#define GD_VERTEX_COLOR 1\n");
	}
	Source.append(Detail::KFragmentShaderBody);
	return Source;
}

} // namespace

// ----------------------------------------------------------------------------------------------
// The Scene3D feature adapter
// ----------------------------------------------------------------------------------------------

FGPUDrivenDrawFeature::FGPUDrivenDrawFeature(FGPUDrivenModule& InOwner)
	: Owner(InOwner)
{
}

bool FGPUDrivenDrawFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	return Owner.EnsureGpuResources(Render, RHI);
}

void FGPUDrivenDrawFeature::ReleaseResources(IRHI& RHI)
{
	// The feature owns no handle of its own, but the module does: the mega pool, the per-slot scene /
	// delta / count / cull-view buffers, the mesh range and material tables and every HZB texture. The
	// renderer calls this BEFORE `RHI::Shutdown`, while the module's own `Shutdown` runs AFTER the device
	// is gone -- so releasing only there left every one of those handles alive when the RHI's reclaimer
	// ran (`Shutdown reclaimed N leaked GPU resource handle(s)`).
	//
	// `ReleaseGpuResources` is idempotent (it clears each handle as it destroys it), so the later
	// module-level call is a no-op, and it deliberately does NOT destroy the renderer-cached PSOs.
	Owner.ReleaseGpuResources(RHI);
}

void FGPUDrivenDrawFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	Owner.SetupPassesForFrame(RDG, Adv);
}

// ----------------------------------------------------------------------------------------------
// The built-in vertex factory (`IVertexFactory`): the pipeline layout AND the draw state
// ----------------------------------------------------------------------------------------------

namespace
{

/// @brief The attribute list `PassType` derives from a geometry, in the factory's binding-slot order.
///
/// `true` when every REQUIRED attribute is present; `Tangent` / `Color` are appended only when the
/// geometry carries them, because a `Default` pass must keep working on a 3-stream pool (the depth-only
/// and pre-Part-B shapes) while using all five streams the moment they exist.
[[nodiscard]] bool CollectFactoryAttributes(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType, std::array<EVertexAttributeType, 5>& OutTypes,
	std::size_t& OutCount) noexcept
{
	OutCount = 0;
	const auto Required = [&](EVertexAttributeType Type) -> bool
	{
		if (Geometry.FindElement(Type) == nullptr)
		{
			return false;
		}
		OutTypes[OutCount++] = Type;
		return true;
	};

	if (!Required(EVertexAttributeType::Position))
	{
		return false;
	}
	if (PassType == EVertexFactoryPassType::PositionOnly)
	{
		return true;
	}
	if (!Required(EVertexAttributeType::Normal) || !Required(EVertexAttributeType::UV0))
	{
		return false;
	}
	// OPTIONAL extension streams: present only after a registration carried them.
	if (Geometry.FindElement(EVertexAttributeType::Tangent) != nullptr)
	{
		OutTypes[OutCount++] = EVertexAttributeType::Tangent;
	}
	if (Geometry.FindElement(EVertexAttributeType::Color) != nullptr)
	{
		OutTypes[OutCount++] = EVertexAttributeType::Color;
	}
	return true;
}

} // namespace

std::size_t FGPUDrivenVertexFactory::CollectAttributes(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType, std::span<EVertexAttributeType> OutAttributes) noexcept
{
	std::array<EVertexAttributeType, 5> Types{};
	std::size_t                         Count = 0;
	if (!CollectFactoryAttributes(Geometry, PassType, Types, Count))
	{
		return 0;
	}
	if (OutAttributes.size() < Count)
	{
		return 0;
	}
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		OutAttributes[Index] = Types[Index];
	}
	return Count;
}

const void* FGPUDrivenVertexFactory::GetTypeId() const noexcept
{
	// The process-unique token of THIS type: the draw-PSO cache keys on it, so a project factory and the
	// built-in one can never collide even when both produce a 3-binding layout.
	return TypeToken<FGPUDrivenVertexFactory>();
}

std::string_view FGPUDrivenVertexFactory::GetName() const noexcept
{
	return "GPUDriven.BuiltinVertexFactory";
}

bool FGPUDrivenVertexFactory::SupportsGeometry(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType) const noexcept
{
	std::array<EVertexAttributeType, 5> Types{};
	std::size_t                         Count = 0;
	if (!CollectFactoryAttributes(Geometry, PassType, Types, Count) || Count == 0)
	{
		return false;
	}
	if (!Geometry.IndexBuffer.IsValid())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVertexStreamElement* const Element = Geometry.FindElement(Types[Index]);
		if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount)
		{
			return false;
		}
		if (!Geometry.Streams[Element->StreamIndex].IsValid())
		{
			return false;
		}
	}
	return true;
}

bool FGPUDrivenVertexFactory::BuildInputLayout(const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType, FVertexInputLayout& OutLayout) const
{
	OutLayout.Bindings.clear();
	OutLayout.Attributes.clear();

	std::array<EVertexAttributeType, 5> Types{};
	std::size_t                         Count = 0;
	if (!CollectFactoryAttributes(Geometry, PassType, Types, Count) || Count == 0)
	{
		return false;
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const EVertexAttributeType          Type    = Types[Index];
		const FVertexStreamElement* const   Element = Geometry.FindElement(Type);
		if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount)
		{
			OutLayout.Bindings.clear();
			OutLayout.Attributes.clear();
			return false;
		}
		const FVertexStream& Stream = Geometry.Streams[Element->StreamIndex];
		if (!Stream.IsValid())
		{
			OutLayout.Bindings.clear();
			OutLayout.Attributes.clear();
			return false;
		}

		// COMPACT slot == the attribute's index in this list. The pipeline state and the draw state derive
		// it from the same walk, so slot N of the PSO and slot N of `BindStreams` are the same stream.
		const std::uint32_t Binding = static_cast<std::uint32_t>(Index);
		OutLayout.Bindings.push_back(FRHIVertexBinding{ Binding, Stream.Stride, Stream.bPerInstance });
		OutLayout.Attributes.push_back(FRHIVertexAttribute{
			GetVertexAttributeLocation(Type), Binding, Element->Format, Element->Offset });
	}
	return true;
}

bool FGPUDrivenVertexFactory::BindStreams(IRHICommandList& Commands, const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType) const
{
	std::array<EVertexAttributeType, 5> Types{};
	std::size_t                         Count = 0;
	if (!CollectFactoryAttributes(Geometry, PassType, Types, Count) || Count == 0
		|| !Geometry.IndexBuffer.IsValid())
	{
		return false;
	}

	// Validate the WHOLE list before binding anything: a half-bound draw would be a pipeline/layout
	// mismatch whose validation error points at the draw instead of at the geometry that caused it.
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVertexStreamElement* const Element = Geometry.FindElement(Types[Index]);
		if (Element == nullptr || Element->StreamIndex >= Geometry.StreamCount
			|| !Geometry.Streams[Element->StreamIndex].IsValid())
		{
			return false;
		}
	}

	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		const FVertexStreamElement* const Element = Geometry.FindElement(Types[Index]);
		const FVertexStream&              Stream  = Geometry.Streams[Element->StreamIndex];
		Commands.BindVertexBuffer(static_cast<std::uint32_t>(Index), Stream.Buffer, Stream.Offset);
	}
	Commands.BindIndexBuffer(Geometry.IndexBuffer, 0, Geometry.bIndex32);
	return true;
}

// ----------------------------------------------------------------------------------------------
// The pool geometry snapshot + the factory selection
// ----------------------------------------------------------------------------------------------

FMeshGeometry FGPUDrivenModule::BuildPoolGeometry() const noexcept
{
	FMeshGeometry Geometry{};
	Geometry.IndexBuffer = IndexBuffer;
	Geometry.IndexCount  = static_cast<std::uint32_t>(IndexAllocator.GetAllocatedElements());
	Geometry.VertexCount = static_cast<std::uint32_t>(VertexAllocator.GetAllocatedElements());
	Geometry.bIndex32    = true;

	const auto Append = [&Geometry](EVertexAttributeType Type, FRHIBufferHandle Buffer,
							std::uint32_t Stride, ERHIVertexFormat Format) noexcept
	{
		if (!Buffer.IsValid() || Geometry.StreamCount >= FMeshGeometry::KMaxStreams
			|| Geometry.ElementCount >= FMeshGeometry::KMaxElements)
		{
			return;
		}
		const std::uint32_t StreamIndex = Geometry.StreamCount;
		Geometry.Streams[StreamIndex]   = FVertexStream{ Buffer, 0, Stride, false };
		Geometry.Elements[Geometry.ElementCount] = FVertexStreamElement{ Type, StreamIndex, Format, 0 };
		++Geometry.StreamCount;
		++Geometry.ElementCount;
	};

	// The three mandatory streams: their strides are the QUANTIZED sizes (`IGPUDriven.h`'s codecs), never
	// the `Float3 / Float3 / Float2` sizes `GetVertexAttributeByteSize` reports -- the geometry carries what
	// the GPU really holds, which is exactly why the layout is DATA and not a hard-coded struct.
	Append(EVertexAttributeType::Position, PositionBuffer,
		static_cast<std::uint32_t>(sizeof(FGPUDrivenQuantizedPosition)), ERHIVertexFormat::UNorm16x4);
	Append(EVertexAttributeType::Normal, NormalBuffer,
		static_cast<std::uint32_t>(sizeof(FGPUDrivenQuantizedNormal)), ERHIVertexFormat::SNorm16x2);
	Append(EVertexAttributeType::UV0, UVBuffer, static_cast<std::uint32_t>(sizeof(std::uint32_t)),
		ERHIVertexFormat::UNorm16x2);

	// The optional pair, only while the lazy policy has actually created them. A pool that never saw a
	// tangent / colour therefore reports 3 streams -- and allocated / uploaded nothing for the other two.
	if (bTangentStreamActive)
	{
		Append(EVertexAttributeType::Tangent, TangentBuffer, static_cast<std::uint32_t>(sizeof(FVec4)),
			ERHIVertexFormat::Float4);
	}
	if (bColorStreamActive)
	{
		Append(EVertexAttributeType::Color, ColorBuffer, static_cast<std::uint32_t>(sizeof(FVec4)),
			ERHIVertexFormat::Float4);
	}
	return Geometry;
}

FMeshGeometry FGPUDrivenModule::GetPoolGeometry() const noexcept
{
	return BuildPoolGeometry();
}

const IVertexFactory* FGPUDrivenModule::GetActiveVertexFactory() const noexcept
{
	return (CustomVertexFactory != nullptr) ? CustomVertexFactory
											: static_cast<const IVertexFactory*>(&BuiltinVertexFactory);
}

void FGPUDrivenModule::SetVertexFactory(const IVertexFactory* CustomFactory)
{
	CustomVertexFactory = CustomFactory;
	// The PSO cache is keyed by the factory's type token, so the entries of the previous policy stay valid
	// for it and a switch back is a cache hit instead of a recompile. Nothing is destroyed here: the
	// renderer owns the PSOs.
	MAHO_LOG_INFO("GPUDriven", "active vertex factory: '{}'",
		GetActiveVertexFactory()->GetName());
}

// ----------------------------------------------------------------------------------------------
// Lifetime
// ----------------------------------------------------------------------------------------------

FGPUDrivenModule::FGPUDrivenModule()
	: Feature(*this)
{
	InstanceTable.reserve(KGPUDrivenMaxInstances / 4u);
	Ranges.reserve(64);
}

FGPUDrivenModule::~FGPUDrivenModule() = default;

bool FGPUDrivenModule::Startup(FModuleContext& Context)
{
	IRenderService* const RenderService = GetRenderService();
	if (RenderService == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "the IRenderService is absent (Render must be installed first)");
		return false;
	}
	IRHI* const Rhi = GetRHI();
	if (Rhi == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "the IRHI is absent (RHI must be installed first)");
		return false;
	}

	Render = RenderService;
	RHI    = Rhi;

	if (!RenderService->RegisterFeature(&Feature))
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterFeature('{}') was rejected", Feature.GetName());
		return false;
	}

	if (!Context.Services.Register<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenService slot was already taken");
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}
	if (!Context.Services.Register<IGPUDrivenStageRegistry>(static_cast<IGPUDrivenStageRegistry*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenStageRegistry slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}
	if (!Context.Services.Register<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenHzbProbe slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
	(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
			static_cast<IGPUDrivenMaterialRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
			static_cast<IGPUDrivenStageRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}
	if (!Context.Services.Register<IGPUDrivenMaterialRegistry>(
			static_cast<IGPUDrivenMaterialRegistry*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenMaterialRegistry slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
	(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
		static_cast<IGPUDrivenMaterialRegistry*>(this));
	(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
			static_cast<IGPUDrivenStageRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}
	bInstalled = true;

	// The pool-geometry / vertex-factory surface. A separate service because it names `<Render/VertexFactory.h>`
	// while `IGPUDrivenService` stays GPU-type free; the failed branch unregisters everything this call did.
	if (!Context.Services.Register<IGPUDrivenVertexFactoryAccess>(
			static_cast<IGPUDrivenVertexFactoryAccess*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenVertexFactoryAccess slot was already taken");
		bInstalled = false;
		(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
			static_cast<IGPUDrivenMaterialRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
		(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
			static_cast<IGPUDrivenStageRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}

	MAHO_LOG_INFO("GPUDriven", "installed: Scene3D draw feature + service + stage registry (features={})",
		RenderService->GetFeatureCount());
	return true;
}

void FGPUDrivenModule::Shutdown(FModuleContext& Context)
{
	// Every hook's vtable lives in the module that registered it, so the table MUST be empty before this
	// module unloads: a leftover pointer would be called through an unmapped image.
	for (auto& StageSlots : Hooks.Slots)
	{
		for (IGPUDrivenStageHook* Hook : StageSlots)
		{
			if (Hook != nullptr && RHI != nullptr)
			{
				Hook->OnStageRelease(*RHI);
			}
		}
	}
	Hooks = FGPUDrivenHookTable{};
	bInstalled = false;

	// The factory pointer is the CALLER's object: clearing it here means a later reload never walks a
	// vtable that belonged to the module the host just unloaded.
	SetVertexFactory(nullptr);

	(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
	(void)Context.Services.Unregister<IGPUDrivenVertexFactoryAccess>(
		static_cast<IGPUDrivenVertexFactoryAccess*>(this));
	(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
		static_cast<IGPUDrivenMaterialRegistry*>(this));
	(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
		static_cast<IGPUDrivenStageRegistry*>(this));
	(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));

	if (IRenderService* const RenderService = GetRenderService())
	{
		(void)RenderService->UnregisterFeature(&Feature);
	}
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MAHO_LOG_INFO("GPUDriven", "shut down");
}

bool FGPUDrivenModule::Initialize(std::uint32_t InMaxInstances, std::uint32_t InMaxMeshRanges)
{
	if (bResourcesReady)
	{
		return true;
	}
	if (RHI == nullptr || Render == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "Initialize before the module was installed");
		return false;
	}
	if (!Render->IsInitialized())
	{
		MAHO_LOG_ERROR("GPUDriven", "Initialize before IRenderService::Initialize");
		return false;
	}

	const std::uint32_t ClampedInstances = (std::max)(1u, (std::min)(
		InMaxInstances, static_cast<std::uint32_t>(KGPUDrivenMaxInstances)));
	const std::uint32_t ClampedRanges = (std::max)(1u, (std::min)(
		InMaxMeshRanges, static_cast<std::uint32_t>(KGPUDrivenMaxMeshRanges)));

	// The bounds must be set BEFORE the per-slot buffers are created: the buffer size comes from
	// `MaxInstances`, so creating first would allocate the documented maximum instead of what was asked.
	MaxInstances  = ClampedInstances;
	MaxMeshRanges = ClampedRanges;

	if (!EnsureGpuResources(*Render, *RHI))
	{
		return false;
	}

	InstanceTable.reserve(MaxInstances);
	Ranges.reserve(MaxMeshRanges);

	// Material 0 is the built-in default: the fragment stage indexes the table for EVERY instance, so the
	// buffer must never be empty on the first frame.
	if (MaterialRecords.empty())
	{
		FGPUDrivenMaterialDesc DefaultMaterial{};
		DefaultMaterial.DebugName = "Default";
		if (RegisterMaterial(DefaultMaterial) == KGPUDrivenInvalidMaterialId)
		{
			MAHO_LOG_ERROR("GPUDriven", "the default material could not be registered");
			return false;
		}
	}

	bResourcesReady = true;
	MAHO_LOG_INFO("GPUDriven",
		"initialized: maxInstances={} maxMeshRanges={} slots={} indirect={} hooks={} (Draw: {})",
		MaxInstances, MaxMeshRanges, SlotCount, bIndirectSupported, Hooks.GetTotalCount(),
		Hooks.HasAny(EGPUDrivenStageType::Draw) ? "consumer hook" : "builtin fallback");
	return true;
}

void FGPUDrivenModule::Shutdown()
{
	if (RHI != nullptr)
	{
		ReleaseGpuResources(*RHI);
	}
	MaxInstances    = 0;
	MaxMeshRanges   = 0;
	SlotCount       = 0;
	bResourcesReady = false;
	MAHO_LOG_INFO("GPUDriven", "released every pool / instance buffer");
}

bool FGPUDrivenModule::IsInitialized() const noexcept
{
	return bResourcesReady;
}

bool FGPUDrivenModule::IsIndirectSupported() const noexcept
{
	return bIndirectSupported;
}

// ----------------------------------------------------------------------------------------------
// GPU resources
// ----------------------------------------------------------------------------------------------

bool FGPUDrivenModule::EnsureGpuResources(IRenderService& InRender, IRHI& InRHI)
{
	Render = &InRender;
	RHI    = &InRHI;

	bIndirectSupported = InRHI.GetCapabilities().bMultiDrawIndirect;
	// P2.1b: the Set 1 bindless albedo table only exists where descriptor indexing does (HighEnd / Desktop).
	bBindlessMaterials = InRHI.GetCapabilities().bBindless;

	// The all-far fallback the cull binds when no occluder is armed: the layout ALWAYS declares the sampled
	// slot, and an unbound descriptor is a validation error even when the shader skips the fetch.
	(void)EnsureHzbPipelines();

	if (!HzbFallback.IsValid())
	{
		FRHITextureDesc HzbDesc{};
		HzbDesc.Width     = 1;
		HzbDesc.Height    = 1;
		HzbDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		HzbDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst
			| ERHITextureUsage::Storage;
		HzbDesc.DebugName = "GPUDriven.HzbFallback";
		HzbFallback = InRHI.CreateTexture(HzbDesc);
		if (HzbFallback.IsValid())
		{
			const std::byte FarPixel[4] = { std::byte{ 0xFF }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0xFF } };
			(void)InRHI.UploadTexture(HzbFallback, std::span<const std::byte>(FarPixel, 4));
		}
	}

	// One instance buffer per ring slot: a slot's buffer is written while a previous frame that used the
	// SAME slot has already been fenced (the renderer's admission task).
	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight());
	SlotCount = (std::min)(FramesInFlight, KMaxSlots);
	if (!CreateSlotBuffers(SlotCount))
	{
		return false;
	}
	return CreatePipelines();
}

bool FGPUDrivenModule::CreateSlotBuffers(std::size_t InSlotCount)
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (MaxInstances == 0)
	{
		// `Initialize` normally sets the bound first; a renderer that initializes the feature before the
		// owner calls `Initialize` gets the documented maximum instead of a zero-byte buffer.
		MaxInstances = static_cast<std::uint32_t>(KGPUDrivenMaxInstances);
	}

	for (std::size_t Slot = 0; Slot < InSlotCount && Slot < KMaxSlots; ++Slot)
	{
		if (!SceneBuffers[Slot].IsValid())
		{
			// The RESIDENT scene the cull pass reads. `GpuOnly`: it survives a level load and is only
			// touched by the scatter kernel, never mapped by the CPU (that is the whole point of P1.1).
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = static_cast<std::uint64_t>(KInstanceBytes) * MaxInstances;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::GpuOnly;
			Desc.DebugName = "GPUDriven.Scene";
			SceneBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!SceneBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "scene buffer creation failed (slot={})", Slot);
				ReleaseSlotBuffers();
				return false;
			}
		}
		if (!DeltaBuffers[Slot].IsValid())
		{
			// The scatter input, PERSISTENTLY MAPPED: writing this frame's changed rows is a plain memcpy,
   // ----------------------------------------------------------------------------------------------
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = static_cast<std::uint64_t>(KScatterEntryBytes) * MaxInstances;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "GPUDriven.ScatterDelta";
			DeltaBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!DeltaBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "scatter delta buffer creation failed (slot={})", Slot);
				ReleaseSlotBuffers();
				return false;
			}
			DeltaCapacityBytes = Desc.SizeBytes;
		}
		if (!CullViewBuffers[0][Slot].IsValid())
		{
			FRHIBufferDesc ViewBufferDesc{};
			ViewBufferDesc.SizeBytes = KCullViewBytes;
			ViewBufferDesc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
			ViewBufferDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
			ViewBufferDesc.DebugName = "GPUDriven.CullView";
			CullViewBuffers[0][Slot] = RHI->CreateBuffer(ViewBufferDesc);
			if (!CullViewBuffers[0][Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "cull view buffer creation failed (slot={})", Slot);
				ReleaseSlotBuffers();
				return false;
			}
		}
		if (!CountBuffers[0][Slot].IsValid())
		{
			// Per (view, slot) draw counter. View 0 is created here; `SetViews` creates the rest, because
			// the view set is configured after `Initialize`.
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenBucketCount * 2u;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
				| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
			Desc.Memory    = ERHIMemoryUsage::GpuOnly;
			Desc.DebugName = "GPUDriven.DrawCount";
			CountBuffers[0][Slot] = RHI->CreateBuffer(Desc);
			if (!CountBuffers[0][Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "draw counter creation failed (slot={})", Slot);
				ReleaseSlotBuffers();
				return false;
			}
		}
	}
	return true;
}

void FGPUDrivenModule::ReleaseSlotBuffers()
{
	for (FRHIBufferHandle& Buffer : SceneBuffers)
	{
		if (Buffer.IsValid() && RHI != nullptr)
		{
			RHI->DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : DeltaBuffers)
	{
		if (Buffer.IsValid() && RHI != nullptr)
		{
			RHI->DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (auto& ViewBuffers : CullViewBuffers)
	{
		for (FRHIBufferHandle& Buffer : ViewBuffers)
		{
			if (Buffer.IsValid() && RHI != nullptr)
			{
				RHI->DestroyBuffer(Buffer);
			}
			Buffer = {};
		}
	}
	for (auto& ViewSlots : CountBuffers)
	{
		for (FRHIBufferHandle& Buffer : ViewSlots)
		{
			if (Buffer.IsValid() && RHI != nullptr)
			{
				RHI->DestroyBuffer(Buffer);
			}
			Buffer = {};
		}
	}
}

void FGPUDrivenModule::ReleaseGpuResources(IRHI& InRHI)
{
	for (FRHIBufferHandle* Buffer : { &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer })
	{
		if (Buffer->IsValid())
		{
			InRHI.DestroyBuffer(*Buffer);
		}
		*Buffer = {};
	}
	// The OPTIONAL extension streams: destroyed only when they were ever created, and the flags reset so a
	// later `Initialize` starts from the documented zero-byte lazy state instead of believing the (now
	// destroyed) tangent buffer still exists.
	for (FRHIBufferHandle* Buffer : { &TangentBuffer, &ColorBuffer })
	{
		if (Buffer->IsValid())
		{
			InRHI.DestroyBuffer(*Buffer);
		}
		*Buffer = {};
	}
	bTangentStreamActive = false;
	bColorStreamActive   = false;
	for (FRHIBufferHandle& Buffer : SceneBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : DeltaBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (auto& ViewBuffers : CullViewBuffers)
	{
		for (FRHIBufferHandle& Buffer : ViewBuffers)
		{
			if (Buffer.IsValid())
			{
				InRHI.DestroyBuffer(Buffer);
			}
			Buffer = {};
		}
	}
	for (auto& ViewSlots : CountBuffers)
	{
		for (FRHIBufferHandle& Buffer : ViewSlots)
		{
			if (Buffer.IsValid())
			{
				InRHI.DestroyBuffer(Buffer);
			}
			Buffer = {};
		}
	}

	ReleasePipelineResources();

	// The HZB pair, the debug probe's level table and the occluder fallback are all plugin-owned textures.
	// Leaving them out of this function is what made the RHI's leak reclaimer report 13/19 handles at
	// shutdown: every one of these is a real `vkDestroyTexture` that nobody was calling.
	for (FRHITextureHandle& Texture : HzbLevels)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
		Texture = {};
	}
	HzbLevelCount = 0;
	HzbWidth      = 0;
	HzbHeight     = 0;
	for (FRHITextureHandle& Texture : HzbPyramid)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
		Texture = {};
	}
	HzbPyramidMipLevels = 0;
	HzbParityBuilt = { false, false };
	HzbChainWidth  = 0;
	HzbChainHeight = 0;
	if (DepthColorTexture.IsValid())
	{
		InRHI.DestroyTexture(DepthColorTexture);
	}
	DepthColorTexture = {};
	DepthColorWidth   = 0;
	DepthColorHeight  = 0;
	if (HzbFallback.IsValid())
	{
		InRHI.DestroyTexture(HzbFallback);
	}
	HzbFallback        = {};
	HzbOccluder        = {};
	bOcclusionEnabled  = false;
	bOccluderExplicit  = false;

	PoolPositions.clear();
	PoolNormals.clear();
	PoolUV0.clear();
	PoolTangents.clear();
	PoolColors.clear();
	PoolIndices.clear();
	Ranges.clear();
	InstanceTable.clear();
	VertexCapacity = 0;
	IndexCapacity  = 0;
	SlotCount      = 0;
	DeltaCapacityBytes = 0;
	bResourcesReady = false;

	// The CPU-side bookkeeping has to go with the handles, otherwise a hot reload / a second `Initialize`
	// starts with a table that claims work the (destroyed) buffers never did:
	//   * `SlotSequence[slot] != 0` would tell the scatter "this slot's resident scene is already at that
	//     sequence", so the fresh scene buffer would never be filled;
	//   * a surviving `BatchLog` entry would be replayed into a scene whose previous batches are gone;
	//   * a stale `ViewCount` would import render targets for views nobody published since;
	//   * `RangeLive` / the allocators would hand out windows of a pool that no longer exists.
	BatchLog.clear();
	DeltaScratch.clear();
	ScatterUpload.clear();
	SceneSequence       = 0;
	SlotSequence        = {};
	PendingUpdates.clear();
	bFullRebuildPending = false;
	RangeLive.clear();
	RangeVertexCount.clear();
	NanoMeshAllocations.clear();
	LodErrorThreshold = 0.005f;
	VertexAllocator.Reset();
	IndexAllocator.Reset();
	LastStats        = FGPUDrivenFrameStats{};
	ViewCount        = 0;
	for (FGPUDrivenViewState& View : Views)
	{
		View = FGPUDrivenViewState{};
	}
	LastCullSlot       = 0;
	bPassesRecorded    = false;
	bBindlessMaterials = false;
	FrameCommandBuffer = {};
	HzbParity          = 0;
}

// ----------------------------------------------------------------------------------------------
// The mega geometry pool
// ----------------------------------------------------------------------------------------------

bool FGPUDrivenModule::EnsurePoolCapacity(std::size_t RequiredVertices, std::size_t RequiredIndices)
{
	if (RHI == nullptr)
	{
		return false;
	}

	const bool bGrowVertices = RequiredVertices > VertexCapacity;
	const bool bGrowIndices  = RequiredIndices > IndexCapacity;
	if (!bGrowVertices && !bGrowIndices)
	{
		return true;
	}

	const std::size_t NewVertexCapacity = GrowCapacity(VertexCapacity, RequiredVertices);
	const std::size_t NewIndexCapacity  = GrowCapacity(IndexCapacity, RequiredIndices);

	// Create the NEW buffers first and only then destroy the old ones: a failure leaves the pool exactly
	// as it was instead of destroying geometry the caller already registered.
	FRHIBufferHandle NewPosition{};
	FRHIBufferHandle NewNormal{};
	FRHIBufferHandle NewUV{};
	FRHIBufferHandle NewIndex{};
	FRHIBufferHandle NewTangent{};
	FRHIBufferHandle NewColor{};

	// ONE descriptor per stream: reusing the position descriptor for the normal stream is how the pool used
	// to allocate 8 B per normal (the QUANTIZED normal is 4 B), i.e. exactly twice the video memory it
	// needs and a stride that disagrees with the vertex attribute the pipeline declares.
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FGPUDrivenQuantizedPosition);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolPosition";
		NewPosition = RHI->CreateBuffer(Desc);
	}
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FGPUDrivenQuantizedNormal);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolNormal";
		NewNormal = RHI->CreateBuffer(Desc);
	}
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(std::uint32_t);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolUV0";
		NewUV = RHI->CreateBuffer(Desc);
	}
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewIndexCapacity) * sizeof(std::uint32_t);
		Desc.Usage     = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolIndex";
		NewIndex = RHI->CreateBuffer(Desc);
	}
	// The OPTIONAL streams keep their lazy contract across a grow: a pool that never enabled them still
	// creates nothing here (and P1.2's exact byte count stays untouched). Once enabled, the new buffers are
	// re-filled by the whole-pool upload the growth path performs immediately after this function.
	if (bTangentStreamActive)
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FVec4);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolTangent";
		NewTangent = RHI->CreateBuffer(Desc);
	}
	if (bColorStreamActive)
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FVec4);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = "GPUDriven.PoolColor";
		NewColor = RHI->CreateBuffer(Desc);
	}

	if (!NewPosition.IsValid() || !NewNormal.IsValid() || !NewUV.IsValid() || !NewIndex.IsValid()
		|| (bTangentStreamActive && !NewTangent.IsValid())
		|| (bColorStreamActive && !NewColor.IsValid()))
	{
		MAHO_LOG_ERROR("GPUDriven", "pool growth failed: {} vertices / {} indices", NewVertexCapacity,
			NewIndexCapacity);
		for (FRHIBufferHandle* Buffer :
			{ &NewPosition, &NewNormal, &NewUV, &NewIndex, &NewTangent, &NewColor })
		{
			if (Buffer->IsValid())
			{
				RHI->DestroyBuffer(*Buffer);
			}
		}
		return false;
	}

	for (FRHIBufferHandle* Buffer :
		{ &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer, &TangentBuffer, &ColorBuffer })
	{
		if (Buffer->IsValid())
		{
			RHI->DestroyBuffer(*Buffer);
		}
	}
	PositionBuffer = NewPosition;
	NormalBuffer   = NewNormal;
	UVBuffer       = NewUV;
	IndexBuffer    = NewIndex;
	TangentBuffer  = NewTangent;
	ColorBuffer    = NewColor;
	VertexCapacity = NewVertexCapacity;
	IndexCapacity  = NewIndexCapacity;

	// The sub-allocators must learn about the new tail, and the CPU mirror must match the new capacity so a
	// window can be written in place. Existing blocks keep their offsets, which is why a grow does not
	// invalidate a single registered mesh.
	VertexAllocator.GrowTo(VertexCapacity);
	IndexAllocator.GrowTo(IndexCapacity);
	PoolPositions.resize(VertexCapacity);
	PoolNormals.resize(VertexCapacity);
	PoolUV0.resize(VertexCapacity);
	PoolIndices.resize(IndexCapacity);
	// A grown extension stream must be neutral (not value-initialised garbage) for every vertex that was
	// already resident: the growth path re-uploads the whole stream right after this function.
	if (bTangentStreamActive)
	{
		PoolTangents.resize(VertexCapacity, KDefaultTangent);
	}
	if (bColorStreamActive)
	{
		PoolColors.resize(VertexCapacity, KDefaultColor);
	}
	return true;
}

bool FGPUDrivenModule::UploadPool()
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (VertexCapacity == 0 || IndexCapacity == 0)
	{
		return true;
	}

	// A BLOCKING one-shot upload of the WHOLE pool. Only the amortized growth path uses it: an append
	// uploads just its own window (`UploadPoolWindow`), which is what keeps a level load from re-pushing
	// megabytes per mesh.
	const auto Upload = [this](FRHIBufferHandle Buffer, const auto& Array) -> bool
	{
		if (!Buffer.IsValid() || Array.empty())
		{
			return true;
		}
		const bool bOk = RHI->UploadBuffer(Buffer, std::as_bytes(std::span<const std::decay_t<decltype(Array[0])>>(
										  Array.data(), Array.size())));
		if (bOk)
		{
			UploadedBytesTotal += static_cast<std::uint64_t>(Array.size()) * sizeof(Array[0]);
		}
		return bOk;
	};

	bool bUploaded = Upload(PositionBuffer, PoolPositions) && Upload(NormalBuffer, PoolNormals)
		&& Upload(UVBuffer, PoolUV0) && Upload(IndexBuffer, PoolIndices);
	// Only an ENABLED extension stream is pushed: an empty `PoolTangents` (the lazy default) uploads
	// nothing at all, so enabling them later never re-charges a pool that does not use them.
	if (bUploaded && bTangentStreamActive)
	{
		bUploaded = Upload(TangentBuffer, PoolTangents);
	}
	if (bUploaded && bColorStreamActive)
	{
		bUploaded = Upload(ColorBuffer, PoolColors);
	}
	if (!bUploaded)
	{
		MAHO_LOG_ERROR("GPUDriven", "pool upload failed ({} vertices / {} indices)",
			PoolPositions.size(), PoolIndices.size());
		return false;
	}
	return true;
}

bool FGPUDrivenModule::UploadPoolWindow(std::size_t VertexOffset, std::size_t VertexCount,
	std::size_t IndexOffset, std::size_t IndexCount)
{
	if (RHI == nullptr || VertexCount == 0 || IndexCount == 0)
	{
		return true;
	}

	const auto UploadWindow = [this](FRHIBufferHandle Buffer, const auto& Array, std::size_t Offset,
								  std::size_t Count) -> bool
	{
		if (!Buffer.IsValid() || Count == 0)
		{
			return true;
		}
		const bool bOk = RHI->UploadBuffer(Buffer,
			std::as_bytes(std::span<const std::decay_t<decltype(Array[0])>>(Array.data() + Offset, Count)),
			static_cast<std::uint64_t>(Offset) * sizeof(Array[0]));
		if (bOk)
		{
			UploadedBytesTotal += static_cast<std::uint64_t>(Count) * sizeof(Array[0]);
		}
		return bOk;
	};

	bool bUploaded = UploadWindow(PositionBuffer, PoolPositions, VertexOffset, VertexCount)
		&& UploadWindow(NormalBuffer, PoolNormals, VertexOffset, VertexCount)
		&& UploadWindow(UVBuffer, PoolUV0, VertexOffset, VertexCount)
		&& UploadWindow(IndexBuffer, PoolIndices, IndexOffset, IndexCount);

	// A window of an ENABLED extension stream is always written -- with the mesh's own values when it
	// carried the stream, and with the neutral default when it did not. Skipping the second case would
	// leave the newly allocated window holding whatever the previous mesh left there.
	if (bUploaded && bTangentStreamActive && PoolTangents.size() >= VertexOffset + VertexCount)
	{
		bUploaded = UploadWindow(TangentBuffer, PoolTangents, VertexOffset, VertexCount);
	}
	if (bUploaded && bColorStreamActive && PoolColors.size() >= VertexOffset + VertexCount)
	{
		bUploaded = UploadWindow(ColorBuffer, PoolColors, VertexOffset, VertexCount);
	}
	return bUploaded;
}

bool FGPUDrivenModule::AcquirePoolWindow(std::size_t VertexCount, std::size_t IndexCount,
	std::size_t& OutVertexBase, std::size_t& OutIndexBase)
{
	OutVertexBase = 0;
	OutIndexBase  = 0;
	if (VertexCount == 0 || IndexCount == 0)
	{
		return false;
	}

	bool bAcquiredVertex = VertexAllocator.Allocate(VertexCount, 1, OutVertexBase);
	// The index window is only attempted once the vertex window landed (the pre-helper short-circuit), so
	// a failed allocation can never reserve index space for a mesh that owns no vertices.
	bool bAcquiredIndex = bAcquiredVertex && IndexAllocator.Allocate(IndexCount, 1, OutIndexBase);
	if (bAcquiredVertex && bAcquiredIndex)
	{
		return true;
	}

	// A pool that cannot fit the request grows ONCE (doubling) and re-uploads the whole stream: the
	// amortized path a level load takes, never the per-mesh one.
	if (bAcquiredVertex)
	{
		VertexAllocator.Free(OutVertexBase, VertexCount);
		OutVertexBase = 0;
	}
	if (bAcquiredIndex)
	{
		IndexAllocator.Free(OutIndexBase, IndexCount);
		OutIndexBase = 0;
	}

	const std::size_t NeededVertices = VertexAllocator.GetCapacity() + VertexCount;
	const std::size_t NeededIndices  = IndexAllocator.GetCapacity() + IndexCount;
	if (!EnsurePoolCapacity(NeededVertices, NeededIndices) || !UploadPool())
	{
		return false;
	}

	bAcquiredVertex = VertexAllocator.Allocate(VertexCount, 1, OutVertexBase);
	bAcquiredIndex  = bAcquiredVertex && IndexAllocator.Allocate(IndexCount, 1, OutIndexBase);
	if (!bAcquiredVertex || !bAcquiredIndex)
	{
		if (bAcquiredVertex)
		{
			VertexAllocator.Free(OutVertexBase, VertexCount);
		}
		OutVertexBase = 0;
		OutIndexBase  = 0;
		return false;
	}
	return true;
}

// ---- The OPTIONAL multi-stream extension (Tangent / Color), lazily materialized -----------------

bool FGPUDrivenModule::EnableExtensionStreams(bool bTangent, bool bColor)
{
	if (RHI == nullptr)
	{
		return false;
	}
	const bool bNeedTangent = bTangent && !bTangentStreamActive;
	const bool bNeedColor   = bColor && !bColorStreamActive;
	if (!bNeedTangent && !bNeedColor)
	{
		return true;
	}
	// The caller has already acquired its window, so the pool (and therefore the stream length every live
	// vertex needs a default for) exists by now. A zero capacity here means the call came out of order.
	if (VertexCapacity == 0)
	{
		MAHO_LOG_ERROR("GPUDriven", "extension stream requested before the pool had a capacity");
		return false;
	}

	// Both streams are `Float4` (16 B/vertex) with a NEUTRAL default: white for the colour (the
	// multiplicative identity of the shading term) and `{1,0,0,1}` for the tangent (a usable basis whose
	// handedness is +1, never a degenerate 0). Back-filling every RESIDENT vertex is what makes "enable
	// the stream" invisible to a mesh registered before it existed.
	const auto Enable = [this](const char* DebugName, std::vector<FVec4>& Mirror, FRHIBufferHandle& Buffer,
							bool& bActive, const FVec4& Default) -> bool
	{
		const std::uint64_t Bytes = static_cast<std::uint64_t>(VertexCapacity) * sizeof(FVec4);
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = Bytes;
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = DebugName;
		const FRHIBufferHandle Created = RHI->CreateBuffer(Desc);
		if (!Created.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the '{}' pool stream could not be created", DebugName);
			return false;
		}

		Mirror.assign(VertexCapacity, Default);
		const bool bUploaded = RHI->UploadBuffer(Created,
			std::as_bytes(std::span<const FVec4>(Mirror.data(), Mirror.size())));
		if (!bUploaded)
		{
			MAHO_LOG_ERROR("GPUDriven", "the '{}' pool stream could not be back-filled", DebugName);
			RHI->DestroyBuffer(Created);
			Mirror.clear();
			return false;
		}
		UploadedBytesTotal += Bytes;

		if (Buffer.IsValid())
		{
			RHI->DestroyBuffer(Buffer);
		}
		Buffer  = Created;
		bActive = true;
		return true;
	};

	if (bNeedTangent
		&& !Enable("GPUDriven.PoolTangent", PoolTangents, TangentBuffer, bTangentStreamActive,
			KDefaultTangent))
	{
		return false;
	}
	if (bNeedColor
		&& !Enable("GPUDriven.PoolColor", PoolColors, ColorBuffer, bColorStreamActive, KDefaultColor))
	{
		return false;
	}
	return true;
}

bool FGPUDrivenModule::FindRangeRun(std::uint32_t Count, std::uint32_t& OutFirstRangeId) const noexcept
{
	OutFirstRangeId = KGPUDrivenInvalidMeshId;
	if (Count == 0u || MaxMeshRanges == 0u || Count > MaxMeshRanges)
	{
		return false;
	}

	// 1) The first run of DEAD slots long enough for the request: a released NanoMesh hands its own run
	//    back, so a register/unregister cycle cannot grow the table forever.
	std::uint32_t RunStart  = 0;
	std::uint32_t RunLength = 0;
	for (std::uint32_t Slot = 0; Slot < static_cast<std::uint32_t>(RangeLive.size()); ++Slot)
	{
		if (!RangeLive[Slot])
		{
			if (RunLength == 0u)
			{
				RunStart = Slot;
			}
			++RunLength;
			if (RunLength == Count)
			{
				OutFirstRangeId = RunStart;
				return true;
			}
		}
		else
		{
			RunLength = 0;
		}
	}

	// 2) Otherwise APPEND: the end of the table is contiguous by definition.
	const std::uint32_t Appended = static_cast<std::uint32_t>(RangeLive.size());
	if (static_cast<std::size_t>(Appended) + Count > MaxMeshRanges)
	{
		return false;
	}
	OutFirstRangeId = Appended;
	return true;
}

bool FGPUDrivenModule::PassesClusterLodCutCpu(const FGPUDrivenInstanceGpu& Instance,
	const FGPUDrivenMeshRangeGpu& Range, const FGPUDrivenCullView& View) noexcept
{
	// The CPU twin of `PassesClusterLodCut` in `GPUDrivenShaders.h`. It MUST stay the twin: on Mobile 1.1
	// the indirect entry points are no-ops, so this branch is the only thing that decides what the CPU
	// submits -- and a divergence between the two would show up as a tier-specific visible set.
	if ((Range.Flags & KMeshRangeFlagCluster) == 0u)
	{
		return true;
	}

	const float Threshold = (std::max)(View.CameraPos.W, 1.0e-5f);
	const float MaxScale  = ComputeMaxBasisLength(Instance.Model);
	const float ProjScale = (std::max)(std::fabs(View.ViewProj.At(1, 1)), 0.1f);
	const FVec3 Eye{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z };

	const FVec4 SelfWorld  = Instance.Model
		* FVec4{ Range.LocalBounds.X, Range.LocalBounds.Y, Range.LocalBounds.Z, 1.0f };
	const FVec3 SelfCenter{ SelfWorld.X, SelfWorld.Y, SelfWorld.Z };
	const float SelfRadius = Range.LocalBounds.W * MaxScale;
	const float SelfDist   = (std::max)((SelfCenter - Eye).Length() - SelfRadius, 1.0e-3f);
	const float SelfProj   = (Range.Min.W <= 0.0f)
		? 0.0f
		: (Range.Min.W * MaxScale * ProjScale) / SelfDist;

	const FVec4 ParentWorld = Instance.Model
		* FVec4{ Range.ParentBounds.X, Range.ParentBounds.Y, Range.ParentBounds.Z, 1.0f };
	const FVec3 ParentCenter{ ParentWorld.X, ParentWorld.Y, ParentWorld.Z };
	const float ParentRadius = Range.ParentBounds.W * MaxScale;
	const float ParentDist   = (std::max)((ParentCenter - Eye).Length() - ParentRadius, 1.0e-3f);
	const float ParentProj   = (Range.Extent.W >= 1.0e29f)
		? 1.0e30f
		: (Range.Extent.W * MaxScale * ProjScale) / ParentDist;

	return (SelfProj <= Threshold) && (ParentProj > Threshold);
}

std::uint32_t FGPUDrivenModule::RegisterMesh(const FGPUDrivenMeshDesc& Desc)
{
	if (!bResourcesReady)
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterMesh before Initialize");
		return KGPUDrivenInvalidMeshId;
	}
	if (Desc.Positions.empty() || Desc.Indices.empty() || (Desc.Indices.size() % 3u) != 0u
		|| Desc.Normals.size() != Desc.Positions.size() || Desc.UV0.size() != Desc.Positions.size()
		|| (!Desc.Tangents.empty() && Desc.Tangents.size() != Desc.Positions.size())
		|| (!Desc.Colors.empty() && Desc.Colors.size() != Desc.Positions.size()))
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected a degenerate descriptor ('{}')",
			Desc.DebugName);
		return KGPUDrivenInvalidMeshId;
	}
	if (Ranges.size() >= MaxMeshRanges)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected '{}': the range table is full ({})",
			Desc.DebugName, MaxMeshRanges);
		return KGPUDrivenInvalidMeshId;
	}

	// Every index is relative to the mesh's own vertex 0; the appender rejects a hostile one instead of
	// letting it read another mesh's vertices.
	for (const std::uint32_t Index : Desc.Indices)
	{
		if (static_cast<std::size_t>(Index) >= Desc.Positions.size())
		{
			MAHO_LOG_WARN("GPUDriven", "RegisterMesh rejected '{}': index {} is out of range",
				Desc.DebugName, Index);
			return KGPUDrivenInvalidMeshId;
		}
	}

	const std::size_t VertexCount = Desc.Positions.size();
	const std::size_t IndexCount  = Desc.Indices.size();

	// Sub-allocate the window: ONE helper owns the growth, the retry and the give-back of a half window,
	// so a failed grow can never leave a registered mesh pointing at a window nobody owns.
	std::size_t VertexBase = 0;
	std::size_t FirstIndex = 0;
	if (!AcquirePoolWindow(VertexCount, IndexCount, VertexBase, FirstIndex))
	{
		MAHO_LOG_ERROR("GPUDriven", "pool allocation failed for '{}'", Desc.DebugName);
		return KGPUDrivenInvalidMeshId;
	}

	// The CPU mirror is the pool's capacity, so a window can be written in place.
	//
	// The OPTIONAL streams are enabled FIRST (they resize their mirrors to the pool's capacity and
	// back-fill every resident vertex with the neutral default), so the per-vertex writes below can
	// address `VertexBase + Index` in all five mirrors without a second resize.
	if (!EnableExtensionStreams(!Desc.Tangents.empty(), !Desc.Colors.empty()))
	{
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(FirstIndex, IndexCount);
		return KGPUDrivenInvalidMeshId;
	}
	PoolPositions.resize(VertexCapacity);
	PoolNormals.resize(VertexCapacity);
	PoolUV0.resize(VertexCapacity);
	PoolIndices.resize(IndexCapacity);
	// Quantize into the pool: positions into the mesh's own AABB (UNORM16), normals into octahedral
	// (SNORM16), UVs into UNORM16 pairs. The range carries `(Min, Extent)` so the vertex stage can decode.
	FVec3 MeshMin{};
	FVec3 MeshExtent{};
	ComputeExtent(Desc.Positions, MeshMin, MeshExtent);
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		PoolPositions[VertexBase + Index] = QuantizePosition(Desc.Positions[Index], MeshMin, MeshExtent);
		PoolNormals[VertexBase + Index]   = EncodeOctahedralNormal(Desc.Normals[Index]);
		PoolUV0[VertexBase + Index]       = PackUV(Desc.UV0[Index]);
		if (bTangentStreamActive)
		{
			PoolTangents[VertexBase + Index] = Desc.Tangents.empty() ? KDefaultTangent
																	: Desc.Tangents[Index];
		}
		if (bColorStreamActive)
		{
			PoolColors[VertexBase + Index] = Desc.Colors.empty() ? KDefaultColor : Desc.Colors[Index];
		}
	}
	std::copy(Desc.Indices.begin(), Desc.Indices.end(), PoolIndices.begin() + static_cast<std::ptrdiff_t>(FirstIndex));

	FGPUDrivenMeshRangeGpu Range{};
	Range.FirstIndex = static_cast<std::uint32_t>(FirstIndex);
	Range.IndexCount = static_cast<std::uint32_t>(IndexCount);
	Range.VertexBase = static_cast<std::uint32_t>(VertexBase);
	// `Flags == 0` is "a traditional whole mesh": the cull draws it unconditionally, and the two spheres stay
	// zeroed. `Extent.w = 1e30` is the `ParentError` of a range that is never replaced, so the LOD arithmetic
	// would keep it even if it were ever evaluated -- both halves of 100% backward compatibility.
	Range.Flags  = 0u;
	Range.Min    = FVec4{ MeshMin.X, MeshMin.Y, MeshMin.Z, 0.0f };
	Range.Extent = FVec4{ MeshExtent.X, MeshExtent.Y, MeshExtent.Z, 1.0e30f };

	// ONLY this window goes to the GPU: appending is a delta, never a whole-pool re-upload.
	if (!UploadPoolWindow(VertexBase, VertexCount, FirstIndex, IndexCount))
	{
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(FirstIndex, IndexCount);
		return KGPUDrivenInvalidMeshId;
	}

	// Recycle the lowest dead range slot (so a released id is handed back), else append a new one. The id a
	// caller holds therefore stays meaningful: it keeps pointing at ITS range until that range is released.
	// The slot travels in a LOCAL from here on: it used to ride in `Range.UserData`, which meant returning a
	// field where the shader now reads `Flags` -- the cluster bit would have been clobbered by a slot index.
	std::size_t RangeSlot = Ranges.size();
	for (std::size_t Candidate = 0; Candidate < RangeLive.size(); ++Candidate)
	{
		if (!RangeLive[Candidate])
		{
			RangeSlot = Candidate;
			break;
		}
	}
	const std::uint32_t RangeSlotId = static_cast<std::uint32_t>(RangeSlot);
	if (RangeSlot < Ranges.size())
	{
		Ranges[RangeSlot]            = Range;
		RangeLive[RangeSlot]         = true;
		RangeVertexCount[RangeSlot]  = static_cast<std::uint32_t>(VertexCount);
	}
	else
	{
		Ranges.push_back(Range);
		RangeLive.push_back(true);
		RangeVertexCount.push_back(static_cast<std::uint32_t>(VertexCount));
	}

	if (!UploadMeshRanges())
	{
		(void)UnregisterMesh(RangeSlotId);
		return KGPUDrivenInvalidMeshId;
	}
	LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
	return RangeSlotId;
}

bool FGPUDrivenModule::UnregisterMesh(std::uint32_t MeshId)
{
	if (MeshId >= Ranges.size() || MeshId >= RangeLive.size() || !RangeLive[MeshId])
	{
		return false;
	}
	// A NanoMesh CLUSTER range owns no window of its own (`RangeVertexCount == 0`): every cluster of one
	// asset indexes into the asset's ONE shared vertex / index window, so returning the slice here would
	// hand the allocator memory that a sibling range still points into. `UnregisterNanoMesh` returns the
	// whole window in one piece; releasing a single cluster only kills that cluster's range.
	if (RangeVertexCount[MeshId] > 0u)
	{
		VertexAllocator.Free(Ranges[MeshId].VertexBase, RangeVertexCount[MeshId]);
		IndexAllocator.Free(Ranges[MeshId].FirstIndex, Ranges[MeshId].IndexCount);
	}
	RangeLive[MeshId] = false;
	Ranges[MeshId].IndexCount = 0; // the GPU skips a zero-length range
	RangeVertexCount[MeshId] = 0;
	return UploadMeshRanges();
}

void FGPUDrivenModule::ClearMeshes()
{
	Ranges.clear();
	RangeLive.clear();
	RangeVertexCount.clear();
	NanoMeshAllocations.clear();
	VertexAllocator.Reset();
	IndexAllocator.Reset();
	// The CPU mirror must match the (now empty) allocator space; the GPU buffers keep their capacity.
	PoolPositions.assign(VertexCapacity, FGPUDrivenQuantizedPosition{});
	PoolNormals.assign(VertexCapacity, FGPUDrivenQuantizedNormal{});
	PoolUV0.assign(VertexCapacity, 0u);
	PoolIndices.assign(IndexCapacity, 0u);
	if (bTangentStreamActive)
	{
		PoolTangents.assign(VertexCapacity, KDefaultTangent);
	}
	if (bColorStreamActive)
	{
		PoolColors.assign(VertexCapacity, KDefaultColor);
	}
	// Re-seed the allocators with the capacity they already own, so the retained buffers stay usable.
	VertexAllocator.GrowTo(VertexCapacity);
	IndexAllocator.GrowTo(IndexCapacity);
	LastStats.MeshRanges = 0;
}

// ---- Cluster-LOD (`INanoMeshService` assets) -----------------------------------------------

FGPUDrivenNanoMeshHandle FGPUDrivenModule::RegisterNanoMesh(const FNanoMeshAsset& Asset)
{
	FGPUDrivenNanoMeshHandle Handle{};
	if (!bResourcesReady)
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterNanoMesh before Initialize");
		return Handle;
	}
	if (!Asset.IsValid())
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterNanoMesh rejected an asset with no clusters or no indices");
		return Handle;
	}
	// A NanoMesh asset is ONE shared vertex stream (every cluster indexes it globally) plus one contiguous
	// index run per cluster, so the streams must agree before a single byte reaches the pool. A mismatched
	// normal stream would quantize garbage into a shared window -- the one failure mode that is invisible
	// until the frame is on screen.
	const bool bStreamsAgree = (Asset.Indices.size() % 3u) == 0u
		&& (Asset.Normals.empty() || Asset.Normals.size() == Asset.Positions.size())
		&& (Asset.UV0.empty() || Asset.UV0.size() == Asset.Positions.size());
	if (!bStreamsAgree)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterNanoMesh rejected an asset whose streams disagree");
		return Handle;
	}
	for (const std::uint32_t Index : Asset.Indices)
	{
		if (static_cast<std::size_t>(Index) >= Asset.Positions.size())
		{
			MAHO_LOG_WARN("GPUDriven", "RegisterNanoMesh rejected an asset with index {} out of range",
				Index);
			return Handle;
		}
	}
	for (const FNanoCluster& Cluster : Asset.Clusters)
	{
		if (Cluster.IndexCount == 0u || (Cluster.IndexCount % 3u) != 0u
			|| static_cast<std::size_t>(Cluster.FirstIndex) + Cluster.IndexCount > Asset.Indices.size())
		{
			MAHO_LOG_WARN("GPUDriven", "RegisterNanoMesh rejected a cluster whose index range is invalid");
			return Handle;
		}
	}

	const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
	std::uint32_t       FirstRangeId = KGPUDrivenInvalidMeshId;
	if (!FindRangeRun(ClusterCount, FirstRangeId))
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterNanoMesh rejected {} clusters: the range table has no run",
			ClusterCount);
		return Handle;
	}

	// ONE window for the whole asset: one vertex base + one index base shared by every cluster, which is
	// what makes an 8-level DAG cost one copy of the geometry instead of one per LOD.
	const std::size_t VertexCount = Asset.Positions.size();
	const std::size_t IndexCount  = Asset.Indices.size();
	std::size_t       VertexBase  = 0;
	std::size_t       IndexBase   = 0;
	if (!AcquirePoolWindow(VertexCount, IndexCount, VertexBase, IndexBase))
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterNanoMesh: no pool window for {} vertices / {} indices",
			VertexCount, IndexCount);
		return Handle;
	}

	// The CPU mirror is the pool's capacity, so the window can be written in place.
	//
	// MULTI-STREAM (P3.4): the optional `Tangent` / `Color` streams come straight out of the NanoMesh
	// asset's generic attribute table, so `NanoMesh -> MegaPool -> IVertexFactory -> shader` is one path
	// with no hand-written conversion. A stream that is present but not exactly 4 floats wide (a colour
	// stored as RGB, a custom layout) is treated as ABSENT instead of being misread as something else.
	const FNanoAttributeStream* const TangentStream = Asset.FindAttribute(ENanoAttributeType::Tangent);
	const FNanoAttributeStream* const ColorStream   = Asset.FindAttribute(ENanoAttributeType::Color);
	const bool bHasTangents = TangentStream != nullptr && TangentStream->ComponentCount == 4u
		&& TangentStream->Data.size() == VertexCount * 4u;
	const bool bHasColors = ColorStream != nullptr && ColorStream->ComponentCount == 4u
		&& ColorStream->Data.size() == VertexCount * 4u;
	if (TangentStream != nullptr && !bHasTangents)
	{
		MAHO_LOG_WARN("GPUDriven",
			"RegisterNanoMesh: the Tangent stream is not a 4-component / vertex-count array; using the "
			"neutral default");
	}
	if (ColorStream != nullptr && !bHasColors)
	{
		MAHO_LOG_WARN("GPUDriven",
			"RegisterNanoMesh: the Color stream is not a 4-component / vertex-count array; using the "
			"neutral default");
	}
	if (!EnableExtensionStreams(bHasTangents, bHasColors))
	{
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(IndexBase, IndexCount);
		return Handle;
	}

	PoolPositions.resize(VertexCapacity);
	PoolNormals.resize(VertexCapacity);
	PoolUV0.resize(VertexCapacity);
	PoolIndices.resize(IndexCapacity);

	// The WHOLE asset shares ONE object-space AABB, which is the same `(Min, Extent)` every cluster's range
	// carries: the vertex stage decodes `Min + unorm16 * Extent` for any triangle of any LOD.
	FVec3 MeshMin{};
	FVec3 MeshExtent{};
	ComputeExtent(Asset.Positions, MeshMin, MeshExtent);
	const bool  bHasNormals = Asset.Normals.size() == Asset.Positions.size();
	const bool  bHasUV0     = Asset.UV0.size() == Asset.Positions.size();
	const FVec3 FallbackNormal{ 0.0f, 0.0f, 1.0f };
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		PoolPositions[VertexBase + Index] = QuantizePosition(Asset.Positions[Index], MeshMin, MeshExtent);
		PoolNormals[VertexBase + Index]   = EncodeOctahedralNormal(
			bHasNormals ? Asset.Normals[Index] : FallbackNormal);
		PoolUV0[VertexBase + Index]       = PackUV(bHasUV0 ? Asset.UV0[Index] : FVec2{});
		if (bTangentStreamActive)
		{
			if (bHasTangents)
			{
				const float* const Source = TangentStream->Data.data() + Index * 4u;
				PoolTangents[VertexBase + Index] = FVec4{ Source[0], Source[1], Source[2], Source[3] };
			}
			else
			{
				PoolTangents[VertexBase + Index] = KDefaultTangent;
			}
		}
		if (bColorStreamActive)
		{
			if (bHasColors)
			{
				const float* const Source = ColorStream->Data.data() + Index * 4u;
				PoolColors[VertexBase + Index] = FVec4{ Source[0], Source[1], Source[2], Source[3] };
			}
			else
			{
				PoolColors[VertexBase + Index] = KDefaultColor;
			}
		}
	}
	std::copy(Asset.Indices.begin(), Asset.Indices.end(),
		PoolIndices.begin() + static_cast<std::ptrdiff_t>(IndexBase));

	if (!UploadPoolWindow(VertexBase, VertexCount, IndexBase, IndexCount))
	{
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(IndexBase, IndexCount);
		return Handle;
	}

	// One 80 B range per cluster. `Cluster.FirstIndex` is relative to the asset's index stream, so the
	// range carries `IndexBase + FirstIndex` and every cluster can share the single `VertexBase`.
	const std::uint32_t VertexBaseU32 = static_cast<std::uint32_t>(VertexBase);
	const std::uint32_t IndexBaseU32  = static_cast<std::uint32_t>(IndexBase);
	for (std::uint32_t ClusterIndex = 0; ClusterIndex < ClusterCount; ++ClusterIndex)
	{
		const FNanoCluster& Cluster = Asset.Clusters[ClusterIndex];
		FGPUDrivenMeshRangeGpu Range{};
		Range.FirstIndex = IndexBaseU32 + Cluster.FirstIndex;
		Range.IndexCount = Cluster.IndexCount;
		Range.VertexBase = VertexBaseU32;
		Range.Flags      = KMeshRangeFlagCluster;
		Range.Min        = FVec4{ MeshMin.X, MeshMin.Y, MeshMin.Z, Cluster.SelfError };
		Range.Extent     = FVec4{ MeshExtent.X, MeshExtent.Y, MeshExtent.Z, Cluster.ParentError };
		Range.LocalBounds = FVec4{ Cluster.Bounds.Center.X, Cluster.Bounds.Center.Y,
			Cluster.Bounds.Center.Z, Cluster.Bounds.Radius };
		Range.ParentBounds = FVec4{ Cluster.ParentBounds.Center.X, Cluster.ParentBounds.Center.Y,
			Cluster.ParentBounds.Center.Z, Cluster.ParentBounds.Radius };

		const std::size_t Slot = static_cast<std::size_t>(FirstRangeId) + ClusterIndex;
		if (Slot < Ranges.size())
		{
			Ranges[Slot]            = Range;
			RangeLive[Slot]         = true;
			RangeVertexCount[Slot]  = 0; // the window belongs to the ASSET, not to this cluster
		}
		else
		{
			Ranges.push_back(Range);
			RangeLive.push_back(true);
			RangeVertexCount.push_back(0);
		}
	}

	if (!UploadMeshRanges())
	{
		// Roll back: the window is nobody's and every range must go back to dead, or a later registration
		// would inherit a range claiming a window this call just returned.
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(IndexBase, IndexCount);
		for (std::uint32_t ClusterIndex = 0; ClusterIndex < ClusterCount; ++ClusterIndex)
		{
			const std::size_t Slot = static_cast<std::size_t>(FirstRangeId) + ClusterIndex;
			if (Slot < Ranges.size())
			{
				Ranges[Slot].IndexCount = 0;
				Ranges[Slot].Flags      = 0u;
				RangeLive[Slot]         = false;
				RangeVertexCount[Slot]  = 0;
			}
		}
		return Handle;
	}

	FNanoMeshAllocation Allocation;
	Allocation.FirstRangeId = FirstRangeId;
	Allocation.ClusterCount = ClusterCount;
	Allocation.VertexBase   = VertexBaseU32;
	Allocation.VertexCount  = static_cast<std::uint32_t>(VertexCount);
	Allocation.IndexBase    = IndexBaseU32;
	Allocation.IndexCount   = static_cast<std::uint32_t>(IndexCount);
	Allocation.bLive        = true;

	bool bStored = false;
	for (FNanoMeshAllocation& Existing : NanoMeshAllocations)
	{
		if (!Existing.bLive)
		{
			Existing = Allocation;
			bStored  = true;
			break;
		}
	}
	if (!bStored)
	{
		NanoMeshAllocations.push_back(Allocation);
	}

	LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
	Handle.FirstRangeId  = FirstRangeId;
	Handle.ClusterCount  = ClusterCount;
	MAHO_LOG_INFO("GPUDriven",
		"registered a NanoMesh: {} clusters at ranges [{}, {}) on ONE window ({} vertices / {} indices @ {} / "
		"{})",
		ClusterCount, FirstRangeId, FirstRangeId + ClusterCount, VertexCount, IndexCount, VertexBase,
		IndexBase);
	return Handle;
}

bool FGPUDrivenModule::UnregisterNanoMesh(FGPUDrivenNanoMeshHandle Handle)
{
	if (!Handle.IsValid())
	{
		return false;
	}
	for (FNanoMeshAllocation& Allocation : NanoMeshAllocations)
	{
		if (!Allocation.bLive || Allocation.FirstRangeId != Handle.FirstRangeId
			|| Allocation.ClusterCount != Handle.ClusterCount)
		{
			continue;
		}

		// Every cluster range dies (the GPU skips a zero-length range) and the LOD payload is cleared, so a
		// stale instance can never project a sphere of a window that just went back to the allocator.
		for (std::uint32_t ClusterIndex = 0; ClusterIndex < Allocation.ClusterCount; ++ClusterIndex)
		{
			const std::size_t Slot = static_cast<std::size_t>(Allocation.FirstRangeId) + ClusterIndex;
			if (Slot < Ranges.size())
			{
				Ranges[Slot].IndexCount   = 0;
				Ranges[Slot].Flags        = 0u;
				Ranges[Slot].LocalBounds  = FVec4{};
				Ranges[Slot].ParentBounds = FVec4{};
			}
			if (Slot < RangeLive.size())
			{
				RangeLive[Slot] = false;
			}
			if (Slot < RangeVertexCount.size())
			{
				RangeVertexCount[Slot] = 0;
			}
		}

		// ONE return of ONE shared window: the vertex and index allocators merge it with their neighbours,
		// so a register / unregister cycle leaves the pool footprint exactly where it started.
		VertexAllocator.Free(Allocation.VertexBase, Allocation.VertexCount);
		IndexAllocator.Free(Allocation.IndexBase, Allocation.IndexCount);
		Allocation.bLive = false;
		LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
		MAHO_LOG_INFO("GPUDriven",
			"unregistered a NanoMesh: {} cluster ranges from {} returned ({} vertices @ {} / {} indices @ {})",
			Allocation.ClusterCount, Allocation.FirstRangeId, Allocation.VertexCount,
			Allocation.VertexBase, Allocation.IndexCount, Allocation.IndexBase);
		return UploadMeshRanges();
	}
	return false;
}

void FGPUDrivenModule::AppendNanoMeshInstances(FGPUDrivenNanoMeshHandle Handle,
	const FGPUDrivenInstanceDesc& Template,
	std::vector<FGPUDrivenInstanceDesc>& OutInstances) const
{
	if (!Handle.IsValid())
	{
		return;
	}
	const float MaxScale = ComputeMaxBasisLength(Template.Model);
	for (std::uint32_t ClusterIndex = 0; ClusterIndex < Handle.ClusterCount; ++ClusterIndex)
	{
		const std::size_t Slot = static_cast<std::size_t>(Handle.FirstRangeId) + ClusterIndex;
		if (Slot >= Ranges.size())
		{
			break;
		}
		const FGPUDrivenMeshRangeGpu& Range = Ranges[Slot];
		if (Range.IndexCount == 0u || (Range.Flags & KMeshRangeFlagCluster) == 0u)
		{
			continue; // a range that was released (or never a cluster) contributes no instance
		}

		FGPUDrivenInstanceDesc Instance = Template;
		Instance.MeshId = static_cast<std::uint32_t>(Slot);
		const FVec4 WorldCenter = Template.Model * FVec4{ Range.LocalBounds.X, Range.LocalBounds.Y,
			Range.LocalBounds.Z, 1.0f };
		Instance.BoundsCenter  = FVec3{ WorldCenter.X, WorldCenter.Y, WorldCenter.Z };
		// The cull bound must ENCLOSE the transformed cluster: a unit local sphere becomes at most
		// `ComputeMaxBasisLength` larger under the instance matrix, whatever its rotation and axis scales.
		Instance.BoundsRadius  = Range.LocalBounds.W * MaxScale;
		OutInstances.push_back(Instance);
	}
}

void FGPUDrivenModule::SetLodErrorThreshold(float NormalizedScreenError)
{
	// A NaN must not survive: `!(Value >= Floor)` catches it, so the budget can only ever be a real number
	// the shaders can compare against.
	float Clamped = NormalizedScreenError;
	if (!(Clamped >= 1.0e-5f))
	{
		Clamped = 1.0e-5f;
	}
	else if (Clamped > 1.0f)
	{
		Clamped = 1.0f;
	}
	LodErrorThreshold = Clamped;
}

float FGPUDrivenModule::GetLodErrorThreshold() const noexcept
{
	return LodErrorThreshold;
}

std::size_t FGPUDrivenModule::GetMeshRangeCount() const noexcept
{
	std::size_t Live = 0;
	for (const bool bLive : RangeLive)
	{
		Live += bLive ? 1u : 0u;
	}
	return Live;
}

std::size_t FGPUDrivenModule::GetPoolVertexCount() const noexcept
{
	return VertexAllocator.GetAllocatedElements();
}

std::uint64_t FGPUDrivenModule::GetUploadedBytesTotal() const noexcept
{
	return UploadedBytesTotal;
}

// ---- Materials (P2.1a) --------------------------------------------------------------------

bool FGPUDrivenModule::UploadMaterials()
{
	if (RHI == nullptr || MaterialRecords.empty())
	{
		return true;
	}
	const std::uint64_t Required =
		static_cast<std::uint64_t>(MaterialRecords.size()) * KMaterialRecordBytes;
	if (!MaterialBuffer.IsValid() || Required > MaterialBufferCapacity)
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = (Required > MaterialBufferCapacity) ? (Required * 2u) : MaterialBufferCapacity;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.Materials";
		const FRHIBufferHandle NewBuffer = RHI->CreateBuffer(Desc);
		if (!NewBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "material buffer creation failed ({} records)",
				MaterialRecords.size());
			return false;
		}
		if (MaterialBuffer.IsValid())
		{
			RHI->DestroyBuffer(MaterialBuffer);
		}
		MaterialBuffer         = NewBuffer;
		MaterialBufferCapacity = Desc.SizeBytes;
	}
	return RHI->UploadBuffer(MaterialBuffer,
		std::as_bytes(std::span<const FGPUDrivenMaterialGpu>(MaterialRecords.data(),
			MaterialRecords.size())));
}

std::uint32_t FGPUDrivenModule::RegisterMaterial(const FGPUDrivenMaterialDesc& Desc)
{
	std::size_t Slot = MaterialRecords.size();
	for (std::size_t Candidate = 0; Candidate < MaterialLive.size(); ++Candidate)
	{
		if (!MaterialLive[Candidate])
		{
			Slot = Candidate;
			break;
		}
	}

	FGPUDrivenMaterialGpu Record{};
	Record.BaseColor  = Desc.BaseColor;
	Record.Emissive   = Desc.Emissive;
	Record.Roughness  = Desc.Roughness;
	Record.Metalness  = Desc.Metalness;
	Record.AlbedoSlot = KInvalidBindlessIndex;
	Record.Flags      = 0;

	// P2.1b: the albedo goes into the Set 1 bindless table and the MATERIAL keeps the exact `uint32` slot.
	// A device without descriptor indexing (Mobile 1.1) simply has no table: the material keeps its
	// `BaseColor` and carries the sentinel, which the fragment stage tests before sampling.
	std::uint32_t BindlessSlot = KInvalidBindlessIndex;
	if (bBindlessMaterials && Desc.Albedo.IsValid() && RHI != nullptr)
	{
		BindlessSlot = RHI->RegisterBindlessTexture(Desc.Albedo, Desc.Sampler);
		if (BindlessSlot == KInvalidBindlessIndex)
		{
			MAHO_LOG_WARN("GPUDriven", "material '{}' could not claim a bindless albedo slot", Desc.DebugName);
		}
	}
	Record.AlbedoSlot = BindlessSlot;

	// A recycled slot must NOT inherit the previous material's bindless ownership: release it first, or the
	// table leaks one slot per register/unregister cycle.
	const std::uint32_t ReleasedSlot = (Slot < MaterialBindlessSlots.size())
		? MaterialBindlessSlots[Slot]
		: KInvalidBindlessIndex;
	if (ReleasedSlot != KInvalidBindlessIndex && RHI != nullptr)
	{
		RHI->UnregisterBindlessTexture(ReleasedSlot);
	}

	if (Slot < MaterialRecords.size())
	{
		MaterialRecords[Slot]       = Record;
		MaterialLive[Slot]          = true;
		MaterialBindlessSlots[Slot] = BindlessSlot;
	}
	else
	{
		MaterialRecords.push_back(Record);
		MaterialLive.push_back(true);
		MaterialBindlessSlots.push_back(BindlessSlot);
	}
	if (!UploadMaterials())
	{
		return KGPUDrivenInvalidMaterialId;
	}
	return static_cast<std::uint32_t>(Slot);
}

void FGPUDrivenModule::UnregisterMaterial(std::uint32_t MaterialId)
{
	if (MaterialId >= MaterialLive.size())
	{
		return;
	}
	MaterialLive[MaterialId] = false;

	// Zero leak: the bindless slot this material owns goes back to the RHI table, and the record keeps the
	// sentinel so a GPU row that still names this (now dead) id samples nothing instead of another
	// material's texture.
	if (MaterialId < MaterialBindlessSlots.size())
	{
		if (MaterialBindlessSlots[MaterialId] != KInvalidBindlessIndex && RHI != nullptr)
		{
			RHI->UnregisterBindlessTexture(MaterialBindlessSlots[MaterialId]);
		}
		MaterialBindlessSlots[MaterialId] = KInvalidBindlessIndex;
	}
	if (MaterialId < MaterialRecords.size())
	{
		MaterialRecords[MaterialId].AlbedoSlot = KInvalidBindlessIndex;
		(void)UploadMaterials();
	}
}

bool FGPUDrivenModule::IsBindlessMaterialsSupported() const noexcept
{
	return bBindlessMaterials;
}

// ---- HZB probe (P3.1) ---------------------------------------------------------------------

bool FGPUDrivenModule::BuildAndRead(FRHITextureHandle Source, std::uint32_t SourceWidth,
	std::uint32_t SourceHeight, std::uint32_t LevelCount,
	std::vector<std::vector<std::byte>>& OutLevels)
{
	OutLevels.clear();
	if (RHI == nullptr || Render == nullptr || !Source.IsValid() || SourceWidth == 0u
		|| SourceHeight == 0u || LevelCount < 2u || LevelCount > KMaxHzbLevels)
	{
		return false;
	}

	// The kernel and the per-level textures are created once and kept: the probe is a diagnostic, so its
	// lifetime is the process, not the frame.
	if (!HzbPipeline.IsValid())
	{
		if (!Render->CompileGlslStageToSpirv(Detail::KHzbShader, EShaderStageType::Compute, HzbSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the HZB kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = HzbSpirv;
		Desc.PushConstantBytes         = 16u;
		Desc.StorageImageBindingCount  = 2; // slot 0 = source, slot 1 = destination
		Desc.DebugName                 = "GPUDriven.Hzb";
		HzbPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!HzbPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the HZB pipeline could not be created");
			return false;
		}
	}

	if (HzbLevelCount != LevelCount || HzbWidth != SourceWidth || HzbHeight != SourceHeight)
	{
		for (FRHITextureHandle& Level : HzbLevels)
		{
			if (Level.IsValid())
			{
				RHI->DestroyTexture(Level);
			}
			Level = {};
		}
		for (std::uint32_t Index = 1; Index < LevelCount; ++Index)
		{
			FRHITextureDesc Desc{};
			Desc.Width     = (std::max)(1u, SourceWidth >> Index);
			Desc.Height    = (std::max)(1u, SourceHeight >> Index);
			Desc.MipLevels = 1;
			Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
			Desc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
				| ERHITextureUsage::TransferSrc;
			Desc.DebugName = "GPUDriven.HzbLevel";
			HzbLevels[Index] = RHI->CreateTexture(Desc);
			if (!HzbLevels[Index].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "HZB level {} creation failed", Index);
				return false;
			}
		}
		HzbLevelCount = LevelCount;
		HzbWidth      = SourceWidth;
		HzbHeight     = SourceHeight;
	}

	// Record the chain on a manual command list: the source is in `ShaderRead` (it was uploaded), and each
	// dispatch reads level L-1 as a storage image and writes level L.
	{
		RHI->BeginFrameSlot(0);
		IRHICommandList* List = RHI->AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		for (std::uint32_t Index = 1; Index < LevelCount; ++Index)
		{
			const bool bFromSource = (Index == 1u);
			if (bFromSource)
			{
				List->TransitionTexture(Source, ERHITextureState::ShaderRead, ERHITextureState::StorageWrite);
			}
			else
			{
				List->TransitionTexture(HzbLevels[Index - 1u], ERHITextureState::StorageWrite,
					ERHITextureState::StorageWrite);
			}
			List->TransitionTexture(HzbLevels[Index], ERHITextureState::Undefined,
				ERHITextureState::StorageWrite);

			const std::uint32_t DstWidth  = (std::max)(1u, SourceWidth >> Index);
			const std::uint32_t DstHeight = (std::max)(1u, SourceHeight >> Index);
			const std::uint32_t SrcWidth  = (std::max)(1u, SourceWidth >> (Index - 1u));
			const std::uint32_t SrcHeight = (std::max)(1u, SourceHeight >> (Index - 1u));
			const std::uint32_t Params[4] = { DstWidth, DstHeight, SrcWidth, SrcHeight };

			List->BindComputePipeline(HzbPipeline);
			List->BindStorageTexture(0, bFromSource ? Source : HzbLevels[Index - 1u]);
			List->BindStorageTexture(1, HzbLevels[Index]);
			List->PushComputeConstants(HzbPipeline, 0, 16u, Params);
			List->Dispatch((DstWidth + 7u) / 8u, (DstHeight + 7u) / 8u, 1u);
		}
		List->End();

		const FRHICommandListHandle Handles[1] = { List->GetHandle() };
		if (!RHI->SubmitFrameAndPresent(0,
				std::span<const FRHICommandListHandle>(Handles, 1), FRHITextureHandle{}))
		{
			MAHO_LOG_ERROR("GPUDriven", "HZB probe: the submission was rejected");
			return false;
		}
		RHI->WaitIdle();
	}

	// Level 0 is the CALLER's data (it uploaded it), so only the generated levels are read back.
	OutLevels.clear();
	OutLevels.resize(LevelCount);
	for (std::uint32_t Index = 1; Index < LevelCount; ++Index)
	{
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		if (!RHI->ReadbackTexture(HzbLevels[Index], Width, Height, OutLevels[Index],
				ERHITextureState::StorageWrite))
		{
			MAHO_LOG_ERROR("GPUDriven", "HZB probe: level {} readback failed", Index);
			return false;
		}
	}
	return true;
}

FTaskHandle FGPUDrivenModule::AddDrawPass(IRDGBuilder& Rdg, FRDGTextureHandle Color,
	FRDGTextureHandle Depth, FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph,
	FRDGBufferHandle Commands, FRDGBufferHandle Count, FTaskHandle Dependency,
	const FGPUDrivenDrawPush& DrawPush, const FGPUDrivenCullView& ViewBlock, FRHIExtent2D Extent,
	bool bClear, std::string_view Name, FRHIPipelineHandle Pipeline, const FMeshGeometry& Geometry,
	EVertexFactoryPassType PassType, const IVertexFactory* Factory, bool bDepthOnly)
{
	// `Geometry` / `Factory` / `Pipeline` are captured BY VALUE: the pool may grow between setup and
	// execution, and a frame must draw with the layout its PSO was compiled for. The factory is a raw
	// pointer by `IVertexFactory`'s own contract (the module-level pointer is what `SetVertexFactory`
	// swaps), so capturing the pointer keeps the policy alive for exactly as long as the contract says.
	const IVertexFactory* const FactoryPtr = Factory;
	return Rdg.AddPass(Name,
		[this, Color, Depth, Scene, MeshRangesGraph, Commands, Count, Dependency, DrawPush, ViewBlock,
			Extent, bClear, Pipeline, Geometry, PassType, FactoryPtr, bDepthOnly](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadBuffer(Commands, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Count, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
			if (!bDepthOnly)
			{
				Pass.WriteTexture(Color, ERHITextureState::ColorAttachment);
			}
			// A depth-only pass still needs a depth target: it is the ONLY attachment it owns.
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

			return [this, Color, Depth, Scene, MeshRangesGraph, Commands, Count, DrawPush, ViewBlock,
					   Extent, bClear, Pipeline, Geometry, PassType, FactoryPtr, bDepthOnly](
					   const FRDGPassContext& Context)
			{
				const FRHIBufferHandle InstanceBuffer = Context.GetRHIBuffer(Scene);
				const FRHIBufferHandle CommandBuffer  = Context.GetRHIBuffer(Commands);
				const FRHIBufferHandle CountBuffer    = Context.GetRHIBuffer(Count);
				if (!InstanceBuffer.IsValid() || !CommandBuffer.IsValid() || !CountBuffer.IsValid()
					|| !Pipeline.IsValid() || FactoryPtr == nullptr)
				{
					return;
				}

				IRHICommandList& List = Context.CommandList;
				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture    = bDepthOnly ? FRHITextureHandle{} : Context.GetRHITexture(Color);
				ColorAttachment.LoadOp     = bClear ? ERHILoadOp::Clear : ERHILoadOp::Load;
				ColorAttachment.StoreOp    = ERHIStoreOp::Store;
				ColorAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

				FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture    = Context.GetRHITexture(Depth);
				DepthAttachment.LoadOp     = bClear ? ERHILoadOp::Clear : ERHILoadOp::Load;
				DepthAttachment.StoreOp    = ERHIStoreOp::Store;
				DepthAttachment.ClearDepth = 1.0f;

				FRHIRenderingInfo Info{};
				Info.RenderArea = Extent;
				// ZERO colour attachments for a depth-only pass: the pipeline was created with
				// `ColorFormat == Unknown`, and an attachment array of one against that is a validation
				// error on Desktop / a render-pass mismatch on Mobile.
				Info.ColorAttachments = bDepthOnly
					? std::span<const FRHIRenderingColorAttachment>{}
					: std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = &DepthAttachment;
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				List.SetScissor(0, 0, Extent.Width, Extent.Height);

				List.BindPipeline(Pipeline);
				List.BindStorageBuffer(0, InstanceBuffer);
				List.BindStorageBuffer(1, Context.GetRHIBuffer(MeshRangesGraph));
				List.BindStorageBuffer(2, MaterialBuffer);
				// THE vertex streams + the index buffer come from the FACTORY, not from three hard-coded
				// `BindVertexBuffer` calls: the SAME geometry binds one stream for `PositionOnly` and five
				// for `Default`, and the slots are the compact ones the PSO's layout declared.
				if (!FactoryPtr->BindStreams(List, Geometry, PassType))
				{
					List.EndRendering();
					return;
				}
				List.PushConstants(Pipeline, 0, KDrawPushBytes, &DrawPush);
				// ONE multi-draw per bucket (P2.2): the cull pass already compacted each render state into
				// its own window of `CommandBuffer`, so the CPU issues a FIXED number of calls.
				constexpr std::uint32_t KBucketStride =
					static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand));
				const std::uint64_t BucketWindowBytes =
					static_cast<std::uint64_t>(MaxInstances) * KBucketStride;
				if (bIndirectSupported)
				{
					for (std::uint32_t Bucket = 0; Bucket < KGPUDrivenBucketCount; ++Bucket)
					{
						List.DrawIndexedIndirectCount(CommandBuffer, BucketWindowBytes * Bucket,
							CountBuffer, static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Bucket,
							MaxInstances, KBucketStride);
					}
				}
				else
				{
					// MOBILE (Vulkan 1.1) CPU fallback (P2.3).
					//
					// Both indirect entry points are documented no-ops on that tier, so nothing the cull
					// kernel wrote is ever executed: the plugin has to submit the visible set itself. The
					// predicate is the SAME one `KCullShader` evaluates -- the six published planes against
					// the world bound sphere -- and `DrawIndexed`'s `FirstInstance` becomes
					// `gl_InstanceIndex`, so the vertex stage still reads `uInstances[InstanceIndex]` and
					// the material/tint lookup is unchanged.
					//
					// No extra buffer is allocated: the loop walks the CPU mirror (`InstanceTable`) and the
					// range table, both of which the plugin already keeps resident.
					std::uint32_t VisibleCount  = 0;
					std::uint32_t DrawCallCount = 0;
					for (std::size_t Index = 0; Index < InstanceTable.size(); ++Index)
					{
						const FGPUDrivenInstanceGpu& Instance = InstanceTable[Index];
						if (Instance.MeshRange >= Ranges.size())
						{
							continue; // a stale / dead range is never drawn
						}
						const FGPUDrivenMeshRangeGpu& Range = Ranges[Instance.MeshRange];
						if (Range.IndexCount == 0u)
						{
							continue;
						}
						const float Radius = Instance.Bounds.W;
						if (Radius > 0.0f)
						{
							bool bOutside = false;
							for (std::uint32_t Plane = 0; Plane < KGPUDrivenFrustumPlaneCount; ++Plane)
							{
								const FVec4& P = ViewBlock.Planes[Plane];
								if (P.X * Instance.Bounds.X + P.Y * Instance.Bounds.Y
										+ P.Z * Instance.Bounds.Z + P.W < -Radius)
								{
									bOutside = true;
									break;
								}
							}
							if (bOutside)
							{
								continue;
							}
						}
						// The SAME Cluster-LOD cut the cull kernel evaluates, applied on the CPU because this
						// tier never executes what the kernel wrote. Without it the Mobile fallback would draw
						// every LOD of every asset at once -- the exact double-draw the cut exists to prevent.
						if (!PassesClusterLodCutCpu(Instance, Range, ViewBlock))
						{
							continue;
						}
						List.DrawIndexed(Range.IndexCount, 1u, Range.FirstIndex,
							static_cast<std::int32_t>(Range.VertexBase),
							static_cast<std::uint32_t>(Index));
						++VisibleCount;
						++DrawCallCount;
					}
					// Reported only for a single-view frame: two views record in PARALLEL, and the second
					// writer would make the counter meaningless instead of merely stale.
					if (ViewCount <= 1u)
					{
						LastStats.Visible   = VisibleCount;
						LastStats.DrawCalls = DrawCallCount;
					}
				}
				List.EndRendering();
			};
		});
}

bool FGPUDrivenModule::EnsureHzbPipelines()
{
	if (RHI == nullptr || Render == nullptr)
	{
		return false;
	}
	if (!DepthToColorPipeline.IsValid())
	{
		if (!Render->CompileGlslStageToSpirv(Detail::KDepthToColorShader, EShaderStageType::Compute,
				DepthToColorSpirv))
		{
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = DepthToColorSpirv;
		Desc.PushConstantBytes          = 16u;
		Desc.SampledTextureBindingCount = 1;
		Desc.StorageImageBindingCount   = 1;
		Desc.DebugName                  = "GPUDriven.DepthToColor";
		DepthToColorPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!DepthToColorPipeline.IsValid())
		{
			return false;
		}
	}
	if (!HzbPipeline.IsValid())
	{
		if (!Render->CompileGlslStageToSpirv(Detail::KHzbShader, EShaderStageType::Compute, HzbSpirv))
		{
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv             = HzbSpirv;
		Desc.PushConstantBytes        = 16u;
		Desc.StorageImageBindingCount = 2;
		Desc.DebugName                = "GPUDriven.Hzb";
		HzbPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!HzbPipeline.IsValid())
		{
			return false;
		}
	}
	// The Phase-2 re-test kernel. Its creation used to live inside the DEBUG PROBE (`BuildAndRead`) -- which
	// was the tell that the pass itself had never been wired: a pipeline only a diagnostic creates is a
	// pipeline the frame never uses. It belongs here, next to the other compute pipelines.
	if (!Phase2Pipeline.IsValid())
	{
		if (!Render->CompileGlslStageToSpirv(Detail::KPhase2Shader, EShaderStageType::Compute,
				Phase2Spirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the Phase-2 cull kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = Phase2Spirv;
		Desc.PushConstantBytes          = 0; // the frame's scalars ride in `FGPUDrivenCullView::Params`
		Desc.UniformBindingCount        = 1;
		Desc.SampledTextureBindingCount = 2; // slot 0 = previous pyramid, slot 1 = this frame's
		Desc.StorageBufferBindingCount  = 4;
		Desc.DebugName                  = "GPUDriven.Phase2Cull";
		Phase2Pipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!Phase2Pipeline.IsValid())
		{
			return false;
		}
	}
	return true;
}

bool FGPUDrivenModule::EnsureHzbChain(std::uint32_t Width, std::uint32_t Height)
{
	if (RHI == nullptr || Width == 0u || Height == 0u)
	{
		return false;
	}

	// `floor(log2(max(W, H))) + 1`, i.e. down to a 1x1 top level -- the SAME rule `Hzb::ComputeLevelCount`
	// (and therefore `Hzb::BuildPyramid`) uses, capped at the storage-image / descriptor budget.
	const std::uint32_t MipLevels = (std::min)(Hzb::ComputeLevelCount(Width, Height),
		static_cast<std::uint32_t>(KMaxHzbLevels));
	if (HzbChainWidth == Width && HzbChainHeight == Height && HzbPyramidMipLevels == MipLevels
		&& HzbPyramid[0].IsValid() && HzbPyramid[1].IsValid())
	{
		// A parity flip does NOT recreate anything: both parities carry the same extent and level count.
		return true;
	}

	for (FRHITextureHandle& Texture : HzbPyramid)
	{
		if (Texture.IsValid())
		{
			RHI->DestroyTexture(Texture);
		}
		Texture = {};
	}
	HzbParityBuilt = { false, false };
	HzbPyramidMipLevels = 0;

	// ONE descriptor per parity, and `MipLevels` is the whole point: `CreateTexture` allocates the per-level
	// `StorageMipViews` for a `Storage` texture with `MipLevels > 1`, so every `BindStorageTextureMip`
	// below resolves a real `levelCount == 1` view instead of failing (or, worse, writing mip 0 twice).
	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = MipLevels;
	Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	// `TransferSrc` keeps the pyramid readable through `ReadbackTexture` for the debug probes;
	// `Storage | Sampled` is what makes it both a compute target and a `textureLod` source.
	Desc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	Desc.DebugName = "GPUDriven.HzbPyramid";
	for (std::size_t Parity = 0; Parity < HzbPyramid.size(); ++Parity)
	{
		HzbPyramid[Parity] = RHI->CreateTexture(Desc);
		if (!HzbPyramid[Parity].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "HZB pyramid {} creation failed ({}x{}, {} mips)", Parity,
				Width, Height, MipLevels);
			for (FRHITextureHandle& Texture : HzbPyramid)
			{
				if (Texture.IsValid())
				{
					RHI->DestroyTexture(Texture);
				}
				Texture = {};
			}
			return false;
		}
	}

	HzbPyramidMipLevels = MipLevels;
	HzbChainWidth       = Width;
	HzbChainHeight      = Height;
	return true;
}

bool FGPUDrivenModule::ConvertDepthAndRead(FRHITextureHandle Depth, std::uint32_t Width,
	std::uint32_t Height, std::vector<std::byte>& OutRgba8)
{
	OutRgba8.clear();
	if (RHI == nullptr || Render == nullptr || !Depth.IsValid() || Width == 0u || Height == 0u)
	{
		return false;
	}

	if (!DepthToColorPipeline.IsValid())
	{
		if (!Render->CompileGlslStageToSpirv(Detail::KDepthToColorShader, EShaderStageType::Compute,
				DepthToColorSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the depth->RGBA8 kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv             = DepthToColorSpirv;
		Desc.PushConstantBytes        = 16u;
		Desc.SampledTextureBindingCount = 1; // binding 4 = the depth attachment
		Desc.StorageImageBindingCount = 1;   // binding 16 = the RGBA8 mirror
		Desc.DebugName                = "GPUDriven.DepthToColor";
		DepthToColorPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!DepthToColorPipeline.IsValid())
		{
			return false;
		}
	}

	if (!DepthColorTexture.IsValid() || DepthColorWidth != Width || DepthColorHeight != Height)
	{
		if (DepthColorTexture.IsValid())
		{
			RHI->DestroyTexture(DepthColorTexture);
			DepthColorTexture = {};
		}
		FRHITextureDesc Desc{};
		Desc.Width     = Width;
		Desc.Height    = Height;
		Desc.MipLevels = 1;
		Desc.Format    = ERHIFormat::R8G8B8A8_UNorm;
		Desc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
			| ERHITextureUsage::TransferSrc;
		Desc.DebugName = "GPUDriven.DepthColor";
		DepthColorTexture = RHI->CreateTexture(Desc);
		if (!DepthColorTexture.IsValid())
		{
			return false;
		}
		DepthColorWidth  = Width;
		DepthColorHeight = Height;
	}

	{
		RHI->BeginFrameSlot(0);
		IRHICommandList* List = RHI->AcquireCommandList(0, 0);
		if (List == nullptr)
		{
			return false;
		}
		List->Begin();
		List->TransitionTexture(Depth, ERHITextureState::DepthStencilAttachment,
			ERHITextureState::ShaderRead);
		List->TransitionTexture(DepthColorTexture, ERHITextureState::Undefined,
			ERHITextureState::StorageWrite);

		const std::uint32_t Params[4] = { Width, Height, 0u, 0u };
		List->BindComputePipeline(DepthToColorPipeline);
		List->BindSampledTexture(0, Depth, ERHISamplerType::NearestClamp);
		List->BindStorageTexture(0, DepthColorTexture);
		List->PushComputeConstants(DepthToColorPipeline, 0, 16u, Params);
		List->Dispatch((Width + 7u) / 8u, (Height + 7u) / 8u, 1u);
		List->End();

		const FRHICommandListHandle Handles[1] = { List->GetHandle() };
		if (!RHI->SubmitFrameAndPresent(0,
				std::span<const FRHICommandListHandle>(Handles, 1), FRHITextureHandle{}))
		{
			return false;
		}
		RHI->WaitIdle();
	}

	std::uint32_t ReadWidth  = 0;
	std::uint32_t ReadHeight = 0;
	return RHI->ReadbackTexture(DepthColorTexture, ReadWidth, ReadHeight, OutRgba8,
		ERHITextureState::StorageWrite);
}

bool FGPUDrivenModule::GetBuiltLevel(std::uint32_t Level, FRHITextureHandle& OutTexture,
	std::uint32_t& OutWidth, std::uint32_t& OutHeight) const noexcept
{
	OutTexture = {};
	OutWidth   = 0;
	OutHeight  = 0;
	if (Level >= HzbLevelCount || Level >= KMaxHzbLevels || !HzbLevels[Level].IsValid())
	{
		return false;
	}
	OutTexture = HzbLevels[Level];
	OutWidth   = (std::max)(1u, HzbWidth >> Level);
	OutHeight  = (std::max)(1u, HzbHeight >> Level);
	return true;
}

void FGPUDrivenModule::SetOcclusionSource(FRHITextureHandle HzbTexture, bool bEnabled)
{
	HzbOccluder       = HzbTexture;
	bOcclusionEnabled = bEnabled;
	// The third state is what makes the two modes distinguishable, and forgetting it is why this switch
	// used to be dead: an EXPLICIT occluder (a unit test's fixed pyramid, a baked static HZB) means "run
	// Phase 1 only", while an EMPTY handle plus `bEnabled` means "run the full frame-internal chain".
	bOccluderExplicit = bEnabled && HzbTexture.IsValid();
}

std::size_t FGPUDrivenModule::GetMaterialCount() const noexcept
{
	std::size_t Live = 0;
	for (const bool bLive : MaterialLive)
	{
		Live += bLive ? 1u : 0u;
	}
	return Live;
}

// ----------------------------------------------------------------------------------------------
// The GPU scene
// ----------------------------------------------------------------------------------------------

FGPUDrivenInstanceGpu FGPUDrivenModule::MakeInstanceGpu(
	const FGPUDrivenInstanceDesc& Source) const noexcept
{
	FGPUDrivenInstanceGpu Target{};
	Target.Model  = Source.Model;
	Target.Tint   = Source.Tint;
	Target.Bounds = FVec4{ Source.BoundsCenter.X, Source.BoundsCenter.Y, Source.BoundsCenter.Z,
		Source.BoundsRadius };
	Target.MeshRange = (Source.MeshId < Ranges.size() && Source.MeshId < RangeLive.size()
						   && RangeLive[Source.MeshId] && Ranges[Source.MeshId].IndexCount > 0)
		? Source.MeshId
		: KGPUDrivenInvalidMeshId;
	Target.UserData  = Source.UserData;
	Target.Bucket    = (std::min)(Source.Bucket, static_cast<std::uint32_t>(KGPUDrivenBucketCount - 1));
	Target.MaterialId = (Source.MaterialId < MaterialRecords.size()) ? Source.MaterialId : 0u;
	return Target;
}

void FGPUDrivenModule::SetInstances(std::span<const FGPUDrivenInstanceDesc> InInstances)
{
	InstanceTable.clear();
	PendingUpdates.clear();
	bFullRebuildPending = false;
	if (!bResourcesReady || InInstances.empty())
	{
		LastStats.Instances = 0;
		return;
	}

	const std::size_t Count = (std::min)(InInstances.size(), static_cast<std::size_t>(MaxInstances));
	InstanceTable.reserve(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		InstanceTable.push_back(MakeInstanceGpu(InInstances[Index]));
	}
	// A wholesale replacement invalidates every row, so the next frame scatters the whole table ONCE. This
 // ----------------------------------------------------------------------------------------------
	bFullRebuildPending = true;
	// The scene lives per ring slot: every slot must be re-filled before its cull result is trustworthy.
	SlotSequence.fill(0);
	SceneSequence = 0;
	BatchLog.clear();
	LastStats.Instances = static_cast<std::uint32_t>(InstanceTable.size());
}

void FGPUDrivenModule::UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> InUpdates)
{
	if (!bResourcesReady || InUpdates.empty() || InstanceTable.empty())
	{
		return;
	}
	for (const FGPUDrivenInstanceUpdate& Update : InUpdates)
	{
		if (Update.Index >= InstanceTable.size())
		{
			continue; // a stale row is dropped, never folded onto another object
		}
		InstanceTable[Update.Index] = MakeInstanceGpu(Update.Instance);
		PendingUpdates.push_back(Update);
	}
	LastStats.Instances = static_cast<std::uint32_t>(InstanceTable.size());
}

void FGPUDrivenModule::BuildScatterBatch(bool bForceFull)
{
	DeltaScratch.clear();
	if (!bResourcesReady || InstanceTable.empty())
	{
		return;
	}

	const auto Pack = [this](std::uint32_t Row)
	{
		const FGPUDrivenInstanceGpu& Source = InstanceTable[Row];
		FGPUDrivenScatterEntry Entry{};
		Entry.Index     = Row;
		Entry.Model     = Source.Model;
		Entry.Tint      = Source.Tint;
		Entry.Bounds    = Source.Bounds;
		Entry.MeshRange = Source.MeshRange;
		Entry.UserData  = Source.UserData;
		Entry.Bucket    = Source.Bucket;
		Entry.MaterialId = Source.MaterialId;
		DeltaScratch.push_back(Entry);
	};

	if (bForceFull || bFullRebuildPending)
	{
		// Every row once, in row order: a level load / a slot that has never been filled.
		DeltaScratch.reserve(InstanceTable.size());
		for (std::size_t Row = 0; Row < InstanceTable.size(); ++Row)
		{
			Pack(static_cast<std::uint32_t>(Row));
		}
		bFullRebuildPending = false;
		PendingUpdates.clear();
		return;
	}

	// Steady state: ONE record per row that actually moved. A frame with no updates produces an EMPTY batch,
	// which records no scatter pass at all.
	DeltaScratch.reserve(PendingUpdates.size());
	for (const FGPUDrivenInstanceUpdate& Update : PendingUpdates)
	{
		if (Update.Index < InstanceTable.size())
		{
			Pack(Update.Index);
		}
	}
	PendingUpdates.clear();
}

std::size_t FGPUDrivenModule::GetInstanceCount() const noexcept
{
	return InstanceTable.size();
}

void FGPUDrivenModule::SetView(const FGPUDrivenViewDesc& InView)
{
	// Single-view convenience: overwrite view 0, keeping any target names already published.
	FGPUDrivenViewState& Target = Views[0];
	Target.ViewProj  = InView.ViewProj;
	for (std::uint32_t Plane = 0; Plane < KGPUDrivenFrustumPlaneCount; ++Plane)
	{
		Target.Planes[Plane] = InView.FrustumPlanes[Plane];
	}
	Target.LightDir  = InView.LightDir;
	Target.CameraPos = InView.CameraPos;
	Target.bDepthOnly = InView.bDepthOnly;
	// The clear policy is part of the view, not of the plugin: a project that already cleared the pair
	// publishes `false` here and keeps its own backplate colour.
	Target.bClearTargets = InView.bClearTargets;
	if (!InView.ColorTargetName.empty())
	{
		Target.ColorTargetName.assign(InView.ColorTargetName);
	}
	if (!InView.DepthTargetName.empty())
	{
		Target.DepthTargetName.assign(InView.DepthTargetName);
	}
	Target.bDepthOnly = InView.bDepthOnly;
	// A depth-only view needs a DEPTH target and nothing else: its colour attachment does not exist, so
	// requiring a colour target name here would silently deactivate it.
	Target.bActive = Target.bDepthOnly ? !Target.DepthTargetName.empty() : true;
	ViewCount      = (std::max)(ViewCount, 1u);
}

std::uint32_t FGPUDrivenModule::SetViews(std::span<const FGPUDrivenViewDesc> InViews)
{
	const std::uint32_t Accepted = static_cast<std::uint32_t>(
		(std::min)(InViews.size(), static_cast<std::size_t>(KGPUDrivenMaxViews)));

	for (std::uint32_t Index = 0; Index < Accepted; ++Index)
	{
		const FGPUDrivenViewDesc& Source = InViews[Index];
		FGPUDrivenViewState&      Target = Views[Index];
		Target.ViewProj  = Source.ViewProj;
		for (std::uint32_t Plane = 0; Plane < KGPUDrivenFrustumPlaneCount; ++Plane)
		{
			Target.Planes[Plane] = Source.FrustumPlanes[Plane];
		}
		Target.LightDir  = Source.LightDir;
		Target.CameraPos = Source.CameraPos;
		Target.ColorTargetName.assign(Source.ColorTargetName);
		Target.DepthTargetName.assign(Source.DepthTargetName);
		Target.bDepthOnly = Source.bDepthOnly;
		Target.bClearTargets = Source.bClearTargets;
		// A `PositionOnly` view owns no colour target: its liveness is the depth target alone.
		Target.bActive = !Target.DepthTargetName.empty()
			&& (Target.bDepthOnly || !Target.ColorTargetName.empty());

		// Each view owns one counter per ring slot; they are created here because the view set is
		// configured AFTER `Initialize` (which only knows view 0).
		for (std::size_t Slot = 0; Slot < SlotCount && Slot < KMaxSlots; ++Slot)
		{
			if (CountBuffers[Index][Slot].IsValid() || RHI == nullptr)
			{
				continue;
			}
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenBucketCount * 2u;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
				| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
			Desc.Memory    = ERHIMemoryUsage::GpuOnly;
			Desc.DebugName = "GPUDriven.DrawCount";
			CountBuffers[Index][Slot] = RHI->CreateBuffer(Desc);
			if (!CullViewBuffers[Index][Slot].IsValid())
			{
				FRHIBufferDesc ViewDesc{};
				ViewDesc.SizeBytes = KCullViewBytes;
				ViewDesc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
				ViewDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
				ViewDesc.DebugName = "GPUDriven.CullView";
				CullViewBuffers[Index][Slot] = RHI->CreateBuffer(ViewDesc);
			}
		}
	}
	for (std::uint32_t Index = Accepted; Index < KGPUDrivenMaxViews; ++Index)
	{
		Views[Index].bActive = false;
	}
	ViewCount = Accepted;
	return ViewCount;
}

std::uint32_t FGPUDrivenModule::GetViewCount() const noexcept
{
	return ViewCount;
}

void FGPUDrivenModule::SetRenderTargets(std::string_view ColorTargetNameIn,
	std::string_view DepthTargetNameIn)
{
	Views[0].ColorTargetName.assign(ColorTargetNameIn);
	Views[0].DepthTargetName.assign(DepthTargetNameIn);
	Views[0].bActive = !Views[0].DepthTargetName.empty()
		&& (Views[0].bDepthOnly || !Views[0].ColorTargetName.empty());
	ViewCount        = (std::max)(ViewCount, 1u);
}

bool FGPUDrivenModule::HasWork() const noexcept
{
	if (Ranges.empty() || InstanceTable.empty() || ViewCount == 0u)
	{
		return false;
	}
	for (std::uint32_t Index = 0; Index < ViewCount; ++Index)
	{
		if (Views[Index].bActive)
		{
			return true;
		}
	}
	return false;
}

FGPUDrivenFrameStats FGPUDrivenModule::GetLastFrameStats() const noexcept
{
	return LastStats;
}

bool FGPUDrivenModule::GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible)
{
	OutVisible = 0;
	if (!bResourcesReady || !bPassesRecorded || RHI == nullptr || LastCullSlot >= KMaxSlots
		|| ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	if (!CountBuffers[ViewIndex][LastCullSlot].IsValid())
	{
		return false;
	}

	// BLOCKING by contract (one device readback): the caller is a test / a stats overlay at a frame
	// boundary, and that view's cull must have finished before the counter means anything.
	RHI->WaitIdle();
	// The counters are PER BUCKET, so "visible" is their SUM: reading only the first word would report
	// bucket 0's share and silently under-count every frame that uses more than one render state.
	std::byte Bytes[sizeof(std::uint32_t) * KGPUDrivenBucketCount] = {};
	if (!RHI->ReadbackBuffer(CountBuffers[ViewIndex][LastCullSlot], Bytes))
	{
		return false;
	}
	std::uint32_t Buckets[KGPUDrivenBucketCount] = { 0, 0, 0, 0 };
	std::memcpy(Buckets, Bytes, sizeof(Buckets));
	for (const std::uint32_t Count : Buckets)
	{
		OutVisible += Count;
	}
	LastStats.Visible = OutVisible;
	return true;
}

bool FGPUDrivenModule::GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred)
{
	OutDeferred = 0;
	if (!bResourcesReady || !bPassesRecorded || RHI == nullptr || LastCullSlot >= KMaxSlots
		|| ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	if (!CountBuffers[ViewIndex][LastCullSlot].IsValid())
	{
		return false;
	}
	RHI->WaitIdle();
	std::byte Bytes[sizeof(std::uint32_t) * KGPUDrivenBucketCount * 2u] = {};
	if (!RHI->ReadbackBuffer(CountBuffers[ViewIndex][LastCullSlot], Bytes))
	{
		return false;
	}
	std::uint32_t Counts[KGPUDrivenBucketCount * 2u] = {};
	std::memcpy(Counts, Bytes, sizeof(Counts));
	for (std::uint32_t Bucket = 0; Bucket < KGPUDrivenBucketCount; ++Bucket)
	{
		OutDeferred += Counts[KGPUDrivenBucketCount + Bucket];
	}
	return true;
}

bool FGPUDrivenModule::GetGpuBucketCounts(std::uint32_t ViewIndex,
	std::uint32_t (&OutCounts)[KGPUDrivenBucketCount])
{
	for (std::uint32_t& Count : OutCounts)
	{
		Count = 0;
	}
	if (!bResourcesReady || !bPassesRecorded || RHI == nullptr || LastCullSlot >= KMaxSlots
		|| ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	if (!CountBuffers[ViewIndex][LastCullSlot].IsValid())
	{
		return false;
	}

	// Same blocking contract as `GetGpuVisibleCount`: a frame-boundary diagnostic, never a per-frame read.
	RHI->WaitIdle();
	std::byte Bytes[sizeof(std::uint32_t) * KGPUDrivenBucketCount] = {};
	if (!RHI->ReadbackBuffer(CountBuffers[ViewIndex][LastCullSlot], Bytes))
	{
		return false;
	}
	std::memcpy(OutCounts, Bytes, sizeof(OutCounts));
	return true;
}

// ----------------------------------------------------------------------------------------------
// Pipelines / shader blobs
// ----------------------------------------------------------------------------------------------

bool FGPUDrivenModule::CreatePipelines()
{
	if (bPipelinesReady)
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		MAHO_LOG_ERROR("GPUDriven", "CreatePipelines before the module was installed");
		return false;
	}

	// The cull kernel has no attachments, so it is format independent and can be built once. The DRAW
	// pipeline depends on the owner's colour / depth formats, so it is created on the first frame that
	// actually imports them (`EnsureDrawPipeline`).
	if (!Render->CompileGlslStageToSpirv(Detail::KCullShader, EShaderStageType::Compute, CullSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the cull compute stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc CullDesc{};
	CullDesc.ComputeSpirv             = CullSpirv;
	CullDesc.PushConstantBytes        = 0; // the frame's scalars ride in `FGPUDrivenCullView::Params`
	CullDesc.UniformBindingCount      = 1; // binding 0 = FGPUDrivenCullView
	CullDesc.SampledTextureBindingCount = 1; // binding 4 = the HZB occluder
	CullDesc.StorageBufferBindingCount = KGPUDrivenStorageBufferCount;
	CullDesc.DebugName                = "GPUDriven.Cull";
	CullPipeline = Render->GetOrCreateComputePipeline(CullDesc);
	if (!CullPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the cull compute pipeline could not be created");
		return false;
	}

	// The DRAW stages are NOT compiled here: their source depends on the pass type and on which optional
	// streams the geometry carries (`GD_VERTEX_TANGENT` / `GD_VERTEX_COLOR`), so they are compiled per
	// `(PassType, StreamMask)` variant inside `EnsureDrawPipeline` -- the only place that knows which
	// variant the frame is about to use.

	// The scatter kernel that folds this frame's changed rows into the resident scene (P1.1).
	if (!Render->CompileGlslStageToSpirv(Detail::KScatterShader, EShaderStageType::Compute, ScatterSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the scatter compute stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc ScatterDesc{};
	ScatterDesc.ComputeSpirv              = ScatterSpirv;
	ScatterDesc.PushConstantBytes         = static_cast<std::uint32_t>(sizeof(FGPUDrivenScatterPush));
	ScatterDesc.StorageBufferBindingCount = 2; // binding 12 = delta, 13 = scene
	ScatterDesc.DebugName                 = "GPUDriven.Scatter";
	ScatterPipeline = Render->GetOrCreateComputePipeline(ScatterDesc);
	if (!ScatterPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the scatter compute pipeline could not be created");
		return false;
	}

	bPipelinesReady = true;
	MAHO_LOG_INFO("GPUDriven",
		"cull + scatter kernels compiled ({} / {} SPIR-V words); draw variants are built lazily",
		CullSpirv.size(), ScatterSpirv.size());
	return true;
}

FRHIPipelineHandle FGPUDrivenModule::FindDrawPipeline(ERHIFormat ColorFormat,
	ERHIFormat DepthFormat, EVertexFactoryPassType PassType, std::uint32_t StreamMask) const noexcept
{
	const IVertexFactory* const Factory = GetActiveVertexFactory();
	const FDrawPipelineKey      Key{ ColorFormat, DepthFormat, PassType, StreamMask,
		(Factory != nullptr) ? Factory->GetTypeId() : nullptr };
	for (const FDrawPipelineEntry& Entry : DrawPipelines)
	{
		if (Entry.Key == Key)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

bool FGPUDrivenModule::EnsureDrawPipeline(const FMeshGeometry& Geometry, ERHIFormat ColorFormat,
	ERHIFormat DepthFormat, EVertexFactoryPassType PassType, std::uint32_t StreamMask)
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	const IVertexFactory* const Factory = GetActiveVertexFactory();
	if (Factory == nullptr)
	{
		return false;
	}

	const bool             bDepthOnly = (PassType == EVertexFactoryPassType::PositionOnly);
	const ERHIFormat       EffectiveColor = bDepthOnly ? ERHIFormat::Unknown : ColorFormat;
	const FDrawPipelineKey Key{ EffectiveColor, DepthFormat, PassType, StreamMask,
		Factory->GetTypeId() };
	for (const FDrawPipelineEntry& Entry : DrawPipelines)
	{
		if (Entry.Key == Key)
		{
			return Entry.Pipeline.IsValid();
		}
	}

	// THE layout comes from the FACTORY, never from a hand-written array: `PositionOnly` compacts to one
	// binding (8 B stride), `Default` binds the three mandatory streams plus whichever optional ones the
	// geometry carries. A factory that cannot serve this geometry means "skip the draw", not "create a
	// pipeline whose shader reads an unbound location".
	if (!Factory->SupportsGeometry(Geometry, PassType))
	{
		return false;
	}
	FVertexInputLayout Layout{};
	if (!Factory->BuildInputLayout(Geometry, PassType, Layout) || Layout.Bindings.empty()
		|| Layout.Attributes.empty())
	{
		MAHO_LOG_ERROR("GPUDriven", "the vertex factory '{}' produced no layout for pass {}",
			Factory->GetName(), static_cast<int>(PassType));
		return false;
	}

	FDrawPipelineEntry Entry{};
	Entry.Key = Key;

	// One shader VARIANT per input contract: `PositionOnly` declares position only and has NO fragment
	// stage at all; `Default` declares the three mandatory streams and opts into the optional ones with
	// `GD_VERTEX_TANGENT` / `GD_VERTEX_COLOR` (the colour variant is what forwards the vertex colour into
	// the fragment stage, i.e. what makes a pixel readback able to prove the stream reached the shader).
	const std::string VertexSource = bDepthOnly
		? std::string(Detail::KVertexShaderPositionOnly)
		: BuildVertexShaderSource(StreamMask);
	if (!Render->CompileGlslStageToSpirv(VertexSource, EShaderStageType::Vertex, Entry.VertexSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the vertex stage failed to compile (pass={}, mask={})",
			static_cast<int>(PassType), StreamMask);
		return false;
	}
	if (!bDepthOnly)
	{
		const std::string FragmentSource = BuildFragmentShaderSource(bBindlessMaterials, StreamMask);
		if (!Render->CompileGlslStageToSpirv(FragmentSource, EShaderStageType::Fragment,
				Entry.FragmentSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the fragment stage failed to compile (mask={})", StreamMask);
			return false;
		}
	}

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv       = std::span<const std::uint32_t>(Entry.VertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(Entry.FragmentSpirv);
	Desc.VertexBindings    = Layout.Bindings;
	Desc.VertexAttributes  = Layout.Attributes;
	Desc.ColorFormat       = EffectiveColor;
	Desc.DepthFormat       = DepthFormat;
	Desc.PushConstantBytes = KDrawPushBytes;
	// binding 12 = instance table, binding 13 = mesh ranges (the quantized position decode needs `Min` /
	// `Extent` per range, which only the range table carries), 14 = the material table.
	Desc.StorageBufferBindingCount = 3;
	// P2.1b: the albedo table is the GLOBAL Set 1 bindless set. A depth-only pipeline has no fragment stage
	// to sample it, so declaring Set 1 there would be an unused descriptor set (and a needless layout).
	Desc.bUseBindlessSet1 = !bDepthOnly && bBindlessMaterials;
	Desc.bDepthTest       = (DepthFormat != ERHIFormat::Unknown);
	Desc.bDepthWrite      = (DepthFormat != ERHIFormat::Unknown);
	Desc.DepthCompareOp   = ERHICompareOp::Less;
	// The pool is shared by every instance, so the plugin cannot assume a winding: a mirrored instance
	// transform would flip it. Culling is therefore off and the fragment stage stays two-sided.
	Desc.CullMode  = ERHICullMode::None;
	Desc.DebugName = bDepthOnly ? "GPUDriven.Draw.PositionOnly" : "GPUDriven.Draw";

	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven",
			"the draw pipeline could not be created (color={} depth={} pass={} mask={})",
			static_cast<int>(EffectiveColor), static_cast<int>(DepthFormat),
			static_cast<int>(PassType), StreamMask);
		return false;
	}
	Entry.Pipeline = Created;
	DrawPipelines.push_back(std::move(Entry));
	return true;
}

void FGPUDrivenModule::ReleasePipelineResources()
{
	// OWNERSHIP: both pipelines came out of `IRenderService::GetOrCreate*Pipeline`, so they belong to the
	// RENDERER's PSO cache and are released by `IRenderService::Shutdown`. Destroying them here would free a
 // ----------------------------------------------------------------------------------------------
	// handle, and the crash would surface far away from this function. Only the plugin-owned buffers below
	// are actually destroyed.
	if (RHI != nullptr && MeshRangeBuffer.IsValid())
	{
		RHI->DestroyBuffer(MeshRangeBuffer);
	}
	if (RHI != nullptr && MaterialBuffer.IsValid())
	{
		RHI->DestroyBuffer(MaterialBuffer);
	}
	// P2.1b: every bindless albedo slot this module claimed goes back to the RHI table BEFORE the buffer
	// dies, so a shutdown leaves the Set 1 table exactly as it was found (no leaked descriptor slot).
	if (RHI != nullptr)
	{
		for (const std::uint32_t BindlessSlot : MaterialBindlessSlots)
		{
			if (BindlessSlot != KInvalidBindlessIndex)
			{
				RHI->UnregisterBindlessTexture(BindlessSlot);
			}
		}
	}
	MaterialBindlessSlots.clear();
	MaterialBuffer         = {};
	MaterialBufferCapacity = 0;
	MaterialRecords.clear();
	MaterialLive.clear();

	CullPipeline     = {};
	ScatterPipeline  = {};
	// The draw PSOs themselves belong to the renderer's cache (never destroyed here), but the VARIANT
	// table -- key, handle and the SPIR-V it was built from -- is this module's bookkeeping and dies with
	// the device: keeping it would make a re-initialised module believe a destroyed PSO still exists.
	DrawPipelines.clear();
	MeshRangeBuffer  = {};
	// The byte count is a lie once the buffer is gone: `UploadMeshRanges` re-creates the buffer when the
	// handle is invalid, but a stale capacity would make a later "does it fit?" test compare against a
	// destroyed allocation.
	MeshRangeCapacityBytes = 0;
	bPipelinesReady  = false;
	CullSpirv.clear();
	ScatterSpirv.clear();
}

bool FGPUDrivenModule::UploadMeshRanges()
{
	if (RHI == nullptr)
	{
		return false;
	}
	if (Ranges.empty())
	{
		return true;
	}
	const std::uint64_t RequiredBytes = static_cast<std::uint64_t>(Ranges.size()) * sizeof(FGPUDrivenMeshRangeGpu);

	if (!MeshRangeBuffer.IsValid() || RequiredBytes > MeshRangeCapacityBytes)
	{
		// Grow to the configured cap once, so a level load does not re-create the buffer per mesh.
		const std::uint64_t CapacityBytes =
			static_cast<std::uint64_t>(MaxMeshRanges) * sizeof(FGPUDrivenMeshRangeGpu);
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = (CapacityBytes > RequiredBytes) ? CapacityBytes : RequiredBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.MeshRanges";
		const FRHIBufferHandle NewBuffer = RHI->CreateBuffer(Desc);
		if (!NewBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "mesh range buffer creation failed ({} ranges)", Ranges.size());
			return false;
		}
		if (MeshRangeBuffer.IsValid())
		{
			RHI->DestroyBuffer(MeshRangeBuffer);
		}
		MeshRangeBuffer        = NewBuffer;
		MeshRangeCapacityBytes = Desc.SizeBytes;
	}

	return RHI->UploadBuffer(MeshRangeBuffer,
		std::as_bytes(std::span<const FGPUDrivenMeshRangeGpu>(Ranges.data(), Ranges.size())));
}

// ----------------------------------------------------------------------------------------------
// The stage-hook registry
// ----------------------------------------------------------------------------------------------

bool FGPUDrivenModule::IsRegistryReady() const noexcept
{
	return bInstalled;
}

EGPUDrivenHookResult FGPUDrivenModule::RegisterHook(IGPUDrivenStageHook& Hook)
{
	if (!bInstalled)
	{
		return EGPUDrivenHookResult::RegistryNotReady;
	}
	if (!IsValidStage(Hook.GetStageType()))
	{
		MAHO_LOG_ERROR("GPUDriven", "hook '{}' claims stage {} which is not a hook slot",
			Hook.GetName(), static_cast<int>(Hook.GetStageType()));
		return EGPUDrivenHookResult::InvalidStage;
	}
	const std::string_view Name = Hook.GetName();
	if (Name.empty())
	{
		MAHO_LOG_ERROR("GPUDriven", "hook for stage {} has an empty name",
			ToString(Hook.GetStageType()));
		return EGPUDrivenHookResult::EmptyName;
	}
	if (Hooks.IsNameTaken(Name))
	{
		MAHO_LOG_ERROR("GPUDriven", "hook name '{}' is already registered", Name);
		return EGPUDrivenHookResult::DuplicateName;
	}
	if (Hooks.GetCount(Hook.GetStageType()) >= KGPUDrivenMaxHooksPerStage)
	{
		MAHO_LOG_ERROR("GPUDriven", "stage {} already holds {} hooks", ToString(Hook.GetStageType()),
			KGPUDrivenMaxHooksPerStage);
		return EGPUDrivenHookResult::StageFull;
	}
	if (!Hooks.Insert(Hook))
	{
		return EGPUDrivenHookResult::StageFull;
	}

	// A hook that cannot create its GPU resources must NOT be left in the table: the stage machine would
	// call it every frame and it would record nothing (a silent black image instead of a loud failure).
	bool bResourcesReadyHook = false;
	if (RHI != nullptr && Render != nullptr)
	{
		bResourcesReadyHook = Hook.OnStageResources(*Render, *RHI);
	}
	if (!bResourcesReadyHook)
	{
		MAHO_LOG_ERROR("GPUDriven", "hook '{}' failed to create its resources; removing it", Name);
		(void)Hooks.Remove(Hook);
		return EGPUDrivenHookResult::RegistryNotReady;
	}

	MAHO_LOG_INFO("GPUDriven", "hook '{}' registered at stage {} (stage now holds {})", Name,
		ToString(Hook.GetStageType()), Hooks.GetCount(Hook.GetStageType()));
	return EGPUDrivenHookResult::Accepted;
}

EGPUDrivenHookResult FGPUDrivenModule::UnregisterHook(IGPUDrivenStageHook& Hook)
{
	if (!Hooks.Remove(Hook))
	{
		return EGPUDrivenHookResult::NotRegistered;
	}
	if (RHI != nullptr)
	{
		Hook.OnStageRelease(*RHI);
	}
	MAHO_LOG_INFO("GPUDriven", "hook '{}' unregistered from stage {}", Hook.GetName(),
		ToString(Hook.GetStageType()));
	return EGPUDrivenHookResult::Accepted;
}

std::size_t FGPUDrivenModule::GetHookCount(EGPUDrivenStageType Stage) const noexcept
{
	return Hooks.GetCount(Stage);
}

std::string_view FGPUDrivenModule::GetHookName(EGPUDrivenStageType Stage,
	std::size_t Index) const noexcept
{
	const auto StageIndex = static_cast<std::size_t>(Stage);
	if (StageIndex >= KGPUDrivenStageCount || Index >= Hooks.Counts[StageIndex])
	{
		return {};
	}
	IGPUDrivenStageHook* const Hook = Hooks.Slots[StageIndex][Index];
	return (Hook != nullptr) ? Hook->GetName() : std::string_view{};
}

bool FGPUDrivenModule::HasHook(EGPUDrivenStageType Stage) const noexcept
{
	return Hooks.HasAny(Stage);
}

// ----------------------------------------------------------------------------------------------
// Frame hook: upload -> cull -> one MDI draw
// ----------------------------------------------------------------------------------------------

void FGPUDrivenModule::RecordStageHooks(IRDGBuilder& RDG, EGPUDrivenStageType Stage,
	const FGPUDrivenFramePayload& Payload)
{
	const auto StageIndex = static_cast<std::size_t>(Stage);
	if (StageIndex >= KGPUDrivenStageCount || Hooks.Counts[StageIndex] == 0u)
	{
		return;
	}
	// Iterate by INDEX and re-check the count: a hook is allowed to unregister itself (or a peer) from
	// inside `OnStageRecord`, and the table must not be walked past its live prefix when it does.
	for (std::size_t Slot = 0; Slot < Hooks.Counts[StageIndex] && Slot < KGPUDrivenMaxHooksPerStage; ++Slot)
	{
		IGPUDrivenStageHook* const Hook = Hooks.Slots[StageIndex][Slot];
		if (Hook == nullptr)
		{
			continue;
		}
		Hook->OnStageRecord(RDG, Payload);
	}
}

void FGPUDrivenModule::SetupPassesForFrame(IRDGBuilder& RDG, const FFrameAdvance& Adv)
{
	++FrameCounter;

	if (!bResourcesReady || !bPipelinesReady)
	{
		LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
		LastStats.Instances  = static_cast<std::uint32_t>(InstanceTable.size());
		return;
	}

	const std::size_t Slot = (std::min)(static_cast<std::size_t>(Adv.Slot),
		(SlotCount > 0) ? (SlotCount - 1u) : 0u);
	LastCullSlot = Slot;

	// The stage payload: ONE value that each stage fills a little more and hands to `RecordStageHooks`.
	//
	// The RDG transients (`Commands`, `VisibleList`, `Buckets`) are frame-local and have no RHI handle at
	// setup time, so they stay `{}` here; the handles a hook can actually use are the plugin-owned buffers
	// (`Instances` = this slot's resident scene, `MeshRanges`, `VisibleCount` = this view's counters).
	FGPUDrivenFramePayload Payload{};
	Payload.Slot       = Slot;
	Payload.Frame      = Adv.Frame;
	Payload.Instances  = SceneBuffers[Slot];
	Payload.MeshRanges = MeshRangeBuffer;

	// ---- Gather runs FIRST, BEFORE the `HasWork()` gate --------------------------------------------
	//
	// A consumer (a game's mesh feature) publishes this frame's nano meshes, instances and view from a
	// `Gather` hook. Running the hook before the work check is what makes the hand-off SAME-FRAME and
	// completely independent of module install order: `Gather` may bring the scene from empty to
	// drawable, and `HasWork()` right below sees the just-published state and records the frame.
	//
	// This is also why the counter refresh below happens AFTER the hook: `LastStats` / the payload counts
	// must describe what `Gather` published, not what the previous frame left behind.
	RecordStageHooks(RDG, EGPUDrivenStageType::Gather, Payload);

	LastStats.MeshRanges   = static_cast<std::uint32_t>(Ranges.size());
	LastStats.Instances    = static_cast<std::uint32_t>(InstanceTable.size());
	Payload.InstanceCount  = static_cast<std::uint32_t>(InstanceTable.size());
	Payload.MeshRangeCount = static_cast<std::uint32_t>(Ranges.size());

	if (!HasWork() || ViewCount == 0u)
	{
		return;
	}

	// ONE resident scene feeds EVERY view: a shadow cascade and the main camera cull the same instance
	// table, which is the point of a multi-view pipeline (no per-view duplicate upload).
	const bool bForceFull = (SlotSequence[Slot] == 0);
	BuildScatterBatch(bForceFull);

	// Log this frame's batch, then assemble what THIS slot is missing. A slot is reused every K frames,
	// so between two uses it may have missed up to K-1 batches; replaying exactly those keeps every slot's
	// scene current without ever re-uploading the whole table (the stale-scene bug the log prevents).
	if (!DeltaScratch.empty())
	{
		++SceneSequence;
		BatchLog.push_back(FScatterBatch{ SceneSequence, DeltaScratch });
		while (BatchLog.size() > 8u)
		{
			BatchLog.pop_front();
		}
	}

	ScatterUpload.clear();
	if (bForceFull)
	{
		// The slot has never been filled: the full table is the only correct starting point.
		ScatterUpload = DeltaScratch;
	}
	else
	{
		for (const FScatterBatch& Batch : BatchLog)
		{
			if (Batch.Sequence > SlotSequence[Slot])
			{
				ScatterUpload.insert(ScatterUpload.end(), Batch.Entries.begin(), Batch.Entries.end());
			}
		}
	}
	SlotSequence[Slot] = SceneSequence;

	const std::size_t ScatterCount = ScatterUpload.size();

	FRHIBufferDesc SceneDesc{};
	SceneDesc.SizeBytes = static_cast<std::uint64_t>(KInstanceBytes) * MaxInstances;
	SceneDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	SceneDesc.DebugName = "GPUDriven.Scene";
	const FRDGBufferHandle Scene = RDG.ImportExternalBuffer("GPUDriven.Scene", SceneBuffers[Slot],
		SceneDesc, ERHIBufferState::StorageReadWrite);

	FRHIBufferDesc DeltaDesc{};
	DeltaDesc.SizeBytes = DeltaCapacityBytes;
	DeltaDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	DeltaDesc.DebugName = "GPUDriven.ScatterDelta";
	const FRDGBufferHandle Delta = RDG.ImportExternalBuffer("GPUDriven.ScatterDelta",
		DeltaBuffers[Slot], DeltaDesc, ERHIBufferState::StorageReadWrite);

	FRHIBufferDesc RangeDesc{};
	RangeDesc.SizeBytes = MeshRangeCapacityBytes;
	RangeDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	RangeDesc.DebugName = "GPUDriven.MeshRanges";
	const FRDGBufferHandle MeshRangesGraph = RDG.ImportExternalBuffer("GPUDriven.MeshRanges",
		MeshRangeBuffer, RangeDesc, ERHIBufferState::ShaderRead);

	if (!Scene.IsValid() || !Delta.IsValid() || !MeshRangesGraph.IsValid())
	{
		return;
	}

	// The scatter pair runs ONCE per frame, before any view culls.
	if (ScatterCount > 0)
	{
		const FTaskHandle ScatterInputTask = RDG.AddPass("GPUDriven.Upload",
			[this, Delta, ScatterCount](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				Pass.WriteBuffer(Delta, ERHIBufferState::StorageReadWrite);
				return [this, Delta, ScatterCount](const FRDGPassContext& Context)
				{
					const FRHIBufferHandle Buffer = Context.GetRHIBuffer(Delta);
					if (!Buffer.IsValid() || RHI == nullptr)
					{
						return;
					}
					(void)RHI->UploadBuffer(Buffer,
						std::as_bytes(std::span<const FGPUDrivenScatterEntry>(ScatterUpload.data(),
							ScatterCount)));
				};
			});

		const FGPUDrivenScatterPush ScatterPush{ FVec4{ static_cast<float>(ScatterCount),
			static_cast<float>(MaxInstances), 0.0f, 0.0f } };
		const std::uint32_t ScatterGroups = static_cast<std::uint32_t>((ScatterCount + 63u) / 64u);
		(void)RDG.AddPass("GPUDriven.Scatter",
			[this, Delta, Scene, ScatterPush, ScatterGroups, ScatterInputTask](
				IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				Pass.GetTaskBuilder().DependsOn(ScatterInputTask);
				Pass.ReadBuffer(Delta, ERHIBufferState::ShaderRead);
				Pass.WriteBuffer(Scene, ERHIBufferState::StorageReadWrite);

				return [this, Delta, Scene, ScatterPush, ScatterGroups](const FRDGPassContext& Context)
				{
					const FRHIBufferHandle DeltaBuffer = Context.GetRHIBuffer(Delta);
					const FRHIBufferHandle SceneBuffer = Context.GetRHIBuffer(Scene);
					if (!DeltaBuffer.IsValid() || !SceneBuffer.IsValid() || !ScatterPipeline.IsValid())
					{
						return;
					}
					IRHICommandList& List = Context.CommandList;
					List.BindComputePipeline(ScatterPipeline);
					List.BindStorageBuffer(0, DeltaBuffer);
					List.BindStorageBuffer(1, SceneBuffer);
					List.PushComputeConstants(ScatterPipeline, 0,
						static_cast<std::uint32_t>(sizeof(FGPUDrivenScatterPush)), &ScatterPush);
					List.Dispatch(ScatterGroups, 1, 1);
				};
			});
	}

	// Per view: cull the shared scene, then ONE MDI draw into that view's own targets.
	static constexpr const char* KCullNames[KGPUDrivenMaxViews] = { "GPUDriven.Cull.0",
		"GPUDriven.Cull.1", "GPUDriven.Cull.2", "GPUDriven.Cull.3" };
	static constexpr const char* KDrawNames[KGPUDrivenMaxViews] = { "GPUDriven.Draw.0",
		"GPUDriven.Draw.1", "GPUDriven.Draw.2", "GPUDriven.Draw.3" };
	static constexpr const char* KDraw2Names[KGPUDrivenMaxViews] = { "GPUDriven.Draw2.0",
		"GPUDriven.Draw2.1", "GPUDriven.Draw2.2", "GPUDriven.Draw2.3" };

	// ---- Prepare: the dirty uploads and the scatter have been recorded ----
	RecordStageHooks(RDG, EGPUDrivenStageType::Prepare, Payload);

	// ONE geometry snapshot per frame: every view derives its own pipeline layout from it through the
	// ACTIVE factory, so a depth-only view and the opaque pass consume the same streams but bind one vs.
	// five. The mask is what selects the vertex/fragment shader variant of the default pass.
	const FMeshGeometry  PoolGeometry = BuildPoolGeometry();
	const IVertexFactory* const ActiveFactory = GetActiveVertexFactory();
	const std::uint32_t StreamMask = MakeStreamMask(PoolGeometry);

	for (std::uint32_t ViewIndex = 0; ViewIndex < ViewCount; ++ViewIndex)
	{
		const FGPUDrivenViewState& View = Views[ViewIndex];
		if (!View.bActive)
		{
			continue;
		}
		// A depth-only view has no colour target: its EXTENT comes from the depth target, and asking the
		// RDG for the empty colour name would log "no render target of that name" every frame.
		const FRDGTextureHandle Depth0 = RDG.ImportRenderTarget(View.DepthTargetName);
		const FRHIExtent2D ViewExtent = RDG.GetTextureExtent(Depth0);

		// The HZB chain is a VIEW-0 structure: `AddOcclusionChainAndPhase2` only builds it when
		// `ViewIndex == 0`. Doing the parity flip and the auto-arm per view therefore (a) flipped the parity
		// twice per frame whenever two views were active -- i.e. not at all -- and (b) let view 1 cull its
		// instances against the pyramid VIEW 0 had just built: a different camera, a different depth buffer,
		// a different extent. That is a cross-view mis-cull, not an optimisation.
		// Build into THIS frame's parity, sample the OTHER one: with `FramesInFlight == 1` the ring slot is
		// always the same, so the parity is what keeps the read and the write on different textures.
		// A depth-only view never owns the chain: the chain is a COLOUR-side structure (it converts the
		// opaque depth and feeds the Phase-2 recovery of the colour draw), and running it for a prepass
		// would consume the parity the opaque view needs.
		const std::size_t ChainParity = HzbParity;
		bool bViewChainReady = false;
		if (ViewIndex == 0u && !View.bDepthOnly)
		{
			bViewChainReady = bOcclusionEnabled && EnsureHzbChain(ViewExtent.Width, ViewExtent.Height);
			const std::size_t SampleParity = 1u - ChainParity;
			// The occluder is the WHOLE multi-mip pyramid of the other parity, not one hand-picked level:
			// the cull kernel picks its own level from each instance's screen rectangle, so binding a
			// single level here is exactly what would make the choice impossible.
			if (bViewChainReady && !bOccluderExplicit && HzbParityBuilt[SampleParity]
				&& HzbPyramid[SampleParity].IsValid())
			{
				HzbOccluder = HzbPyramid[SampleParity];
			}
			if (HzbChainWidth != 0u)
			{
				HzbParity = 1u - HzbParity;
			}
		}
		// Only view 0 may sample an occluder. Every other view culls with the test explicitly DISARMED
		// (`Params.w == 0`, no occluder graph), which is what the cull kernel reads as "frustum only".
		const bool bViewOcclusion = (ViewIndex == 0u) && !View.bDepthOnly && bOcclusionEnabled
			&& HzbOccluder.IsValid();

		const FRDGTextureHandle Color = View.bDepthOnly ? FRDGTextureHandle{}
													   : RDG.ImportRenderTarget(View.ColorTargetName);
		const FRDGTextureHandle Depth = RDG.ImportRenderTarget(View.DepthTargetName);
		if ((!View.bDepthOnly && !Color.IsValid()) || !Depth.IsValid())
		{
			continue;
		}

		// THE pass type: a depth-only view binds ONE stream and uses a pipeline with no colour attachment
		// and no fragment stage; every other view uses the full multi-stream policy of the active factory.
		const EVertexFactoryPassType PassType = View.bDepthOnly ? EVertexFactoryPassType::PositionOnly
																: EVertexFactoryPassType::Default;
		const std::uint32_t          ViewStreamMask = View.bDepthOnly ? 0u : StreamMask;
		const ERHIFormat             ColorFormat =
			View.bDepthOnly ? ERHIFormat::Unknown : RDG.GetTextureFormat(Color);
		if (!EnsureDrawPipeline(PoolGeometry, ColorFormat, RDG.GetTextureFormat(Depth), PassType,
				ViewStreamMask))
		{
			continue;
		}
		const FRHIPipelineHandle DrawPipeline =
			FindDrawPipeline(ColorFormat, RDG.GetTextureFormat(Depth), PassType, ViewStreamMask);
		if (!DrawPipeline.IsValid() || ActiveFactory == nullptr)
		{
			continue;
		}

		FRHIBufferDesc CountDesc{};
		CountDesc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenBucketCount * 2u;
		CountDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
			| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
		CountDesc.DebugName = "GPUDriven.DrawCount";
		const FRDGBufferHandle Count = RDG.ImportExternalBuffer("GPUDriven.DrawCount",
			CountBuffers[ViewIndex][Slot], CountDesc, ERHIBufferState::StorageReadWrite);

		FRHIBufferDesc CommandDesc{};
		// Four command windows, then the deferred list (4 B per entry).
		CommandDesc.SizeBytes = static_cast<std::uint64_t>(MaxInstances) * 20u * KGPUDrivenBucketCount
			+ static_cast<std::uint64_t>(MaxInstances) * 4u;
		CommandDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
			| ERHIBufferUsage::TransferDst;
		CommandDesc.DebugName = "GPUDriven.Commands";
		const FRDGBufferHandle Commands = RDG.CreateTransientBuffer(CommandDesc);
		if (!Count.IsValid() || !Commands.IsValid())
		{
			continue;
		}

		// The VIEW block goes into a uniform buffer (planes + ViewProj = 160 B, past the push floor); the
		// per-dispatch values stay in the 16 B push constant.
		FGPUDrivenCullView ViewBlock{};
		for (std::uint32_t Plane = 0; Plane < KGPUDrivenFrustumPlaneCount; ++Plane)
		{
			ViewBlock.Planes[Plane] = View.Planes[Plane];
		}
		ViewBlock.ViewProj   = View.ViewProj;
		// `w` carries the Cluster-LOD screen-space error budget instead of the constant 1.0f nobody read:
		// `FGPUDrivenCullView` stays 192 B (the cull and the Phase-2 re-test both index this block), and the
		// two kernels read the threshold out of the ONE place the CPU already uploads once per view.
		ViewBlock.CameraPos  = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z,
			LodErrorThreshold };

		FGPUDrivenCullPush CullPush{};
		CullPush.Params = FVec4{ static_cast<float>(InstanceTable.size()),
			static_cast<float>(MaxInstances), static_cast<float>(Ranges.size()),
			bViewOcclusion ? 1.0f : 0.0f };
		// ONE source of truth for the frame's scalars: the view block both kernels already read. The push
		// block is kept in the descriptor for diagnostics but the kernels read `uView.uParams`.
		ViewBlock.Params = CullPush.Params;
		const std::uint32_t Groups = static_cast<std::uint32_t>((InstanceTable.size() + 63u) / 64u);

		FRDGTextureHandle OccluderGraph{};
		if (bViewOcclusion)
		{
			// The import descriptor only feeds the graph's extent / format queries (the sampled descriptor
			// always uses the RHI texture's own view), but it must still describe the REAL image:
			//   * the frame-internal occluder is a full-extent, multi-mip pyramid -- one image, all levels;
			//   * a caller-supplied occluder cannot be queried through this interface, so the historical
			//     single-level, half-extent description is kept for it.
			FRHITextureDesc OccluderDesc{};
			OccluderDesc.Width     = bOccluderExplicit ? (std::max)(1u, ViewExtent.Width >> 1)
													  : ViewExtent.Width;
			OccluderDesc.Height    = bOccluderExplicit ? (std::max)(1u, ViewExtent.Height >> 1)
													  : ViewExtent.Height;
			OccluderDesc.MipLevels = bOccluderExplicit ? 1u : (std::max)(1u, HzbPyramidMipLevels);
			OccluderDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
			OccluderDesc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
			// The entry layout is the SAME in both modes, and it is `ShaderRead` because that is what the
			// previous frame really left behind:
			//   * an EXPLICIT occluder was handed in by a caller and `UploadTexture` left it `ShaderRead`;
			//   * the frame-internal pyramid's LAST use is the Phase-2 SAMPLED re-test, so the whole image
			//     (every mip level) also ends a frame in `ShaderRead`.
			// Declaring `StorageWrite` here (the layout it held during the build) asked the RDG for a
			// `StorageWrite -> ShaderRead` transition on an image that was already `ShaderRead`, and the
			// mismatched old layout is what validation rejected.
			const ERHITextureState InitialState = ERHITextureState::ShaderRead;
			OccluderGraph = RDG.ImportExternalTexture("GPUDriven.Occluder", HzbOccluder, OccluderDesc,
				InitialState);
		}

		const FTaskHandle CullTask = RDG.AddPass(KCullNames[ViewIndex],
			[this, Scene, MeshRangesGraph, Count, Commands, CullPush, Groups, ViewBlock, ViewIndex, Slot,
				OccluderGraph](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (OccluderGraph.IsValid())
				{
					Pass.ReadTexture(OccluderGraph, ERHITextureState::ShaderRead);
				}
				Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
				Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
				Pass.WriteBuffer(Commands, ERHIBufferState::StorageReadWrite);
				Pass.WriteBuffer(Count, ERHIBufferState::StorageReadWrite);

				return [this, Scene, MeshRangesGraph, Count, Commands, CullPush,
						   Groups, ViewBlock, ViewIndex, Slot, OccluderGraph](const FRDGPassContext& Context)
				{
					IRHICommandList& List = Context.CommandList;
					const FRHIBufferHandle InstanceBuffer = Context.GetRHIBuffer(Scene);
					const FRHIBufferHandle RangeBuffer    = Context.GetRHIBuffer(MeshRangesGraph);
					const FRHIBufferHandle CountBuffer     = Context.GetRHIBuffer(Count);
					const FRHIBufferHandle CommandBuffer   = Context.GetRHIBuffer(Commands);
					if (!InstanceBuffer.IsValid() || !RangeBuffer.IsValid() || !CountBuffer.IsValid()
						|| !CommandBuffer.IsValid() || !CullPipeline.IsValid())
					{
						return;
					}

					List.BufferBarrier(CountBuffer, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::TransferDst);
					List.FillBuffer(CountBuffer, 0, sizeof(std::uint32_t) * KGPUDrivenBucketCount * 2u, 0u);
					List.BufferBarrier(CountBuffer, ERHIBufferState::TransferDst,
						ERHIBufferState::StorageReadWrite);

					// The slot's cull-view buffer was fenced by the admission task, so a mapped write here is
					// stall-free (the same argument the instance scatter uses).
					if (CullViewBuffers[ViewIndex][Slot].IsValid() && RHI != nullptr)
					{
						(void)RHI->UploadBuffer(CullViewBuffers[ViewIndex][Slot],
							std::as_bytes(std::span<const FGPUDrivenCullView>(&ViewBlock, 1)));
					}

					List.BindComputePipeline(CullPipeline);
					List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
					List.BindSampledTexture(0, OccluderGraph.IsValid()
							? Context.GetRHITexture(OccluderGraph) : HzbFallback,
						ERHISamplerType::NearestClamp);
					List.BindStorageBuffer(0, InstanceBuffer);
					List.BindStorageBuffer(1, RangeBuffer);
					List.BindStorageBuffer(2, CommandBuffer);
					List.BindStorageBuffer(3, CountBuffer);
					List.Dispatch(Groups, 1, 1);
				};
			});

		FGPUDrivenDrawPush DrawPush{};
		DrawPush.ViewProj  = View.ViewProj;
		DrawPush.LightDir  = FVec4{ View.LightDir.X, View.LightDir.Y, View.LightDir.Z, 0.0f };
		DrawPush.CameraPos = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z, 1.0f };

		const FRHIExtent2D Extent = View.bDepthOnly ? RDG.GetTextureExtent(Depth)
												 : RDG.GetTextureExtent(Color);

		// ---- Cull / Classify / Args: the traversal ran, the visible set is bucketed, the indirect
		// arguments are the pass's own write. The three stages see progressively more of the payload. ----
		Payload.VisibleCount = CountBuffers[ViewIndex][Slot];
		Payload.BucketCount  = KGPUDrivenBucketCount;
		RecordStageHooks(RDG, EGPUDrivenStageType::Cull, Payload);
		RecordStageHooks(RDG, EGPUDrivenStageType::Classify, Payload);
		RecordStageHooks(RDG, EGPUDrivenStageType::Args, Payload);

		// Phase 2 re-derives the deferred set from BOTH pyramids, so it needs the one Phase 1 sampled. When the
		// occlusion test was disarmed (or no pyramid exists yet) it binds the all-far fallback instead: the
		// layout always declares the slot, and an unbound descriptor is a validation error.
		FRDGTextureHandle PreviousHzbGraph = OccluderGraph;
		if (!PreviousHzbGraph.IsValid())
		{
			FRHITextureDesc FallbackDesc{};
			FallbackDesc.Width     = 1;
			FallbackDesc.Height    = 1;
			FallbackDesc.MipLevels = 1;
			FallbackDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
			FallbackDesc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
			PreviousHzbGraph = RDG.ImportExternalTexture("GPUDriven.HzbFallback", HzbFallback, FallbackDesc,
				ERHITextureState::ShaderRead);
		}

		const FTaskHandle Draw1Task = AddDrawPass(RDG, Color, Depth, Scene, MeshRangesGraph, Commands,
			Count, CullTask, DrawPush, ViewBlock, Extent, View.bClearTargets, KDrawNames[ViewIndex],
			DrawPipeline, PoolGeometry, PassType, ActiveFactory, View.bDepthOnly);

		// ---- Draw: the consumer's shading hook, after the engine's minimal draw is recorded ----
		RecordStageHooks(RDG, EGPUDrivenStageType::Draw, Payload);

		// A depth-only view has no colour attachment, so the two-phase colour loop (depth -> HZB -> Phase-2
		// recovery -> second colour draw) does not apply to it at all.
		if (ViewIndex == 0u && !bOccluderExplicit && !View.bDepthOnly)
		{
			(void)AddOcclusionChainAndPhase2(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count,
				Draw1Task, PreviousHzbGraph, DrawPush, Extent, ViewBlock, ViewIndex, Slot, ChainParity,
				bViewChainReady, KDraw2Names[ViewIndex], DrawPipeline, PoolGeometry, PassType,
				ActiveFactory);
		}
	}

	bPassesRecorded     = true;
	LastStats.Scattered = static_cast<std::uint32_t>(ScatterCount);
	// ONE multi-draw per bucket per view: the CPU submission count is a CONSTANT, never a function of the
	// instance or material count (the G2 "submission is O(1)" gate).
	if (bIndirectSupported)
	{
		LastStats.DrawCalls = static_cast<std::uint32_t>(ViewCount) * KGPUDrivenBucketCount;
	}

	// ---- Post: the frame's statistics are final; the only stage allowed to touch the CPU (delayed) ----
	Payload.VisibleCount = CountBuffers[0][Slot];
	RecordStageHooks(RDG, EGPUDrivenStageType::Post, Payload);
}

bool FGPUDrivenModule::AddOcclusionChainAndPhase2(IRDGBuilder& RDG, FRDGTextureHandle Color,
	FRDGTextureHandle Depth, FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph,
	FRDGBufferHandle Commands, FRDGBufferHandle Count, FTaskHandle Draw1Task,
	FRDGTextureHandle PreviousHzbGraph, const FGPUDrivenDrawPush& DrawPush,
	FRHIExtent2D Extent, const FGPUDrivenCullView& ViewBlock, std::uint32_t ViewIndex,
	std::size_t Slot, std::size_t ChainParity, bool bChainReady, std::string_view SecondDrawName,
	FRHIPipelineHandle Pipeline, const FMeshGeometry& Geometry, EVertexFactoryPassType PassType,
	const IVertexFactory* Factory)
{
	const std::uint32_t MipCount = (std::min)(HzbPyramidMipLevels,
		static_cast<std::uint32_t>(KMaxHzbLevels));
	if (!bChainReady || ViewIndex != 0u || MipCount == 0u || !HzbPyramid[ChainParity].IsValid()
		|| RHI == nullptr || !DepthToColorPipeline.IsValid() || !HzbPipeline.IsValid()
		|| !Phase2Pipeline.IsValid() || !PreviousHzbGraph.IsValid())
	{
		return false;
	}

	const std::uint32_t ExtentW = Extent.Width;
	const std::uint32_t ExtentH = Extent.Height;
	if (ExtentW == 0u || ExtentH == 0u)
	{
		return false;
	}

	// ONE import, of ONE texture, for the whole chain -- and the Phase-2 re-test below reuses THIS handle.
	// The pyramid is a single multi-mip image now, so "level 1" is not a resource of its own: every level
	// lives inside this graph resource, under one state machine, at one layout (`GENERAL`).
	const FRHITextureHandle PyramidTex = HzbPyramid[ChainParity];
	FRHITextureDesc PyramidDesc{};
	PyramidDesc.Width     = ExtentW;
	PyramidDesc.Height    = ExtentH;
	PyramidDesc.MipLevels = MipCount;
	PyramidDesc.Format    = ERHIFormat::R8G8B8A8_UNorm;
	PyramidDesc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	const FRDGTextureHandle PyramidGraph = RDG.ImportExternalTexture("GPUDriven.HzbPyramid",
		PyramidTex, PyramidDesc, ERHITextureState::Undefined);
	if (!PyramidGraph.IsValid())
	{
		return false;
	}

	HzbParityBuilt[ChainParity] = true;
	const std::uint32_t Params[4] = { ExtentW, ExtentH, 0u, 0u };

	// THE WHOLE PYRAMID IS BUILT IN ONE PASS (depth -> mip 0, then mip 1 .. mip N-1), because the RDG
	// cannot express the inter-level dependency: `FPassSetup::AddBarrier` skips the barrier when the
	// tracked state already equals the desired one, and every level here WRITES the same image, so
	// `StorageWrite -> StorageWrite` would emit nothing and level L would sample level L-1 with no
	// `COMPUTE_SHADER_WRITE -> COMPUTE_SHADER_READ` memory dependency. Recording the chain by hand inside
	// ONE pass (one command list, serialized dispatches, one explicit barrier per level) is the only shape
	// that is ordered on every tier.
	const FTaskHandle HzbBuildTask = RDG.AddPass("GPUDriven.HzbBuild",
		[this, Depth, PyramidGraph, PyramidTex, MipCount, Params, ExtentW, ExtentH, Draw1Task](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			// The pyramid must observe the FIRST draw. Without this edge the conversion is free to run
			// before that draw wrote the depth it converts, the pyramid is then built from the previous
			// frame's clear, and Phase 2 "recovers" nothing -- which is exactly the symptom
			// (`visible=0, deferred=1`) the two-phase loop was stuck on.
			if (Draw1Task.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Draw1Task);
			}
			Pass.ReadTexture(Depth, ERHITextureState::ShaderRead);
			// ONE write claim for the ONE image: the RDG emits `Undefined -> StorageWrite` (i.e.
			// `VK_IMAGE_LAYOUT_GENERAL`) over EVERY mip level before the pass body starts.
			Pass.WriteTexture(PyramidGraph, ERHITextureState::StorageWrite);
			return [this, Depth, PyramidTex, MipCount, Params, ExtentW, ExtentH](
					   const FRDGPassContext& Context)
			{
				IRHICommandList& List = Context.CommandList;
				if (!DepthToColorPipeline.IsValid() || !HzbPipeline.IsValid())
				{
					return;
				}

				// Step 0: the depth attachment -> RGBA8 (16-bit fixed point in R/G) into MIP 0. Naming the
				// level explicitly (rather than the implicit `BindStorageTexture`) keeps this step honest
				// about the image being multi-mip, and it is the same call the downsample loop makes.
				List.BindComputePipeline(DepthToColorPipeline);
				List.BindSampledTexture(0, Context.GetRHITexture(Depth), ERHISamplerType::NearestClamp);
				List.BindStorageTextureMip(0, PyramidTex, 0u);
				List.PushComputeConstants(DepthToColorPipeline, 0, 16u, Params);
				List.Dispatch((ExtentW + 7u) / 8u, (ExtentH + 7u) / 8u, 1u);

				// Step 1 .. MipCount-1: each level reads mip L-1 and writes mip L, both as storage images.
				for (std::uint32_t Level = 1; Level < MipCount; ++Level)
				{
					const std::uint32_t DstW = (std::max)(1u, ExtentW >> Level);
					const std::uint32_t DstH = (std::max)(1u, ExtentH >> Level);
					const std::uint32_t SrcW = (std::max)(1u, ExtentW >> (Level - 1u));
					const std::uint32_t SrcH = (std::max)(1u, ExtentH >> (Level - 1u));
					const std::uint32_t LevelParams[4] = { DstW, DstH, SrcW, SrcH };

					// The inter-level dependency the RDG CANNOT record (see the comment above the pass):
					// `StorageWrite -> StorageWrite` keeps every mip in `GENERAL` and still records the
					// full-image `COMPUTE_SHADER_WRITE -> COMPUTE_SHADER_READ|WRITE` memory barrier in both
					// synchronization dialects (Synchronization2 and the legacy `vkCmdPipelineBarrier`).
					List.TransitionTexture(PyramidTex, ERHITextureState::StorageWrite,
						ERHITextureState::StorageWrite);
					List.BindComputePipeline(HzbPipeline);
					List.BindStorageTextureMip(0, PyramidTex, Level - 1u);
					List.BindStorageTextureMip(1, PyramidTex, Level);
					List.PushComputeConstants(HzbPipeline, 0, 16u, LevelParams);
					List.Dispatch((DstW + 7u) / 8u, (DstH + 7u) / 8u, 1u);
				}
			};
		});
	if (!HzbBuildTask.IsValid())
	{
		return false;
	}

	// The Phase-2 re-test samples THIS frame's whole pyramid through the SAME graph handle the build pass
	// produced (a second import of one texture is a second state machine on it), after the RDG's automatic
	// `StorageWrite -> ShaderRead` transition over every mip level.
	const FRDGTextureHandle CurrentHzb    = PyramidGraph;
	const FTaskHandle       LastChainTask = HzbBuildTask;

	// ---- Phase 2: re-test the deferred queue against the pyramid we just built, then draw again ----
	//
	// Phase 1 rejected those instances against the PREVIOUS frame's depth. A camera that moved may have
	// revealed them, so every rejection was queued; this pass re-tests the queue with the CURRENT pyramid
	// and appends whatever is provably visible into its bucket's command window. The second draw replays
	// the accepted set (idempotent) plus these recoveries.
	//
	// It samples the SAME graph handle the build pass produced (a second import of one texture would give
	// the RDG a second state machine on one image: the import would claim `Undefined` while the image is
	// really in `GENERAL`, and the re-test could read stale contents or be reordered before the build).
	if (!LastChainTask.IsValid())
	{
		return false;
	}

	const std::uint32_t Phase2Groups =
		static_cast<std::uint32_t>((InstanceTable.size() + 63u) / 64u);
	const FTaskHandle Phase2Task = RDG.AddPass("GPUDriven.Phase2Cull",
		[this, Scene, MeshRangesGraph, Commands, Count, Phase2Groups, CurrentHzb, PreviousHzbGraph,
			ViewIndex, Slot, LastChainTask](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			// The re-test MUST run after the whole pyramid chain: it samples the level that chain wrote.
			Pass.GetTaskBuilder().DependsOn(LastChainTask);
			Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
			// The kernel only APPENDS recovered commands and bumps the per-bucket counters: it never reads
			// the Phase-1 queue, which is what keeps it independent of the cull's command buffer.
			Pass.ReadBuffer(Commands, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(Commands, ERHIBufferState::StorageReadWrite);
			Pass.ReadBuffer(Count, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(Count, ERHIBufferState::StorageReadWrite);
			Pass.ReadTexture(CurrentHzb, ERHITextureState::ShaderRead);
			Pass.ReadTexture(PreviousHzbGraph, ERHITextureState::ShaderRead);
			return [this, Scene, MeshRangesGraph, Commands, Count, Phase2Groups, CurrentHzb,
					   PreviousHzbGraph, ViewIndex, Slot](const FRDGPassContext& Context)
			{
				IRHICommandList& List = Context.CommandList;
				const FRHIBufferHandle InstanceBuffer = Context.GetRHIBuffer(Scene);
				const FRHIBufferHandle RangeBuffer    = Context.GetRHIBuffer(MeshRangesGraph);
				const FRHIBufferHandle CommandBuffer  = Context.GetRHIBuffer(Commands);
				const FRHIBufferHandle CountBuffer    = Context.GetRHIBuffer(Count);
				if (!InstanceBuffer.IsValid() || !RangeBuffer.IsValid() || !CommandBuffer.IsValid()
					|| !CountBuffer.IsValid() || !Phase2Pipeline.IsValid())
				{
					return;
				}
				// The view block is NOT re-uploaded here. The Phase-1 cull of THIS frame already wrote this
				// `CullViewBuffers[view][slot]` from the same `ViewBlock`, and pass bodies of several views
				// record in PARALLEL: a second upload would race with the other view's cull and could hand
				// the re-test a different frustum than the one that produced the deferred set.
				List.BindComputePipeline(Phase2Pipeline);
				List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
				// Sampled Set 0 slot 0 = the pyramid Phase 1 used, slot 1 = the one this frame built. Both are
				// WHOLE multi-mip images: the kernel picks a level per instance from its screen rectangle,
				// so binding one hand-picked level would defeat the whole point (and `textureQueryLevels`
				// would report 1).
				List.BindSampledTexture(0, Context.GetRHITexture(PreviousHzbGraph),
					ERHISamplerType::NearestClamp);
				List.BindSampledTexture(1, Context.GetRHITexture(CurrentHzb),
					ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, InstanceBuffer);
				List.BindStorageBuffer(1, RangeBuffer);
				List.BindStorageBuffer(2, CommandBuffer);
				List.BindStorageBuffer(3, CountBuffer);
				List.Dispatch((Phase2Groups > 0u) ? Phase2Groups : 1u, 1u, 1u);
			};
		});

	(void)AddDrawPass(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count, Phase2Task, DrawPush,
		ViewBlock, Extent, false, SecondDrawName, Pipeline, Geometry, PassType, Factory, false);
	return true;
}


} // namespace Maho::GPUDriven

/// The three plugins this DLL cannot come up without. Every one is resolved through `GetService<T>()`,
/// never through a `.lib`, so this list is a START ORDER requirement and not a link dependency.
static constexpr const char* KGPUDrivenDependencies[] = { "Render", "RHI", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::GPUDriven::FGPUDrivenModule, "GPUDriven", KGPUDrivenDependencies)

