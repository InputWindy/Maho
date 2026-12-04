/// @file
/// @brief `PCGMaterial.dll` lifecycle and the CPU half of `IPCGMaterialService`: the two static tables,
///        the name lookups, the pending-bake queue and the two synchronous bake entry points.
///
/// The GPU half lives in `PCGMaterialBake.cpp`; this file never records a command except through
/// `RecordBakeCommands` / `BakeImmediateByIndex`, which are thin wrappers around the ONE recorder there.
///
/// Threading summary (see `.h` for the contract): the queries and `RequestBake*` are lock-guarded and
/// never touch the GPU; everything that creates or destroys a `VkImage` / `VkPipeline` runs on the frame
/// thread.

#include "PCGMaterialInternal.h"

#include <Log/ILog.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

namespace Maho::PCGMaterial
{

// ── Small shared helpers ────────────────────────────────────────────────────────────────────

FVec4 Srgb8ToLinear(std::uint32_t Rgb24) noexcept
{
	const float Red   = static_cast<float>((Rgb24 >> 16) & 0xFFu) / 255.0f;
	const float Green = static_cast<float>((Rgb24 >> 8) & 0xFFu) / 255.0f;
	const float Blue  = static_cast<float>(Rgb24 & 0xFFu) / 255.0f;
	return FVec4{ std::pow(Red, 2.2f), std::pow(Green, 2.2f), std::pow(Blue, 2.2f), 1.0f };
}

std::uint32_t ComputeMipCount(std::uint32_t Size) noexcept
{
	std::uint32_t Levels = 1;
	std::uint32_t Edge   = (Size == 0) ? 1u : Size;
	while (Edge > 1)
	{
		Edge >>= 1;
		++Levels;
	}
	return Levels;
}

std::string ToLower(std::string_view Text)
{
	std::string Result;
	Result.reserve(Text.size());
	for (const char Character : Text)
	{
		const auto Byte = static_cast<unsigned char>(Character);
		Result.push_back(static_cast<char>((Byte >= 'A' && Byte <= 'Z') ? Byte + 32 : Byte));
	}
	return Result;
}

namespace
{

/// @brief Clamps the requested edge length into `[128, 2048]` and snaps it to a multiple of 8.
///
/// The snap matters: `local_size_x = 8` means a non-multiple edge would leave a partial workgroup whose
/// invocations the shader discards, i.e. permanent wasted lanes in every bake.
///
/// The FLOOR is 128 rather than 8 for a CONTENT reason: the finest structures these kernels generate (a
/// 200-300 cell noise budget on a 0.5 m tile, chain-link wire a few millimetres thick) are past the
/// Nyquist limit of a 64-texel tile, so a 64^2 bake aliases into noise instead of a material. 128 is the
/// smallest edge at which every set in the table still reads as itself.
[[nodiscard]] std::uint32_t NormalizeResolution(std::uint32_t Requested) noexcept
{
	constexpr std::uint32_t KMinEdge = 128;
	constexpr std::uint32_t KMaxEdge = 2048;
	constexpr std::uint32_t KEdgeStep = 8;

	std::uint32_t Size = (Requested < KMinEdge) ? KMinEdge : Requested;
	if (Size > KMaxEdge)
	{
		Size = KMaxEdge;
	}
	Size = (Size / KEdgeStep) * KEdgeStep;
	return (Size < KMinEdge) ? KMinEdge : Size;
}

} // namespace

// ── IModule ─────────────────────────────────────────────────────────────────────────────────

bool FPCGMaterialService::Startup(Maho::FModuleContext& Context)
{
	if (Maho::GetPCGMaterialService() != nullptr)
	{
		MAHO_LOG_ERROR("PCGMaterial",
			"an IPCGMaterialService is already registered; refusing a second instance");
		return false;
	}
	if (!Context.Services.Register<Maho::IPCGMaterialService>(this))
	{
		MAHO_LOG_ERROR("PCGMaterial", "the IPCGMaterialService slot was rejected by the registry");
		return false;
	}
	MAHO_LOG_INFO("PCGMaterial",
		"GPU procedural-material service installed (35 bake kernels + 37 sets + 60 named PBR presets)");
	return true;
}

void FPCGMaterialService::Shutdown(Maho::FModuleContext& Context)
{
	// Release the GPU objects BEFORE the service stops being reachable: a caller that still holds a
	// texture handle must never see it outliving the device.
	Shutdown();
	(void)Context.Services.Unregister<Maho::IPCGMaterialService>(this);
	MAHO_LOG_INFO("PCGMaterial", "GPU procedural-material service shut down");
}

// ── IPCGMaterialService: lifetime ───────────────────────────────────────────────────────────

bool FPCGMaterialService::Initialize(std::uint32_t BaseResolution)
{
	if (bInitialized)
	{
		return true;
	}

	RHI    = GetRHI();
	Render = GetRenderService();
	if (RHI == nullptr || !RHI->IsInitialized())
	{
		MAHO_LOG_ERROR("PCGMaterial", "Initialize requires an initialized IRHI service");
		return false;
	}
	if (Render == nullptr || !Render->IsInitialized())
	{
		// The GLSL -> SPIR-V bridge is the renderer's; this plugin deliberately links no shader compiler.
		MAHO_LOG_ERROR("PCGMaterial",
			"Initialize requires an initialized IRenderService (the GLSL -> SPIR-V bridge)");
		return false;
	}

	Resolution      = NormalizeResolution(BaseResolution);
	bUseRenderCache = true;

	// ── The two static tables, in registration order ──────────────────────────────────────
	const std::span<const FPCGSetDesc>    Sets    = GetSetTable();
	const std::span<const FPCGPresetDesc> Presets = GetPresetTable();

	SetNames.clear();
	SetIndex.clear();
	PresetNames.clear();
	PresetIndex.clear();
	SetSlots.assign(Sets.size(), FPCGBakeSlot{});
	PresetSlots.assign(Presets.size(), FPCGBakeSlot{});

	for (std::size_t Index = 0; Index < Sets.size(); ++Index)
	{
		const std::string Name(Sets[Index].Name);
		SetIndex.emplace(ToLower(Name), static_cast<std::uint32_t>(Index));
		SetNames.push_back(Name);
	}
	for (std::size_t Index = 0; Index < Presets.size(); ++Index)
	{
		const std::string Name(Presets[Index].Name);
		PresetIndex.emplace(ToLower(Name), static_cast<std::uint32_t>(Index));
		PresetNames.push_back(Name);
	}

	MaterialPipelines.assign(KSurfTypeCount, FPipelineEntry{});
	SobelPipeline = FPipelineEntry{};

	// The Sobel kernel is needed by EVERY bake, so it is compiled here (one shader); the 35 material
	// kernels are compiled lazily, the first time a set that needs one is baked.
	if (!EnsureSobelPipeline())
	{
		MAHO_LOG_ERROR("PCGMaterial", "the Sobel normal kernel could not be built; Initialize failed");
		DestroyPipelines();
		MaterialPipelines.clear();
		SetNames.clear();
		SetIndex.clear();
		PresetNames.clear();
		PresetIndex.clear();
		SetSlots.clear();
		PresetSlots.clear();
		return false;
	}

	// ── The `Setup`-stage feature that drains the queue inside the frame graph ────────────
	Feature = std::make_unique<FPCGMaterialBakeFeature>(*this);
	if (!Render->RegisterFeature(Feature.get()))
	{
		MAHO_LOG_ERROR("PCGMaterial", "the renderer refused the bake feature");
		Feature.reset();
		DestroyPipelines();
		MaterialPipelines.clear();
		return false;
	}

	bInitialized = true;
	MAHO_LOG_INFO("PCGMaterial",
		"initialized: {} sets + {} presets at {}x{} ({} mips), Sobel kernel ready", SetNames.size(),
		PresetNames.size(), Resolution, Resolution, ComputeMipCount(Resolution));
	return true;
}

void FPCGMaterialService::Shutdown()
{
	if (Feature != nullptr && Render != nullptr)
	{
		// The renderer calls the feature's ReleaseResources here; the GPU objects below belong to the
		// service, so they are released after the feature stops being scheduled.
		(void)Render->UnregisterFeature(Feature.get());
	}
	Feature.reset();

	ReleaseAllBakedTextures();
	DestroyPipelines();

	MaterialPipelines.clear();
	SetSlots.clear();
	PresetSlots.clear();
	SetNames.clear();
	SetIndex.clear();
	PresetNames.clear();
	PresetIndex.clear();

	{
		std::lock_guard<std::mutex> Lock(QueueMutex);
		PendingJobs.clear();
	}

	RHI             = nullptr;
	Render          = nullptr;
	Resolution      = 0;
	bInitialized    = false;
	bUseRenderCache = false;
}

// ── IPCGMaterialService: lookups ────────────────────────────────────────────────────────────

std::uint32_t FPCGMaterialService::FindSet(std::string_view Name) const
{
	if (Name.empty())
	{
		return 0xFFFFFFFFu;
	}
	const auto Iterator = SetIndex.find(ToLower(Name));
	return (Iterator == SetIndex.end()) ? 0xFFFFFFFFu : Iterator->second;
}

std::uint32_t FPCGMaterialService::FindPreset(std::string_view Name) const
{
	if (Name.empty())
	{
		return 0xFFFFFFFFu;
	}
	const auto Iterator = PresetIndex.find(ToLower(Name));
	return (Iterator == PresetIndex.end()) ? 0xFFFFFFFFu : Iterator->second;
}

FPCGBakeSlot* FPCGMaterialService::SlotFor(EPCGMaterialBakeType Type, std::uint32_t Id) noexcept
{
	if (Type == EPCGMaterialBakeType::Set)
	{
		return (Id < SetSlots.size()) ? &SetSlots[Id] : nullptr;
	}
	return (Id < PresetSlots.size()) ? &PresetSlots[Id] : nullptr;
}

const FPCGBakeSlot* FPCGMaterialService::SlotFor(EPCGMaterialBakeType Type,
	std::uint32_t Id) const noexcept
{
	if (Type == EPCGMaterialBakeType::Set)
	{
		return (Id < SetSlots.size()) ? &SetSlots[Id] : nullptr;
	}
	return (Id < PresetSlots.size()) ? &PresetSlots[Id] : nullptr;
}

bool FPCGMaterialService::ResolveRequest(EPCGMaterialBakeType Type, std::uint32_t Id,
	FPCGBakeRequest& OutRequest) const
{
	const std::span<const FPCGSetDesc>    Sets    = GetSetTable();
	const std::span<const FPCGPresetDesc> Presets = GetPresetTable();

	if (Type == EPCGMaterialBakeType::Set)
	{
		if (Id >= Sets.size())
		{
			return false;
		}
		const FPCGSetDesc& Set = Sets[Id];
		OutRequest.Name       = Set.Name;
		OutRequest.Surf       = Set.Surf;
		OutRequest.Seed       = Set.Seed;
		OutRequest.Params     = Set.Params;
		OutRequest.Bump       = Set.Bump;
		OutRequest.TintType   = EPCGMaterialTintType::Multiply;
		OutRequest.BaseColor  = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
		OutRequest.RoughnessScale = 1.0f;
		OutRequest.MetalnessScale = 1.0f;
		OutRequest.NormalScale    = 1.0f;
		OutRequest.TileMeters = FVec2{ Set.TileX, Set.TileY };
		return true;
	}

	if (Id >= Presets.size())
	{
		return false;
	}
	const FPCGPresetDesc& Preset = Presets[Id];
	const std::uint32_t   SetId  = FindSet(Preset.SetName);
	if (SetId >= Sets.size())
	{
		return false;
	}
	const FPCGSetDesc& Set = Sets[SetId];
	OutRequest.Name           = Preset.Name;
	OutRequest.Surf           = Set.Surf;
	OutRequest.Seed           = (Preset.SeedOverride >= 0.0f) ? Preset.SeedOverride : Set.Seed;
	OutRequest.Params         = Set.Params;
	OutRequest.Bump           = Set.Bump;
	OutRequest.TintType       = Preset.TintType;
	OutRequest.BaseColor      = Srgb8ToLinear(Preset.BaseColorSrgb);
	OutRequest.RoughnessScale = Preset.RoughnessScale;
	OutRequest.MetalnessScale = Preset.MetalnessScale;
	OutRequest.NormalScale    = Preset.NormalScale;
	OutRequest.TileMeters     = FVec2{ Set.TileX, Set.TileY };
	return true;
}

FPCGMaterialSet FPCGMaterialService::DescribeTarget(EPCGMaterialBakeType Type,
	std::uint32_t Id) const
{
	FPCGMaterialSet Result;
	const FPCGBakeSlot* Slot = SlotFor(Type, Id);
	if (Slot == nullptr)
	{
		return Result;
	}

	const std::span<const FPCGSetDesc> Sets = GetSetTable();
	if (Type == EPCGMaterialBakeType::Set)
	{
		if (Id < SetNames.size())
		{
			Result.Name = SetNames[Id];
		}
		if (Id < Sets.size())
		{
			Result.TileMeters = FVec2{ Sets[Id].TileX, Sets[Id].TileY };
		}
	}
	else
	{
		const std::span<const FPCGPresetDesc> Presets = GetPresetTable();
		if (Id < PresetNames.size())
		{
			Result.Name = PresetNames[Id];
		}
		if (Id < Presets.size())
		{
			const std::uint32_t SetId = FindSet(Presets[Id].SetName);
			if (SetId < Sets.size())
			{
				Result.TileMeters = FVec2{ Sets[SetId].TileX, Sets[SetId].TileY };
			}
		}
	}

	Result.Albedo     = Slot->Albedo;
	Result.Orm        = Slot->Orm;
	Result.Normal     = Slot->Normal;
	Result.Resolution = Slot->Resolution;
	Result.bBaked     = Slot->bBaked;
	return Result;
}

bool FPCGMaterialService::GetPreset(std::string_view PresetName, FPCGMaterialPreset& OutPreset) const
{
	const std::uint32_t Id = FindPreset(PresetName);
	const std::span<const FPCGPresetDesc> Presets = GetPresetTable();
	if (Id >= Presets.size())
	{
		return false;
	}

	const FPCGPresetDesc& Desc = Presets[Id];
	FPCGMaterialPreset Result;
	Result.Name           = PresetNames[Id];
	Result.SetName        = std::string(Desc.SetName);
	Result.TintType       = Desc.TintType;
	Result.BaseColor      = Srgb8ToLinear(Desc.BaseColorSrgb);
	Result.RoughnessScale = Desc.RoughnessScale;
	Result.MetalnessScale = Desc.MetalnessScale;
	Result.NormalScale    = Desc.NormalScale;
	Result.WetParams      = Desc.WetParams;
	Result.MacroParams    = Desc.MacroParams;
	Result.bTransparent   = Desc.bTransparent;
	Result.bAlphaCut      = Desc.bAlphaCut;
	Result.bDoubleSided   = Desc.bDoubleSided;

	OutPreset = std::move(Result);
	return true;
}

std::vector<std::string> FPCGMaterialService::ListPresetNames() const
{
	// A snapshot, never a reference into the service: a caller may hold it across a `Shutdown`.
	return PresetNames;
}

bool FPCGMaterialService::GetMaterialSet(std::string_view SetName, FPCGMaterialSet& OutSet) const
{
	// A set name is tried first, then a preset name: a caller that only knows "paint_red" gets the baked
	// preset, and a caller that knows "paint" gets the shared procedural set.
	if (const std::uint32_t SetId = FindSet(SetName); SetId < SetSlots.size())
	{
		OutSet = DescribeTarget(EPCGMaterialBakeType::Set, SetId);
		return true;
	}
	if (const std::uint32_t PresetId = FindPreset(SetName); PresetId < PresetSlots.size())
	{
		OutSet = DescribeTarget(EPCGMaterialBakeType::Preset, PresetId);
		return true;
	}
	return false;
}

std::size_t FPCGMaterialService::GetBakedSetCount() const noexcept
{
	std::size_t Count = 0;
	for (const FPCGBakeSlot& Slot : SetSlots)
	{
		Count += Slot.bBaked ? 1u : 0u;
	}
	for (const FPCGBakeSlot& Slot : PresetSlots)
	{
		Count += Slot.bBaked ? 1u : 0u;
	}
	return Count;
}

// ── IPCGMaterialService: the queue ─────────────────────────────────────────────────────────

bool FPCGMaterialService::Enqueue(EPCGMaterialBakeType Type, std::uint32_t Id)
{
	if (FPCGBakeSlot* Slot = SlotFor(Type, Id); Slot == nullptr)
	{
		return false;
	}
	else if (Slot->bBaked)
	{
		return true; // O(1): the pixels are already there
	}
	else if (Slot->bQueued)
	{
		return true; // already scheduled; a second request is a no-op
	}

	std::lock_guard<std::mutex> Lock(QueueMutex);
	PendingJobs.push_back(FPCGBakeJob{ Type, Id });
	if (FPCGBakeSlot* QueueSlot = SlotFor(Type, Id))
	{
		QueueSlot->bQueued = true;
	}
	return true;
}

bool FPCGMaterialService::RequestBakeSet(std::string_view SetName)
{
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("PCGMaterial", "RequestBakeSet('{}') before Initialize", SetName);
		return false;
	}
	const std::uint32_t Id = FindSet(SetName);
	if (Id >= SetSlots.size())
	{
		MAHO_LOG_WARN("PCGMaterial", "RequestBakeSet: unknown set '{}'", SetName);
		return false;
	}
	return Enqueue(EPCGMaterialBakeType::Set, Id);
}

bool FPCGMaterialService::RequestBakePreset(std::string_view PresetName)
{
	if (!bInitialized)
	{
		MAHO_LOG_ERROR("PCGMaterial", "RequestBakePreset('{}') before Initialize", PresetName);
		return false;
	}
	const std::uint32_t Id = FindPreset(PresetName);
	if (Id >= PresetSlots.size())
	{
		MAHO_LOG_WARN("PCGMaterial", "RequestBakePreset: unknown preset '{}'", PresetName);
		return false;
	}
	return Enqueue(EPCGMaterialBakeType::Preset, Id);
}

// ── IPCGMaterialService: the two synchronous paths ─────────────────────────────────────────

bool FPCGMaterialService::RecordBakeCommands(IRHICommandList& CommandList, std::string_view SetName)
{
	if (!bInitialized)
	{
		return false;
	}
	const std::uint32_t Id = FindSet(SetName);
	if (Id >= SetSlots.size())
	{
		MAHO_LOG_WARN("PCGMaterial", "RecordBakeCommands: unknown set '{}'", SetName);
		return false;
	}

	FPCGBakeSlot& Slot = SetSlots[Id];
	FPCGBakeRequest Request;
	if (!ResolveRequest(EPCGMaterialBakeType::Set, Id, Request) || !PreparePipelinesFor(Request)
		|| !CreateSlotTextures(Slot))
	{
		return false;
	}

	// An explicit caller owns the entry barrier here, exactly like the immediate path.
	const FRHITextureHandle Height = AcquireHeightTexture(0);
	if (!Height.IsValid())
	{
		return false;
	}

	const bool bRecorded = RecordInto(CommandList, Request, Slot.Albedo, Slot.Orm, Slot.Normal, Height,
		true);
	Slot.bBaked = bRecorded;
	Slot.bQueued = false;
	return bRecorded;
}

bool FPCGMaterialService::BakeImmediateByIndex(EPCGMaterialBakeType Type, std::uint32_t Id,
	FPCGMaterialSet* OutSet)
{
	if (!bInitialized || RHI == nullptr)
	{
		return false;
	}

	FPCGBakeSlot* Slot = SlotFor(Type, Id);
	FPCGBakeRequest Request;
	if (Slot == nullptr || !ResolveRequest(Type, Id, Request))
	{
		return false;
	}

	if (Slot->bBaked)
	{
		if (OutSet != nullptr)
		{
			*OutSet = DescribeTarget(Type, Id);
		}
		return true;
	}

	if (!PreparePipelinesFor(Request) || !CreateSlotTextures(*Slot))
	{
		return false;
	}

	// Slot 0 is taken over for exactly ONE submission (see the header's contract). The height map at
	// cursor 0 is always free here: immediate bakes are strictly sequential.
	const FRHITextureHandle Height = AcquireHeightTexture(0);
	if (!Height.IsValid())
	{
		return false;
	}

	constexpr std::size_t KSlot = 0;

	// `BeginFrameSlot` admits the ring position (waits its fence, recycles its command pools), which is
	// what makes the following `AcquireCommandList` legal. This is the documented "outside the frame
	// loop" boundary, so a caller must never do this from inside a `BuildFrame` pass.
	RHI->BeginFrameSlot(KSlot);
	IRHICommandList* CommandList = RHI->AcquireCommandList(KSlot, 0);
	if (CommandList == nullptr)
	{
		MAHO_LOG_ERROR("PCGMaterial", "AcquireCommandList returned no list for the immediate bake");
		return false;
	}

	CommandList->Begin();
	const bool bRecorded = RecordInto(*CommandList, Request, Slot->Albedo, Slot->Orm, Slot->Normal,
		Height, true);
	CommandList->End();
	if (!bRecorded)
	{
		Slot->bQueued = false;
		return false;
	}

	const FRHICommandListHandle Handles[1] = { CommandList->GetHandle() };
	// `{}` for the present source: this is a compute-only submit, so the RHI signals the slot fence and
	// never touches the swapchain (the same contract the RHI's own demo tests rely on).
	if (!RHI->SubmitFrameAndPresent(KSlot, std::span<const FRHICommandListHandle>(Handles, 1),
			FRHITextureHandle{}))
	{
		MAHO_LOG_ERROR("PCGMaterial", "the immediate bake submit of '{}' failed", Request.Name);
		Slot->bQueued = false;
		return false;
	}

	// The whole point of this entry point: the pixels are READABLE when it returns.
	RHI->WaitIdle();

	Slot->bBaked  = true;
	Slot->bQueued = false;
	if (OutSet != nullptr)
	{
		*OutSet = DescribeTarget(Type, Id);
	}
	MAHO_LOG_INFO("PCGMaterial", "baked '{}' synchronously ({}x{}, {} mips)", Request.Name,
		Resolution, Resolution, ComputeMipCount(Resolution));
	return true;
}

bool FPCGMaterialService::BakeSetImmediate(std::string_view SetName, FPCGMaterialSet* OutSet)
{
	if (!bInitialized)
	{
		return false;
	}
	const std::uint32_t Id = FindSet(SetName);
	if (Id >= SetSlots.size())
	{
		MAHO_LOG_WARN("PCGMaterial", "BakeSetImmediate: unknown set '{}'", SetName);
		return false;
	}
	return BakeImmediateByIndex(EPCGMaterialBakeType::Set, Id, OutSet);
}

bool FPCGMaterialService::BakePresetImmediate(std::string_view PresetName, FPCGMaterialSet* OutSet)
{
	if (!bInitialized)
	{
		return false;
	}
	const std::uint32_t Id = FindPreset(PresetName);
	if (Id >= PresetSlots.size())
	{
		MAHO_LOG_WARN("PCGMaterial", "BakePresetImmediate: unknown preset '{}'", PresetName);
		return false;
	}
	return BakeImmediateByIndex(EPCGMaterialBakeType::Preset, Id, OutSet);
}

std::size_t FPCGMaterialService::FlushPendingBakesImmediate()
{
	std::vector<FPCGBakeJob> Jobs;
	{
		std::lock_guard<std::mutex> Lock(QueueMutex);
		Jobs.swap(PendingJobs);
	}

	std::size_t Baked = 0;
	for (const FPCGBakeJob& Job : Jobs)
	{
		// The immediate path re-checks the slot, so an already-baked entry is a cheap no-op.
		if (BakeImmediateByIndex(Job.TargetType, Job.TargetId, nullptr))
		{
			++Baked;
		}
	}
	return Baked;
}

void FPCGMaterialService::ReleaseAllBakedTextures()
{
	for (FPCGBakeSlot& Slot : SetSlots)
	{
		DestroySlotTextures(Slot);
	}
	for (FPCGBakeSlot& Slot : PresetSlots)
	{
		DestroySlotTextures(Slot);
	}
	DestroyHeightPool();

	std::lock_guard<std::mutex> Lock(QueueMutex);
	for (FPCGBakeJob& Job : PendingJobs)
	{
		if (FPCGBakeSlot* Slot = SlotFor(Job.TargetType, Job.TargetId); Slot != nullptr)
		{
			Slot->bQueued = false;
		}
	}
	PendingJobs.clear();
}

} // namespace Maho::PCGMaterial

// The service needs `IRenderService` (GLSL -> SPIR-V, the compute PSO cache, the RDG) and therefore
// installs AFTER `Render`; it deliberately links NO `.lib` of it (the interfaces are header-only), so
// the dependency is a RUNTIME start order, never a PE import.
static constexpr const char* KPCGMaterialDependencies[] = { "Render", nullptr };

MAHO_IMPLEMENT_MODULE(Maho::PCGMaterial::FPCGMaterialService, "PCGMaterial", KPCGMaterialDependencies)