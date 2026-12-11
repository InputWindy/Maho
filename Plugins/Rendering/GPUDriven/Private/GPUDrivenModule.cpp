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
// Gap #1 / 1.1: THIS is the translation unit that instantiates the compile-time contract between this
// plugin's shading ABI and `Plugins/Rendering/Material`'s authority. Including it exactly once is enough: every
// `static_assert` in that header is namespace-scope, so a single inclusion per program is what makes the
// two enumerators' disagreement a build error instead of a level that re-shades itself.
#include "GPUDrivenMaterialBridge.h"
// W3-4: the shared streaming bases (request fold / O(1) cluster->page map / batched install plan / async
// reads). Header-only, and `StreamingCore.dll` is resolved at RUN time, so no `.lib` is added.
#include <GPUDriven/GPUDrivenStreamingBatch.h>

#include <Core/Base/TypeToken.h>
// B2b / W4: the GPU skinning ABI this plugin's pack kernel CONSUMES (`FGpuSkinnedVertex` and its
// `KGpuSkinnedVertexStride`). A HEADER-ONLY value header -- POD records and pure functions, no RHI type
// and no shader text -- so naming it adds an include path and not one byte to this DLL's import table.
// The MECHANISM (`Render/GpuSkinning.h`, which owns the SSBOs and the dispatch) still belongs to the
// producer: this plugin only knows the 64 B record layout it has to quantize.
#include <Animation/GpuSkinningTypes.h>
// The `r.GPUDriven.DebugView` console variable. `IConfig.h` is HEADER-ONLY and the registry is resolved
// through `Maho::GetCVarRegistry()`, so `Config.dll` is a RUN time dependency at most: not one byte of its
// `.lib` is linked and a process that never installs it keeps the `SetDebugView` API path.
#include <Config/IConfig.h>
// The host's flat task system: `PumpStreaming` posts ONE page read per job and never creates a thread pool
// of its own. Header-only (the service is injected through `SetTaskSystem`), so nothing is linked for it.
#include <Core/Task/TaskSystem.h>
// W3-4 / NM-02: the deterministic 4-wide node layer + the CPU traversal twin. `NanoMesh.Interfaces` is a
// HEADER-ONLY dependency, exactly like `INanoMesh.h` above, so the import table is unchanged.
#include <NanoMesh/NanoMeshHierarchy.h>
// W0.3 / NM-06: the v3 (compressed, self-contained) page-payload decoder. HEADER-ONLY and
// `<NanoMesh/INanoMesh.h>` + the C++ standard library ONLY (`NanoMesh.Interfaces` is an include path, so
// `NanoMesh.lib` is never named), which is exactly why the page pool can install a v3 page without
// depending on `Asset.Interfaces` or on the `.masset` persistence codec.
#include <NanoMesh/NanoMeshPageDecode.h>
// W0-1 / NM-12: the unified telemetry service. `Diag.Interfaces` is a HEADER-ONLY dependency (`Diag.dll` is
// resolved at run time through `Maho::GetDiagService()`), so the PE import table stays MahoCore + CRT +
// KERNEL32, and a process that never installs `Diag` still runs every counter call as a no-op.
#include <Diag/IDiag.h>
#include <GPUDriven/Hzb.h>
// W3-4: the pure-mechanism headers (no RHI, no device): the exact sphere projector, the SW rasteriser's
// fixed-point reference, and the material / depth bin arithmetic. Header-only and `Math` + `std` only, so
// including them adds neither a link dependency nor a GPU type to this translation unit.
#include <GPUDriven/ClusteredLightGrid.h>
#include <GPUDriven/MaterialTileBinning.h>
#include <GPUDriven/SphereProjection.h>
#include <GPUDriven/SwRaster.h>
#include <Log/ILog.h>
// M1: the shader entry point of every Runtime system is `Maho::GetShaderProgramLibrary()`, NOT the
// renderer's device-owning service. `<Render/IRender.h>` already re-exports this header through
// `Render.Interfaces`' `INTERFACE_DEPS ShaderProgram.Interfaces`, so naming it here is a documented
// dependency and NOT a new one; nothing from `ShaderCompiler/*` is included and
// `ShaderProgramCompiler.Interfaces` is never linked.
#include <Shader/IShaderProgramLibrary.h>
// The page pool's stream-in reads ONE page's bytes through `IVirtualFileSystem::ReadFileRange`. Header-only:
// `VFS.dll` is resolved at run time through `Maho::GetVFS()`, so the PE import table gains nothing.
#include <VFS/IVFS.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::GPUDriven
{

namespace
{

/// @brief The ONE bridge from this translation unit's kernels and stages to the shader-program library.
///
/// F3-F7 / M1: the `shaderc` stack no longer sits behind `IRenderService`. Every stage this module
/// assembles is handed to `IShaderProgramLibrary::AcquireGlslStage`, which resolves the DEVICE's
/// shader platform, keys the source, answers from the memory LRU / `/Saved/ShaderDDC` when it can and only
/// THEN invokes the reverse-registered fallback compiler. `Render` keeps owning the device and the
/// pipelines; this module keeps owning the GLSL text it assembles, and the two halves meet at
/// `GetOrCreateGraphicsPipeline` / `GetOrCreateComputePipeline`.
///
/// The three refusals a call site has to be able to tell apart all come back as `false` with a log line: no
/// `ShaderProgram.dll` at all (the service pointer is `nullptr`), no device to derive a platform from, and a
/// stage that did not compile. `OutSpirv` is empty in every one of them -- a pipeline is never created from a
/// half-filled word list (the Zero Silent Failure rule).
///
/// The SAME bridge lives in `GPUDrivenVgClosedLoop.cpp` and `GPUDrivenMegaLights.cpp`: an
/// anonymous-namespace helper cannot be shared across translation units, and a header for it would be a
/// third place to keep in step with the two call conventions it wraps.
[[nodiscard]] bool CompileGpuDrivenStage(std::string_view Source, EShaderStageType Stage,
	std::string_view DebugName, std::vector<std::uint32_t>& OutSpirv)
{
	Maho::IShaderProgramLibrary* const ShaderLib = Maho::GetShaderProgramLibrary();
	if (ShaderLib == nullptr)
	{
		OutSpirv.clear();
		MAHO_LOG_ERROR("GPUDriven", "{}: no IShaderProgramLibrary is installed -- "
			"ShaderProgram.dll must be installed before a kernel can be acquired", DebugName);
		return false;
	}
	std::string Diagnostic;
	if (!ShaderLib->AcquireGlslStage(Source, Stage, DebugName, OutSpirv, &Diagnostic))
	{
		if (Diagnostic.empty())
		{
			Diagnostic = "the shader library produced no diagnostic";
		}
		MAHO_LOG_ERROR("GPUDriven", "{} could not be acquired: {}", DebugName, Diagnostic);
		return false;
	}
	return true;
}

/// @brief Bytes reserved on the first pool growth (a few hundred props without a second re-upload).
constexpr std::size_t KInitialVertexCapacity = 8192;
constexpr std::size_t KInitialIndexCapacity  = 24576;

/// @brief How many page requests one slot's GPU feedback buffer can hold (word 0 is the count).
constexpr std::uint32_t KStreamingFeedbackCapacity = 256;

/// @brief The diagnostic subsystem name every counter / throttled warning of this plugin uses.
constexpr std::string_view KDiagSubsystem = "GPUDriven";

/// @brief Throttled-warning event ids (`IDiagService::WarnOnceOrThrottled` keys on them).
constexpr std::uint32_t KDiagEventBucketOverflow   = 1; ///< a per-bucket command window ran full
constexpr std::uint32_t KDiagEventDeferredOverflow = 2; ///< the shared deferred queue ran full
constexpr std::uint32_t KDiagEventDrainDeferred    = 3; ///< a counter drain was refused (epoch open)
constexpr std::uint32_t KDiagEventFroxelOverflow   = 4; ///< a froxel's light list ran full
constexpr std::uint32_t KDiagEventHierarchyMask    = 5; ///< the node-layer mask budget was exceeded

/// @brief How many local lights the resident clustered-light table holds (`1024` = 64 KiB of records).
///
/// The table is a `CpuToGpu` ring slot, so a caller that publishes more than this is TRUNCATED with a warning
/// instead of silently binding a shorter buffer than the kernel is dispatched over.
constexpr std::uint32_t KMaxClusteredLightCapacity = 1024u;

/// @brief How often (in frames) a repeating overflow / stalled-drain condition may log (one line per 120).
constexpr std::uint64_t KDiagWarnIntervalFrames = 120u;

/// @brief Extra epochs a counter drain waits beyond the submission that filled it.
///
/// `IRHI::GetCurrentFrameEpoch()` is the epoch of the LAST SUBMITTED frame, so the submit that will carry
/// the copy recorded this frame takes `epoch + 1`. ONE extra epoch of slack costs one frame of statistics
/// and covers the pathological case where the pass lands in the next submission instead (a host that
/// records ahead of the submit); being late only delays a report, being early would read a counter block the
/// GPU has not written yet.
/// @brief How many epochs AFTER the copy's own submission the drain must wait (`0`).
///
/// The copy is recorded during this frame's command-list build and is submitted at the end of it, so its
/// epoch is `GetCurrentFrameEpoch() + 1` -- exactly the value `RecordCountDrain` stores. A historical `1`
/// of extra slack made every pending epoch one BEYOND the next frame's submission, so the drain was
/// retried, re-armed with a new future epoch, and deferred forever: `BucketOverflowCount` was permanently
/// 0 even while every bucket overflowed. `WaitIdle` (and the slot fence) still publish completion, so the
/// gate remains the proof; it just no longer waits for an epoch that can never arrive.
constexpr std::uint64_t KCountDrainEpochSlack = 0u;

/// @brief The automatic capacity growth factor: `ceil(peak * 5 / 4)`, i.e. +25% headroom (NM-12).
constexpr std::uint32_t KCapacityGrowthNumerator   = 5u;
constexpr std::uint32_t KCapacityGrowthDenominator = 4u;

/// @brief Bytes one resident vertex occupies in the physical page pool (position 8 + normal 4 + UV0 4).
///
/// That is EXACTLY `FGPUDrivenVisVertex` -- the same quantized position / octahedral normal / packed UV0
/// record the visibility resolve reads -- so the number is `sizeof` of that type, not a second spelling of
/// "16". A record that grows here can no longer disagree with the pool's addressing arithmetic.
constexpr std::uint64_t KStreamingVertexBytes =
	static_cast<std::uint64_t>(sizeof(FGPUDrivenVisVertex));
static_assert(KStreamingVertexBytes == 16u,
	"the resident vertex is 8 + 4 + 4 B: quantized position (UNORM16 xyz + pad), octahedral normal "
	"(SNORM16) and packed UV0 (UNORM16 x2)");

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

/// @brief The ONE descriptor of a per-(view, slot) counter block (`uCounts`).
///
/// Factorized so the initial creation, the per-view creation and the NM-12 re-creation after a capacity
/// change cannot drift: a block with a different word count than the shader declares is a silent
/// out-of-bounds `atomicAdd`.
[[nodiscard]] FRHIBufferDesc MakeCountBufferDesc() noexcept
{
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenCountWordCount;
	Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
		| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
	Desc.Memory    = ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = "GPUDriven.DrawCount";
	return Desc;
}

/// @brief The ONE descriptor of a counter block's host-visible mirror (the NM-12 drain target).
[[nodiscard]] FRHIBufferDesc MakeCountDrainDesc() noexcept
{
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenCountWordCount;
	// `TransferDst` for the recorded `vkCmdCopyBuffer`; `Storage` keeps the option of writing the mirror
	// from a kernel later without re-creating it.
	Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	// `GpuToCpu` is PERSISTENTLY MAPPED: the drain is an invalidate + memcpy with no staging buffer and no
	// fence wait, which is exactly why the steady state still reports `GetReadbackCount()` unchanged.
	Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = "GPUDriven.CountDrain";
	return Desc;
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

/// @brief The step a DEGENERATE axis of an explicit quantization volume is widened to (0.1 mm).
///
/// `ComputeExtent` may legitimately report extent 0 and leans on the quantizer's own `Extent > 0` guard.
/// An EXPLICIT volume is a caller's DECLARATION, so it is normalised here instead: a degenerate axis
/// becomes this step, which keeps the registered volume strictly positive on all three axes (the
/// decoder's denominator is then never the guarded 0 branch) while the decode of a planar mesh stays
/// EXACT -- every vertex of that axis quantizes to 0, which dequantizes back to `Min`.
constexpr float KMinExplicitBoundsExtent = 1.0e-4f;

/// @brief How far a position may sit outside an explicit volume before the registration is refused (0.1 mm).
///
/// The allowance exists because the caller computes the box and the positions in floating point (a
/// transform applied per corner, a bound accumulated per vertex): a vertex exactly ON the declared face
/// can land a few ULPs outside it. It is a rounding allowance, never a licence to clamp real geometry.
constexpr float KExplicitBoundsTolerance = 1.0e-4f;

/// @brief Resolves `Desc.BoundsMin/Max` into the `(Min, Extent)` pair the quantizer needs, or refuses.
///
/// The ONE place an explicit volume is validated, so `RegisterMesh` cannot quantize against a box this
/// function did not accept. Every refusal is a caller bug a clamp would have hidden -- see
/// `FGPUDrivenMeshDesc::bHasExplicitBounds`.
///
/// @param Desc    The descriptor whose explicit box is read.
/// @param OutMin    Receives `BoundsMin` (the decode origin).
/// @param OutExtent Receives the strictly positive per-axis extent.
/// @return `false` for a non-finite / inverted corner, a zero-volume (point) box, or a position outside
///         the declared box; in which case the caller must not register anything.
[[nodiscard]] bool ResolveExplicitBounds(const FGPUDrivenMeshDesc& Desc, FVec3& OutMin, FVec3& OutExtent)
{
	const FVec3 Min = Desc.BoundsMin;
	const FVec3 Max = Desc.BoundsMax;

	// A NaN compares false against EVERYTHING, so it would sail through the ordering test below and turn
	// the extent (and therefore every decoded vertex) into NaN. It is a caller bug, not a box.
	if (!std::isfinite(Min.X) || !std::isfinite(Min.Y) || !std::isfinite(Min.Z)
		|| !std::isfinite(Max.X) || !std::isfinite(Max.Y) || !std::isfinite(Max.Z))
	{
		MAHO_LOG_ERROR("GPUDriven",
			"RegisterMesh rejected '{}': the explicit bounds are not finite", Desc.DebugName);
		return false;
	}
	// An inverted axis is an empty box: there is no volume between the two corners, and quantizing into
	// the negative extent would mirror the mesh instead of reporting the mistake.
	if (Max.X < Min.X || Max.Y < Min.Y || Max.Z < Min.Z)
	{
		MAHO_LOG_ERROR("GPUDriven",
			"RegisterMesh rejected '{}': the explicit bounds are inverted (min ({}, {}, {}) > max ({}, "
			"{}, {}))",
			Desc.DebugName, static_cast<double>(Min.X), static_cast<double>(Min.Y),
			static_cast<double>(Min.Z), static_cast<double>(Max.X), static_cast<double>(Max.Y),
			static_cast<double>(Max.Z));
		return false;
	}
	// A box degenerate on ALL three axes is a POINT: zero volume, nothing to quantize into, and the only
	// way to author it is an unfilled field. (A box degenerate on ONE or TWO axes is a plane / a line,
	// which is real geometry; those axes are widened below.)
	if (Max.X == Min.X && Max.Y == Min.Y && Max.Z == Min.Z)
	{
		MAHO_LOG_ERROR("GPUDriven",
			"RegisterMesh rejected '{}': the explicit bounds have zero volume at ({}, {}, {})",
			Desc.DebugName, static_cast<double>(Min.X), static_cast<double>(Min.Y),
			static_cast<double>(Min.Z));
		return false;
	}

	// The degenerate-axis normalisation: always a STRICTLY positive extent, so the decoder frame is a
	// real box on every axis and a planar / linear mesh still decodes exactly (see the constant's doc).
	const auto AxisExtent = [](float Low, float High)
	{
		const float Span = High - Low;
		return (Span > 0.0f) ? Span : KMinExplicitBoundsExtent;
	};
	OutMin    = Min;
	OutExtent = FVec3{ AxisExtent(Min.X, Max.X), AxisExtent(Min.Y, Max.Y), AxisExtent(Min.Z, Max.Z) };

	// Containment: the declared box has to be TRUE for the bytes handed over with it. Refusing is the
	// whole point -- `QuantizePosition` clamps into `[0, 1]`, so a vertex outside the box would be
	// silently moved onto the box face and the frame would show a flattened mesh with no trace of why.
	const FVec3 High{ Min.X + OutExtent.X, Min.Y + OutExtent.Y, Min.Z + OutExtent.Z };
	for (std::size_t Index = 0; Index < Desc.Positions.size(); ++Index)
	{
		const FVec3& Position = Desc.Positions[Index];
		if (!std::isfinite(Position.X) || !std::isfinite(Position.Y) || !std::isfinite(Position.Z))
		{
			MAHO_LOG_ERROR("GPUDriven",
				"RegisterMesh rejected '{}': vertex {} is not finite", Desc.DebugName, Index);
			return false;
		}
		const bool bInside = Position.X >= (Min.X - KExplicitBoundsTolerance)
			&& Position.X <= (High.X + KExplicitBoundsTolerance)
			&& Position.Y >= (Min.Y - KExplicitBoundsTolerance)
			&& Position.Y <= (High.Y + KExplicitBoundsTolerance)
			&& Position.Z >= (Min.Z - KExplicitBoundsTolerance)
			&& Position.Z <= (High.Z + KExplicitBoundsTolerance);
		if (!bInside)
		{
			MAHO_LOG_ERROR("GPUDriven",
				"RegisterMesh rejected '{}': vertex {} at ({}, {}, {}) is outside the declared bounds "
				"({}, {}, {})..({}, {}, {}) -- declare a box that contains the stream instead of letting "
				"the quantizer clamp it",
				Desc.DebugName, Index, static_cast<double>(Position.X),
				static_cast<double>(Position.Y), static_cast<double>(Position.Z),
				static_cast<double>(Min.X), static_cast<double>(Min.Y), static_cast<double>(Min.Z),
				static_cast<double>(High.X), static_cast<double>(High.Y), static_cast<double>(High.Z));
			return false;
		}
	}
	return true;
}

/// @brief The smallest radius the shared Cluster-LOD sphere may report (`1 mm`).
///
/// The sphere is the ONE projection denominator of the cut (NM-01), and the shader falls back to the
/// cluster's own sphere only when `w <= 0`. Registration clamps to this value so a degenerate asset (a
/// point, a single triangle) still gets a STRICTLY positive sphere: the fallback branch then stays
/// unreachable for every cooked asset, which is what keeps the cut a partition across the whole DAG.
constexpr float KMinSharedLodRadius = 1.0e-3f;

/// @brief The DAG-component joint sphere every cluster range of one asset carries (NM-01).
///
/// Why the ASSET sphere and not the builder's per-group sphere: the cut is a partition only when the
/// projection factor `K` is the SAME for both halves of every cluster AND constant along every
/// root-to-leaf path. Two adjacent levels agree only when `ParentError(child) * K_child ==
/// SelfError(parent) * K_parent`, i.e. when `K_child == K_parent`; since the DAG connects every cluster to
/// its siblings and ancestors, one sphere per connected component is the only invariant choice. A per-group
/// sphere leaves a band of budgets where the children have already dropped out and the parent has not yet
/// entered --geometry that vanishes instead of double-drawing.
///
/// The sphere is the asset AABB's circumscribed sphere: it is a strict superset of every cluster, needs no
/// DAG walk, and is derived from the SAME `(Min, Extent)` pair the position quantizer already uses, so the
/// regular and the streaming registration paths cannot disagree.
[[nodiscard]] FVec4 MakeSharedLodBounds(const FVec3& MeshMin, const FVec3& MeshExtent) noexcept
{
	const FVec3 Centre{ MeshMin.X + MeshExtent.X * 0.5f, MeshMin.Y + MeshExtent.Y * 0.5f,
		MeshMin.Z + MeshExtent.Z * 0.5f };
	const float Radius = 0.5f * FVec3{ MeshExtent.X, MeshExtent.Y, MeshExtent.Z }.Length();
	return FVec4{ Centre.X, Centre.Y, Centre.Z, (std::max)(Radius, KMinSharedLodRadius) };
}

/// @brief The SPIR-V target this device drives (`EShaderPlatformType`), for the variant resolver.
///
/// The platform is an INPUT of the verdict (a `BindlessMaterials == On` permutation is illegal on the
/// Vulkan 1.1 track), so it is resolved from the device ONCE per frame -- never sniffed from source text.
/// A process without an RHI has no platform; the draw path cannot run there anyway (`EnsureDrawPipeline`
/// returns early), and `Vulkan12` is the conservative answer for the axes a capability probe already
/// produced.
[[nodiscard]] EShaderPlatformType ResolveShaderPlatform() noexcept
{
	EShaderPlatformType Platform = EShaderPlatformType::Vulkan12;
	if (!GetDeviceShaderPlatform(Platform))
	{
		return EShaderPlatformType::Vulkan12;
	}
	return Platform;
}

/// @brief The 14 axes ONE view requests, BEFORE the resource front gates run.
///
/// This is the ONLY place a view turns its data (`bLinearOutput`, `bStandardDepthCompare`, a shadow atlas,
/// the device's bindless capability, ...) into axes. Everything downstream reads the resolved variant:
/// a handle that could not be created CLEARS the axis it stood for, so "the buffer is missing" and "the
/// variant is off" can never drift apart again (the historical `ShadowBlock.IsValid()` proxy).
/// @param View          the view descriptor being scheduled.
/// @param StreamMask    the `KStreamMask*` bits of the pool geometry (`0` for a depth-only view).
/// @param bBindless     whether THIS device compiled the Set 1 bindless material table.
/// @param Platform      the SPIR-V target (a Vulkan 1.1 device must not ask for the bindless form).
template <typename ViewRecord>
[[nodiscard]] FGpuDrivenDrawAxes MakeViewAxes(const ViewRecord& View, std::uint32_t StreamMask,
	bool bBindless, EShaderPlatformType Platform) noexcept
{
	FGpuDrivenDrawAxes Axes{};
	Axes.Pass = View.bDepthOnly ? EGpuDrivenDrawPassType::DepthOnly : EGpuDrivenDrawPassType::Color;
	// A depth-only pass binds ONE 8 B position stream and asks for no Set 1 table: the depth pipeline has
	// no fragment stage to sample it, and a layout that declared it would be an unused descriptor set.
	Axes.VertexStreams = View.bDepthOnly ? EGpuDrivenDrawStreamsType::PositionNormalUv0
										 : MakeVertexStreamsType(StreamMask);
	Axes.BindlessMaterials = (!View.bDepthOnly && bBindless && Platform == EShaderPlatformType::Vulkan12)
		? EGpuDrivenDrawBindlessType::On
		: EGpuDrivenDrawBindlessType::Off;
	Axes.DepthConvention = View.bStandardDepthCompare ? EGpuDrivenDrawDepthType::Standard
													  : EGpuDrivenDrawDepthType::ReverseZ;
	Axes.DepthBias = View.bDepthBias ? EGpuDrivenDrawBiasType::On : EGpuDrivenDrawBiasType::Off;
	// The physical output is ONE decision with the environment block: the sun / sky / ground-bounce / fog
	// values are what turn a Lambert wash into a physical image, and the fragment source declares the block
	// only under `GD_ENVIRONMENT`. The two axes therefore always travel together.
	if (View.bLinearOutput)
	{
		Axes.Output      = EGpuDrivenDrawOutputType::LinearHdr;
		Axes.Environment = EGpuDrivenDrawEnvironmentType::Physical;
	}
	return Axes;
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
		ERHIVertexFormat::Half2);

	// The generic auxiliary slots, only while the lazy policy has actually created them. A pool that never
	// saw an auxiliary stream therefore reports 3 streams -- and allocated / uploaded nothing for the rest.
	//
	// WHICH SLOTS APPEAR HERE IS THE VERTEX INTERFACE'S DECISION, NOT THIS LOOP'S: an `FMeshGeometry`
	// element carries an `EVertexAttributeType` whose `GetVertexAttributeLocation` IS the shader `location`,
	// and the two auxiliary slots that exist as `Float4` attributes today are `Tangent` (`AuxSlot0`, location
	// 3) and `Color` (`AuxSlot2`, location 5). `AuxSlot1` / `AuxSlot3` (locations 4 / 6) have no `Float4`
	// enumerator yet -- `UV1` is a `Float2` and `BoneIndices` is a 4-byte skinning index -- so they are
	// registered, pooled and forwarded, but not bound until that additive enumerator lands in
	// `<Render/VertexFactory.h>`. Creating a buffer nothing binds would be dead VRAM claiming otherwise,
	// which is why `KGPUDrivenBindableAuxSlotMask` is what `EnableAuxSlots` honours.
	static_assert((KGPUDrivenBindableAuxSlotMask & (1u << 0u)) != 0u
			&& (KGPUDrivenBindableAuxSlotMask & (1u << 2u)) != 0u,
		"the two legacy streams (tangent at location 3, colour at location 5) must stay bindable");
	if (AuxSlotActive[0])
	{
		Append(EVertexAttributeType::Tangent, AuxSlotBuffers[0], static_cast<std::uint32_t>(sizeof(FVec4)),
			ERHIVertexFormat::Float4);
	}
	if (AuxSlotActive[2])
	{
		Append(EVertexAttributeType::Color, AuxSlotBuffers[2], static_cast<std::uint32_t>(sizeof(FVec4)),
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

	// The Visibility-Buffer access surface (P3.5a). A separate service for the same reason as the vertex
	// factory: it hands out RHI handles so a FOREIGN shading pass can resolve the visibility buffer without
	// linking -- or naming -- a single `GPUDriven` type. The failure branch withdraws everything above.
	if (!Context.Services.Register<IGPUDrivenVisibilityAccess>(
			static_cast<IGPUDrivenVisibilityAccess*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenVisibilityAccess slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenVertexFactoryAccess>(
			static_cast<IGPUDrivenVertexFactoryAccess*>(this));
		(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
			static_cast<IGPUDrivenMaterialRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
		(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
			static_cast<IGPUDrivenStageRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}

	// Wave 2B / W2B.4: the closed-loop probe (the three mechanisms' kernels on a CALLER's command list). A
	// separate service for the same reason as the HZB probe above: it BLOCKS nothing, but it is a debug /
	// verification surface, not something a frame's stage order should ever call.
	if (!Context.Services.Register<IGPUDrivenVgClosedLoopProbe>(
			static_cast<IGPUDrivenVgClosedLoopProbe*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenVgClosedLoopProbe slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenVisibilityAccess>(
			static_cast<IGPUDrivenVisibilityAccess*>(this));
		(void)Context.Services.Unregister<IGPUDrivenVertexFactoryAccess>(
			static_cast<IGPUDrivenVertexFactoryAccess*>(this));
		(void)Context.Services.Unregister<IGPUDrivenMaterialRegistry>(
			static_cast<IGPUDrivenMaterialRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenHzbProbe>(static_cast<IGPUDrivenHzbProbe*>(this));
		(void)Context.Services.Unregister<IGPUDrivenStageRegistry>(
			static_cast<IGPUDrivenStageRegistry*>(this));
		(void)Context.Services.Unregister<IGPUDrivenService>(static_cast<IGPUDrivenService*>(this));
		(void)RenderService->UnregisterFeature(&Feature);
		return false;
	}

	// Wave 3 / W3.2 (M06): the MegaLights stochastic sampler's probe. A separate service for the same reason as
	// the two probes above: it is a verification surface that records the module's own kernels on a CALLER's
	// command list, never something the frame's stage order calls.
	if (!Context.Services.Register<IGPUDrivenMegaLightsProbe>(
			static_cast<IGPUDrivenMegaLightsProbe*>(this)))
	{
		MAHO_LOG_ERROR("GPUDriven", "the IGPUDrivenMegaLightsProbe slot was already taken");
		(void)Context.Services.Unregister<IGPUDrivenVgClosedLoopProbe>(
			static_cast<IGPUDrivenVgClosedLoopProbe*>(this));
		(void)Context.Services.Unregister<IGPUDrivenVisibilityAccess>(
			static_cast<IGPUDrivenVisibilityAccess*>(this));
		(void)Context.Services.Unregister<IGPUDrivenVertexFactoryAccess>(
			static_cast<IGPUDrivenVertexFactoryAccess*>(this));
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
}void FGPUDrivenModule::Shutdown(FModuleContext& Context)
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
	(void)Context.Services.Unregister<IGPUDrivenMegaLightsProbe>(
		static_cast<IGPUDrivenMegaLightsProbe*>(this));
	(void)Context.Services.Unregister<IGPUDrivenVgClosedLoopProbe>(
		static_cast<IGPUDrivenVgClosedLoopProbe*>(this));
	(void)Context.Services.Unregister<IGPUDrivenVisibilityAccess>(
		static_cast<IGPUDrivenVisibilityAccess*>(this));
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

	// NM-12: the AUTOMATIC per-bucket capacity starts at the instance cap --which can never overflow, so
	// the default behaviour (and every pre-existing visible count) is bit-for-bit unchanged. The growth
	// policy only ever moves this value UP after an observed overflow, and only while no override is pinned.
	AutoBucketCapacity     = ClampedInstances;
	BucketCapacityOverride = 0u;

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
	StreamingPoolBudgetBytes = (StreamingPoolBudgetBytes == 0u) ? (64ull * 1024ull * 1024ull)
															   : StreamingPoolBudgetBytes;
	StreamingStats.PoolBudgetBytes = StreamingPoolBudgetBytes;
	// ── THE SHADER DEBUG VIEW'S CVAR ────────────────────────────────────────────────────────────────
	//
	// `r.GPUDriven.DebugView=<ordinal>` (`0` == the PBR frame, `1..8` == `EGPUDrivenDebugViewType`'s
	// channels) is the persistent, per-project way to select the view -- an ini line, a console variable,
	// or a script -- with no CLI flag and no rebuild. It is READ live on every environment-block fill, so
	// changing it takes effect on the next frame; an explicit `SetDebugView` call pins the view and the
	// CVar then stops overriding it (the `r.RenderKit.*` precedence).
	//
	// Registration is best-effort: a process that never installs `Config.dll` (a bare unit-test host)
	// simply keeps the API path, which is why the pointer is not required.
	if (Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		(void)CVars->RegisterInt("r.GPUDriven.DebugView",
			static_cast<int>(EGPUDrivenDebugViewType::None),
			"Shader debug view: 0 none, 1 albedo, 2 normal, 3 orm, 4 direct, 5 indirect, 6 shadow, "
			"7 emissive, 8 lights (EGPUDrivenDebugViewType; the fragment stage writes the selected "
			"channel instead of the shaded radiance)",
			Maho::ECVarFlags::Shipping);
	}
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
		// W0-1: every handle the re-creation paths retired is still gated on its submission's epoch. This is
		// the ONE place a `WaitIdle` is allowed, so it is where the queue is drained unconditionally: the
		// handle count after this call is exactly 0, which is what makes "0 leaked handles" provable instead
		// of hopeful.
		RHI->WaitIdle();
		(void)DeferredDestroy.FlushAllAfterWaitIdle(*RHI);
		ReleaseGpuResources(*RHI);
	}
	MaxInstances           = 0;
	MaxMeshRanges          = 0;
	SlotCount              = 0;
	AutoBucketCapacity     = 0;
	BucketCapacityOverride = 0;
	bResourcesReady        = false;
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

	// Both GPU-driven indirect entry points are core on the Vulkan 1.3 baseline, so the cull pass is
	// always the authority for what is drawn.
	bIndirectSupported = InRHI.GetCapabilities().bMultiDrawIndirect
		&& InRHI.GetCapabilities().bDrawIndirectCount;
	// P2.1b: the Set 1 bindless albedo table only exists where descriptor indexing does (HighEnd).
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
			// Reverse-Z: `0` is the FARTHEST value, so an all-`0` pyramid never occludes anything and is
			// the only safe "no occluder armed" fallback (an all-near fallback would cull the whole scene).
			const std::byte FarPixel[4] = { std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0xFF } };
			(void)InRHI.UploadTexture(HzbFallback, std::span<const std::byte>(FarPixel, 4));
		}
	}

	// The hierarchy gate's DISARMED bound: a 1x1 `R32_UInt` texel holding `1` ("every instance is a
	// candidate"). The cull pipeline always declares the sampled slot, and an unbound descriptor is a
	// validation error even when the shader skips the fetch -- exactly like `HzbFallback` above.
	if (!BvhMaskFallback.IsValid())
	{
		FRHITextureDesc MaskDesc{};
		MaskDesc.Width     = 1;
		MaskDesc.Height    = 1;
		MaskDesc.MipLevels = 1;
		MaskDesc.Format    = ERHIFormat::R32_UInt;
		// `TransferDst` is what `IRHI::UploadTexture` needs for the one-shot all-ones upload below.
		MaskDesc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled
			| ERHITextureUsage::TransferDst;
		MaskDesc.DebugName = "GPUDriven.BvhMaskFallback";
		BvhMaskFallback = InRHI.CreateTexture(MaskDesc);
		if (BvhMaskFallback.IsValid())
		{
			const std::byte AllVisible[4] = { std::byte{ 1 }, std::byte{ 0 }, std::byte{ 0 }, std::byte{ 0 } };
			(void)InRHI.UploadTexture(BvhMaskFallback, std::span<const std::byte>(AllVisible, 4));
		}
	}

	// One instance buffer per ring slot: a slot's buffer is written while a previous frame that used the
	// SAME slot has already been fenced (the renderer's admission task).
	const std::size_t FramesInFlight = (std::max)(std::size_t{ 1 }, Render->GetFramesInFlight());	SlotCount = (std::min)(FramesInFlight, KMaxSlots);
	if (!CreateSlotBuffers(SlotCount))
	{
		return false;
	}

	// The Visibility-Buffer RESOLVE blocks: one 176 B persistently mapped UBO per (view, slot), exactly like
	// the cull view block. They are created here (a frame boundary) so no pass ever allocates a buffer.
	for (std::uint32_t ViewIndex = 0; ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
	{
		for (std::size_t SlotIndex = 0; SlotIndex < SlotCount; ++SlotIndex)
		{
			if (VisResolveBuffers[ViewIndex][SlotIndex].IsValid())
			{
				continue;
			}
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = KVisResolveViewBytes;
			Desc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "GPUDriven.VisResolveView";
			VisResolveBuffers[ViewIndex][SlotIndex] = InRHI.CreateBuffer(Desc);
			if (!VisResolveBuffers[ViewIndex][SlotIndex].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "resolve view buffer creation failed (view={} slot={})",
					ViewIndex, SlotIndex);
				return false;
			}
		}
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
			//
			// NM-12: the block is `KGPUDrivenCountWordCount` words now -- the four bucket windows, the
			// shared deferred counter AND the two appended overflow slots. Every PRE-EXISTING index is
			// unchanged, which is what keeps `DrawIndexedIndirectCount`'s per-bucket offsets valid.
			CountBuffers[0][Slot] = RHI->CreateBuffer(MakeCountBufferDesc());
			if (!CountBuffers[0][Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "draw counter creation failed (slot={})", Slot);
				ReleaseSlotBuffers();
				return false;
			}
		}
		// The host-visible mirror the cull copies the block into (NM-12's non-blocking drain). Created with
		// the block itself so a view can never record a counter it has no readable copy of.
		if (!EnsureCountDrain(0u, Slot))
		{
			ReleaseSlotBuffers();
			return false;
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
	for (auto& ViewSlots : CountDrainBuffers)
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
	for (FCountDrainPending& Pending : CountDrains)
	{
		Pending = FCountDrainPending{};
	}
}

void FGPUDrivenModule::ReleaseGpuResources(IRHI& InRHI)
{
	// W2B.4f: the decal pass owns ONE storage buffer, the bindless Set 1 slots it claimed and its PSO cache.
	// Releasing them here is what keeps a world load / unload cycle at ZERO leaked GPU handles -- the same
	// contract every other mechanism of this plugin satisfies.
	ReleaseDecalResources(InRHI);
	// W3-R3: the VoxelSDF DFAO fallback 3D image (created lazily the first frame the channel armed). It is
	// the ONLY GPU object the two indirect-radiance channels own -- the probes and the cascade metadata ride
	// the environment block's bytes -- so releasing it here is the whole "0 leaked handles" story for them.
	if (SdfFallbackTexture.IsValid())
	{
		InRHI.DestroyTexture(SdfFallbackTexture);
		SdfFallbackTexture = {};
	}
	ReflectionProbes.clear();
	IndirectRadianceStats = FGPUDrivenIndirectRadianceStats{};
	bReflectionProbeLogged = false;
	bVoxelSdfAoLogged      = false;
	bVoxelSdfAoWarned      = false;
	bReflectionProbeArmLogged = false;
	bVoxelSdfAoActive      = false;
	for (FRHIBufferHandle* Buffer : { &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer })
	{
		if (Buffer->IsValid())
		{
			InRHI.DestroyBuffer(*Buffer);
		}
		*Buffer = {};
	}
	// The AUXILIARY SLOTS: destroyed only when they were ever created, and the flags reset so a later
	// `Initialize` starts from the documented zero-byte lazy state instead of believing the (now destroyed)
	// slot buffer still exists.
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotBuffers[Slot].IsValid())
		{
			InRHI.DestroyBuffer(AuxSlotBuffers[Slot]);
		}
		AuxSlotBuffers[Slot] = {};
		AuxSlotActive[Slot]  = false;
	}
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
	// The cascade shadow block ring (created lazily the first frame a view published a shadow atlas).
	for (auto& ViewBuffers : ShadowBuffers)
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
	// The stage-3 physical environment ring (created lazily the first frame a view asked for linear output).
	for (auto& ViewBuffers : EnvironmentBuffers)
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
	// NM-12: the host-visible counter mirrors die with the counter blocks they shadow.
	for (auto& ViewSlots : CountDrainBuffers)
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
	for (FCountDrainPending& Pending : CountDrains)
	{
		Pending = FCountDrainPending{};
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
	for (std::vector<FVec4>& Mirror : PoolAuxSlots)
	{
		Mirror.clear();
	}
	PoolIndices.clear();
	Ranges.clear();

	// -- The Visibility Buffer + the streaming page pool (P3.5) -------------------------------
	for (FRHITextureHandle& Texture : VisBufferTextures)
	{
		if (Texture.IsValid())
		{
			InRHI.DestroyTexture(Texture);
		}
		Texture = {};
	}
	VisBufferWidths  = {};
	VisBufferHeights = {};
	LastResolveRangeCounts = {};
	if (VisVertexBuffer.IsValid())
	{
		InRHI.DestroyBuffer(VisVertexBuffer);
	}
	VisVertexBuffer   = {};
	VisVertexCapacity = 0;
	if (IdentityIndexBuffer.IsValid())
	{
		InRHI.DestroyBuffer(IdentityIndexBuffer);
	}
	IdentityIndexBuffer   = {};
	IdentityIndexCapacity = 0;
	VisBufferPipelines.clear();
	VisResolvePipelines.clear();
	VisBufferVertexSpirv.clear();
	VisBufferFragmentSpirv.clear();
	VisResolveVertexSpirv.clear();
	VisResolveFragmentSpirv.clear();

	// -- 1B: the TLAS mirrors, the per-view masks and the traversal PSO ----------------------
	// Released BEFORE the per-slot / per-view tables below, so the `SpatialAccel` service is still asked
	// for the teardown of the two buffers it created (its byte ledger stays consistent).
	ReleaseBvhResources(InRHI);
	for (auto& ViewSlots : VisResolveBuffers)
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
	for (FRHIBufferHandle& Buffer : StreamingFeedbackBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	StreamingFeedbackCapacityBytes = 0;
	StreamingFeedbackPipeline      = {};
	StreamingFeedbackSpirv.clear();
	StreamingAssets.clear();
	StreamingPoolUsedBytes = 0;
	StreamingBytesRead     = 0;
	StreamingStats         = FGPUDrivenStreamingStats{};
	StreamingStats.PoolBudgetBytes = StreamingPoolBudgetBytes;

	InstanceTable.clear();
	VertexCapacity = 0;
	IndexCapacity  = 0;

	// -- W3-4 / Stage 3: EVERY buffer the four GPU passes own ----------------------------------------
	//
	// The pipelines are NOT destroyed here on purpose: `IRenderService::GetOrCreateComputePipeline` /
	// `GetOrCreateGraphicsPipeline` hand out handles the RENDERER owns (it releases them in its own
	// `Shutdown`), so this only drops the local handle. Every buffer below is this plugin's own, and each one
	// is a real `DestroyBuffer` that the leak reclaimer counts -- which is what makes "0 leaked handles after
	// Shutdown" a measurement instead of a claim.
	if (HierarchyNodeBuffer.IsValid())
	{
		InRHI.DestroyBuffer(HierarchyNodeBuffer);
	}
	HierarchyNodeBuffer = {};
	HierarchyNodeCapacityBytes = 0;
	HierarchyNodeCount = 0;
	HierarchyAssetCount = 0;
	for (FHierarchyAsset& Asset : HierarchyAssets)
	{
		Asset.Nodes.clear();
		Asset.Nodes.shrink_to_fit();
		Asset.bLive = false;
		Asset.FirstNode = 0;
		Asset.RootCount = 0;
		Asset.ClusterCount = 0;
		Asset.FirstRangeId = KGPUDrivenInvalidMeshId;
	}
	HierarchyCullPipeline = {};
	HierarchyCullSpirv.clear();
	bHierarchyPassRecorded = false;
	HierarchyDispatchThreads = 0u;

	ReleaseNanoObjectResources(InRHI);

	ReleaseVisBuffer64(InRHI);
	SwRasterPipeline = {};
	SwRasterSpirv.clear();
	EmitDepthPipelines.clear();
	EmitDepthVertexSpirv.clear();
	EmitDepthFragmentSpirv.clear();

	for (FRHIBufferHandle& Buffer : MaterialBinBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : MaterialTileBinBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	MaterialBinCapacityBytes = 0;
	MaterialTileBinCapacityBytes = 0;
	MaterialBinning = FGPUDrivenMaterialBinningStats{};
	bMaterialBinsPending = false;
	MaterialBinEpoch = 0;
	MaterialClassifyPipeline = {};
	MaterialClassifySpirv.clear();
	ThinNormalPipelines.clear();
	ThinNormalVertexSpirv.clear();
	ThinNormalFragmentSpirv.clear();

	for (FRHIBufferHandle& Buffer : ClusteredLightBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : ClusteredLightBlockBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	for (FRHIBufferHandle& Buffer : ClusteredLightCounterBuffers)
	{
		if (Buffer.IsValid())
		{
			InRHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	if (ClusteredLightGridBuffer.IsValid())
	{
		InRHI.DestroyBuffer(ClusteredLightGridBuffer);
	}
	ClusteredLightGridBuffer = {};
	ClusteredLightCapacityBytes = 0;
	ClusteredLightCount = 0;
	// The shading-side grid window dies with the buffer: `ClusteredLightGridNear == 0` is the fallback trigger.
	ClusteredLightGridNear = 0.0f;
	ClusteredLightGridFar  = 0.0f;
	ClusteredLightMirror.clear();
	ClusteredLightMirror.shrink_to_fit();
	ClusteredLightStats = FClusteredLightGridStats{};
	bClusteredLightStatsPending = false;
	ClusteredLightStatsEpoch = 0;
	bClusteredLightPassRecorded = false;
	ClusteredLightCullPipeline = {};
	ClusteredLightCullSpirv.clear();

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
	std::array<FRHIBufferHandle, KGPUDrivenMaxAuxSlots> NewAuxSlots{};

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
	// The AUXILIARY SLOTS keep their lazy contract across a grow: a pool that never enabled them still
	// creates nothing here (and P1.2's exact byte count stays untouched). Once enabled, the new buffers are
	// re-filled by the whole-pool upload the growth path performs immediately after this function.
	static constexpr const char* KSlotDebugNames[KGPUDrivenMaxAuxSlots] = {
		"GPUDriven.PoolAuxSlot0",
		"GPUDriven.PoolAuxSlot1",
		"GPUDriven.PoolAuxSlot2",
		"GPUDriven.PoolAuxSlot3",
	};
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (!AuxSlotActive[Slot])
		{
			continue;
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(NewVertexCapacity) * sizeof(FVec4);
		Desc.Usage     = ERHIBufferUsage::Vertex | ERHIBufferUsage::TransferDst
			| ERHIBufferUsage::Storage;
		Desc.DebugName = KSlotDebugNames[Slot];
		NewAuxSlots[Slot] = RHI->CreateBuffer(Desc);
	}

	bool bSlotBuffersReady = true;
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotActive[Slot] && !NewAuxSlots[Slot].IsValid())
		{
			bSlotBuffersReady = false;
		}
	}
	if (!NewPosition.IsValid() || !NewNormal.IsValid() || !NewUV.IsValid() || !NewIndex.IsValid()
		|| !bSlotBuffersReady)
	{
		MAHO_LOG_ERROR("GPUDriven", "pool growth failed: {} vertices / {} indices", NewVertexCapacity,
			NewIndexCapacity);
		for (FRHIBufferHandle* Buffer : { &NewPosition, &NewNormal, &NewUV, &NewIndex })
		{
			if (Buffer->IsValid())
			{
				RHI->DestroyBuffer(*Buffer);
			}
		}
		for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
		{
			if (NewAuxSlots[Slot].IsValid())
			{
				RHI->DestroyBuffer(NewAuxSlots[Slot]);
			}
		}
		return false;
	}

	for (FRHIBufferHandle* Buffer : { &PositionBuffer, &NormalBuffer, &UVBuffer, &IndexBuffer })
	{
		if (Buffer->IsValid())
		{
			RHI->DestroyBuffer(*Buffer);
		}
	}
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotBuffers[Slot].IsValid())
		{
			RHI->DestroyBuffer(AuxSlotBuffers[Slot]);
		}
	}
	PositionBuffer = NewPosition;
	NormalBuffer   = NewNormal;
	UVBuffer       = NewUV;
	IndexBuffer    = NewIndex;
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		AuxSlotBuffers[Slot] = NewAuxSlots[Slot];
	}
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
	// A grown auxiliary slot must be neutral (not value-initialised garbage) for every vertex that was
	// already resident: the growth path re-uploads the whole stream right after this function.
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotActive[Slot])
		{
			PoolAuxSlots[Slot].resize(VertexCapacity, GetGpuDrivenAuxSlotDefault(Slot));
		}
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
	// Only an ENABLED auxiliary slot is pushed: an empty `PoolAuxSlots[i]` (the lazy default) uploads
	// nothing at all, so enabling a slot later never re-charges a pool that does not use it.
	for (std::uint32_t Slot = 0u; bUploaded && Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotActive[Slot])
		{
			bUploaded = Upload(AuxSlotBuffers[Slot], PoolAuxSlots[Slot]);
		}
	}
	if (!bUploaded)
	{
		MAHO_LOG_ERROR("GPUDriven", "pool upload failed ({} vertices / {} indices)",
			PoolPositions.size(), PoolIndices.size());
		return false;
	}
	// The combined visibility stream is a derived view of the three quantized streams: a whole-pool upload
	// (growth) rebuilds it too, so the resolve can never read a stale vertex.
	if (VisVertexBuffer.IsValid() && VisVertexCapacity >= VertexCapacity && VertexCapacity > 0u)
	{
		std::vector<FGPUDrivenVisVertex> Packed(VertexCapacity);
		for (std::size_t Index = 0; Index < VertexCapacity; ++Index)
		{
			Packed[Index].Position = Index < PoolPositions.size() ? PoolPositions[Index]
																  : FGPUDrivenQuantizedPosition{};
			Packed[Index].Normal   = Index < PoolNormals.size() ? PoolNormals[Index]
																: FGPUDrivenQuantizedNormal{};
			Packed[Index].UV0      = Index < PoolUV0.size() ? PoolUV0[Index] : 0u;
		}
		if (!RHI->UploadBuffer(VisVertexBuffer,
				std::as_bytes(std::span<const FGPUDrivenVisVertex>(Packed.data(), Packed.size()))))
		{
			return false;
		}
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

	// A window of an ENABLED auxiliary slot is always written -- with the mesh's own values when it carried
	// the stream, and with the slot's neutral default when it did not. Skipping the second case would leave
	// the newly allocated window holding whatever the previous mesh left there.
	for (std::uint32_t Slot = 0u; bUploaded && Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotActive[Slot] && PoolAuxSlots[Slot].size() >= VertexOffset + VertexCount)
		{
			bUploaded = UploadWindow(AuxSlotBuffers[Slot], PoolAuxSlots[Slot], VertexOffset, VertexCount);
		}
	}
	// The COMBINED stream the visibility resolve reads is kept in sync by the same window: it is the one
	// extra 16 B copy per vertex, paid only when a view actually uses the visibility mode.
	if (bUploaded && VisVertexBuffer.IsValid() && PoolPositions.size() >= VertexOffset + VertexCount)
	{
		std::vector<FGPUDrivenVisVertex> Packed(VertexCount);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			const std::size_t Source = VertexOffset + Index;
			Packed[Index].Position = PoolPositions[Source];
			Packed[Index].Normal   = PoolNormals[Source];
			Packed[Index].UV0      = PoolUV0[Source];
		}
		bUploaded = RHI->UploadBuffer(VisVertexBuffer,
			std::as_bytes(std::span<const FGPUDrivenVisVertex>(Packed.data(), Packed.size())),
			static_cast<std::uint64_t>(VertexOffset) * KVisVertexBytes);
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

// ---- The GENERIC auxiliary slot layer (`AuxSlot0..3`), lazily materialized ----------------------

bool FGPUDrivenModule::EnableAuxSlots(std::uint32_t SlotMask)
{
	if (RHI == nullptr)
	{
		return false;
	}
	// Only the slots the vertex interface can really bind are eligible: a buffer nothing ever binds would
	// be pure VRAM waste AND would make "this mesh carries AuxSlot{i}" mean something it does not.
	std::uint32_t Needed = 0u;
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if ((SlotMask & (1u << Slot)) != 0u && !AuxSlotActive[Slot])
		{
			Needed |= (1u << Slot);
		}
	}
	Needed = GetGpuDrivenBindableAuxSlotMask(Needed);
	if (Needed == 0u)
	{
		return true;
	}
	// The caller has already acquired its window, so the pool (and therefore the stream length every live
	// vertex needs a default for) exists by now. A zero capacity here means the call came out of order.
	if (VertexCapacity == 0)
	{
		MAHO_LOG_ERROR("GPUDriven", "an auxiliary slot was requested before the pool had a capacity");
		return false;
	}

	// Every slot is ONE `Float4` stream (16 B/vertex) with that slot's NEUTRAL default
	// (`GetGpuDrivenAuxSlotDefault`: `{1,0,0,1}` for the tangent slot, `{1,1,1,1}` for the colour slot, zero
	// for the two channels whose neutral value is not knowable). Back-filling every RESIDENT vertex is what
	// makes "enable the slot" invisible to a mesh registered before it existed.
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

	// The debug names are per slot (a validation-layer message must name WHICH stream it is), and they are
	// a compile-time table so no `std::string` is built on a registration path.
	static constexpr const char* KSlotDebugNames[KGPUDrivenMaxAuxSlots] = {
		"GPUDriven.PoolAuxSlot0",
		"GPUDriven.PoolAuxSlot1",
		"GPUDriven.PoolAuxSlot2",
		"GPUDriven.PoolAuxSlot3",
	};
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if ((Needed & (1u << Slot)) == 0u)
		{
			continue;
		}
		const std::uint32_t Index = Slot;
		if (!Enable(KSlotDebugNames[Index], PoolAuxSlots[Index], AuxSlotBuffers[Index],
				AuxSlotActive[Index], GetGpuDrivenAuxSlotDefault(Index)))
		{
			return false;
		}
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
	// NM-01: this used to be the THIRD verbatim copy of the Cluster-LOD arithmetic (the two cull kernels
	// carried the other two), which is exactly how the two-denominator bug survived three audits. It now
	// delegates to the header-only oracle `Maho::EvaluateClusterLodCutSingleDenom`, which is the same
	// single-denominator predicate the GLSL snippet `KClusterLodCutGlsl` evaluates -- so there is ONE
	// implementation per side and no drift to police.
	FGPUDrivenClusterLodCutInput Input{};
	Input.SelfError              = Range.Min.W;
	Input.ParentError            = Range.Extent.W;
	Input.SharedBounds           = Range.ParentBounds; // the DAG-component sphere (the ONE denominator)
	Input.LocalBounds            = Range.LocalBounds;  // the root / missing-bounds fallback
	Input.Model                  = Instance.Model;
	Input.ViewProj               = View.ViewProj;
	Input.CameraPos              = FVec3{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z };
	Input.Threshold              = View.CameraPos.W;
	Input.bCluster               = (Range.Flags & KMeshRangeFlagCluster) != 0u;
	Input.bHasUnresidentChildren = (Range.Flags & KMeshRangeFlagHasUnresidentChildren) != 0u;
	return EvaluateClusterLodCutSingleDenom(Input).bDraw;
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

	// ── the QUANTIZATION VOLUME ──────────────────────────────────────────────────────────────────
	//
	// Resolved BEFORE any pool window is taken, so a descriptor whose declaration is false (a box that
	// does not contain its own stream) leaves the allocators exactly as it found them.
	//
	// The derived path is UNCHANGED (byte for byte): no explicit bounds means "the AABB of `Positions`",
	// which is what every pre-existing caller -- a cooked level mesh, a cluster window, the fallback cube
	// -- relies on. The explicit path is the DYNAMIC-mesh contract: the volume covers the poses the mesh
	// will hold, not only the ones it registers with (see `FGPUDrivenMeshDesc::bHasExplicitBounds`).
	FVec3 MeshMin{};
	FVec3 MeshExtent{};
	if (Desc.bHasExplicitBounds)
	{
		if (!ResolveExplicitBounds(Desc, MeshMin, MeshExtent))
		{
			return KGPUDrivenInvalidMeshId;
		}
	}
	else
	{
		ComputeExtent(Desc.Positions, MeshMin, MeshExtent);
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
	// The AUXILIARY SLOTS are enabled FIRST (they resize their mirrors to the pool's capacity and back-fill
	// every resident vertex with that slot's neutral default), so the per-vertex writes below can address
	// `VertexBase + Index` in every mirror without a second resize. `ResolveGpuDrivenAuxSlots` is the ONE
	// place the legacy `Tangents` / `Colors` views are promoted onto `AuxSlot0` / `AuxSlot2`.
	const std::array<std::span<const FVec4>, KGPUDrivenMaxAuxSlots> AuxStreams =
		ResolveGpuDrivenAuxSlots(Desc);
	const std::uint32_t AuxMask = GetGpuDrivenAuxSlotMask(Desc);
	if (!EnableAuxSlots(AuxMask))
	{
		VertexAllocator.Free(VertexBase, VertexCount);
		IndexAllocator.Free(FirstIndex, IndexCount);
		return KGPUDrivenInvalidMeshId;
	}
	PoolPositions.resize(VertexCapacity);
	PoolNormals.resize(VertexCapacity);
	PoolUV0.resize(VertexCapacity);
	PoolIndices.resize(IndexCapacity);
	// Quantize into the pool: positions into the mesh's OWN quantization volume (UNORM16), normals into
	// octahedral (SNORM16), UVs into UNORM16 pairs. The range carries `(Min, Extent)` so the vertex stage
	// can decode. `MeshMin` / `MeshExtent` were resolved above, BEFORE anything was allocated.
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		PoolPositions[VertexBase + Index] = QuantizePosition(Desc.Positions[Index], MeshMin, MeshExtent);
		PoolNormals[VertexBase + Index]   = EncodeOctahedralNormal(Desc.Normals[Index]);
		PoolUV0[VertexBase + Index]       = PackUV(Desc.UV0[Index]);
		// ONE loop for the slot layer: a slot this mesh does not carry gets the slot's neutral default so
		// the window never inherits the previous mesh's bytes.
		for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
		{
			if (!AuxSlotActive[Slot])
			{
				continue;
			}
			PoolAuxSlots[Slot][VertexBase + Index] = AuxStreams[Slot].empty()
				? GetGpuDrivenAuxSlotDefault(Slot)
				: AuxStreams[Slot][Index];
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
	// W3-4: a whole-mesh range has no cone, and `NanoUnpackNormalCone(0)` would decode a USABLE cone that
	// happens to point down -X. `Cutoff == +1` is the documented "unusable" encoding (the cull then never
	// rejects on it), so the byte is pinned here instead of leaving the zero default to mean "point at -X".
	Range.PackedNormalCone   = 0xFF000000u;
	Range.MaterialInstanceId = 0u;
	Range.VertexFactoryType  = static_cast<std::uint32_t>(EGPUDrivenVertexFactoryRoute::LocalMesh);
	Range.CustomFlags        = 0u;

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

// ── B2b-1: the DYNAMIC mesh window ───────────────────────────────────────────────────────────────
//
// The producer of a skinned mesh (CPU LBS today, a compute pass later) needs exactly this and nothing
// else: rewrite ONE registered mesh's vertex window, in the quantization volume that mesh was registered
// with, without touching the range table, the index stream, the UV stream or any other mesh.
//
// The order below is the whole failure contract: EVERY input is validated first, and only then is a
// single byte written. A refused call therefore cannot leave a half-updated window (half of the vertices
// deformed, half still in the bind pose) on screen -- which would be worse than refusing outright,
// because it looks like a skinning bug rather than a rejected call.
bool FGPUDrivenModule::UpdateMeshVertices(std::uint32_t MeshId, std::span<const FVec3> Positions,
	std::span<const FVec3> Normals)
{
	if (!bResourcesReady || RHI == nullptr)
	{
		return false;
	}
	// A released id, an id that never existed and `KGPUDrivenInvalidMeshId` all land here: the range table
	// is the only authority on "is this id live", and it never hands out a slot that another mesh owns.
	if (MeshId >= Ranges.size() || MeshId >= RangeLive.size() || MeshId >= RangeVertexCount.size()
		|| !RangeLive[MeshId])
	{
		return false;
	}
	const FGPUDrivenMeshRangeGpu& Range = Ranges[MeshId];
	// A NanoMesh CLUSTER range (and every streaming PAGE range) owns no window of its own: its vertices
	// belong to the asset's shared window, which this call has no business rewriting for one cluster.
	const std::size_t VertexCount = static_cast<std::size_t>(RangeVertexCount[MeshId]);
	const std::size_t VertexBase  = static_cast<std::size_t>(Range.VertexBase);
	if (VertexCount == 0u || Positions.size() != VertexCount || Normals.size() != VertexCount)
	{
		return false;
	}
	// The window must still be inside the CPU mirror. The allocator guarantees it; the check is here so a
	// corrupted range record is a refusal instead of an out-of-bounds write into the pool.
	if (VertexBase + VertexCount > PoolPositions.size() || VertexBase + VertexCount > PoolNormals.size())
	{
		return false;
	}

	// Non-finite input would quantize to a valid-looking 0 (the codec clamps into `[0, 1]`), i.e. the mesh
	// would silently collapse onto its own AABB corner instead of reporting the bug. Refuse it.
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		const FVec3& Position = Positions[Index];
		const FVec3& Normal   = Normals[Index];
		if (!std::isfinite(Position.X) || !std::isfinite(Position.Y) || !std::isfinite(Position.Z)
			|| !std::isfinite(Normal.X) || !std::isfinite(Normal.Y) || !std::isfinite(Normal.Z))
		{
			return false;
		}
	}

	// The FROZEN quantization volume: `Min.xyz` / `Extent.xyz` are the box `RegisterMesh` computed and the
	// vertex stage decodes with. Re-deriving it from the NEW positions would move the decoder's frame out
	// from under the geometry -- the whole point of freezing it at registration is that a deforming mesh
	// keeps a stable decode frame (and a caller that deforms outside the box is told to register a box that
	// covers the deformation, e.g. a character's skeleton-reach AABB).
	const FVec3 MeshMin{ Range.Min.X, Range.Min.Y, Range.Min.Z };
	const FVec3 MeshExtent{ Range.Extent.X, Range.Extent.Y, Range.Extent.Z };

	// From here on nothing can fail before the upload: write the CPU mirror with the SAME codec the
	// registration used, then push ONLY this window.
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		PoolPositions[VertexBase + Index] = QuantizePosition(Positions[Index], MeshMin, MeshExtent);
		PoolNormals[VertexBase + Index]   = EncodeOctahedralNormal(Normals[Index]);
	}

	// ── ONLY the streams this call can have changed are pushed ────────────────────────────────────
	//
	// This used to call `UploadPoolWindow`, which re-uploads Position / Normal / UV / Index (+ Tangent /
	// Color) for the window -- but a skinned pose rewrites exactly TWO of those, and the other five are
	// the mesh's STATIC author data that `RegisterMesh` already uploaded once. On a `GpuOnly` buffer every
	// one of those redundant pushes is a `CopyThroughStaging` round trip that WAITS on a fence, so a
	// 4 000-vertex character paid 5-7 fence waits per frame to rewrite two streams.
	//
	// The quantized UV / index / tangent / colour streams are therefore left exactly as registered (that
	// IS their contract: `Min` / `Extent` are frozen here for the same reason), and only what this call
	// owns is written.
	const auto UploadStream = [this](FRHIBufferHandle Buffer, const auto& Array, std::size_t Offset,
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
	if (!UploadStream(PositionBuffer, PoolPositions, VertexBase, VertexCount)
		|| !UploadStream(NormalBuffer, PoolNormals, VertexBase, VertexCount))
	{
		return false;
	}
	// The COMBINED visibility vertex is a DERIVED view of position + normal + UV0, so a window that
	// rewrote the first two must rebuild it (`GPUDriven.VisResolve` fetches it by pool index and would
	// otherwise shade a six-month-old deformation). Its UV0 lanes come from the untouched `PoolUV0`.
	if (VisVertexBuffer.IsValid() && PoolUV0.size() >= VertexBase + VertexCount)
	{
		std::vector<FGPUDrivenVisVertex> Packed(VertexCount);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			const std::size_t Source = VertexBase + Index;
			Packed[Index].Position = PoolPositions[Source];
			Packed[Index].Normal   = PoolNormals[Source];
			Packed[Index].UV0      = PoolUV0[Source];
		}
		if (!RHI->UploadBuffer(VisVertexBuffer,
				std::as_bytes(std::span<const FGPUDrivenVisVertex>(Packed.data(), Packed.size())),
				static_cast<std::uint64_t>(VertexBase) * KVisVertexBytes))
		{
			return false;
		}
		UploadedBytesTotal += static_cast<std::uint64_t>(VertexCount) * KVisVertexBytes;
	}

	// Monotone observable of "a dynamic mesh really was rewritten in place" (see the field's doc): it is
	// bumped ONLY on success, so a refused call leaves both the window and the counter untouched.
	++LastStats.MeshVertexUpdates;
	return true;
}

// ── B2b / W4: the ZERO-BLOCKING GPU skinning write channel ───────────────────────────────────────
//
// The counterpart of `UpdateMeshVertices` for a producer whose vertices are ALREADY on the GPU (a
// compute skinner). It performs NO upload, NO readback and NO synchronisation: it validates the request
// and appends it to this frame's queue. Everything else -- the quantization, the window write and the
// barriers -- happens inside `GPUDriven.PackSkinnedPool`, whose pass is recorded after the `Prepare`
// stage hooks (i.e. after the producer's own dispatch was recorded) and chained in front of every view's
// cull.
//
// The validation is the whole failure contract, so it runs over EVERY input before a single entry is
// queued: a refused call leaves the queue and the range exactly as it was.
bool FGPUDrivenModule::EnqueueSkinnedPoolPack(std::uint32_t MeshId,
	FRHIBufferHandle SkinnedVertexBuffer, std::uint32_t VertexCount)
{
	if (!bResourcesReady || RHI == nullptr)
	{
		return false;
	}
	// The range table is the only authority on "is this id live": a released id, an id that never
	// existed, `KGPUDrivenInvalidMeshId` and a NanoMesh cluster range (which owns no window of its own,
	// so its `RangeVertexCount` is 0) all land here.
	if (MeshId >= Ranges.size() || MeshId >= RangeLive.size() || MeshId >= RangeVertexCount.size()
		|| !RangeLive[MeshId])
	{
		return false;
	}
	if (!SkinnedVertexBuffer.IsValid() || VertexCount == 0u)
	{
		return false;
	}
	// The producer's stream must describe EXACTLY the window: a shorter one would leave the tail of the
	// mesh in its previous pose, a longer one would write past the window into another mesh's vertices.
	if (RangeVertexCount[MeshId] != VertexCount)
	{
		return false;
	}

	const FGPUDrivenMeshRangeGpu& Range = Ranges[MeshId];
	FPendingSkinnedPack Pack;
	Pack.MeshId              = MeshId;
	Pack.SkinnedVertexBuffer = SkinnedVertexBuffer;
	Pack.VertexCount         = VertexCount;
	Pack.VertexBase          = Range.VertexBase;
	// The FROZEN quantization volume, captured HERE (not re-read at dispatch time): the pass body then
	// depends on no live range, so a range released between the enqueue and the dispatch can never
	// redirect this write onto a recycled window.
	Pack.Min    = FVec4{ Range.Min.X, Range.Min.Y, Range.Min.Z, 0.0f };
	Pack.Extent = FVec4{ Range.Extent.X, Range.Extent.Y, Range.Extent.Z, 0.0f };
	Pack.Flags  = 0u;
	// The two OPTIONAL streams the pool carries are refreshed in the same dispatch when they exist. The
	// buffers are the pool's own, so this reads the same state `UploadPoolWindow` writes.
	if (AuxSlotActive[0] && AuxSlotBuffers[0].IsValid())
	{
		Pack.Flags |= KPackSkinnedPoolFlagTangent;
	}
	if (VisVertexBuffer.IsValid() && PoolUV0.size() >= static_cast<std::size_t>(Range.VertexBase)
			+ static_cast<std::size_t>(VertexCount))
	{
		Pack.Flags |= KPackSkinnedPoolFlagVisVertex;
	}

	PendingSkinnedPacks.push_back(Pack);
	// NO counter bump here: "packed" is counted by the pass that really records the dispatch, so the
	// observable means "a window was rewritten this frame", never "a call was made".
	return true;
}

void FGPUDrivenModule::ClearMeshes()
{
	// The streaming assets own ONE WINDOW PER PAGE, so they go FIRST: rewinding the allocators while a page
	// still believes it is resident would hand its window to the next registration and leak the rest.
	for (FStreamingAsset& Asset : StreamingAssets)
	{
		if (Asset.bLive)
		{
			for (FStreamingPage& Page : Asset.Pages)
			{
				if (!Page.bResident)
				{
					continue;
				}
				VertexAllocator.Free(Page.VertexBase, Page.VertexCount);
				IndexAllocator.Free(Page.IndexBase, Page.IndexCount);
				Page.bResident = false;
			}
			Asset.Meta.Clear();
			Asset.Pages.clear();
			Asset.VirtualPath.clear();
			Asset.bLive = false;
		}
	}
	StreamingPoolUsedBytes = 0;
	RefreshStreamingStats();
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
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (AuxSlotActive[Slot])
		{
			PoolAuxSlots[Slot].assign(VertexCapacity, GetGpuDrivenAuxSlotDefault(Slot));
		}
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
	if (!EnableAuxSlots((bHasTangents ? (1u << 0u) : 0u) | (bHasColors ? (1u << 2u) : 0u)))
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
		if (AuxSlotActive[0])
		{
			if (bHasTangents)
			{
				const float* const Source = TangentStream->Data.data() + Index * 4u;
				PoolAuxSlots[0][VertexBase + Index] = FVec4{ Source[0], Source[1], Source[2], Source[3] };
			}
			else
			{
				PoolAuxSlots[0][VertexBase + Index] = GetGpuDrivenAuxSlotDefault(0u);
			}
		}
		if (AuxSlotActive[2])
		{
			if (bHasColors)
			{
				const float* const Source = ColorStream->Data.data() + Index * 4u;
				PoolAuxSlots[2][VertexBase + Index] = FVec4{ Source[0], Source[1], Source[2], Source[3] };
			}
			else
			{
				PoolAuxSlots[2][VertexBase + Index] = GetGpuDrivenAuxSlotDefault(2u);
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
	// NM-01: ONE sphere for every cluster of this asset --the single projection denominator of the cut.
	// It overwrites the builder's per-group `ParentBounds` on purpose (see `MakeSharedLodBounds`); the
	// per-cluster `LocalBounds` is untouched because the instance cull bound still needs it.
	const FVec4 SharedLodBounds = MakeSharedLodBounds(MeshMin, MeshExtent);

	// -- W3-4 / NM-02: publish the asset's 4-wide NODE TABLE into the resident node pool -------------
	//
	// The slot index (+1) travels in every cluster range's `CustomFlags`, which is the ONE word the cull reads
	// to decide whether the candidate mask applies to a range. An asset WITHOUT a node table gets `0` and is
	// culled exactly as before -- so "the switch is on but this asset is flat" changes nothing at all, which is
	// the compatibility contract of the whole node layer.
	std::uint32_t HierarchySlot = KGPUDrivenInvalidMeshId;
	if (Asset.HasHierarchy())
	{
		HierarchySlot = AcquireHierarchyAssetSlot(Asset.HierarchyNodes, Asset.HierarchyRootCount,
			ClusterCount, FirstRangeId);
		if (HierarchySlot == KGPUDrivenInvalidMeshId)
		{
			MAHO_LOG_WARN("GPUDriven",
				"RegisterNanoMesh: no free node-table slot for the asset's {} node(s); its clusters keep the "
				"flat cull path",
				Asset.HierarchyNodes.size());
		}
	}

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
		Range.ParentBounds = SharedLodBounds;
		// W3-4 (NM-10 / NM-16b): the material / normal-cone row. The cone is the builder's own 4-byte
		// packing -- copied, never re-derived -- so the GPU back-face test decodes exactly what the builder
		// measured. `0` (the default) decodes to an unusable cone, which keeps a hand-authored cluster that
		// never set one visible rather than culling it on an invented axis.
		Range.PackedNormalCone   = Cluster.PackedNormalCone;
		Range.MaterialInstanceId = 0u;
		Range.VertexFactoryType  = static_cast<std::uint32_t>(EGPUDrivenVertexFactoryRoute::GpuDrivenCluster);
		// NM-02: bits 0..7 = the node-table slot + 1 (`0` = no node table, the flat path).
		Range.CustomFlags = (HierarchySlot == KGPUDrivenInvalidMeshId) ? 0u : (HierarchySlot + 1u);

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
		// NM-02: the node table goes back too, so a failed registration never leaves a slot whose ranges
		// nobody references (the pool is rebuilt without it).
		if (HierarchySlot != KGPUDrivenInvalidMeshId)
		{
			ReleaseHierarchyAssetSlot(HierarchySlot);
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
	Allocation.HierarchySlot = HierarchySlot;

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

	// A STREAMING asset owns one window PER PAGE (not one shared window), so it is released here FIRST:
	// every resident page returns its window, every cluster range dies, and the CPU mirror is dropped.
	for (FStreamingAsset& Streaming : StreamingAssets)
	{
		if (!Streaming.bLive || Streaming.Handle.FirstRangeId != Handle.FirstRangeId)
		{
			continue;
		}
		for (FStreamingPage& Page : Streaming.Pages)
		{
			if (!Page.bResident)
			{
				continue;
			}
			VertexAllocator.Free(Page.VertexBase, Page.VertexCount);
			IndexAllocator.Free(Page.IndexBase, Page.IndexCount);
			Page.bResident = false;
			StreamingPoolUsedBytes = (StreamingPoolUsedBytes > Page.PoolBytes)
				? (StreamingPoolUsedBytes - Page.PoolBytes)
				: 0u;
		}
		for (std::uint32_t ClusterIndex = 0; ClusterIndex < Streaming.Handle.ClusterCount; ++ClusterIndex)
		{
			const std::size_t Slot = static_cast<std::size_t>(Streaming.Handle.FirstRangeId) + ClusterIndex;
			if (Slot < Ranges.size())
			{
				Ranges[Slot].IndexCount   = 0;
				Ranges[Slot].Flags        = 0;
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
		Streaming.Meta.Clear();
		Streaming.Pages.clear();
		Streaming.VirtualPath.clear();
		Streaming.bLive = false;
		// NM-02: the node table goes back to the pool (the descriptors of every other asset are renumbered by
		// the rebuild, so a stale slot index can never point at another asset's tree).
		if (Streaming.HierarchySlot != KGPUDrivenInvalidMeshId)
		{
			ReleaseHierarchyAssetSlot(Streaming.HierarchySlot);
			Streaming.HierarchySlot = KGPUDrivenInvalidMeshId;
		}
		(void)UploadMeshRanges();
		RefreshStreamingStats();
		LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
		MAHO_LOG_INFO("GPUDriven", "unregistered a STREAMING NanoMesh at ranges [{}, {})",
			Handle.FirstRangeId, Handle.FirstRangeId + Handle.ClusterCount);
		return true;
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
		// NM-02: and its node table, for the same reason (a released slot must never be reachable from a
		// range that a stale instance still names).
		if (Allocation.HierarchySlot != KGPUDrivenInvalidMeshId)
		{
			ReleaseHierarchyAssetSlot(Allocation.HierarchySlot);
			Allocation.HierarchySlot = KGPUDrivenInvalidMeshId;
		}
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
			// A range that was released (or never a cluster) contributes no instance. A NOT-RESIDENT page
			// still contributes one on purpose: its cluster is what the GPU feedback kernel requests, and
			// `AppendNanoMeshInstances` must publish exactly the instances the cull / feedback walk.
			if ((Range.Flags & KMeshRangeFlagNotResident) == 0u
				|| (Range.Flags & KMeshRangeFlagCluster) == 0u)
			{
				continue;
			}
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
	Record.NormalSlot = KInvalidBindlessIndex;
	Record.OrmSlot    = KInvalidBindlessIndex;
	// 3A-3 / F3: the emissive slot starts at the sentinel, so a caller that publishes no emissive map gets a
	// record whose APPENDED tail is byte-identical to the pre-F3 one (`Flags` bit 2 stays clear).
	Record.EmissiveExtra = FGPUDrivenMaterialExtra{};
	// Wave 2 / E3: the aux tail starts at its documented "no ramp / no binding" state, so a record whose
	// producer sets none of the new fields is byte-identical to the pre-E3 one.
	Record.AuxExtra      = FGPUDrivenMaterialAuxExtra{};
	Record.Flags      = 0;

	// 3A-2: the shading-model / blend-mode surface. Both ordinals are CLAMPED to the ABI's closed set,
	// so a manifest that names an unknown model degrades to the physical one instead of reading past
	// the fragment stage's `if` ladder (which would shade the surface with NO model at all).
	Record.ShadingModel = (static_cast<std::uint32_t>(Desc.ShadingModelType) < KGPUDrivenShadingModelCount)
		? static_cast<std::uint32_t>(Desc.ShadingModelType)
		: static_cast<std::uint32_t>(EGPUDrivenShadingModelType::DefaultLit);
	Record.BlendMode = (static_cast<std::uint32_t>(Desc.BlendModeType) < KGPUDrivenBlendModeCount)
		? static_cast<std::uint32_t>(Desc.BlendModeType)
		: static_cast<std::uint32_t>(EGPUDrivenBlendModeType::Opaque);
	Record.ShadowTintAndDirect = FVec4{ (std::max)(Desc.ShadowTint.X, 0.0f),
		(std::max)(Desc.ShadowTint.Y, 0.0f), (std::max)(Desc.ShadowTint.Z, 0.0f),
		(std::max)(Desc.DirectLightScale, 0.0f) };
	Record.SurfaceExtra = FVec4{ (Desc.UvTiling.X > 0.0f) ? Desc.UvTiling.X : 1.0f,
		(Desc.UvTiling.Y > 0.0f) ? Desc.UvTiling.Y : 1.0f,
		(std::min)((std::max)(Desc.ShadowDirectLightScale, 0.0f), 1.0f),
		(std::min)((std::max)(Desc.AlphaCutoff, 0.0f), 1.0f) };

	// P2.1b / 3A: each of the three surface maps goes into the Set 1 bindless table and the MATERIAL keeps the
	// exact `uint32` slot. A `Desktop` device without descriptor indexing simply has no table: the material
	// keeps its `BaseColor` + scalar roughness and carries the sentinels, which is exactly what the shader's
	// `slot != 0xFFFFFFFFu` tests handle -- so a texture-rich scene degrades to flat PBR instead of a crash.
	FMaterialBindlessSlots Slots{};
	if (bBindlessMaterials && RHI != nullptr)
	{
		const auto Claim = [this, &Desc](FRHITextureHandle Texture, const char* What) -> std::uint32_t
		{
			// `What` is consumed ONLY by the log line, which a Shipping build compiles out entirely: the
			// explicit `(void)` is what keeps `/W4` at zero warnings in that configuration.
			(void)What;
			if (!Texture.IsValid())
			{
				return KInvalidBindlessIndex;
			}
			const std::uint32_t Claimed = RHI->RegisterBindlessTexture(Texture, Desc.Sampler);
			if (Claimed == KInvalidBindlessIndex)
			{
				MAHO_LOG_WARN("GPUDriven", "material '{}' could not claim a bindless {} slot", Desc.DebugName,
					What);
			}
			return Claimed;
		};
		Slots.Albedo   = Claim(Desc.Albedo, "albedo");
		Slots.Normal   = Claim(Desc.NormalTexture, "normal");
		Slots.Orm      = Claim(Desc.OrmTexture, "orm");
		// 3A-3 / F3: the FOURTH map. The Set 1 table is `KMaxBindlessTextures == 4096` slots and the level
		// registers ~270 distinct surfaces, so four per material is ~1100 -- inside the table with room to
		// spare. A refused claim keeps the invalid sentinel and the material degrades to its factor.
		Slots.Emissive = Claim(Desc.EmissiveTexture, "emissive");
		// Wave 2 / E3: the FIFTH map -- the stylised toon RAMP LUT. It rides the same table for the same
		// reason (a ramp is a texture the look-dev pipeline baked, not a shader constant), and an unclaimed
		// slot keeps `KInvalidBindlessIndex`, which is exactly the shader's "no ramp" arm.
		Slots.Ramp     = Claim(Desc.RampTexture, "toon-ramp");
	}
	Record.AlbedoSlot = Slots.Albedo;
	Record.NormalSlot = Slots.Normal;
	Record.OrmSlot    = Slots.Orm;
	Record.EmissiveExtra.EmissiveSlot = Slots.Emissive;
	// 鈹€鈹€ Gap #1 / 1.3: the REAL engine-material binding 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// `.yzw` used to be three ignored reserved words. They now carry the `IMaterialService` identity of the
	// surface (`GetShadingBinId` / `GetInstanceIndex` + the handle's generation), so the GPU record itself
	// describes which engine material instance shades it -- no second CPU lookup, and no way for the two to
	// disagree at draw time.
	//
	// The clamp is deliberate: `ShadingBinId` is a 14-bit value in `Plugins/Rendering/Material`'s ABI, and a producer that
	// hands over a wider number would otherwise smuggle a foreign bit pattern into a field a shader may one day
	// mask. `MaterialInstanceIndex` / `Generation` are stored verbatim (they are opaque to this plugin).
	Record.EmissiveExtra.ShadingBinId = Desc.ShadingBinId & 0x3FFFu;
	Record.EmissiveExtra.MaterialInstanceIndex      = Desc.MaterialInstanceIndex;
	Record.EmissiveExtra.MaterialInstanceGeneration = Desc.MaterialInstanceGeneration;
	// The flag bits are what the SHADER tests before it touches a slot, so they are set only when a slot was
	// really claimed (never from the descriptor's intent).
	if (Slots.Normal != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagNormalMap;
	}
	if (Slots.Orm != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagOrmMap;
	}
	if (Slots.Emissive != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagEmissiveMap;
	}
	// 鈹€鈹€ Gap #1 / 1.2: the two POLICY bits. They carry NO slot, so they are taken from the DESCRIPTOR's
	//    intent rather than from a successful claim -- but only when the matching map really exists, so a
	//    caller that sets `bAlbedoSrgb` on a texture-less material cannot silence the (correct) `pow(2.2)`
	//    decode of the 1x1 white fallback.
	//
	//    The double-gamma this deletes is the single most visible "the imported level is washed out" defect:
	//    a `R8G8B8A8_SRGB` texture is decoded BY THE SAMPLER, so the fragment stage's `pow(rgb, 2.2)` would
	//    apply the curve a second time. A texture uploaded as `R8G8B8A8_UNorm` holds the same sRGB bytes and
	//    the shader MUST decode them, which is why the flag -- not the format -- decides: the fragment stage
	//    cannot know a format from a bindless slot index.
	if (Desc.bAlbedoSrgb && Slots.Albedo != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagAlbedoSrgb;
	}
	if (Desc.bEmissiveSrgb && Slots.Emissive != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagEmissiveSrgb;
	}
	// A two-sided material needs a NORMAL flip on its back faces (see `KMaterialFlagTwoSided`). The flag is
	// pure shading policy: the RASTER half (cull mode) belongs to the caller's pipeline, and a material that
	// never sets it keeps byte-identical shading.
	if (Desc.bTwoSided)
	{
		Record.Flags |= KMaterialFlagTwoSided;
	}
	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the TOON RAMP ────────────────────────────────
	//
	// Bit 6 is the whole "stop dyeing every surface with COLOR_0" fix: it is set exactly when the material
	// binds NO slot as its vertex tint, and the fragment stage then reads `vec3(1.0)` instead of the
	// interpolated vertex colour. It is taken from the DESCRIPTOR's intent (a binding is a statement about
	// slots, not a texture that can fail to upload), so an unbound tint is honoured even on a device with no
	// bindless table -- which is right: the multiply happens on the vertex varying, not in the table.
	if (IsGpuDrivenVertexTintUnbound(Desc.VertexTintSlot))
	{
		Record.Flags |= KMaterialFlagIgnoreVertexColor;
	}
	// The ramp slot + its sRGB transfer. `RampSlot` keeps the invalid sentinel when the claim failed (or no
	// texture was authored), which is exactly the shader's "keep the analytic `smoothstep` banding" arm; the
	// sRGB bit is therefore also gated on a LIVE slot, the same rule the albedo / emissive maps use.
	Record.AuxExtra.RampSlot = Slots.Ramp;
	if (Desc.bRampSrgb && Slots.Ramp != KInvalidBindlessIndex)
	{
		Record.Flags |= KMaterialFlagRampSrgb;
	}
	// The three slot bindings travel as ONE packed word so a consumer that only holds the GPU record can
	// still tell which slot carries the tangent / the tint / the outline normal (see
	// `PackGpuDrivenSlotBindings`). `>= 4` in a 3-bit field means "unbound".
	Record.AuxExtra.SlotBindingsPacked = PackGpuDrivenSlotBindings(Desc.TangentSlot,
		Desc.VertexTintSlot, Desc.OutlineNormalSlot);

	// A recycled slot must NOT inherit the previous material's bindless ownership: release every slot it still
	// holds first, or the table leaks five slots per register/unregister cycle.
	const FMaterialBindlessSlots ReleasedSlots = (Slot < MaterialBindlessSlots.size())
		? MaterialBindlessSlots[Slot]
		: FMaterialBindlessSlots{};
	if (RHI != nullptr)
	{
		const std::uint32_t Owned[5] = { ReleasedSlots.Albedo, ReleasedSlots.Normal, ReleasedSlots.Orm,
			ReleasedSlots.Emissive, ReleasedSlots.Ramp };
		for (const std::uint32_t OwnedSlot : Owned)
		{
			if (OwnedSlot != KInvalidBindlessIndex)
			{
				RHI->UnregisterBindlessTexture(OwnedSlot);
			}
		}
	}

	if (Slot < MaterialRecords.size())
	{
		MaterialRecords[Slot]       = Record;
		MaterialLive[Slot]          = true;
		MaterialBindlessSlots[Slot] = Slots;
	}
	else
	{
		MaterialRecords.push_back(Record);
		MaterialLive.push_back(true);
		MaterialBindlessSlots.push_back(Slots);
	}

	// 鈹€鈹€ Wave 2B / W2B.4: the PROGRAMMABLE RASTER surface 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// It is NOT part of the 96 B GPU record (whose offsets every fragment variant pins): it rides in the
	// instance word's high bits, exactly like the plan-B NanoObject flag. The threshold rule is the documented
	// one -- `AlphaClipThreshold` wins only when the MASKED bit is set, so a caller that never touches the flags
	// keeps the historical `AlphaCutoff` clipping and therefore byte-identical pixels.
	FGPUDrivenMaterialRasterType Raster{};
	Raster.Flags = Desc.RasterFlags;
	Raster.AlphaClipThreshold = HasRasterFlag(Desc.RasterFlags, EGPUDrivenRasterFlagsType::MaskedAlphaClip)
		? (std::min)((std::max)(Desc.AlphaClipThreshold, 0.0f), 1.0f)
		: (std::min)((std::max)(Desc.AlphaCutoff, 0.0f), 1.0f);
	Raster.WorldPositionOffset = Desc.WorldPositionOffset;
	if (Slot < MaterialRaster.size())
	{
		MaterialRaster[Slot] = Raster;
	}
	else
	{
		MaterialRaster.resize(Slot, FGPUDrivenMaterialRasterType{});
		MaterialRaster.push_back(Raster);
	}

	if (!UploadMaterials())
	{
		return KGPUDrivenInvalidMaterialId;
	}
	return static_cast<std::uint32_t>(Slot);
}

std::uint32_t FGPUDrivenModule::MakeInstanceRasterBits(std::uint32_t MaterialId) const noexcept
{
	if (MaterialId >= MaterialRaster.size() || MaterialId >= MaterialLive.size() || !MaterialLive[MaterialId])
	{
		return 0u;
	}
	return PackRasterFlagsIntoInstanceWord(MaterialRaster[MaterialId].Flags);
}

void FGPUDrivenModule::UnregisterMaterial(std::uint32_t MaterialId)
{
	if (MaterialId >= MaterialLive.size())
	{
		return;
	}
	MaterialLive[MaterialId] = false;

	// Zero leak: the bindless slots this material owns go back to the RHI table, and the record keeps the
	// sentinels so a GPU row that still names this (now dead) id samples nothing instead of another
	// material's texture.
	if (MaterialId < MaterialBindlessSlots.size())
	{
		const FMaterialBindlessSlots Owned = MaterialBindlessSlots[MaterialId];
		const std::uint32_t Slots[5] = { Owned.Albedo, Owned.Normal, Owned.Orm, Owned.Emissive, Owned.Ramp };
		for (const std::uint32_t OwnedSlot : Slots)
		{
			if (OwnedSlot != KInvalidBindlessIndex && RHI != nullptr)
			{
				RHI->UnregisterBindlessTexture(OwnedSlot);
			}
		}
		MaterialBindlessSlots[MaterialId] = FMaterialBindlessSlots{};
	}
	if (MaterialId < MaterialRecords.size())
	{
		MaterialRecords[MaterialId].AlbedoSlot = KInvalidBindlessIndex;
		MaterialRecords[MaterialId].NormalSlot = KInvalidBindlessIndex;
		MaterialRecords[MaterialId].OrmSlot    = KInvalidBindlessIndex;
		MaterialRecords[MaterialId].EmissiveExtra = FGPUDrivenMaterialExtra{};
		MaterialRecords[MaterialId].AuxExtra      = FGPUDrivenMaterialAuxExtra{};
		MaterialRecords[MaterialId].Flags      = 0;
		(void)UploadMaterials();
	}
}

bool FGPUDrivenModule::IsBindlessMaterialsSupported() const noexcept
{
	return bBindlessMaterials;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// W2B.4f: THE DEFERRED / DEPTH-PROJECTED DECAL PASS
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

namespace
{

/// @brief The decal pass's `inverse(ViewProj)`, delegated to the header-only twin `Samples/Sandbox` grades.
///
/// It USED to be a private copy of the cofactor expansion. A private copy of a sign-critical matrix
/// operation is exactly the kind of code that is right on the day it is written and wrong after the next
/// edit to either side -- and a wrong inverse here does not fail: it reconstructs a plausible world position
/// a few metres from the real one, so the decal lands on the wrong surface (or outside its box, and is
/// discarded) with no error anywhere. `Maho::InvertDecalViewProjCpu` (`Public/GPUDriven/DecalProjection.h`)
/// is now the ONE implementation, graded by `Samples/Sandbox` (`inv(VP) * VP == I` on the real Reverse-Z
/// camera of a floor decal and of a vertical wall decal), and this pass simply calls it.
[[nodiscard]] FMat4 InvertDecalViewProj(const FMat4& Matrix) noexcept
{
	return InvertDecalViewProjCpu(Matrix);
}

/// @brief The 64-bit lookup key of a texture handle (its two words, packed).
[[nodiscard]] inline std::uint64_t DecalTextureKey(FRHITextureHandle Texture) noexcept
{
	return (static_cast<std::uint64_t>(Texture.Generation) << 32u) | static_cast<std::uint64_t>(Texture.Index);
}

} // namespace

void FGPUDrivenModule::SetDecals(std::span<const FGPUDrivenDecalDesc> Decals)
{
	DecalRecords.clear();
	DecalAlphaCount    = 0;
	DecalModulateCount = 0;
	if (Decals.empty())
	{
		// An EMPTY list is the documented "this world has no decals" state: every bindless slot this pass
		// claimed goes back to the RHI table, so a world unload leaves the Set 1 table exactly as it found
		// it (the 0-leaked-handle contract).
		if (RHI != nullptr)
		{
			for (const FDecalBindlessEntry& Entry : DecalBindless)
			{
				if (Entry.Slot != KInvalidBindlessIndex)
				{
					RHI->UnregisterBindlessTexture(Entry.Slot);
				}
			}
		}
		DecalBindless.clear();
		DecalClaimedSlots = 0;
		return;
	}

	// The albedo slot is resolved ONCE per distinct texture (a level reuses 76 decal materials across 1704
	// decals, so the cache is what keeps the Set 1 table from filling up with duplicates).
	const auto ResolveSlot = [this](FRHITextureHandle Texture) -> std::uint32_t
	{
		if (!Texture.IsValid())
		{
			return KInvalidBindlessIndex;
		}
		const std::uint64_t Key = DecalTextureKey(Texture);
		for (const FDecalBindlessEntry& Entry : DecalBindless)
		{
			if (Entry.TextureKey == Key)
			{
				return Entry.Slot;
			}
		}
		if (RHI == nullptr || !bBindlessMaterials)
		{
			return KInvalidBindlessIndex;
		}
		const std::uint32_t Slot = RHI->RegisterBindlessTexture(Texture, ERHISamplerType::LinearClamp);
		if (Slot == KInvalidBindlessIndex)
		{
			return KInvalidBindlessIndex;
		}
		FDecalBindlessEntry Added;
		Added.TextureKey = Key;
		Added.Slot       = Slot;
		Added.Texture    = Texture;
		DecalBindless.push_back(Added);
		++DecalClaimedSlots;
		return Slot;
	};

	// The DRAW order is the list order, so the sort is what makes `SortOrder` mean something: decals are
	// recorded into ONE instanced draw PER BLEND GROUP, and an instance's fragments are blended after the
	// lower instances'. The group bit is the PRIMARY key: the alpha-blended group is packed first
	// (`[0, DecalAlphaCount)`) and the modulating group second (`[DecalAlphaCount, end)`), so each is one
	// contiguous `Draw(36, count, 0, firstInstance)` and `gl_InstanceIndex` still selects its record.
	std::vector<const FGPUDrivenDecalDesc*> Ordered;
	Ordered.reserve(Decals.size());
	for (const FGPUDrivenDecalDesc& Decal : Decals)
	{
		Ordered.push_back(&Decal);
	}
	std::stable_sort(Ordered.begin(), Ordered.end(),
		[](const FGPUDrivenDecalDesc* Left, const FGPUDrivenDecalDesc* Right)
		{
			if (Left->bModulate != Right->bModulate)
			{
				return !Left->bModulate; // `false` (alpha blend) before `true` (modulate)
			}
			return Left->SortOrder < Right->SortOrder;
		});

	DecalRecords.reserve(Ordered.size());
	for (const FGPUDrivenDecalDesc* Source : Ordered)
	{
		const FGPUDrivenDecalDesc& Decal = *Source;
		FGPUDrivenDecalGpu        Record{};
		if (Decal.bModulate)
		{
			++DecalModulateCount;
		}
		else
		{
			++DecalAlphaCount;
		}
		Record.WorldToLocal  = Decal.WorldToLocal;
		Record.LocalToWorld  = Decal.LocalToWorld;
		// A zero / negative half extent would collapse the box and discard every pixel, so the record
		// carries a strictly positive one (1e-5 m is below any decal's own resolution).
		Record.HalfExtentSort = FVec4{ (std::max)(Decal.HalfExtentMeters.X, 1.0e-5f),
			(std::max)(Decal.HalfExtentMeters.Y, 1.0e-5f), (std::max)(Decal.HalfExtentMeters.Z, 1.0e-5f),
			static_cast<float>(Decal.SortOrder) };
		Record.BaseColor = Decal.BaseColor;
		// W3-R3: the sprite-sheet cell and the strength multiplier. `UvRect` is copied verbatim (`xy` offset,
		// `zw` scale; a negative `zw` is the mirror the box normalisation may have introduced), and the
		// `OpacityLevel` multiplier is folded into the record's own alpha so the fragment stage still reads
		// ONE opacity number (`BaseColor.a * sampled alpha`).
		Record.UvRect = Decal.UvRect;
		Record.OpacityMisc = FVec4{ (std::max)(Decal.OpacityScale, 0.0f), 0.0f, 0.0f, 0.0f };
		Record.Meta[0]   = ResolveSlot(Decal.AlbedoTexture);
		Record.Meta[1]   = (Decal.bAlbedoSrgb ? KDecalFlagAlbedoSrgb : 0u)
			| (Decal.bModulate ? KDecalFlagModulate : 0u);
		Record.Meta[2]   = 0u;
		Record.Meta[3]   = 0u;
		DecalRecords.push_back(Record);
	}

	// R16: the record table the pass reads is now STALE, and this call is the only thing that can make it
	// stale (`SceneRenderer::PublishDecals` calls it only when the level's own decal list really changed).
	// Without this flag `AddDecalPass` would re-upload the whole table every frame -- one blocking
	// `CopyThroughStaging` + fence wait per frame on the old `GpuOnly` buffer.
	bDecalBufferDirty = true;

	if (!bDecalArmLogged && !DecalRecords.empty())
	{
		bDecalArmLogged = true;
		MAHO_LOG_INFO("GPUDriven",
			"deferred decals armed: {} decal(s) submitted ({} alpha-blend, {} modulate), {} distinct albedo "
			"texture(s) bound to Set 1 (2D box projection against Scene3DDepth, Front-face OBB proxy, no "
			"depth test / no depth write)",
			DecalRecords.size(), DecalAlphaCount, DecalModulateCount, DecalClaimedSlots);
	}
}

std::uint32_t FGPUDrivenModule::GetDecalCount() const noexcept
{
	return static_cast<std::uint32_t>(DecalRecords.size());
}

// ---- W3-R3: the reflection-probe IBL + VoxelSDF DFAO channels --------------------------------

FGPUDrivenReflectionProbeGpu FGPUDrivenModule::PackReflectionProbe(
	const FGPUDrivenReflectionProbeDesc& Probe) noexcept
{
	FGPUDrivenReflectionProbeGpu Record{};
	Record.PositionRadius = FVec4{ Probe.Position.X, Probe.Position.Y, Probe.Position.Z,
		(Probe.InfluenceRadiusMeters > 0.0f) ? (1.0f / Probe.InfluenceRadiusMeters) : 0.0f };
	// A negative radiance would make the probe a light SINK: the band is an energy quantity, so it is
	// clamped at the boundary the same way the environment's own sky / ground terms are.
	const float Brightness = (std::max)(Probe.Brightness, 0.0f);
	Record.RadianceUp = FVec4{ (std::max)(Probe.RadianceUp.X, 0.0f), (std::max)(Probe.RadianceUp.Y, 0.0f),
		(std::max)(Probe.RadianceUp.Z, 0.0f), Brightness };
	Record.RadianceHorizon = FVec4{ (std::max)(Probe.RadianceHorizon.X, 0.0f),
		(std::max)(Probe.RadianceHorizon.Y, 0.0f), (std::max)(Probe.RadianceHorizon.Z, 0.0f),
		(Probe.CaptureType == 1u) ? 1.0f : 0.0f };
	Record.RadianceDown = FVec4{ (std::max)(Probe.RadianceDown.X, 0.0f),
		(std::max)(Probe.RadianceDown.Y, 0.0f), (std::max)(Probe.RadianceDown.Z, 0.0f),
		(std::max)(Probe.BoxTransitionDistanceMeters, 0.0f) };
	return Record;
}

void FGPUDrivenModule::SetReflectionProbes(std::span<const FGPUDrivenReflectionProbeDesc> Probes)
{
	ReflectionProbes.clear();
	ReflectionProbes.reserve((std::min)(Probes.size(),
		static_cast<std::size_t>(KGPUDrivenMaxReflectionProbes)));
	std::uint32_t Dropped = 0;
	for (const FGPUDrivenReflectionProbeDesc& Probe : Probes)
	{
		if (!Probe.bEnabled)
		{
			continue;
		}
		if (ReflectionProbes.size() >= KGPUDrivenMaxReflectionProbes)
		{
			++Dropped;
			continue;
		}
		ReflectionProbes.push_back(PackReflectionProbe(Probe));
	}
	IndirectRadianceStats.ReflectionProbes = static_cast<std::uint32_t>(ReflectionProbes.size());
	if (!bReflectionProbeLogged && !ReflectionProbes.empty())
	{
		bReflectionProbeLogged = true;
		MAHO_LOG_INFO("GPUDriven",
			"reflection probes armed: {} probe(s) published (capacity {}), {} dropped; the specular IBL "
			"blends the covering probes' three-band radiance, so an interior Metalness=1 surface is lit "
			"even when SunShadow==0", ReflectionProbes.size(), KGPUDrivenMaxReflectionProbes, Dropped);
	}
}

void FGPUDrivenModule::SetVoxelSdfAo(const FGPUDrivenVoxelSdfAoDesc& Desc)
{
	VoxelSdfAo = Desc;
	IndirectRadianceStats.VoxelSdfCascades = 0u;
	for (const FGPUDrivenVoxelSdfCascade& Cascade : VoxelSdfAo.Cascades)
	{
		if (Cascade.bValid && Cascade.ClipmapTexture.IsValid() && Cascade.Resolution > 0u)
		{
			++IndirectRadianceStats.VoxelSdfCascades;
		}
	}
	if (!Desc.IsUsable())
	{
		// A withdrawal 鈥?the next frame's variable ladder drops the bit and recompiles the plain source.
		if (bVoxelSdfAoLogged)
		{
			bVoxelSdfAoLogged = false;
			MAHO_LOG_INFO("GPUDriven", "VoxelSDF DFAO withdrawn (no sampleable cascade published)");
		}
		return;
	}
	if (!bVoxelSdfAoLogged)
	{
		bVoxelSdfAoLogged = true;
		MAHO_LOG_INFO("GPUDriven",
			"VoxelSDF DFAO armed: {} sampleable cascade(s) of {} (resolution {} voxel {} m), "
			"maxDistance {} m, cones {} x steps {}",
			IndirectRadianceStats.VoxelSdfCascades, KGPUDrivenVoxelSdfCascadeCount,
			VoxelSdfAo.Cascades[0].Resolution, VoxelSdfAo.Cascades[0].VoxelSize,
			VoxelSdfAo.MaxOcclusionDistanceMeters, VoxelSdfAo.ConeCount, VoxelSdfAo.StepsPerCone);
	}
}

FGPUDrivenIndirectRadianceStats FGPUDrivenModule::GetIndirectRadianceStats() const noexcept
{
	return IndirectRadianceStats;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════════
// THE SHADER DEBUG VIEW (`EGPUDrivenDebugViewType`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════════
//
// One ordinal, three ways in, one precedence, ZERO shader variants:
//
//   SetDebugView(API)  -- pins the view for the process (an acceptance run's `--debug-view=...`);
//   r.GPUDriven.DebugView -- live, read on every environment-block fill, but only while nobody pinned
//                            the view through the API (the same precedence `r.RenderKit.HdrPipeline` has);
//   None (0)           -- the default: the fragment stage's debug branch is not taken.
//
// The value reaches the GPU in `FGPUDrivenEnvironmentBlock::GroundBounce.w`, the block's one reserved
// lane: the UBO does not grow, no other field's std140 offset moves, and no shader is recompiled per
// view -- which is precisely what makes this a permanent mechanism rather than a diagnostic build.

void FGPUDrivenModule::SetDebugView(EGPUDrivenDebugViewType View)
{
	// Clamp by ORDINAL, not by enum value: an out-of-range ordinal (a stale script, an ini typo) selects
	// the default frame instead of wrapping onto a DIFFERENT diagnostic that would be believed.
	const std::uint32_t Ordinal = static_cast<std::uint32_t>(View);
	DebugView = (Ordinal < KGPUDrivenDebugViewCount) ? View : EGPUDrivenDebugViewType::None;
	bDebugViewPinned = true;
	bDebugViewLogged = false;
}

EGPUDrivenDebugViewType FGPUDrivenModule::GetDebugView() const noexcept
{
	if (bDebugViewPinned)
	{
		return DebugView;
	}
	if (const Maho::ICVarRegistry* CVars = Maho::GetCVarRegistry())
	{
		if (const Maho::IConsoleVariable* Variable = CVars->Find("r.GPUDriven.DebugView"))
		{
			const int Ordinal = Variable->GetInt();
			if (Ordinal > 0 && static_cast<std::uint32_t>(Ordinal) < KGPUDrivenDebugViewCount)
			{
				return static_cast<EGPUDrivenDebugViewType>(Ordinal);
			}
		}
	}
	return EGPUDrivenDebugViewType::None;
}

bool FGPUDrivenModule::EnsureSdfFallbackTexture()
{
	if (SdfFallbackTexture.IsValid())
	{
		return true;
	}
	if (RHI == nullptr)
	{
		return false;
	}
	// `1 x 1 x 1` of `R8_UNorm` holding `255`. The clipmap decode is `(norm * 2 - 1) * MaxDistance`, so
	// `255` is EXACTLY `+MaxDistance`: the fallback is the documented "empty field" the VoxelSDF service
	// itself answers for a ring that is not sampleable, which is why sampling it is a no-op instead of an
	// invented occlusion.
	FRHITextureDesc Desc{};
	Desc.Width     = 1u;
	Desc.Height    = 1u;
	Desc.Depth     = 1u;
	Desc.MipLevels = 1u;
	Desc.Format    = ERHIFormat::R8_UNorm;
	Desc.Dimension = ERHITextureDimension::Texture3D;
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	Desc.DebugName = "GPUDriven.VoxelSdfAo.Fallback";
	SdfFallbackTexture = RHI->CreateTexture(Desc);
	if (!SdfFallbackTexture.IsValid())
	{
		MAHO_LOG_WARN("GPUDriven",
			"the VoxelSDF DFAO fallback 3D texture could not be created: the cone trace stays disarmed "
			"(a Set 0 `sampler3D` slot must hold a 3D view)");
		return false;
	}
	const std::byte Far = static_cast<std::byte>(255u);
	if (!RHI->UploadTexture(SdfFallbackTexture, std::span<const std::byte>(&Far, 1)))
	{
		MAHO_LOG_WARN("GPUDriven", "the VoxelSDF DFAO fallback 3D texture could not be uploaded");
		RHI->DestroyTexture(SdfFallbackTexture);
		SdfFallbackTexture = {};
		return false;
	}
	return true;
}

void FGPUDrivenModule::FillIndirectRadianceAux(FGPUDrivenEnvironmentBlock& Block,
	std::uint32_t FrameIndex) const noexcept
{
	// 鈹€鈹€ 1) The reflection probes: ONE `memcpy` of the packed rows 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	const std::size_t ProbeCount = (std::min)(ReflectionProbes.size(),
		static_cast<std::size_t>(KGPUDrivenMaxReflectionProbes));
	if (ProbeCount > 0u)
	{
		std::memcpy(Block.Probes, ReflectionProbes.data(),
			ProbeCount * sizeof(FGPUDrivenReflectionProbeGpu));
	}
	// `x` = the published count. `0` is the "no probe covers this level" degrade, and the fragment stage
	// then keeps the analytic three-band gradient byte for byte.
	Block.ProbeMisc = FVec4{ static_cast<float>(ProbeCount), 0.0f, 0.0f, 0.0f };

	// 鈹€鈹€ 2) The VoxelSDF clipmap metadata (the TEXTURES are bound as sampled slots, never here) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	const bool bArmed = VoxelSdfAo.IsUsable();
	if (!bArmed)
	{
		Block.SdfParams = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		Block.SdfTuning = FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
		for (FGPUDrivenVoxelSdfCascadeGpu& Cascade : Block.SdfCascades)
		{
			Cascade = FGPUDrivenVoxelSdfCascadeGpu{};
		}
		return;
	}
	const float MaxDistance = (std::max)(VoxelSdfAo.MaxOcclusionDistanceMeters, 1.0e-3f);
	// The decode range a clipmap texel carries is `2 * VoxelSize * 8` in the VoxelSDF stream (the R8 ring
	// stores a signed distance normalised by the mechanism's own `MaxDistance`); the producer publishes the
	// cascade's voxel size, and the service's `MaxDistance` is `KVoxelSdfMaxDistanceScale * Radius`, which a
	// consumer recomputes from the SAME numbers rather than guessing: a ring that covers `Radius` metres
	// cannot represent a distance beyond it, so `Radius` IS the decode range.
	Block.SdfParams = FVec4{ 1.0f, static_cast<float>(KGPUDrivenVoxelSdfCascadeCount), MaxDistance,
		(std::max)(VoxelSdfAo.OcclusionStrength, 0.0f) };
	// The dither seed: a frame-stable value (the same pixel must get the same jitter for a still camera, or
	// the AO itself becomes the noise the cone trace exists to remove). `FrameIndex` is published anyway so a
	// caller that wants temporal noise can use it.
	//
	// `w` is the sky-visibility FLOOR (UE `SkyLightComponent::MinOcclusion`): the fragment stage clamps its
	// final `SkyVisibility` up to it after the trace has run (`GDVoxelSdfSkyVisibility`'s caller). `0` is the
	// pre-rework "no floor", so a producer that never publishes one keeps the old image byte for byte.
	Block.SdfTuning = FVec4{ static_cast<float>((std::min)((std::max)(VoxelSdfAo.ConeCount, 1u), 9u)),
		static_cast<float>((std::min)((std::max)(VoxelSdfAo.StepsPerCone, 1u), 10u)),
		static_cast<float>(FrameIndex & 63u),
		(std::min)((std::max)(VoxelSdfAo.MinSkyVisibility, 0.0f), 1.0f) };
	for (std::uint32_t Index = 0; Index < KGPUDrivenVoxelSdfCascadeCount; ++Index)
	{
		const FGPUDrivenVoxelSdfCascade& Source = VoxelSdfAo.Cascades[Index];
		FGPUDrivenVoxelSdfCascadeGpu&   Target = Block.SdfCascades[Index];
		const bool bValid = Source.bValid && Source.ClipmapTexture.IsValid()
			&& Source.Resolution > 0u && Source.VoxelSize > 0.0f;
		Target.OriginVoxelSize = FVec4{ Source.Origin.X, Source.Origin.Y, Source.Origin.Z,
			bValid ? Source.VoxelSize : 1.0f };
		Target.AnchorRadius = FVec4{ Source.WrapAnchor.X, Source.WrapAnchor.Y, Source.WrapAnchor.Z,
			bValid ? Source.Radius : 0.0f };
		// `x` = the R8 decode range, `y` = texels per axis, `z` = 1 when this ring is sampleable. An
		// unsampleable ring still publishes a VALID voxel size (1 m) and a huge decode range, so a shader
		// that reads it by mistake answers "far field" instead of dividing by zero.
		Target.Params = FVec4{ bValid ? (std::max)(Source.Radius, Source.VoxelSize) : MaxDistance,
			bValid ? static_cast<float>(Source.Resolution) : 1.0f, bValid ? 1.0f : 0.0f, 0.0f };
	}
}

FRHIPipelineHandle FGPUDrivenModule::FindDecalPipeline(ERHIFormat ColorFormat,
	bool bCsmShadow, bool bLocalLights, bool bModulate) const noexcept
{
	for (const FDecalPipelineEntry& Entry : DecalPipelines)
	{
		if (Entry.ColorFormat == ColorFormat && Entry.bCsmShadow == bCsmShadow
			&& Entry.bLocalLights == bLocalLights && Entry.bModulate == bModulate)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

bool FGPUDrivenModule::EnsureDecalPipeline(ERHIFormat ColorFormat, bool bCsmShadow, bool bLocalLights,
	bool bModulate)
{
	if (Render == nullptr || RHI == nullptr || ColorFormat == ERHIFormat::Unknown)
	{
		return false;
	}
	if (FindDecalPipeline(ColorFormat, bCsmShadow, bLocalLights, bModulate).IsValid())
	{
		return true;
	}

	// M2-A: the decal family is a VARIANT DOMAIN too. The three booleans are its three axes, and the
	// resolution is what decides the `#define`s, the descriptor counts and the blend recipe -- so the
	// decal cannot drift from the draw family it shares the Set 0 group with.
	FGpuDrivenDecalAxes        DecalAxes{};
	DecalAxes.bCsmShadow   = bCsmShadow;
	DecalAxes.bLocalLights = bLocalLights;
	DecalAxes.bModulate    = bModulate;
	const FGpuDrivenDecalResolution DecalVariant = ResolveGpuDrivenDecalVariant(DecalAxes,
		ResolveShaderPlatform());

	// The vertex stage is shared by all EIGHT variants (it only places the OBB); the fragment stage is the
	// one that carries the `#define`s, so a view without a cascade atlas compiles a descriptor set with no
	// shadow block and no atlas instead of binding two descriptors nobody declared -- and a frame with no
	// local-light table compiles a stage without the `binding = 13` it would have to bind.
	std::vector<std::uint32_t>* FragSpirv = nullptr;
	for (FDecalSpirvEntry& Entry : DecalFragmentSpirv)
	{
		if (Entry.bCsm == bCsmShadow && Entry.bLocalLights == bLocalLights
			&& Entry.bModulate == bModulate)
		{
			FragSpirv = &Entry.Spirv;
			break;
		}
	}
	if (DecalVertexSpirv.empty())
	{
		const std::string VertexSource = Detail::BuildDecalVertexSource();
		if (!CompileGpuDrivenStage(VertexSource, EShaderStageType::Vertex,
				"GPUDriven.DeferredDecalVertex", DecalVertexSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the decal vertex stage failed to compile");
			return false;
		}
	}
	if (FragSpirv == nullptr)
	{
		FDecalSpirvEntry Entry{};
		Entry.bCsm        = bCsmShadow;
		Entry.bLocalLights = bLocalLights;
		Entry.bModulate    = bModulate;
		const std::string FragmentSource =
			Detail::BuildDecalFragmentSource(bCsmShadow, bLocalLights, bModulate);
		if (!CompileGpuDrivenStage(FragmentSource, EShaderStageType::Fragment,
				"GPUDriven.DeferredDecalFragment", Entry.Spirv))
		{
			MAHO_LOG_ERROR("GPUDriven",
				"the decal fragment stage failed to compile (csm={} localLights={} modulate={})",
				bCsmShadow ? 1 : 0, bLocalLights ? 1 : 0, bModulate ? 1 : 0);
			return false;
		}
		DecalFragmentSpirv.push_back(std::move(Entry));
		FragSpirv = &DecalFragmentSpirv.back().Spirv;
	}

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv       = std::span<const std::uint32_t>(DecalVertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(*FragSpirv);
	// NO vertex buffer at all: the cube corners are a compile-time table and the instance index selects the
	// decal, so the pipeline declares an empty input layout and the pass binds no stream.
	Desc.ColorFormat       = ColorFormat;
	// NO depth attachment: the pass reads `Scene3DDepth` as a TEXTURE and never tests or writes depth, so a
	// depth format here would demand an attachment the pass does not have.
	Desc.DepthFormat       = ERHIFormat::Unknown;
	// `InvViewProj` + `ViewProj` = exactly two `mat4`s, the whole 128-byte push-constant budget -- and
	// `Detail::KDecalPushBlockBytes` IS that 128, generated from `Shaders/Blocks/DecalPush.block`, so a third
	// field fails the build here instead of silently overflowing the one push range Vulkan guarantees.
	Desc.PushConstantBytes = Detail::KDecalPushBlockBytes;
	// Storage slot 0 = binding 12 (the decal table), slot 1 = binding 13 (the clustered light TABLE, declared
	// only by the `GD_DECAL_LOCAL_LIGHTS` variant). Sampled slot 0 = binding 4 (the scene depth); the cascade
	// variant adds slot 1 = binding 5 (the shadow atlas). Every number below is the DECAL RESOLVER answer,
	// never a boolean test on this side of the call.
	Desc.StorageBufferBindingCount  = DecalVariant.Layout.StorageBufferBindingCount;
	Desc.SampledTextureBindingCount = DecalVariant.Layout.SampledTextureBindingCount;
	// Uniforms: the cascade variant takes the shadow block at slot 0 and the environment at slot 1.
	Desc.UniformBindingCount = DecalVariant.Layout.UniformBindingCount;
	Desc.BlendMode           = DecalVariant.PipelineState.BlendMode;
	Desc.bDepthTest          = false;
	Desc.bDepthWrite         = false;
	// ── THE CULL PAIR, DERIVED FROM MAHO'S OWN MATRICES AND VIEWPORT (do not change one without the other)
	//
	// `CullMode::Front` draws the box's BACK faces. That is not a preference: it is what keeps a decal alive
	// when the camera walks INSIDE its own box (a floor marking under the player's feet), and it is also what
	// guarantees exactly ONE fragment per covered pixel -- the box is symmetric, so drawing both sides would
	// composite every decal twice.
	//
	// Which faces are "front" is decided by `FrontFace`, and Maho's camera makes that a fact rather than a
	// convention to guess:
	//   * `FMat4::Perspective` (the engine's Vulkan Reverse-Z projection) writes `At(1, 1) = -Focal`, and
	//   * the 3D pass sets `SetViewport(0, 0, W, H)` with `H > 0`, so framebuffer Y grows DOWNWARD and an
	//     outward-CCW triangle that FACES the camera stays counter-clockwise in framebuffer space.
	// `VK_FRONT_FACE_COUNTER_CLOCKWISE` therefore classifies it FRONT and `CullMode::Front` removes it. The
	// same pair is what the RHI's inverted-hull outline pass relies on (`Samples/RHIDemo`'s `OutlineTarget`,
	// whose hull keeps the default front face and culls the NEAR faces), so a mesh and the decal proxy agree
	// about which side of a triangle is outside.
	//
	// `FrontFace` is set EXPLICITLY even though it equals the descriptor's default: this pairing is the one
	// property of the pass that cannot be seen in a screenshot when it is wrong (the projection simply
	// disappears, and the two faces of a box axis disappear TOGETHER -- see `KDecalVertexShader`'s winding
	// note), so it is named here instead of inherited.
	// `Samples/Sandbox` asserts all three pieces: the twelve outward-CCW triangles, the sign of `P[1][1]`, and
	// that a floor decal and a vertical wall decal each keep a NON-ZERO back-face footprint under this pair.
	Desc.CullMode            = ERHICullMode::Front;
	Desc.FrontFace           = ERHIFrontFace::CounterClockwise;
	Desc.bUseBindlessSet1    = bBindlessMaterials;
	Desc.DebugName           = bCsmShadow
		? (bLocalLights ? "GPUDriven.DeferredDecals.Csm.Lights" : "GPUDriven.DeferredDecals.Csm")
		: (bLocalLights ? "GPUDriven.DeferredDecals.Lights" : "GPUDriven.DeferredDecals");
	// One name per PSO so a validation / capture log says WHICH recipe it graded (`Modulate` is a
	// different raster state, not a cosmetic variant of `AlphaBlend`). `DebugName` is a `string_view`,
	// so it points at this local for the `GetOrCreateGraphicsPipeline` call below and nowhere else.
	const std::string PipelineName = bModulate
		? std::string(Desc.DebugName) + ".Modulate"
		: std::string(Desc.DebugName);
	Desc.DebugName = PipelineName;

	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven",
			"the decal pipeline could not be created (color={} csm={} lights={} modulate={})",
			static_cast<int>(ColorFormat), bCsmShadow ? 1 : 0, bLocalLights ? 1 : 0, bModulate ? 1 : 0);
		return false;
	}
	FDecalPipelineEntry Entry{};
	Entry.ColorFormat  = ColorFormat;
	Entry.bCsmShadow   = bCsmShadow;
	Entry.bLocalLights = bLocalLights;
	Entry.bModulate    = bModulate;
	Entry.Pipeline     = Created;
	DecalPipelines.push_back(Entry);
	return true;
}

void FGPUDrivenModule::ReleaseDecalResources(IRHI& Device)
{
	for (const FDecalBindlessEntry& Entry : DecalBindless)
	{
		if (Entry.Slot != KInvalidBindlessIndex)
		{
			Device.UnregisterBindlessTexture(Entry.Slot);
		}
	}
	DecalBindless.clear();
	DecalClaimedSlots = 0;
	DecalRecords.clear();
	if (DecalBuffer.IsValid())
	{
		Device.DestroyBuffer(DecalBuffer);
		DecalBuffer = {};
	}
	DecalBufferCapacityBytes = 0;
	// No buffer, no pending contents: a later `SetDecals` is what marks the (new) table stale again.
	bDecalBufferDirty = false;
	// The pipelines are owned by the render service's cache (`GetOrCreateGraphicsPipeline`), so they are
	// only FORGOTTEN here -- destroying them would hand the service a dangling handle.
	DecalPipelines.clear();
	DecalVertexSpirv.clear();
	DecalFragmentSpirv.clear();
	DecalLocalLights = {};
	bDecalViewValid = false;
}

FTaskHandle FGPUDrivenModule::AddDecalPass(IRDGBuilder& RDG, FTaskHandle Dependency)
{
	// 鈹€鈹€ The gates, in the order that costs the least 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	//   * no decals            -> ZERO cost: no pass, no buffer, no barrier, not one pixel (the default
	//                             scene and every unit test take this branch);
	//   * no colour view       -> the loop recorded no linear-HDR draw into view 0, so there is no
	//                             `Scene3DColorHdr` to composite into;
	//   * no depth target      -> the decal pass is DEPTH-PROJECTED, so without a sampleable depth there is
	//                             nothing to project onto;
	//   * no storage buffer    -> the record upload failed this frame.
	if (DecalRecords.empty() || !bDecalViewValid || RHI == nullptr || Render == nullptr
		|| !DecalColorGraph.IsValid() || !DecalDepthGraph.IsValid()
		|| DecalExtent.Width == 0u || DecalExtent.Height == 0u)
	{
		return {};
	}

	const ERHIFormat ColorFormat = RDG.GetTextureFormat(DecalColorGraph);
	const bool bCsm = DecalShadowAtlas.IsValid() || DecalShadowAtlasGraph.IsValid();
	// W3-R3: the local-light TABLE the decal stage shades with. Bound only when the frame really published
	// one (`uEnv.uEnvMisc.x` is what arms the loop in the shader), so a level with no point / spot lights
	// keeps the exact sun + hemisphere decal of the pre-R3 build.
	const bool bLocalLights = DecalLocalLights.IsValid();
	// ── ROUND 4: TWO DRAW GROUPS, ONE PSO EACH ─────────────────────────────────────────────────────────
	//
	// The decal list is pre-sorted into two contiguous ranges by blend RECIPE (see `SetDecals`). A group is
	// drawn with the PSO its recipe needs and the descriptor shape ITS fragment variant declared -- the
	// hydrate ladder is run per group, so a driver that cannot compile the four-slot stage drops that group
	// to a lighter rung without dragging the other one with it.
	struct FDecalGroup
	{
		FRHIPipelineHandle Pipeline{};
		std::uint32_t      FirstInstance = 0u;
		std::uint32_t      Count         = 0u;
		bool               bCsm          = false;
		bool               bLocalLights  = false;
		bool               bModulate     = false;
	};
	const auto Hydrate = [&](bool bModulate) -> FDecalGroup
	{
		FDecalGroup Group;
		Group.bModulate = bModulate;
		if (bCsm && bLocalLights && EnsureDecalPipeline(ColorFormat, true, true, bModulate))
		{
			Group.Pipeline      = FindDecalPipeline(ColorFormat, true, true, bModulate);
			Group.bCsm          = true;
			Group.bLocalLights  = true;
		}
		else if (bCsm && EnsureDecalPipeline(ColorFormat, true, false, bModulate))
		{
			Group.Pipeline = FindDecalPipeline(ColorFormat, true, false, bModulate);
			Group.bCsm     = true;
		}
		else if (bLocalLights && EnsureDecalPipeline(ColorFormat, false, true, bModulate))
		{
			Group.Pipeline     = FindDecalPipeline(ColorFormat, false, true, bModulate);
			Group.bLocalLights = true;
		}
		else if (EnsureDecalPipeline(ColorFormat, false, false, bModulate))
		{
			Group.Pipeline = FindDecalPipeline(ColorFormat, false, false, bModulate);
		}
		return Group;
	};

	FDecalGroup AlphaGroup;
	if (DecalAlphaCount > 0u)
	{
		AlphaGroup               = Hydrate(false);
		AlphaGroup.FirstInstance = 0u;
		AlphaGroup.Count         = DecalAlphaCount;
	}
	FDecalGroup ModulateGroup;
	if (DecalModulateCount > 0u)
	{
		ModulateGroup               = Hydrate(true);
		ModulateGroup.FirstInstance = DecalAlphaCount;
		ModulateGroup.Count         = DecalModulateCount;
	}
	if (!AlphaGroup.Pipeline.IsValid())
	{
		// A group whose PSO could not be built draws nothing but does NOT stop the other group: a broken
		// `Modulate` variant must not take the 1 500 alpha-blended signs / floor lines down with it.
		AlphaGroup.Count = 0u;
	}
	if (!ModulateGroup.Pipeline.IsValid())
	{
		ModulateGroup.Count = 0u;
	}
	if (AlphaGroup.Count == 0u && ModulateGroup.Count == 0u)
	{
		if (!bDecalLostLogged)
		{
			bDecalLostLogged = true;
			MAHO_LOG_WARN("GPUDriven",
				"the decal pass could not build a pipeline for color format {}: the {} decal(s) are skipped "
				"this frame (the scene is otherwise unchanged)",
				static_cast<int>(ColorFormat), DecalRecords.size());
		}
		return {};
	}

	// The uploaded record table: one contiguous 176 B stride, re-created only when the count outgrows the
	// current buffer, and filled only when its contents are STALE (`bDecalBufferDirty`). Both halves are
	// R16: a steady-state frame neither re-allocates nor copies, and the frame that does copy cannot stall
	// the queue, because the buffer is persistently mapped (`CpuToGpu` -> `memcpy` + flush,
	// `VulkanResources.cpp:935-951`) rather than staged through a fence-waited transfer.
	const std::uint64_t RequiredBytes =
		static_cast<std::uint64_t>(DecalRecords.size()) * static_cast<std::uint64_t>(KGPUDrivenDecalGpuBytes);
	if (!DecalBuffer.IsValid() || DecalBufferCapacityBytes < RequiredBytes)
	{
		std::uint64_t Capacity = (std::max)(RequiredBytes, static_cast<std::uint64_t>(KGPUDrivenDecalGpuBytes));
		Capacity = (Capacity + 4095ull) & ~4095ull;
		if (DecalBuffer.IsValid())
		{
			// The buffer is read by a submission that may still be in flight, so it is retired through the
			// device's own destroy door rather than released inline.
			RHI->DestroyBuffer(DecalBuffer);
			DecalBuffer = {};
		}
		FRHIBufferDesc BufferDesc{};
		BufferDesc.SizeBytes = Capacity;
		BufferDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		BufferDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = "GPUDriven.Decals";
		DecalBuffer = RHI->CreateBuffer(BufferDesc);
		if (!DecalBuffer.IsValid())
		{
			DecalBufferCapacityBytes = 0;
			return {};
		}
		DecalBufferCapacityBytes = Capacity;
		// Fresh device memory holds undefined bytes, so the very next frame MUST fill it whatever the flag
		// said about the previous buffer.
		bDecalBufferDirty = true;
	}
	if (bDecalBufferDirty)
	{
		if (!RHI->UploadBuffer(DecalBuffer,
				std::as_bytes(std::span<const FGPUDrivenDecalGpu>(DecalRecords.data(), DecalRecords.size()))))
		{
			return {};
		}
		// The bytes are in the mapped allocation now, so this frame -- and every frame after it, until the
		// level authors a different decal set -- reads the table without touching it again.
		bDecalBufferDirty = false;
	}

	FRHIBufferDesc RecordDesc{};
	RecordDesc.SizeBytes = DecalBufferCapacityBytes;
	RecordDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	RecordDesc.DebugName = "GPUDriven.Decals";
	const FRDGBufferHandle Records = RDG.ImportExternalBuffer("GPUDriven.Decals", DecalBuffer, RecordDesc,
		ERHIBufferState::ShaderRead);
	if (!Records.IsValid())
	{
		return {};
	}

	const FMat4 InvViewProj = InvertDecalViewProj(DecalViewProj);
	const std::uint32_t DecalCount = static_cast<std::uint32_t>(DecalRecords.size());
	const std::uint32_t Width      = DecalExtent.Width;
	const std::uint32_t Height     = DecalExtent.Height;
	// Every handle the two lambdas touch is copied into a LOCAL first: a lambda may capture `this` or a local
	// variable, never a member by name, and capturing `this` inside the second (execute) lambda would keep the
	// module reachable from a worker that outlives the pass setup.
	const FRDGTextureHandle ColorGraph       = DecalColorGraph;
	const FRDGTextureHandle DepthGraph       = DecalDepthGraph;
	const FRHITextureHandle ShadowAtlas      = DecalShadowAtlas;
	const FRHIBufferHandle  ShadowBlock      = DecalShadowBlock;
	const FRHIBufferHandle  EnvBlock         = DecalEnvBlock;
	const FRHIBufferHandle  LocalLights      = DecalLocalLights;
	const FRDGTextureHandle ShadowAtlasGraph = DecalShadowAtlasGraph;
	const FMat4             ViewProj         = DecalViewProj;

	return RDG.AddPass("GPUDriven.DeferredDecals",
		[Dependency, ColorGraph, DepthGraph, Records, AlphaGroup, ModulateGroup, InvViewProj, ViewProj,
			DecalCount, Width, Height, ShadowAtlas, ShadowBlock, EnvBlock, ShadowAtlasGraph,
			LocalLights](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			// The depth is SAMPLED, never attached: this is the transition that makes the Reverse-Z buffer
			// readable, and the same claim is what orders the pass AFTER every view that wrote it.
			Pass.ReadTexture(DepthGraph, ERHITextureState::ShaderRead);
			// Writing the colour claims it as a WRITER, which orders the pass after the opaque draw (also a
			// writer) and before every post-process reader -- the whole hand-off is the frame graph's.
			Pass.WriteTexture(ColorGraph, ERHITextureState::ColorAttachment);
			Pass.ReadBuffer(Records, ERHIBufferState::ShaderRead);
			if (ShadowAtlasGraph.IsValid())
			{
				Pass.ReadTexture(ShadowAtlasGraph, ERHITextureState::ShaderRead);
			}
			return [ColorGraph, DepthGraph, Records, AlphaGroup, ModulateGroup, InvViewProj, ViewProj,
					   DecalCount, Width, Height, ShadowAtlas, ShadowBlock, EnvBlock, ShadowAtlasGraph,
					   LocalLights](const FRDGPassContext& Context)
			{
				if (DecalCount == 0u)
				{
					return;
				}
				IRHICommandList& List = Context.CommandList;

				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture    = Context.GetRHITexture(ColorGraph);
				// LOAD, never clear: the pass composites onto the geometry the draw already wrote.
				ColorAttachment.LoadOp     = ERHILoadOp::Load;
				ColorAttachment.StoreOp    = ERHIStoreOp::Store;
				ColorAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 0.0f };

				FRHIRenderingInfo Info{};
				Info.RenderArea       = FRHIExtent2D{ Width, Height };
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				// NO depth attachment: the pass has `bDepthTest = false` / `bDepthWrite = false` and reads the
				// frame's depth through a sampler instead of an attachment.
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Width), static_cast<float>(Height));
				List.SetScissor(0, 0, Width, Height);

				const FMat4 Push[2] = { InvViewProj, ViewProj };
				// ── ONE INSTANCED DRAW PER BLEND GROUP ─────────────────────────────────────────────────
				//
				// `FirstInstance` is the group's base record index and `gl_InstanceIndex` INCLUDES it (the
				// Vulkan rule), so the shared vertex stage indexes `uDecals[]` correctly for both groups
				// without a base-index uniform or a second push constant. Descriptors are (re)bound per
				// group because each group's PSO may have hydrated at a different rung of the ladder.
				for (const FDecalGroup* Group : { &AlphaGroup, &ModulateGroup })
				{
					if (!Group->Pipeline.IsValid() || Group->Count == 0u)
					{
						continue;
					}
					List.BindPipeline(Group->Pipeline);
					List.BindStorageBuffer(0, Context.GetRHIBuffer(Records));
					// Storage slot 1 = binding 13: the clustered light TABLE. Bound ONLY when THIS PSO
					// declared it (`GD_DECAL_LOCAL_LIGHTS`), which is the same boolean its layout used.
					if (Group->bLocalLights && LocalLights.IsValid())
					{
						List.BindStorageBuffer(1, LocalLights);
					}
					// Set 0 sampled slot 0 = binding 4: the frame's own Reverse-Z depth.
					List.BindSampledTexture(0, Context.GetRHITexture(DepthGraph),
						ERHISamplerType::NearestClamp);
					if (Group->bCsm && ShadowBlock.IsValid())
					{
						// Uniform slot 0 = the cascade block (the environment follows at slot 1), and sampled
						// slot 1 = binding 5 = the atlas. The layout used the SAME two booleans.
						List.BindUniformBuffer(0, ShadowBlock);
						if (EnvBlock.IsValid())
						{
							List.BindUniformBuffer(1, EnvBlock);
						}
						const FRHITextureHandle Atlas =
							ShadowAtlasGraph.IsValid() ? Context.GetRHITexture(ShadowAtlasGraph) : ShadowAtlas;
						if (Atlas.IsValid())
						{
							List.BindSampledTexture(1, Atlas, ERHISamplerType::LinearClamp);
						}
					}
					else if (EnvBlock.IsValid())
					{
						List.BindUniformBuffer(0, EnvBlock);
					}
					List.PushConstants(Group->Pipeline, 0, Detail::KDecalPushBlockBytes, Push);
					List.Draw(36u, Group->Count, 0u, Group->FirstInstance);
				}
				List.EndRendering();
			};
		});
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
		if (!CompileGpuDrivenStage(Detail::BuildHzbShaderSource(), EShaderStageType::Compute,
				"GPUDriven.Hzb", HzbSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the HZB kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = HzbSpirv;
		Desc.PushConstantBytes         = Detail::KHzbPushBlockBytes;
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
			List->PushComputeConstants(HzbPipeline, 0, Detail::KHzbPushBlockBytes, Params);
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
	bool bClear, std::string_view Name, FRHIPipelineHandle Pipeline, FRHIPipelineHandle BlendPipeline,
	FRHIPipelineHandle AdditivePipeline, FRHIPipelineHandle PremultipliedPipeline,
	const FMeshGeometry& Geometry,
	const IVertexFactory* Factory, const FGpuDrivenDrawResolution& Variant,
	const FGPUDrivenPassOptions& Options, FRHITextureHandle ShadowAtlas, FRHIBufferHandle ShadowBlock,
	FRHIBufferHandle EnvironmentBlock, FRHIBufferHandle LocalLights, FRDGTextureHandle ShadowAtlasGraph,
	FRHIBufferHandle LightGrid, const FGPUDrivenSurfaceCacheGiBinding& Gi,
	const FGPUDrivenVirtualShadowMapBinding& Vsm, FTaskHandle ExtraDependency,
	const FGPUDrivenVoxelSdfBinding& VoxelSdf)
{
	// The pass type and the "no colour attachment" fact are DERIVED from the axes, never passed beside them:
	// two spellings of "this is the depth-only pass" is the drift this batch removes.
	const EVertexFactoryPassType PassType   = ToVertexFactoryPassType(Variant.Axes.Pass);
	const bool                   bDepthOnly = Variant.Axes.Pass == EGpuDrivenDrawPassType::DepthOnly;
	// `Geometry` / `Factory` / `Pipeline` are captured BY VALUE: the pool may grow between setup and
	// execution, and a frame must draw with the layout its PSO was compiled for. The factory is a raw
	// pointer by `IVertexFactory`'s own contract (the module-level pointer is what `SetVertexFactory`
	// swaps), so capturing the pointer keeps the policy alive for exactly as long as the contract says.
	const IVertexFactory* const FactoryPtr = Factory;
	// W0.1: the FROXEL GRID is imported into the graph BEFORE the pass is set up, and as a REAL RDG resource
	// rather than a raw handle. `GPUDriven.ClusteredLightCull` imported the same buffer under the same name
	// and declared it `StorageReadWrite`; importing it again returns the SAME graph handle
	// (`FRDGBuilder::ImportExternalBuffer` dedupes by RHI handle), so the pass's `ReadBuffer` records the
	// `StorageWrite -> ShaderRead` barrier AND the read-after-write edge from the cull dispatch. That is the
	// "the grid has a real dependency ahead of the main draw" contract of W0.1, expressed in the frame graph
	// itself instead of a hand-maintained CPU task handle.
	FRDGBufferHandle LightGridGraph{};
	if (LightGrid.IsValid())
	{
		FRHIBufferDesc GridDesc{};
		GridDesc.SizeBytes = ClusteredLightGridBufferBytes();
		GridDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		GridDesc.DebugName = "GPUDriven.ClusteredLightGrid";
		LightGridGraph = Rdg.ImportExternalBuffer("GPUDriven.ClusteredLightGrid", LightGrid, GridDesc,
			ERHIBufferState::StorageReadWrite);
	}
	// Wave 2A: the physical page pool is imported into the graph as a READ-ONLY dependency, which is what
	// orders this draw against the producer's `MeshFeature.VirtualShadowMap` pass (that pass claims the SAME
	// graph resource as a writer) without either side owning the pool's layout: the producer's mechanism
	// already transitions it and leaves it in `ShaderRead`, which is the state declared here.
	FRDGTextureHandle PoolGraph{};
	if (Vsm.bArmed && Vsm.Pool.IsValid())
	{
		FRHITextureDesc PoolDesc{};
		PoolDesc.Width     = Vsm.PoolWidth;
		PoolDesc.Height    = Vsm.PoolHeight;
		PoolDesc.Format    = ERHIFormat::R32_UInt;
		PoolDesc.Usage     = ERHITextureUsage::Sampled;
		PoolDesc.DebugName = "GPUDriven.VsmPhysicalPool";
		PoolGraph = Rdg.ImportExternalTexture("GPUDriven.VsmPhysicalPool", Vsm.Pool, PoolDesc,
			ERHITextureState::ShaderRead);
	}
	return Rdg.AddPass(Name,
		[this, Color, Depth, Scene, MeshRangesGraph, Commands, Count, Dependency, DrawPush, ViewBlock,
			Extent, bClear, Pipeline, BlendPipeline, AdditivePipeline, PremultipliedPipeline, Geometry,
			PassType, FactoryPtr, bDepthOnly, Options, Variant,
			ShadowAtlas, ShadowBlock, EnvironmentBlock, LocalLights, ShadowAtlasGraph, LightGridGraph, Gi,
			Vsm, PoolGraph, ExtraDependency, VoxelSdf](
				IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			// Plan B: the draw must not start before the Nano passes appended their cluster commands.
			if (ExtraDependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(ExtraDependency);
			}
			Pass.ReadBuffer(Commands, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Count, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
			if (LightGridGraph.IsValid())
			{
				// See the note at the import: this is what orders the shading AFTER the grid fill.
				Pass.ReadBuffer(LightGridGraph, ERHIBufferState::ShaderRead);
			}
			// Wave 2A: the physical page pool the VSM variant samples. Claiming it is what orders THIS draw
			// after the producer's `MeshFeature.VirtualShadowMap` pass (which claims the same graph resource
			// as a writer) -- without the claim the RDG would be free to run the pool raster after the draw and
			// the shadow would be a frame stale. The declared state is the one the mechanism leaves it in.
			if (PoolGraph.IsValid())
			{
				Pass.ReadTexture(PoolGraph, ERHITextureState::ShaderRead);
			}
			// The cascade block is NOT claimed through the RDG: it is a `CpuToGpu` uniform buffer the CPU
			// writes through its mapped pointer right before the pass records, exactly like the cull view
			// block above (a barrier there would be a no-op on host-visible memory and a lie about the
			// dependency the real one is: the host write happened before the submit).
			//
			// The SHADOW ATLAS, however, IS claimed: when the view published its target NAME, this pass
			// samples an image the four cascade passes just wrote as a depth attachment, so the RDG must
			// record BOTH the `DepthStencilAttachment -> ShaderRead` barrier and the read-after-write
			// edge. Declaring it is what makes the shadow correct on the FIRST frame as well as legal on
			// a validation-enabled device.
			if (ShadowAtlasGraph.IsValid())
			{
				Pass.ReadTexture(ShadowAtlasGraph, ERHITextureState::ShaderRead);
			}
			if (!bDepthOnly)
			{
				Pass.WriteTexture(Color, ERHITextureState::ColorAttachment);
			}
			// A depth-only pass still needs a depth target: it is the ONLY attachment it owns.
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

			return [this, Color, Depth, Scene, MeshRangesGraph, Commands, Count, DrawPush, ViewBlock,
					   Extent, bClear, Pipeline, BlendPipeline, AdditivePipeline, PremultipliedPipeline,
					   Geometry, PassType, FactoryPtr, bDepthOnly, Variant,
					   Options, ShadowAtlas, ShadowBlock, EnvironmentBlock, LocalLights, ShadowAtlasGraph,
					   LightGridGraph, Gi, Vsm, VoxelSdf](const FRDGPassContext& Context)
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
				// Reverse-Z: clear to the FAR plane (0.0); the pipeline compares with `Greater`. A STANDARD
				// `[0, 1]` CSM cascade is the opposite convention (`LessOrEqual`, near == 0), so its clear
				// must be the FAR value of that convention, i.e. `1.0`.
				DepthAttachment.ClearDepth = Options.bStandardDepthCompare ? 1.0f : 0.0f;

				FRHIRenderingInfo Info{};
				// The RENDER AREA stays the WHOLE target even when this view rasterises one quadrant: that
				// is what makes a `Load` of the other three tiles a real preserve (a render area shrunk to
				// the quadrant would be legal too, but keeping it full is what lets a caller clear the
				// atlas ONCE and then draw four cascades into it).
				Info.RenderArea = Extent;
				// ZERO colour attachments for a depth-only pass: the pipeline was created with
				// `ColorFormat == Unknown`, and an attachment array of one against that is a validation
				// error.
				Info.ColorAttachments = bDepthOnly
					? std::span<const FRHIRenderingColorAttachment>{}
					: std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = &DepthAttachment;
				List.BeginRendering(Info);

				// The SUB-VIEWPORT: a `0` width means "the whole target" (every pre-existing caller), and a
				// non-zero one scissions the rasteriser to that quadrant while the render area still covers
				// the image. Scissor AND viewport both have to move: the viewport decides the NDC mapping
				// (a depth value depends on it) and the scissor decides which pixels may be written.
				const std::uint32_t ViewX = Options.HasSubViewport() ? Options.ViewportX : 0u;
				const std::uint32_t ViewY = Options.HasSubViewport() ? Options.ViewportY : 0u;
				const std::uint32_t ViewW = Options.HasSubViewport() ? Options.ViewportWidth : Extent.Width;
				const std::uint32_t ViewH = Options.HasSubViewport() ? Options.ViewportHeight : Extent.Height;
				List.SetViewport(static_cast<float>(ViewX), static_cast<float>(ViewY),
					static_cast<float>(ViewW), static_cast<float>(ViewH));
				List.SetScissor(static_cast<std::int32_t>(ViewX), static_cast<std::int32_t>(ViewY),
					static_cast<std::uint32_t>(ViewW), static_cast<std::uint32_t>(ViewH));

				// 鈹€鈹€ The bucket recording body: ONE implementation, TWO PSOs 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
				//
				// The opaque PSO and the transparent one (`BlendMode == Alpha`) differ ONLY in compiled
				// state -- the blend recipe and `depthWriteEnable` -- never in their descriptor-set layout,
				// their vertex layout or their push-constant range. `BindPipeline` is nonetheless NOT a no-op
				// for the BINDINGS: `FVulkanCommandList::BindPipeline` calls `ResetPendingBindings()` (a new
				// pipeline may declare a different Set 0 shape), which clears every pending descriptor write
				// and clears `bDescriptorsDirty`. Every descriptor therefore has to be re-bound after a
				// switch, which is exactly why the binds live in THIS body instead of once before the loop:
				// binding them once and switching the PSO afterwards would issue the transparent multi-draw
				// against NO descriptor set at all.
				//
				// `BucketMask` selects the exact command windows this range draws; each window is drawn under a PSO
				// whose blend recipe matches the bucket's meaning. A DEPTH-ONLY pass only ever passes the opaque
				// mask, which is what keeps a glass window pane out of the CSM cascades: only the opaque window
				// FRAME and the building structure may occlude the sun.
				//
				// NM-12: the window stride is the SAME effective capacity the cull published in
				// `uView.uParams.y`; deriving it from the instance cap instead would read the wrong command
				// for every bucket above 0 the moment a capacity override or a growth changed the layout.
				constexpr std::uint32_t KBucketStride =
					static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand));
				const std::uint32_t WindowCapacity =
					(std::max)(1u, static_cast<std::uint32_t>((std::max)(ViewBlock.Params.Y, 1.0f)));
				const std::uint64_t BucketWindowBytes =
					static_cast<std::uint64_t>(WindowCapacity) * KBucketStride;
				const auto RecordBucketRange = [&](FRHIPipelineHandle RangePipeline,
					std::uint32_t BucketMask) -> bool
				{
					List.BindPipeline(RangePipeline);
					List.BindStorageBuffer(0, InstanceBuffer);
					List.BindStorageBuffer(1, Context.GetRHIBuffer(MeshRangesGraph));
					List.BindStorageBuffer(2, MaterialBuffer);
					// 鈹€鈹€ THE DESCRIPTORS: decided by `Variant.Axes`, placed by `Variant.Layout` 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
					//
					// Not one `if` below tests a handle to decide WHETHER a channel is armed: the axis says
					// that, and the resource front gate cleared the axis when the handle could not be made
					// (so "axis on" implies "handle valid"). The handle check that remains is the crash guard
					// an ordinary frame never takes -- the invariant is asserted by the front gate, not
					// re-derived here.
					const FGpuDrivenDrawLayout& Layout = Variant.Layout;
					if (Variant.Axes.ShadowAtlas != EGpuDrivenDrawShadowAtlasType::Off)
					{
						// The cascade block, at the slot the `GD_CSM_SHADOW` region declares it in.
						List.BindUniformBuffer(Layout.ShadowAtlasUniformSlot, ShadowBlock);
						// The atlas is taken from the GRAPH when the view named its target: a raw handle is
						// pinned to one ring slot, while the frame graph resolves THIS frame's slot --
						// sampling the pinned one would read another slot's image (an image nobody
						// transitioned).
						const FRHITextureHandle AtlasTexture =
							ShadowAtlasGraph.IsValid() ? Context.GetRHITexture(ShadowAtlasGraph) : ShadowAtlas;
						if (AtlasTexture.IsValid())
						{
							List.BindSampledTexture(0, AtlasTexture, ERHISamplerType::LinearClamp);
						}
					}
					// The PHYSICAL variant's environment block: the slot follows the cascade block.
					if (Variant.Axes.Environment == EGpuDrivenDrawEnvironmentType::Physical)
					{
						List.BindUniformBuffer(Layout.EnvironmentUniformSlot, EnvironmentBlock);
					}
					// The shared local-light record: Set 0 storage slot 3 (`binding = 15`), declared only by
					// `GD_CLUSTERED_LIGHTS`.
					if (Variant.Axes.LocalLightMode != EGpuDrivenDrawLocalLightType::None)
					{
						List.BindStorageBuffer(3, LocalLights);
					}
					// W0.1: the froxel grid, Set 0 storage slot 4 (`binding = 16`), declared only by
					// `GD_FROXEL_LIGHT_GRID` (which subsumes the table above, so the axis cannot ask for the
					// grid without the table).
					if (Variant.Axes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid
						&& LightGridGraph.IsValid())
					{
						List.BindStorageBuffer(4, Context.GetRHIBuffer(LightGridGraph));
					}
					// W0.2 / M10-G1: the SurfaceCache indirect channel. EVERY bind below exists only because
					// `IndirectDiffuse != Off`, which is the structural guarantee that a declared descriptor is
					// always written and an undeclared one never is -- the two ways this class of feature
					// usually breaks a validation run.
					if (Variant.Axes.IndirectDiffuse != EGpuDrivenDrawGiType::Off)
					{
						List.BindUniformBuffer(Layout.GiUniformSlot, Gi.Block);
						List.BindStorageBuffer(5, Gi.Cards);      // binding 17
						List.BindStorageBuffer(6, Gi.MeshCards);  // binding 18
						List.BindSampledTexture(Layout.GiTextureRelativeSlot, Gi.Radiance,
							ERHISamplerType::LinearClamp);
						List.BindSampledTexture(Layout.GiTextureRelativeSlot + 1u, Gi.Depth,
							ERHISamplerType::LinearClamp);
					}
					// Gap #2 / 2.2: the SPG atlas + the hybrid-reflection colour, on the slots the PSO's own
					// `GD_INDIRECT_TEX_BINDING` was emitted with. `BindSampledTexture` takes the RELATIVE Set 0
					// slot, which is exactly what the layout stores (the `#define` is the absolute one).
					if (Variant.Axes.IndirectSpecular != EGpuDrivenDrawSpecularType::Off)
					{
						List.BindSampledTexture(Layout.IndirectFirstRelativeSlot, Gi.ScreenProbe,
							ERHISamplerType::LinearClamp);
						List.BindSampledTexture(Layout.IndirectFirstRelativeSlot + 1u, Gi.Reflection,
							ERHISamplerType::LinearClamp);
					}
					// Wave 2A / S1..S7: the virtual-shadow-map channel. The block carries the 17-level
					// clipmap's projection table plus the SMRT tuning, the page table is the mechanism's
					// reserved `binding = 19`, and the pool is a POINT-sampled `R32_UInt` texel fetch (a shadow
					// depth must be read back verbatim: a bilinear blend between two pages would invent an
					// occluder).
					if (Variant.Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off)
					{
						List.BindUniformBuffer(Layout.VsmUniformSlot, Vsm.Block);
						List.BindStorageBuffer(7, Vsm.PageTable); // binding 19
						List.BindSampledTexture(Layout.VsmPoolRelativeSlot, Vsm.Pool,
							ERHISamplerType::NearestClamp);
					}
					// W3-R3: the VoxelSDF clipmap cascades. EVERY bind here exists only because the PSO was
					// compiled with `GD_VOXEL_SDF_AO`, and a slot whose ring is not sampleable this frame takes
					// the module's own `1 x 1 x 1` `+MaxDistance` fallback -- the two ways this class of
					// feature breaks a validation run are an unwritten declared slot and a `sampler3D` holding
					// a 2D view, and this pair rules out both.
					if (Variant.Axes.AmbientOcclusion != EGpuDrivenDrawAoType::Off)
					{
						for (std::uint32_t CascadeIndex = 0; CascadeIndex < Layout.VoxelSdfCascadeCount;
							++CascadeIndex)
						{
							const FRHITextureHandle CascadeTexture = VoxelSdf.Textures[CascadeIndex].IsValid()
								? VoxelSdf.Textures[CascadeIndex]
								: VoxelSdf.Fallback;
							if (CascadeTexture.IsValid())
							{
								List.BindSampledTexture(Layout.VoxelSdfFirstRelativeSlot + CascadeIndex,
									CascadeTexture, ERHISamplerType::LinearClamp);
							}
						}
					}
					// THE vertex streams + the index buffer come from the FACTORY, not from three hard-coded
					// `BindVertexBuffer` calls: the SAME geometry binds one stream for `PositionOnly` and five
					// for `Default`, and the slots are the compact ones the PSO's layout declared.
					if (!FactoryPtr->BindStreams(List, Geometry, PassType))
					{
						return false;
					}
					List.PushConstants(RangePipeline, 0, KDrawPushBytes, &DrawPush);
					// ONE `DrawIndexedIndirectCount` per bucket in THIS range: the GPU cull pass wrote every
					// count, so the CPU issues a fixed number of calls and never re-derives the visible set.
					for (std::uint32_t Bucket = 0; Bucket < KGPUDrivenBucketCount; ++Bucket)
					{
						// A MASK, not a "transparent or not" flag: Gap #1 / 1.1 split the one blended bucket
						// into three recipes, so a range is now "these exact windows, with this one PSO".
						if ((BucketMask & (1u << Bucket)) == 0u)
						{
							continue;
						}
						List.DrawIndexedIndirectCount(CommandBuffer, BucketWindowBytes * Bucket,
							CountBuffer, static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Bucket,
							WindowCapacity, KBucketStride);
					}
					return true;
				};

				// Phase A: the OPAQUE / MASKED bucket (window 0) first. On a depth-only view this is the WHOLE pass:
				// a shadow cascade deliberately omits every blended window -- the "a shop window must not put the
				// factory in shadow" rule from the block above.
				//
				// Gap #1 / 1.1 split the old "everything except bucket 1" range into FOUR explicit windows, one
				// per blend recipe: `1 << 0` opaque/masked (opaque PSO), `1 << 1` translucent (AlphaBlend),
				// `1 << 2` additive (Additive), `1 << 3` premultiplied (PremultipliedAlpha). Before that split
				// windows 2 and 3 were drawn with the OPAQUE pipeline, so anything an additive material put
				// there was rasterised `One / Zero` -- an opaque cut-out wherever the glow card overlapped.
				if (!RecordBucketRange(Pipeline, 1u << 0u))
				{
					List.EndRendering();
					return;
				}
				// Phase B..D: the three BLENDED windows, each against the depth the opaque phase just wrote.
				// Only a COLOUR view reaches here (a `PositionOnly` PSO has no blend state and no fragment
				// stage), and a frame whose recipe PSO failed to compile keeps the pre-fix behaviour -- drawing
				// the window with the opaque PSO -- instead of dropping every window in the level.
				if (!bDepthOnly)
				{
					const auto RecordBlendedWindow = [&](FRHIPipelineHandle RecipePipeline, std::uint32_t Bucket) -> bool
					{
						return RecordBucketRange(RecipePipeline.IsValid() ? RecipePipeline : Pipeline,
							1u << Bucket);
					};
					if (!RecordBlendedWindow(BlendPipeline, KGPUDrivenTransparentBucket)
						|| !RecordBlendedWindow(AdditivePipeline, KGPUDrivenAdditiveBucket)
						|| !RecordBlendedWindow(PremultipliedPipeline, KGPUDrivenPremultipliedBucket))
					{
						List.EndRendering();
						return;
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
		if (!CompileGpuDrivenStage(Detail::BuildDepthToColorShaderSource(),
				EShaderStageType::Compute, "GPUDriven.DepthToColor", DepthToColorSpirv))
		{
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv               = DepthToColorSpirv;
		Desc.PushConstantBytes          = Detail::KDepthToColorPushBlockBytes;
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
		if (!CompileGpuDrivenStage(Detail::BuildHzbShaderSource(), EShaderStageType::Compute,
				"GPUDriven.Hzb", HzbSpirv))
		{
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv             = HzbSpirv;
		Desc.PushConstantBytes        = Detail::KHzbPushBlockBytes;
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
		// NM-01: same assembly as the Phase-1 cull --the shared `KClusterLodCutGlsl` snippet is the ONLY
		// copy of the cut, so a Phase-2 recovery always re-tests with the arithmetic that rejected it.
		const std::string Phase2Source = Detail::BuildPhase2ShaderSource();
		if (!CompileGpuDrivenStage(Phase2Source, EShaderStageType::Compute, "GPUDriven.Phase2Cull",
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
			// W0-1: the extent changed at a frame boundary, but earlier ring slots may still be sampling or
			// writing this pyramid (Phase 2 samples the whole multi-mip image), so the retirement is
			// epoch-gated instead of an inline `DestroyTexture`.
			if (RHI->IsInitialized())
			{
				DeferredDestroy.EnqueueTexture(Texture, RHI->GetCurrentFrameEpoch(), *RHI);
			}
			else
			{
				RHI->DestroyTexture(Texture);
			}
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
		if (!CompileGpuDrivenStage(Detail::BuildDepthToColorShaderSource(),
				EShaderStageType::Compute, "GPUDriven.DepthToColor", DepthToColorSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the depth->RGBA8 kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv             = DepthToColorSpirv;
		Desc.PushConstantBytes        = Detail::KDepthToColorPushBlockBytes;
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
		List->PushComputeConstants(DepthToColorPipeline, 0, Detail::KDepthToColorPushBlockBytes, Params);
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

	// 鈹€鈹€ Plan B: 1 NanoMesh OBJECT = 1 instance 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// The object instance points at the asset's FIRST range so `Meta.x` stays a legal range id (the
	// feedback kernel and the fallback paths still address cluster 0), and the node-table slot + the
	// flag ride in the high bits of the material word. `Meta.w` keeps the material in its low 16 bits,
	// so every shader that reads it masks with `KInstanceMaterialMask` and the material is unchanged.
	std::uint32_t NanoSlot = KGPUDrivenInvalidMeshId;
	if (Source.bNanoObject && Source.NanoHandle.IsValid() && bNanoObjectQueue)
	{
		for (const FNanoMeshAllocation& Allocation : NanoMeshAllocations)
		{
			if (Allocation.bLive && Allocation.FirstRangeId == Source.NanoHandle.FirstRangeId)
			{
				NanoSlot = Allocation.HierarchySlot;
				break;
			}
		}
	}
	if (NanoSlot != KGPUDrivenInvalidMeshId)
	{
		const std::uint32_t Material = (Source.MaterialId < MaterialRecords.size())
			? Source.MaterialId : 0u;
		// 鈹€鈹€ THE HARD GUARD (W2B.4b) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// A slot past the 12-bit window is REFUSED here, loudly, instead of being shifted and silently
		// wrapping: `(NanoSlot + 1) << 16` of 4095 lands on bit 28, which is `KInstanceFlagMaskedAlphaClip`,
		// and 4096 lands on the NanoObject flag itself. Both produce an object drawn through a stranger's
		// node table (or dropped), which is precisely the 8-bit wrap this encoding ends. The object then
		// stays a whole-mesh instance (`MeshRange` is still the asset's first range), so it is still DRAWN --
		// it simply loses the GPU-side cluster expansion for this frame, which is visible and countable.
		if (NanoSlot > KInstanceMaxNanoSlot)
		{
			if (!bNanoSlotOverflowLogged)
			{
				bNanoSlotOverflowLogged = true;
				MAHO_LOG_WARN("GPUDriven",
					"hierarchy slot {} exceeds the {} encodable NanoSlots: the object is drawn as a whole "
					"mesh this frame instead of being wrapped onto another asset's node table",
					NanoSlot, KInstanceMaxNanoSlot + 1u);
			}
		}
		else
		{
			Target.MeshRange  = Source.NanoHandle.FirstRangeId;
			Target.UserData   = Source.UserData;
			Target.Bucket     = (std::min)(Source.Bucket, static_cast<std::uint32_t>(KGPUDrivenBucketCount - 1));
			// The WRITER and the READER share ONE codec (`PackInstanceNanoSlot` / `UnpackInstanceNanoSlot`),
			// so the 12-bit window cannot drift between this line and the two GLSL kernels that read it.
			Target.MaterialId = (Material & KInstanceMaterialMask)
				| PackInstanceNanoSlot(NanoSlot)
				| KInstanceFlagNanoObject
				// W2B.4: the material's programmable-raster bits ride in the SAME word (bits 28 / 29), so a
				// masked / WPO object published as ONE instance still tells the rasteriser what it is.
				| MakeInstanceRasterBits(Material);
			return Target;
		}
	}

	// A range stays ADDRESSABLE while it exists, even when its page is NOT resident: the instance is what
	// the feedback kernel walks to request that page, and the cull skips it by its own flag. Testing
	// `IndexCount > 0` alone here would silently drop every not-yet-streamed cluster from the GPU scene --
	// which is exactly the bug that made the feedback buffer stay empty (a not-resident page has no index
	// window YET, but it is a live range).
	const bool bAddressable = Source.MeshId < Ranges.size() && Source.MeshId < RangeLive.size()
		&& RangeLive[Source.MeshId]
		&& (Ranges[Source.MeshId].IndexCount > 0u
			|| (Ranges[Source.MeshId].Flags & KMeshRangeFlagNotResident) != 0u);
	Target.MeshRange = bAddressable ? Source.MeshId : KGPUDrivenInvalidMeshId;
	Target.UserData  = Source.UserData;
	Target.Bucket    = (std::min)(Source.Bucket, static_cast<std::uint32_t>(KGPUDrivenBucketCount - 1));
	Target.MaterialId = (Source.MaterialId < MaterialRecords.size()) ? Source.MaterialId : 0u;
	// W2B.4: the material's programmable-raster bits (masked / WPO) travel in the high bits of the SAME word,
	// so every kernel that already reads `Meta.w & KInstanceMaterialMask` keeps its exact behaviour while the
	// rasteriser can now see the two new bits.
	Target.MaterialId |= MakeInstanceRasterBits(Target.MaterialId & KInstanceMaterialMask);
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
		// An empty scene has no tree: drop it so the next frame records no hierarchy pass at all.
		SceneTlas.Clear();
		BvhStats = FGPUDrivenBvhStats{};
		return;
	}

	// THE NEVER-SILENT TRUNCATION RULE (`docs/MAHO_FIVE_SUBSYSTEMS_AAA_CLOSED_LOOP_TASK_PLAN.md`).
	//
	// The table is `MaxInstances * 128 B` of GPU state, so an oversized span must not be written past its
	// end -- but clipping it WITHOUT A WORD is how a whole level's far half disappeared while every
	// counter still read "healthy". The clamp stays (memory safety), and the DROP is now an ERROR that
	// names both numbers, so a CI run and a human log both see it immediately. The publisher is expected
	// to keep its own scene inside the ceiling it asked for (see `MeshFeature`'s demotion of a mesh whose
	// cluster expansion would not fit); this line is the backstop that proves whether it did.
	if (InInstances.size() > static_cast<std::size_t>(MaxInstances))
	{
		MAHO_LOG_ERROR("GPUDriven",
			"SetInstances TRUNCATED: {} instance(s) submitted, the ceiling is {} -- {} instance(s) were "
			"DROPPED and are not in the GPU scene (a level that reports missing geometry is short by "
			"exactly this many). Raise the ceiling or publish fewer instances per object.",
			InInstances.size(), MaxInstances, InInstances.size() - MaxInstances);
	}

	const std::size_t Count = (std::min)(InInstances.size(), static_cast<std::size_t>(MaxInstances));
	InstanceTable.reserve(Count);
	for (std::size_t Index = 0; Index < Count; ++Index)
	{
		InstanceTable.push_back(MakeInstanceGpu(InInstances[Index]));
	}
	// A wholesale replacement invalidates every row, so the next frame scatters the whole table ONCE.
	// It also REBUILDS the TLAS: the instance SET changed, which an in-place refit cannot express.
	bFullRebuildPending = true;
	// The scene lives per ring slot: every slot must be re-filled before its cull result is trustworthy.
	SlotSequence.fill(0);
	SceneSequence = 0;
	BatchLog.clear();
	LastStats.Instances = static_cast<std::uint32_t>(InstanceTable.size());

	// -- 1B: the TLAS is rebuilt HERE, at a frame boundary, never inside a pass ----------------
	BuildSceneTlas();
}

void FGPUDrivenModule::UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> InUpdates)
{
	if (!bResourcesReady || InUpdates.empty() || InstanceTable.empty())
	{
		return;
	}
	bool bRowChanged = false;
	for (const FGPUDrivenInstanceUpdate& Update : InUpdates)
	{
		if (Update.Index >= InstanceTable.size())
		{
			continue; // a stale row is dropped, never folded onto another object
		}
		InstanceTable[Update.Index] = MakeInstanceGpu(Update.Instance);
		PendingUpdates.push_back(Update);
		bRowChanged = true;
	}
	LastStats.Instances = static_cast<std::uint32_t>(InstanceTable.size());

	// -- 1B: an in-place REFIT, never a rebuild: the topology (and `NodeCount`) stays identical --
	if (bRowChanged)
	{
		RefitSceneTlas();
	}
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

// ----------------------------------------------------------------------------------------------
// Hierarchical (TLAS) instance culling --the `SpatialAccel` bridge
// ----------------------------------------------------------------------------------------------
//
// The whole section is LATE-BOUND on purpose: every entry point asks `Maho::GetSpatialAccel()` and does
// NOTHING when the plugin is absent (a log line is the only trace, and `bActive` stays false). That is
// what makes a process without `SpatialAccel.dll` run the flat cull with zero cost and zero error, which
// is the hard compatibility requirement of the mechanism.
//
// Why a MASK and not a compacted list: the cull kernel already owns all four Set 0 storage-buffer slots
// and the engine's descriptor ABI is fixed (four storage buffers / eight sampled textures). A per-instance
// candidate BIT therefore travels as an `R32_UInt` SAMPLED texture, which is one of the mandatory
// storage-image formats on Vulkan 1.1 and costs the cull exactly one `texelFetch` per instance.

void FGPUDrivenModule::SetHierarchicalCullingEnabled(bool bEnabled)
{
	if (bHierarchicalCulling == bEnabled)
	{
		return;
	}
	bHierarchicalCulling = bEnabled;
	BvhStats.bActive     = false;
	MAHO_LOG_INFO("GPUDriven", "hierarchical TLAS culling {}", bEnabled ? "enabled" : "disabled");
}

bool FGPUDrivenModule::IsHierarchicalCullingEnabled() const noexcept
{
	return bHierarchicalCulling;
}

FGPUDrivenBvhStats FGPUDrivenModule::GetLastFrameBvhStats() const noexcept
{
	return BvhStats;
}

FSpatialAabb FGPUDrivenModule::MakeInstanceAabb(const FGPUDrivenInstanceGpu& Instance) noexcept
{
	const FVec3 Center{ Instance.Bounds.X, Instance.Bounds.Y, Instance.Bounds.Z };
	const float Radius = Instance.Bounds.W;
	if (!(Radius > 0.0f))
	{
		// `radius <= 0` means "always visible" to the cull, so its tree box must never be rejected either:
		// a practically infinite box keeps that semantic WITHOUT excluding it from the tree (an excluded
		// instance would own no mask texel, which is exactly the clear pass this design avoids).
		constexpr float KInfinite = 1.0e18f;
		return FSpatialAabb{ FVec3{ -KInfinite, -KInfinite, -KInfinite },
			FVec3{ KInfinite, KInfinite, KInfinite } };
	}
	return FSpatialAabb{ FVec3{ Center.X - Radius, Center.Y - Radius, Center.Z - Radius },
		FVec3{ Center.X + Radius, Center.Y + Radius, Center.Z + Radius } };
}

void FGPUDrivenModule::BuildSceneTlas()
{
	BvhStats.NodeCount = 0;
	BvhStats.PrimCount = 0;
	BvhStats.bActive   = false;

	if (!bHierarchicalCulling || InstanceTable.empty())
	{
		SceneTlas.Clear();
		return;
	}
	ISpatialAccelService* const Spatial = GetSpatialAccel();
	if (Spatial == nullptr)
	{
		SceneTlas.Clear();
		return;
	}

	SceneTlasBounds.resize(InstanceTable.size());
	for (std::size_t Row = 0; Row < InstanceTable.size(); ++Row)
	{
		SceneTlasBounds[Row] = MakeInstanceAabb(InstanceTable[Row]);
	}
	if (!Spatial->BuildDynamicLBVH(SceneTlasBounds, SceneTlas) || SceneTlas.Nodes.empty())
	{
		SceneTlas.Clear();
		return;
	}

	++BvhStats.RebuildCount;
	BvhStats.NodeCount = SceneTlas.GetNodeCount();
	BvhStats.PrimCount = SceneTlas.GetPrimCount();
	bTlasUploadPending = true;
	// Gap #2 / 2.1: ONE line the acceptance run can read, stating that the hierarchy is real this frame
	// rather than silently degraded to the flat per-instance frustum test.
	//
	// `SpatialAccel.dll` is an ANONYMOUS optional service: with it installed `BuildDynamicLBVH` produced
	// the `NodeCount` internal nodes below, `GPUDriven.BvhCull` traverses them per view and a whole
	// sub-tree that misses the frustum is rejected in one tap. Without it this function returns early,
	// `bActive` stays false and the flat cull runs -- correct, slower, and now VISIBLE.
	if (!bTlasActiveLogged)
	{
		bTlasActiveLogged = true;
		MAHO_LOG_INFO("GPUDriven",
			"hierarchical TLAS culling ACTIVE: {} node(s) / {} instance primitive(s) from the "
			"'SpatialAccel' service, traversed per view by GPUDriven.BvhCull (flat per-instance frustum "
			"test replaced)",
			BvhStats.NodeCount, BvhStats.PrimCount);
	}
	// Upload NOW, at the frame boundary this call already is: a `SetInstances` is a level-load / a scene
	// publish, so its one blocking transfer must NOT be charged to the next steady-state frame (the G1
	// gate asserts a steady frame stages nothing).
	(void)UploadSceneTlasIfPending();
}

void FGPUDrivenModule::RefitSceneTlas()
{
	if (!bHierarchicalCulling || SceneTlas.Nodes.empty() || InstanceTable.empty())
	{
		return;
	}
	ISpatialAccelService* const Spatial = GetSpatialAccel();
	if (Spatial == nullptr)
	{
		// The plugin disappeared (an uninstall during play): drop the tree so the next frame falls back.
		SceneTlas.Clear();
		BvhStats        = FGPUDrivenBvhStats{};
		return;
	}
	if (SceneTlas.PrimBounds.size() != InstanceTable.size())
	{
		// The row count changed without a `SetInstances`: a refit cannot express that, so rebuild.
		BuildSceneTlas();
		return;
	}
	SceneTlasBounds.resize(InstanceTable.size());
	for (std::size_t Row = 0; Row < InstanceTable.size(); ++Row)
	{
		SceneTlasBounds[Row] = MakeInstanceAabb(InstanceTable[Row]);
	}
	if (Spatial->RefitBvh(SceneTlas, SceneTlasBounds))
	{
		++BvhStats.RefitCount;
		bTlasUploadPending = true;
		// Same rule as the rebuild: the delta reaches the device at THIS boundary, never inside a frame.
		(void)UploadSceneTlasIfPending();
	}
}

bool FGPUDrivenModule::UploadSceneTlasIfPending()
{
	if (!bTlasUploadPending)
	{
		return TlasNodeBuffer.IsValid() && TlasPrimBuffer.IsValid();
	}
	bTlasUploadPending = false;

	ISpatialAccelService* const Spatial = GetSpatialAccel();
	if (Spatial == nullptr || RHI == nullptr || SceneTlas.Nodes.empty())
	{
		return false;
	}
	if (!Spatial->UploadBvhToGpu(*RHI, SceneTlas, TlasNodeBuffer, TlasPrimBuffer))
	{
		// Keep the flag set: the next frame boundary retries instead of silently culling against a stale
		// (or missing) tree.
		bTlasUploadPending = true;
		MAHO_LOG_WARN("GPUDriven", "the TLAS node / primitive upload failed; falling back to the flat cull");
		return false;
	}
	return true;
}

bool FGPUDrivenModule::EnsureBvhMaskTexture(std::uint32_t ViewIndex, std::size_t Slot,
	std::uint32_t Height)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews || Slot >= KMaxSlots)
	{
		return false;
	}
	// Grow in powers of two so a scene that gains a few instances does not re-create the texture every
	// frame; it only ever GROWS (a shrinking scene keeps its mask and simply ignores the extra rows).
	std::uint32_t Rows = 1u;
	while (Rows < Height && Rows < (1u << 20u))
	{
		Rows <<= 1u;
	}
	if (BvhMaskTextures[ViewIndex][Slot].IsValid() && BvhMaskHeights[ViewIndex][Slot] >= Rows)
	{
		return true;
	}
	if (BvhMaskTextures[ViewIndex][Slot].IsValid())
	{
		RHI->DestroyTexture(BvhMaskTextures[ViewIndex][Slot]);
		BvhMaskTextures[ViewIndex][Slot] = {};
		BvhMaskHeights[ViewIndex][Slot]  = 0;
	}

	FRHITextureDesc Desc{};
	Desc.Width     = BvhMaskWidth;
	Desc.Height    = Rows;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R32_UInt;
	// A mandatory storage-image format on every Vulkan 1.1 device, readable as a `usampler2D`.
	Desc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
	Desc.DebugName = "GPUDriven.BvhMask";
	BvhMaskTextures[ViewIndex][Slot] = RHI->CreateTexture(Desc);
	if (!BvhMaskTextures[ViewIndex][Slot].IsValid())
	{
		MAHO_LOG_WARN("GPUDriven", "the BVH mask texture creation failed (view={} slot={} rows={})",
			ViewIndex, Slot, Rows);
		BvhMaskHeights[ViewIndex][Slot] = 0;
		return false;
	}
	BvhMaskHeights[ViewIndex][Slot] = Rows;
	return true;
}

bool FGPUDrivenModule::EnsureBvhCullPipeline()
{
	if (BvhCullPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr)
	{
		return false;
	}
	const std::string Source = Detail::BuildBvhCullShaderSource();
	if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.BvhCull", BvhCullSpirv))
	{
		MAHO_LOG_WARN("GPUDriven", "the BVH traversal kernel failed to compile; using the flat cull");
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv = BvhCullSpirv;
	// The node / primitive lists ride the STANDARD `SpatialAccel` slots (0 / 1), the candidate mask is
	// storage image slot 0 and the view block is uniform slot 0.
	Desc.PushConstantBytes          = 0;
	Desc.UniformBindingCount        = 1;
	Desc.StorageBufferBindingCount  = 2;
	Desc.StorageImageBindingCount   = 1;
	Desc.DebugName                  = "GPUDriven.BvhCull";
	BvhCullPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!BvhCullPipeline.IsValid())
	{
		MAHO_LOG_WARN("GPUDriven", "the BVH traversal pipeline could not be created; using the flat cull");
		return false;
	}
	MAHO_LOG_INFO("GPUDriven", "TLAS traversal kernel compiled ({} SPIR-V words)", BvhCullSpirv.size());
	return true;
}

void FGPUDrivenModule::ReleaseBvhResources(IRHI& Device)
{
	for (std::uint32_t ViewIndex = 0; ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
	{
		for (std::size_t Slot = 0; Slot < KMaxSlots; ++Slot)
		{
			if (BvhMaskTextures[ViewIndex][Slot].IsValid())
			{
				Device.DestroyTexture(BvhMaskTextures[ViewIndex][Slot]);
			}
			BvhMaskTextures[ViewIndex][Slot] = {};
			BvhMaskHeights[ViewIndex][Slot]  = 0;
		}
	}
	if (BvhMaskFallback.IsValid())
	{
		Device.DestroyTexture(BvhMaskFallback);
	}
	BvhMaskFallback = {};

	// The tree's two buffers were created by `SpatialAccel::UploadBvhToGpu`. Hand them back through the
	// service WHEN IT IS STILL INSTALLED (it owns the byte ledger); otherwise destroy them directly, so a
	// module unloaded after the plugin can never leak a device buffer.
	if (TlasNodeBuffer.IsValid() || TlasPrimBuffer.IsValid())
	{
		if (ISpatialAccelService* const Spatial = GetSpatialAccel())
		{
			Spatial->DestroyGpuBvh(Device, TlasNodeBuffer, TlasPrimBuffer);
			// Gap #2 / 2.1: `DestroyGpuBvh` only ENQUEUES the two handles -- the submission that last
			// read them may still be in flight -- and the service's own flush is `Shutdown`, which the
			// interface documents as "a consumer that is finished with the service must call this while
			// the IRHI is still alive". Without it the queue can NEVER drain, and the module unload runs
			// after `ShutdownDevice`: the node / prim buffers are then reclaimed by the device leak
			// reclaimer ("2 leaked GPU resource handle(s)").
			//
			// This plugin is the LAST user of `SpatialAccel` (it is the only consumer of the BVH), and
			// `Shutdown` is idempotent, so the module's own unload calling it again is a no-op.
			Spatial->Shutdown();
		}
		else
		{
			if (TlasNodeBuffer.IsValid())
			{
				Device.DestroyBuffer(TlasNodeBuffer);
			}
			if (TlasPrimBuffer.IsValid())
			{
				Device.DestroyBuffer(TlasPrimBuffer);
			}
		}
	}
	TlasNodeBuffer     = {};
	TlasPrimBuffer     = {};
	bTlasUploadPending = false;

	BvhCullPipeline = {};
	BvhCullSpirv.clear();
	SceneTlas.Clear();
	SceneTlasBounds.clear();
	BvhStats = FGPUDrivenBvhStats{};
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
	// `bUseVisibilityBuffer` is a VIEW property, so the single-view path must carry it too: `SetView` and
	// `SetViews` are two entry points into the same state, and a mode that only one of them honours is a
	// switch that silently does nothing on the path a game actually uses.
	Target.bUseVisibilityBuffer = InView.bUseVisibilityBuffer;
	// The appended contract (linear HDR output / standard depth / cascade atlas / sub-viewport). Both entry
	// points must carry it: a mode only one of them honours is a switch that silently does nothing on the
	// path a game actually uses.
	Target.bLinearOutput         = InView.bLinearOutput;
	Target.bStandardDepthCompare = InView.bStandardDepthCompare;
	Target.bDepthBias            = InView.bDepthBias;
	Target.ShadowAtlas           = InView.ShadowAtlas;
	Target.ShadowAtlasTargetName.assign(InView.ShadowAtlasTargetName);
	for (std::uint32_t Cascade = 0; Cascade < KGPUDrivenCsmCascades; ++Cascade)
	{
		Target.ShadowViewProj[Cascade] = InView.ShadowViewProj[Cascade];
		Target.ShadowSplits[Cascade]   = InView.ShadowSplits[Cascade];
	}
	Target.ShadowCascadeCount = (std::min)(InView.ShadowCascadeCount, KGPUDrivenCsmCascades);
	Target.ShadowStrength     = InView.ShadowStrength;
	Target.ShadowAmbient      = InView.ShadowAmbient;
	Target.ViewportX          = InView.ViewportX;
	Target.ViewportY          = InView.ViewportY;
	Target.ViewportWidth      = InView.ViewportWidth;
	Target.ViewportHeight     = InView.ViewportHeight;
	// W3-4: the per-view LOD / precision tuple and the optional Thin Normal/Roughness target. Both entry
	// points must carry them for the same reason every other appended field is carried twice.
	Target.LodScale                  = InView.LodScale;
	Target.LodScaleHW                = InView.LodScaleHW;
	Target.bOrthographic             = InView.bOrthographic;
	Target.NearPlane                 = InView.NearPlane;
	Target.ThinNormalRoughnessTarget = InView.ThinNormalRoughnessTarget;
	Target.ThinNormalRoughnessFormat = InView.ThinNormalRoughnessFormat;
	// Stage 3 / 3A: the PHYSICAL environment. Carried through BOTH entry points, like every other appended
	// field: a mode only one of them honours is a switch that silently does nothing on the path a game uses.
	Target.SunColor              = InView.SunColor;
	Target.SunIntensity          = InView.SunIntensity;
	Target.SkyColor              = InView.SkyColor;
	Target.SkyIntensity          = InView.SkyIntensity;
	Target.GroundBounceColor     = InView.GroundBounceColor;
	Target.FogColor              = InView.FogColor;
	Target.FogDensity            = InView.FogDensity;
	Target.FogHeightFalloff      = InView.FogHeightFalloff;
	Target.FogStartDistance      = InView.FogStartDistance;
	Target.FogBaseHeight         = InView.FogBaseHeight;
	Target.bEnableClusteredLights = InView.bEnableClusteredLights;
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
		Target.bUseVisibilityBuffer = Source.bUseVisibilityBuffer;
		// The appended contract, mirrored from `SetView` (see the comment there).
		Target.bLinearOutput         = Source.bLinearOutput;
		Target.bStandardDepthCompare = Source.bStandardDepthCompare;
		Target.bDepthBias            = Source.bDepthBias;
		Target.ShadowAtlas           = Source.ShadowAtlas;
		Target.ShadowAtlasTargetName.assign(Source.ShadowAtlasTargetName);
		for (std::uint32_t Cascade = 0; Cascade < KGPUDrivenCsmCascades; ++Cascade)
		{
			Target.ShadowViewProj[Cascade] = Source.ShadowViewProj[Cascade];
			Target.ShadowSplits[Cascade]   = Source.ShadowSplits[Cascade];
		}
		Target.ShadowCascadeCount = (std::min)(Source.ShadowCascadeCount, KGPUDrivenCsmCascades);
		Target.ShadowStrength     = Source.ShadowStrength;
		Target.ShadowAmbient      = Source.ShadowAmbient;
		Target.ViewportX          = Source.ViewportX;
		Target.ViewportY          = Source.ViewportY;
		Target.ViewportWidth      = Source.ViewportWidth;
		Target.ViewportHeight     = Source.ViewportHeight;
		// W3-4: mirrored from `SetView` (see the comment there).
		Target.LodScale                  = Source.LodScale;
		Target.LodScaleHW                = Source.LodScaleHW;
		Target.bOrthographic             = Source.bOrthographic;
		Target.NearPlane                 = Source.NearPlane;
		Target.ThinNormalRoughnessTarget = Source.ThinNormalRoughnessTarget;
		Target.ThinNormalRoughnessFormat = Source.ThinNormalRoughnessFormat;
		// Stage 3 / 3A: mirrored from `SetView` (see the comment there).
		Target.SunColor               = Source.SunColor;
		Target.SunIntensity           = Source.SunIntensity;
		Target.SkyColor               = Source.SkyColor;
		Target.SkyIntensity           = Source.SkyIntensity;
		Target.GroundBounceColor      = Source.GroundBounceColor;
		Target.FogColor               = Source.FogColor;
		Target.FogDensity             = Source.FogDensity;
		Target.FogHeightFalloff       = Source.FogHeightFalloff;
		Target.FogStartDistance       = Source.FogStartDistance;
		Target.FogBaseHeight          = Source.FogBaseHeight;
		Target.bEnableClusteredLights = Source.bEnableClusteredLights;
		// A `PositionOnly` view owns no colour target: its liveness is the depth target alone.
		Target.bActive = !Target.DepthTargetName.empty()
			&& (Target.bDepthOnly || !Target.ColorTargetName.empty());

		// Each view owns one counter per ring slot; they are created here because the view set is
		// configured AFTER `Initialize` (which only knows view 0).
		for (std::size_t Slot = 0; Slot < SlotCount && Slot < KMaxSlots; ++Slot)
		{
			if (RHI == nullptr)
			{
				continue;
			}
			if (!CountBuffers[Index][Slot].IsValid())
			{
				CountBuffers[Index][Slot] = RHI->CreateBuffer(MakeCountBufferDesc());
			}
			// NM-12: every counter block has its host-visible mirror (the non-blocking drain target).
			(void)EnsureCountDrain(Index, Slot);
			// The view block is created INDEPENDENTLY of the counter: the streaming feedback kernel binds it
			// on a frame where the counter already existed but this view's block had not been created yet.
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

bool FGPUDrivenModule::EnsureShadowBuffer(std::uint32_t ViewIndex, std::size_t Slot)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews || Slot >= KMaxSlots)
	{
		return false;
	}
	FRHIBufferHandle& Buffer = ShadowBuffers[ViewIndex][Slot];
	if (Buffer.IsValid())
	{
		return true;
	}
	// Created LAZILY, the first frame a view publishes a cascade atlas: a process that never asks for
	// shadows allocates not one byte for them, which is what keeps every pre-existing resource count.
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = static_cast<std::uint64_t>(KShadowBlockBytes);
	Desc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
	Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "GPUDriven.ShadowBlock";
	Buffer = RHI->CreateBuffer(Desc);
	if (!Buffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the cascade shadow block for view {} slot {} could not be created",
			ViewIndex, static_cast<unsigned long long>(Slot));
		return false;
	}
	return true;
}

bool FGPUDrivenModule::EnsureEnvironmentBuffer(std::uint32_t ViewIndex, std::size_t Slot)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews || Slot >= KMaxSlots)
	{
		return false;
	}
	FRHIBufferHandle& Buffer = EnvironmentBuffers[ViewIndex][Slot];
	if (Buffer.IsValid())
	{
		return true;
	}
	// Created LAZILY, the first frame a view publishes `bLinearOutput == true`: a process that never asks for
	// the physical pipeline allocates not one byte for the environment, which is what keeps every pre-existing
	// resource count (and therefore every pre-existing test assertion) exactly where it was.
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = static_cast<std::uint64_t>(KEnvironmentBlockBytes);
	Desc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
	Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "GPUDriven.EnvironmentBlock";
	Buffer = RHI->CreateBuffer(Desc);
	if (!Buffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the environment block for view {} slot {} could not be created",
			ViewIndex, static_cast<unsigned long long>(Slot));
		return false;
	}
	return true;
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

// =================================================
// NM-12 --the per-bucket command window: capacity policy + the NON-BLOCKING overflow drain.
// =================================================

std::uint32_t FGPUDrivenModule::BucketCapacity() const noexcept
{
	const std::uint32_t Ceiling = (MaxInstances > 0u) ? MaxInstances : 1u;
	if (BucketCapacityOverride > 0u)
	{
		// The caller owns the number while the override is set (that is the test hook's whole point).
		return (std::min)(BucketCapacityOverride, Ceiling);
	}
	const std::uint32_t Automatic = (AutoBucketCapacity > 0u) ? AutoBucketCapacity : Ceiling;
	return (std::min)(Automatic, Ceiling);
}

std::uint32_t FGPUDrivenModule::GetBucketCapacity() const noexcept
{
	return BucketCapacity();
}

void FGPUDrivenModule::SetBucketCapacityOverride(std::uint32_t PerBucketCapacity)
{
	const std::uint32_t Ceiling = (MaxInstances > 0u) ? MaxInstances : 1u;
	if (PerBucketCapacity == 0u)
	{
		BucketCapacityOverride = 0u;
		MAHO_LOG_INFO("GPUDriven",
			"per-bucket capacity override cleared (automatic capacity is {})", BucketCapacity());
		return;
	}
	BucketCapacityOverride = (std::min)(PerBucketCapacity, Ceiling);
	MAHO_LOG_INFO("GPUDriven",
		"per-bucket capacity pinned to {} (of {} instances): a window that runs full now reports "
		"FGPUDrivenFrameStats::BucketOverflowCount instead of silently dropping geometry",
		BucketCapacityOverride, Ceiling);
}

bool FGPUDrivenModule::EnsureCountDrain(std::uint32_t ViewIndex, std::size_t Slot)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews || Slot >= KMaxSlots)
	{
		return false;
	}
	FRHIBufferHandle& Buffer = CountDrainBuffers[ViewIndex][Slot];
	if (Buffer.IsValid())
	{
		return true;
	}
	Buffer = RHI->CreateBuffer(MakeCountDrainDesc());
	if (!Buffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "counter drain buffer creation failed (view={}, slot={})", ViewIndex,
			static_cast<unsigned long long>(Slot));
		return false;
	}
	return true;
}

void FGPUDrivenModule::RecordCountDrain(IRHICommandList& List, std::uint32_t ViewIndex, std::size_t Slot,
	FRHIBufferHandle CountBuffer)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews || Slot >= KMaxSlots || !CountBuffer.IsValid())
	{
		return;
	}
	const FRHIBufferHandle Drain = CountDrainBuffers[ViewIndex][Slot];
	if (!Drain.IsValid())
	{
		return;
	}

	// The counter block was just written by a dispatch, so it needs `StorageReadWrite -> TransferSrc`
	// before the copy (this is the caller's barrier to own: `IRHICommandList::CopyBuffer` documents it),
	// and it must go back to `StorageReadWrite` afterwards because the draw / Phase-2 passes still read it.
	const std::uint64_t Bytes = sizeof(std::uint32_t) * KGPUDrivenCountWordCount;
	List.BufferBarrier(CountBuffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferSrc);
	List.CopyBuffer(CountBuffer, Drain, Bytes, 0u, 0u);
	List.BufferBarrier(CountBuffer, ERHIBufferState::TransferSrc, ERHIBufferState::StorageReadWrite);
	// Consecutive frames copy into the SAME mirror: a write-after-write dependency keeps the newer copy
	// from racing the older one on a ring deeper than one frame.
	List.BufferBarrier(Drain, ERHIBufferState::TransferDst, ERHIBufferState::TransferDst);

	// The drain is only meaningful once the submission that carries this copy has finished, so the epoch it
	// will be submitted under is recorded here and re-tested at the next frame boundary.
	FCountDrainPending& Pending = CountDrains[ViewIndex];
	Pending.Slot     = Slot;
	Pending.Epoch    = RHI->GetCurrentFrameEpoch() + 1u + KCountDrainEpochSlack;
	Pending.bPending = true;
}

void FGPUDrivenModule::DrainCountStats()
{
	if (RHI == nullptr)
	{
		return;
	}
	// The frame's overflow observables restart here: every number below is what the LAST completed frame
	// reported, so a stale non-zero value can never be attributed to the wrong frame.
	LastStats.BucketOverflowCount   = 0u;
	LastStats.DeferredOverflowCount = 0u;
	LastStats.DeferredDrains        = 0u;

	for (std::uint32_t ViewIndex = 0; ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
	{
		FCountDrainPending& Pending = CountDrains[ViewIndex];
		if (!Pending.bPending)
		{
			continue;
		}
		// THE gate: never read a counter block whose submission may still be running. `IsFrameEpochComplete`
		// is a monotone epoch comparison, so this can never be a "usually true" heuristic.
		if (!RHI->IsFrameEpochComplete(Pending.Epoch))
		{
			++LastStats.DeferredDrains;
			MahoDiagAdd(KDiagSubsystem, EDiagCounterType::DeferredDrains, 1u);
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventDrainDeferred, KDiagWarnIntervalFrames,
				"GPUDriven: a counter drain was deferred (the frame that filled it is not GPU-complete "
				"yet); statistics lag by a frame instead of stalling the device");
			continue;
		}
		const FRHIBufferHandle Drain = CountDrainBuffers[ViewIndex][Pending.Slot];
		if (!Drain.IsValid())
		{
			Pending = FCountDrainPending{};
			continue;
		}
		std::uint32_t Counts[KGPUDrivenCountWordCount] = {};
		std::byte     Bytes[sizeof(std::uint32_t) * KGPUDrivenCountWordCount] = {};
		// A `GpuToCpu` buffer readback is an invalidate + memcpy: NOT a blocking readback, so it neither
		// stalls the device nor moves `IRHI::GetReadbackCount()`.
		if (!RHI->ReadbackBuffer(Drain, Bytes))
		{
			Pending = FCountDrainPending{};
			continue;
		}
		std::memcpy(Counts, Bytes, sizeof(Counts));
		Pending = FCountDrainPending{};

		// @note The mirror is NOT cleared: it is device-owned memory, and a host write would race the next
		// copy. A host that records a frame and then never submits it can therefore report the previous
		// frame's numbers once more; the next submitted frame overwrites the mirror, so the error is one
		// duplicate reading of an already-reported (and already acted-on) counter, never a lost one.
		const std::uint32_t BucketOverflow   = Counts[KGPUDrivenBucketOverflowSlot];
		const std::uint32_t DeferredOverflow = Counts[KGPUDrivenDeferredOverflowSlot];
		LastStats.BucketOverflowCount   += BucketOverflow;
		LastStats.DeferredOverflowCount += DeferredOverflow;

		if (BucketOverflow > 0u)
		{
			// Zero-silent-failure: a dropped visible cluster is a COUNTER and a throttled warning, never a
			// quiet gap in the picture.
			MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow, BucketOverflow);
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBucketOverflow, KDiagWarnIntervalFrames,
				"GPUDriven: a per-bucket command window ran full and dropped VISIBLE clusters; the "
				"capacity grows for the next frame (see FGPUDrivenFrameStats::BucketOverflowCount)");
			// The observed demand is the window size plus everything that did not fit; the policy adds 25%.
			std::uint32_t Peak = 0u;
			for (std::uint32_t Bucket = 0; Bucket < KGPUDrivenBucketCount; ++Bucket)
			{
				Peak = (std::max)(Peak, Counts[Bucket]);
			}
			// `Counts[Bucket]` is the post-increment total (accepted + rejected), so it IS the demand.
			GrowBucketCapacity((std::max)(Peak, BucketCapacity() + BucketOverflow));
		}
		if (DeferredOverflow > 0u)
		{
			MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow, DeferredOverflow);
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventDeferredOverflow, KDiagWarnIntervalFrames,
				"GPUDriven: the deferred (Phase-2 candidate) queue ran full and dropped recoveries; the "
				"capacity grows for the next frame (see FGPUDrivenFrameStats::DeferredOverflowCount)");
			GrowBucketCapacity(BucketCapacity() + DeferredOverflow);
		}

		// NM-10: the normal-cone rejections. A cumulative counter (never a delta) because it answers "did the
		// cone really reject anything this frame?" for a test, and a per-frame reset would make the answer
		// depend on when the readback landed.
		LastBackFaceCulledClusters += Counts[KGPUDrivenBackFaceCulledSlot];

		// NM-10: the HW/SW raster split. Word 5 (one of the three words the block always had) is the SW
		// window's own counter, so the split is observed with the SAME drain the overflow counters already
		// use -- no second readback, no second mirror.
		LastSwClusterCount = Counts[KGPUDrivenBucketCount + 1u];
		std::uint32_t HwClusters = 0u;
		for (std::uint32_t Bucket = 0u; Bucket < KGPUDrivenBucketCount; ++Bucket)
		{
			HwClusters += Counts[Bucket];
		}
		LastHwClusterCount = HwClusters;
	}
}

void FGPUDrivenModule::GrowBucketCapacity(std::uint32_t PeakDemand)
{
	if (BucketCapacityOverride > 0u)
	{
		// The caller owns the capacity while an override is pinned (the NM-12 test hook shrinks it on
		// purpose), so growing it here would fight the caller and re-create every counter block once per
		// frame. The overflow is still reported; CLEARING the override restores the automatic policy.
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventBucketOverflow, KDiagWarnIntervalFrames,
			"GPUDriven: buckets overflow while the capacity is PINNED by SetBucketCapacityOverride "
			"(the automatic growth policy is suspended until the override is cleared)");
		return;
	}
	const std::uint32_t Ceiling = (MaxInstances > 0u) ? MaxInstances : 1u;
	const std::uint64_t Wanted  = (static_cast<std::uint64_t>(PeakDemand)
		* KCapacityGrowthNumerator + KCapacityGrowthDenominator - 1u) / KCapacityGrowthDenominator;
	const std::uint32_t Next = static_cast<std::uint32_t>(
		(std::min)(Wanted, static_cast<std::uint64_t>(Ceiling)));
	const std::uint32_t Current = (AutoBucketCapacity > 0u) ? AutoBucketCapacity : Ceiling;
	if (Next <= Current)
	{
		return;
	}
	AutoBucketCapacity = Next;
	MAHO_LOG_WARN("GPUDriven",
		"per-bucket capacity grew {} -> {} (ceil(peak {} * 1.25)); the previous counter blocks are retired "
		"through the epoch-gated destroy queue",
		Current, AutoBucketCapacity, PeakDemand);

	if (RHI == nullptr)
	{
		return;
	}

	// Why the block is re-created at all: the counter block records what happened under ONE window layout,
	// and the frames still in flight were recorded against the OLD one. Replacing the pair keeps the first
	// frame at the new capacity from reading a block that mixes two layouts, and the OLD pair cannot be
	// destroyed inline -- a submission of an earlier ring slot still references it -- so it is handed to the
	// epoch-gated queue (W0-1) and released only once `IsFrameEpochComplete` proves the GPU is done.
	//
	// The replacement is created FIRST: if the allocation fails the old block stays live and the next frame
	// simply reports the same overflow again (a metric, never a lost frame).
	const std::uint64_t SubmitEpoch = RHI->GetCurrentFrameEpoch();
	std::size_t         Replaced    = 0u;
	for (std::uint32_t ViewIndex = 0; ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
	{
		for (std::size_t Slot = 0; Slot < KMaxSlots; ++Slot)
		{
			const FRHIBufferHandle OldCount = CountBuffers[ViewIndex][Slot];
			const FRHIBufferHandle OldDrain = CountDrainBuffers[ViewIndex][Slot];
			if (!OldCount.IsValid() && !OldDrain.IsValid())
			{
				continue;
			}
			const FRHIBufferHandle NewCount = RHI->CreateBuffer(MakeCountBufferDesc());
			const FRHIBufferHandle NewDrain = NewCount.IsValid() ? RHI->CreateBuffer(MakeCountDrainDesc())
																 : FRHIBufferHandle{};
			if (!NewCount.IsValid() || !NewDrain.IsValid())
			{
				if (NewCount.IsValid())
				{
					RHI->DestroyBuffer(NewCount);
				}
				continue;
			}
			if (OldCount.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(OldCount, SubmitEpoch, *RHI);
			}
			if (OldDrain.IsValid())
			{
				DeferredDestroy.EnqueueBuffer(OldDrain, SubmitEpoch, *RHI);
			}
			CountBuffers[ViewIndex][Slot]      = NewCount;
			CountDrainBuffers[ViewIndex][Slot] = NewDrain;
			CountDrains[ViewIndex]             = FCountDrainPending{}; // the new block was never recorded
			++Replaced;
		}
	}
	MAHO_LOG_INFO("GPUDriven",
		"NM-12: re-created {} counter block(s) at the new capacity ({} handle(s) pending their epoch)",
		Replaced, static_cast<unsigned long long>(DeferredDestroy.GetPendingCount()));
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
	//
	// NM-01: the source is ASSEMBLED rather than being one literal with its own copy of the cut, so the
	// cull and the Phase-2 re-test cannot disagree.
	// F2 / B2: the assembly is now DESC-DRIVEN -- `Detail::BuildCullShaderSource()` is a one-line call of
	// the renderer's single assembler over `KCullProgramDesc`, whose `Id` is `"GPUDriven.Cull"` (the same
	// string as `CullDesc.DebugName` below). Nothing about the bytes changed: `Samples/Sandbox`'s B2 suite
	// compares this source against the retained pre-F2 builder (`BuildCullShaderSourceLegacy`, marked
	// DIAGNOSTIC-ONLY) and asserts they are byte- and SHA-256-identical.
	const std::string CullSource = Detail::BuildCullShaderSource();
	if (!CompileGpuDrivenStage(CullSource, EShaderStageType::Compute, "GPUDriven.Cull", CullSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the cull compute stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc CullDesc{};
	CullDesc.ComputeSpirv             = CullSpirv;
	CullDesc.PushConstantBytes        = 0; // the frame's scalars ride in `FGPUDrivenCullView::Params`
	CullDesc.UniformBindingCount      = 1; // binding 0 = FGPUDrivenCullView
	// binding 4 = the HZB occluder, binding 5 = the TLAS candidate mask (1x1 all-ones when disarmed)
	CullDesc.SampledTextureBindingCount = 2;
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
	if (!CompileGpuDrivenStage(Detail::BuildScatterShaderSource(), EShaderStageType::Compute,
			"GPUDriven.Scatter", ScatterSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the scatter compute stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc ScatterDesc{};
	ScatterDesc.ComputeSpirv              = ScatterSpirv;
	ScatterDesc.PushConstantBytes         = Detail::KScatterPushBlockBytes;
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

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// B2b / W4: `GPUDriven.PackSkinnedPool` -- the zero-blocking GPU skinning write channel
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// ONE compute pass per frame, one dispatch per character, recorded AFTER the `Prepare` stage hooks and
// BEFORE any view's cull / depth prepass / draw, and chained in front of the cull by
// `SetupPassesForFrame`. Three properties make it a real replacement for the CPU path:
//
//   1. NO UPLOAD. The producer's vertices are already in a `GpuOnly` SSBO, and the pool streams are
//      `GpuOnly` too: the kernel reads one and writes the other. `IRHI::GetBlockingUploadCount()` is not
//      touched by a steady-state frame.
//   2. ONE CODEC. The quantization is this plugin's canonical `QuantizePosition` /
//      `EncodeOctahedralNormal` arithmetic, mirrored in `KPackSkinnedPoolShader.glsl` and pinned by the
//      `static_assert`s in `GPUDrivenInternal.h` -- never a second, drifting implementation.
//   3. NO VALIDATION ERROR. Every one of the six Set 0 slots is ALWAYS bound: a stream the pool does not
//      carry has its flag bit clear AND the position buffer bound as a safe dummy, so the descriptor set
//      is complete while the kernel provably writes nothing there.

bool FGPUDrivenModule::EnsurePackSkinnedPoolPipeline()
{
	if (PackSkinnedPoolPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	if (!CompileGpuDrivenStage(Detail::BuildPackSkinnedPoolShaderSource(), EShaderStageType::Compute,
			"GPUDriven.PackSkinnedPool", PackSkinnedPoolSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the GPU-skinning pack compute stage failed to compile");
		return false;
	}

	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = PackSkinnedPoolSpirv;
	Desc.PushConstantBytes         = Detail::KPackSkinnedPoolPushBlockBytes;
	// The six Set 0 storage slots (`binding = 12 + slot`) are part of the pipeline's layout: the skeleton /
	// cache / pool / tangent / UV / visibility roles are the kernel's own contract above.
	Desc.StorageBufferBindingCount = KPackSkinnedPoolStorageBufferCount;
	Desc.DebugName                 = "GPUDriven.PackSkinnedPool";
	PackSkinnedPoolPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!PackSkinnedPoolPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the GPU-skinning pack compute pipeline could not be created");
		return false;
	}
	MAHO_LOG_INFO("GPUDriven",
		"GPU skinning pack kernel compiled ({} SPIR-V words, push {} B, {} storage slots)",
		PackSkinnedPoolSpirv.size(), Detail::KPackSkinnedPoolPushBlockBytes,
		KPackSkinnedPoolStorageBufferCount);
	return true;
}

FTaskHandle FGPUDrivenModule::AddPackSkinnedPoolPass(IRDGBuilder& RDG)
{
	if (PendingSkinnedPacks.empty() || RHI == nullptr)
	{
		PendingSkinnedPacks.clear();
		return {};
	}
	if (!EnsurePackSkinnedPoolPipeline())
	{
		// The queues are DROPPED rather than kept for a retry: the producer's buffers are per-frame state
		// and a stale entry would pack a pose that is no longer the one the palette holds.
		PendingSkinnedPacks.clear();
		return {};
	}

	// The list is MOVED into the pass: the execute body runs on a worker thread after setup returns, so it
	// must own its copy. Queuing the same pack twice in one frame is also exactly what must NOT happen --
	// two dispatches over one window are a write-after-write for no reason.
	std::vector<FPendingSkinnedPack> Packs = std::move(PendingSkinnedPacks);
	PendingSkinnedPacks.clear();

	// Which OPTIONAL pool streams exist RIGHT NOW. A pack whose flag names a stream that disappeared (the
	// pool never had a tangent, or the visibility stream was never created) has that bit cleared rather
	// than a wrong buffer bound, so the kernel's `if` and the descriptor agree by construction.
	const bool bTangentStream = AuxSlotActive[0] && AuxSlotBuffers[0].IsValid();
	const bool bVisStream     = VisVertexBuffer.IsValid() && VisVertexCapacity > 0u && !PoolUV0.empty();

	const auto MakePoolBufferDesc = [](std::uint64_t SizeBytes, std::string_view Name)
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = SizeBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.DebugName = Name;
		return Desc;
	};

	const FRDGBufferHandle PositionsGraph = RDG.ImportExternalBuffer("GPUDriven.PoolPositions",
		PositionBuffer,
		MakePoolBufferDesc(static_cast<std::uint64_t>(VertexCapacity)
				* sizeof(FGPUDrivenQuantizedPosition),
			"GPUDriven.PoolPositions"),
		ERHIBufferState::ShaderRead);
	const FRDGBufferHandle NormalsGraph = RDG.ImportExternalBuffer("GPUDriven.PoolNormals", NormalBuffer,
		MakePoolBufferDesc(static_cast<std::uint64_t>(VertexCapacity)
				* sizeof(FGPUDrivenQuantizedNormal),
			"GPUDriven.PoolNormals"),
		ERHIBufferState::ShaderRead);
	// The UV stream is READ ONLY (the visibility vertex copies the author's UV), so it is imported even when
	// the visibility stream is off: the layout always declares the slot.
	const FRDGBufferHandle UVGraph = RDG.ImportExternalBuffer("GPUDriven.PoolUV0", UVBuffer,
		MakePoolBufferDesc(static_cast<std::uint64_t>(VertexCapacity) * sizeof(std::uint32_t),
			"GPUDriven.PoolUV0"),
		ERHIBufferState::ShaderRead);
	const FRDGBufferHandle TangentsGraph = bTangentStream
		? RDG.ImportExternalBuffer("GPUDriven.PoolAuxSlot0", AuxSlotBuffers[0],
			MakePoolBufferDesc(static_cast<std::uint64_t>(VertexCapacity) * sizeof(FVec4),
				"GPUDriven.PoolAuxSlot0"),
			ERHIBufferState::ShaderRead)
		: FRDGBufferHandle{};
	const FRDGBufferHandle VisGraph = bVisStream
		? RDG.ImportExternalBuffer("GPUDriven.PoolVisVertices", VisVertexBuffer,
			MakePoolBufferDesc(static_cast<std::uint64_t>(VisVertexCapacity) * KVisVertexBytes,
				"GPUDriven.PoolVisVertices"),
			ERHIBufferState::ShaderRead)
		: FRDGBufferHandle{};

	if (!PositionsGraph.IsValid() || !NormalsGraph.IsValid() || !UVGraph.IsValid()
		|| (bTangentStream && !TangentsGraph.IsValid()) || (bVisStream && !VisGraph.IsValid()))
	{
		// A stream could not enter the graph: packing a PARTIAL vertex would be worse than not packing at
		// all (a character with quantized positions and a stale normal), so the frame's packs are refused.
		MAHO_LOG_ERROR("GPUDriven",
			"GPU-skinning pool pack refused: a pool stream could not be imported into this frame's graph");
		return {};
	}

	// The per-character plan: the resolved graph handles, the flags this frame can honour and the push
	// constant the dispatch will push.
	struct FPendingPackGpu
	{
		FRDGBufferHandle                   Skinned{};
		FGPUDrivenPackSkinnedPoolPush      Push{};
	};

	std::vector<FPendingPackGpu> Items;
	Items.reserve(Packs.size());
	std::uint32_t FlagsOr = 0u;
	for (const FPendingSkinnedPack& Pack : Packs)
	{
		if (!Pack.SkinnedVertexBuffer.IsValid() || Pack.VertexCount == 0u)
		{
			continue;
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(Pack.VertexCount) * KGpuSkinnedVertexStride;
		// The producer's real usage (`Storage | TransferSrc | Vertex`); the graph only reads the size.
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferSrc
			| ERHIBufferUsage::Vertex;
		Desc.DebugName = "GPUDriven.SkinnedVertices";
		const FRDGBufferHandle SkinnedGraph = RDG.ImportExternalBuffer("GPUDriven.SkinnedVertices",
			Pack.SkinnedVertexBuffer, Desc, ERHIBufferState::ShaderRead);
		if (!SkinnedGraph.IsValid())
		{
			continue;
		}

		FPendingPackGpu Item{};
		Item.Skinned = SkinnedGraph;
		// The flags this FRAME can honour: a stream the pool does not carry right now has its bit cleared
		// here (so the kernel's `if` and the dummy descriptor agree), never "assumed present".
		std::uint32_t Flags = Pack.Flags;
		if (!bTangentStream)
		{
			Flags &= ~KPackSkinnedPoolFlagTangent;
		}
		if (!bVisStream)
		{
			Flags &= ~KPackSkinnedPoolFlagVisVertex;
		}
		Item.Push.VertexBase  = Pack.VertexBase;
		Item.Push.VertexCount = Pack.VertexCount;
		Item.Push.Flags       = Flags;
		Item.Push.Reserved    = 0u;
		Item.Push.Min         = Pack.Min;
		Item.Push.Extent      = Pack.Extent;
		FlagsOr |= Flags;
		Items.push_back(Item);
	}
	if (Items.empty())
	{
		return {};
	}

	// "A window was really rewritten this frame" -- ONE bump for the whole batch, computed from the plan
	// (every item below is dispatched unconditionally), so it is a frame-thread write and not a race with
	// the worker that runs the body.
	LastStats.MeshVertexUpdates += Items.size();

	const bool bWritesTangent = (FlagsOr & KPackSkinnedPoolFlagTangent) != 0u;
	const bool bWritesVis     = (FlagsOr & KPackSkinnedPoolFlagVisVertex) != 0u;
	// The plan is SHARED between the setup callback (which declares the graph claims) and the execute body
	// (which dispatches): one immutable heap block, so neither lambda copies the vector and the body --
	// which runs on a worker thread -- provably reads what the setup saw.
	const std::shared_ptr<const std::vector<FPendingPackGpu>> Plan =
		std::make_shared<const std::vector<FPendingPackGpu>>(std::move(Items));

	return RDG.AddPass("GPUDriven.PackSkinnedPool",
		[this, PositionsGraph, NormalsGraph, UVGraph, TangentsGraph, VisGraph, Plan, bWritesTangent,
			bWritesVis](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			// The pool streams this pass REWRITES: the claims are what make the draw / resolve passes that
			// follow (which bind these handles raw) execute after it, and they are also the source of the
			// `StorageReadWrite -> VertexInput / ShaderRead` barriers recorded in the body below.
			Pass.WriteBuffer(PositionsGraph, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(NormalsGraph, ERHIBufferState::StorageReadWrite);
			if (TangentsGraph.IsValid())
			{
				Pass.WriteBuffer(TangentsGraph, ERHIBufferState::StorageReadWrite);
			}
			if (VisGraph.IsValid())
			{
				Pass.WriteBuffer(VisGraph, ERHIBufferState::StorageReadWrite);
			}
			Pass.ReadBuffer(UVGraph, ERHIBufferState::ShaderRead);
			// The producer's cache: a READ of the buffer `SceneRenderer.GpuSkinning` (or any other
			// producer's `Prepare` hook) declared as a WRITE earlier in this frame -- which is the ONE edge
			// that orders "skin" before "pack", derived by the graph instead of by a pass-name list.
			for (const FPendingPackGpu& Item : *Plan)
			{
				Pass.ReadBuffer(Item.Skinned, ERHIBufferState::ShaderRead);
			}

			return [this, PositionsGraph, NormalsGraph, UVGraph, TangentsGraph, VisGraph, Plan,
					   bWritesTangent, bWritesVis](const FRDGPassContext& Context)
			{
				const FRHIBufferHandle Positions = Context.GetRHIBuffer(PositionsGraph);
				const FRHIBufferHandle Normals   = Context.GetRHIBuffer(NormalsGraph);
				const FRHIBufferHandle UVs       = Context.GetRHIBuffer(UVGraph);
				const FRHIBufferHandle Tangents  = TangentsGraph.IsValid()
					? Context.GetRHIBuffer(TangentsGraph)
					: FRHIBufferHandle{};
				const FRHIBufferHandle VisVertices = VisGraph.IsValid()
					? Context.GetRHIBuffer(VisGraph)
					: FRHIBufferHandle{};
				if (!Positions.IsValid() || !Normals.IsValid() || !UVs.IsValid()
					|| !PackSkinnedPoolPipeline.IsValid())
				{
					return;
				}

				IRHICommandList& List = Context.CommandList;
				List.BindComputePipeline(PackSkinnedPoolPipeline);
				// Slots 1..5 are constant for the whole pass; slot 0 (the producer's cache) is rebound per
				// character. A stream the pool does not carry binds the POSITION buffer as a safe dummy and
				// its flag bit is clear, so the descriptor set is complete and the kernel writes nothing.
				List.BindStorageBuffer(1, Positions);
				List.BindStorageBuffer(2, Normals);
				List.BindStorageBuffer(3, Tangents.IsValid() ? Tangents : Positions);
				List.BindStorageBuffer(4, UVs);
				List.BindStorageBuffer(5, VisVertices.IsValid() ? VisVertices : Positions);

				for (const FPendingPackGpu& Item : *Plan)
				{
					const FRHIBufferHandle Skinned = Context.GetRHIBuffer(Item.Skinned);
					if (!Skinned.IsValid())
					{
						continue;
					}
					List.BindStorageBuffer(0, Skinned);
					List.PushComputeConstants(PackSkinnedPoolPipeline, 0u,
						Detail::KPackSkinnedPoolPushBlockBytes, &Item.Push);
					List.Dispatch((Item.Push.VertexCount + 63u) / 64u, 1u, 1u);
				}

				// THE HAND-OFF to the draw stage. A buffer barrier is a stage/access dependency only (it has
				// no layout), so these are exact and unconditional:
				//   * the vertex streams the rasteriser binds as `VertexInput`;
				//   * the combined visibility stream, which `GPUDriven.VisResolve` reads as an SSBO.
				List.BufferBarrier(Positions, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::VertexInput);
				List.BufferBarrier(Normals, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::VertexInput);
				if (bWritesTangent && Tangents.IsValid())
				{
					List.BufferBarrier(Tangents, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::VertexInput);
				}
				if (bWritesVis && VisVertices.IsValid())
				{
					List.BufferBarrier(VisVertices, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::ShaderRead);
				}
			};
		});
}

/// @brief The PSO cache key of one `(formats, axes, factory)` contract.
///
/// The variant field is the RESOLUTION's `PackedAxes` (`Resolution.PackedAxes`), handed in by the caller:
/// a key must not be able to name a variant the pipeline was not compiled for, so the key never re-derives
/// the word from anything but the one resolver. `Find` (which resolves nothing) calls the SAME pure packer.
[[nodiscard]] FDrawPipelineKey MakeDrawPipelineKey(const void* FactoryTypeId, ERHIFormat ColorFormat,
	ERHIFormat DepthFormat, const FGpuDrivenDrawAxes& Axes, std::uint32_t PackedVariantAxes) noexcept
{
	FDrawPipelineKey Key{};
	Key.ColorFormat       = ColorFormat;
	Key.DepthFormat       = DepthFormat;
	Key.PassType          = ToVertexFactoryPassType(Axes.Pass);
	Key.StreamMask        = ToStreamMask(Axes.VertexStreams);
	Key.FactoryTypeId     = FactoryTypeId;
	Key.PackedVariantAxes = PackedVariantAxes;
	return Key;
}

FRHIPipelineHandle FGPUDrivenModule::FindDrawPipeline(ERHIFormat ColorFormat,
	ERHIFormat DepthFormat, const FGpuDrivenDrawAxes& Axes) const noexcept
{
	const IVertexFactory* const Factory = GetActiveVertexFactory();
	const FDrawPipelineKey      Key = MakeDrawPipelineKey((Factory != nullptr) ? Factory->GetTypeId() : nullptr,
		ColorFormat, DepthFormat, Axes, PackGpuDrivenDrawAxes(Axes));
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
	ERHIFormat DepthFormat, const FGpuDrivenDrawAxes& Axes)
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

	// THE variant, decided ONCE. `Fragment` is the type that owns the COLOUR pipeline's descriptor layout,
	// so a depth-only pass resolves `DepthOnlyVertex` instead (there is no fragment stage at all then).
	const EShaderPlatformType           Platform  = ResolveShaderPlatform();
	const bool                          bDepthOnly = Axes.Pass == EGpuDrivenDrawPassType::DepthOnly;
	const EGpuDrivenDrawShaderType      StageType =
		bDepthOnly ? EGpuDrivenDrawShaderType::DepthOnlyVertex : EGpuDrivenDrawShaderType::DrawFragment;
	const FGpuDrivenDrawResolution Variant = ResolveGpuDrivenDrawVariant(StageType, Axes, Platform);
	if (Variant.Legality != EVariantLegalityType::Legal)
	{
		// C2: an illegal permutation is NOT compiled. It is reported with the resolver's own reason, so a
		// missing variant is a named fact instead of a darker frame.
		MAHO_LOG_ERROR("GPUDriven",
			"the draw variant is illegal ({} pass, {}): {} -- the pipeline is not built",
			ToString(StageType), ToString(Variant.Legality), Variant.Reason.data());
		return false;
	}
	// The vertex stage's own resolution: the SAME axes, a different stage. For a depth-only pass it IS the
	// same resolution (the type emits no define either way).
	const FGpuDrivenDrawResolution VertexVariant = bDepthOnly
		? Variant
		: ResolveGpuDrivenDrawVariant(EGpuDrivenDrawShaderType::DrawVertex, Axes, Platform);
	if (VertexVariant.Legality != EVariantLegalityType::Legal)
	{
		MAHO_LOG_ERROR("GPUDriven", "the draw vertex variant is illegal: {}", VertexVariant.Reason.data());
		return false;
	}

	const ERHIFormat       EffectiveColor = bDepthOnly ? ERHIFormat::Unknown : ColorFormat;
	const FDrawPipelineKey Key = MakeDrawPipelineKey(Factory->GetTypeId(), EffectiveColor, DepthFormat, Axes,
		Variant.PackedAxes);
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
	const EVertexFactoryPassType PassType = ToVertexFactoryPassType(Axes.Pass);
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
	const std::string VertexSource = bDepthOnly ? Detail::BuildDepthOnlyVertexShaderSource(VertexVariant)
											   : Detail::BuildDrawVertexShaderSource(VertexVariant);
	if (!CompileGpuDrivenStage(VertexSource, EShaderStageType::Vertex, "GPUDriven.DrawVertex",
			Entry.VertexSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the vertex stage failed to compile (pass={}, streams={})",
			static_cast<int>(Axes.Pass), static_cast<int>(Axes.VertexStreams));
		return false;
	}
	if (!bDepthOnly)
	{
		const std::string FragmentSource = Detail::BuildDrawFragmentShaderSource(Variant);
		if (!CompileGpuDrivenStage(FragmentSource, EShaderStageType::Fragment,
				"GPUDriven.DrawFragment", Entry.FragmentSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the fragment stage failed to compile (key={})",
				Key.PackedVariantAxes);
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
	// 鈹€鈹€ THE DESCRIPTOR SET: every count is the resolver's 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// Not one of these numbers is re-derived here: the layout knows that the froxel grid is a FIFTH storage
	// buffer, that the SurfaceCache channel claims `12..18`, that the VSM page table is `19`, that the GI
	// pair is TWO sampled slots and that the clipmaps take whatever is left. A layout that disagrees with
	// the `#define`s would be an unbound descriptor (a validation error) or a bound-but-undeclared one --
	// which is exactly why both halves read the same resolution.
	Desc.StorageBufferBindingCount  = Variant.Layout.StorageBufferBindingCount;
	Desc.UniformBindingCount        = Variant.Layout.UniformBindingCount;
	Desc.SampledTextureBindingCount = Variant.Layout.SampledTextureBindingCount;
	// P2.1b: the albedo table is the GLOBAL Set 1 bindless set. A depth-only pipeline has no fragment stage
	// to sample it, so declaring Set 1 there would be an unused descriptor set (and a needless layout).
	Desc.bUseBindlessSet1 = Variant.Layout.bBindlessSet1;
	Desc.bDepthTest       = (DepthFormat != ERHIFormat::Unknown);
	// "test yes, write no" is the standard transparent contract. The ATTACHMENT decides whether testing is
	// possible at all, so the variant's answer is ANDed with it -- an axis never knows about a format.
	Desc.bDepthWrite      = (DepthFormat != ERHIFormat::Unknown) && Variant.PipelineState.bDepthWrite;
	// 鈹€鈹€ THE COMPILED STATE: the resolver's 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// The four buckets' PSOs differ ONLY in the blend recipe and the depth write, and both are compiled
	// into the `VkPipeline`; the compare op decides Reverse-Z vs a standard cascade; the bias pair is what
	// stops a shadow caster from z-fighting itself.
	Desc.BlendMode      = Variant.PipelineState.BlendMode;
	Desc.DepthCompareOp = Variant.PipelineState.DepthCompareOp;
	if (Variant.PipelineState.bDepthBias)
	{
		Desc.bDepthBias        = true;
		Desc.DepthBiasConstant = KGPUDrivenDepthBiasConstant;
		Desc.DepthBiasSlope    = KGPUDrivenDepthBiasSlope;
	}
	// The pool is shared by every instance, so the plugin cannot assume a winding: a mirrored instance
	// transform would flip it. Culling is therefore off and the fragment stage stays two-sided.
	Desc.CullMode  = ERHICullMode::None;
	Desc.DebugName = bDepthOnly ? "GPUDriven.Draw.PositionOnly" : "GPUDriven.Draw";

	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven",
			"the draw pipeline could not be created (color={} depth={} pass={} streams={} key={})",
			static_cast<int>(EffectiveColor), static_cast<int>(DepthFormat),
			static_cast<int>(Axes.Pass), static_cast<int>(Axes.VertexStreams), Key.PackedVariantAxes);
		return false;
	}
	Entry.Pipeline = Created;
	DrawPipelines.push_back(std::move(Entry));
	// W0.2: the observable that the `GD_SURFACE_CACHE_GI` fragment variant really went through the GLSL ->
	// SPIR-V -> PSO path on THIS device (a variant that is never compiled is a channel that never ran, even
	// if the switch reads "on").
	if (Variant.Axes.IndirectDiffuse != EGpuDrivenDrawGiType::Off)
	{
		SurfaceCacheGiVariantCompiles += 1u;
	}
	// Wave 2A: the same observable for the `GD_VIRTUAL_SHADOW_MAP` fragment variant.
	if (Variant.Axes.SunShadow != EGpuDrivenDrawSunShadowType::Off)
	{
		VirtualShadowMapVariantCompiles += 1u;
	}
	// The three blended buckets' PSOs are DIFFERENT `VkPipeline`s (blend state + `depthWriteEnable`), so the
	// counters below are the proof that a frame really reached them instead of silently re-using the opaque
	// one: the cache is keyed by exactly the axes that produce those two states.
	switch (Variant.Axes.BlendMode)
	{
	case EGpuDrivenDrawBlendType::Alpha:
		AlphaBlendVariantCompiles += 1u;
		MAHO_LOG_INFO("GPUDriven",
			"transparent-bucket PSO compiled: hardware AlphaBlend (SrcAlpha/OneMinusSrcAlpha) + depth-write "
			"OFF, depth-test ON (bucket {})",
			KGPUDrivenTransparentBucket);
		break;
	case EGpuDrivenDrawBlendType::Additive:
		AdditiveBlendVariantCompiles += 1u;
		MAHO_LOG_INFO("GPUDriven",
			"additive-bucket PSO compiled: hardware Additive (SrcAlpha/One) + depth-write OFF, depth-test ON "
			"(bucket {})",
			KGPUDrivenAdditiveBucket);
		break;
	case EGpuDrivenDrawBlendType::Premultiplied:
		PremultipliedBlendVariantCompiles += 1u;
		MAHO_LOG_INFO("GPUDriven",
			"premultiplied-bucket PSO compiled: hardware PremultipliedAlpha (One/OneMinusSrcAlpha) + "
			"depth-write OFF, depth-test ON (bucket {})",
			KGPUDrivenPremultipliedBucket);
		break;
	case EGpuDrivenDrawBlendType::Opaque:
	case EGpuDrivenDrawBlendType::Count:
		break;
	}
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
	// W0.2 / 3A: the per-ring-slot SurfaceCache GI blocks are this module's OWN buffers, exactly like the
	// VSM projection blocks below -- the producer owns the card table and the atlases, never these 176 B
	// uniform blocks. Releasing them HERE is what keeps "the GI channel is armed" from meaning "the RHI
	// reclaims `FramesInFlight` leaked handles at shutdown": the channel used to be armed only by an
	// explicit test gate, so the leak never showed in the default matrix, but the highest-quality stack is
	// on by default now and would leak on every run.
	if (RHI != nullptr)
	{
		for (FRHIBufferHandle& GiBlock : SurfaceCacheGiBlocks)
		{
			if (GiBlock.IsValid())
			{
				RHI->DestroyBuffer(GiBlock);
			}
			GiBlock = {};
		}
	}
	SurfaceCacheGi                = FGPUDrivenSurfaceCacheGiDesc{};
	SurfaceCacheGiStats           = FGPUDrivenSurfaceCacheGiStats{};
	SurfaceCacheGiVariantCompiles = 0u;
	bSurfaceCacheGiActive         = false;
	bSurfaceCacheGiArmLogged      = false;
	SurfaceCacheGiCardMirror.clear();
	SurfaceCacheGiMeshCardsMirror.clear();
	// Wave 2A: the per-ring-slot VSM projection blocks are this module's OWN buffers (the renderer's PSO
	// cache owns the pipelines, not these), so they are released HERE -- leaving them to the RHI's leak
	// reclaimer would report three more reclaimed handles per process for no reason.
	if (RHI != nullptr)
	{
		for (FRHIBufferHandle& VsmBlock : VirtualShadowMapBlocks)
		{
			if (VsmBlock.IsValid())
			{
				RHI->DestroyBuffer(VsmBlock);
			}
			VsmBlock = {};
		}
	}
	VirtualShadowMap               = FGPUDrivenVirtualShadowMapDesc{};
	VirtualShadowMapStats          = FGPUDrivenVirtualShadowMapStats{};
	VirtualShadowMapVariantCompiles = 0u;
	bVirtualShadowMapActive        = false;
	// P2.1b: every bindless albedo slot this module claimed goes back to the RHI table BEFORE the buffer
	// dies, so a shutdown leaves the Set 1 table exactly as it was found (no leaked descriptor slot).
	if (RHI != nullptr)
	{
		for (const FMaterialBindlessSlots& Owned : MaterialBindlessSlots)
		{
			const std::uint32_t Slots[5] = { Owned.Albedo, Owned.Normal, Owned.Orm, Owned.Emissive,
				Owned.Ramp };
			for (const std::uint32_t OwnedSlot : Slots)
			{
				if (OwnedSlot != KInvalidBindlessIndex)
				{
					RHI->UnregisterBindlessTexture(OwnedSlot);
				}
			}
		}
	}
	MaterialBindlessSlots.clear();
	MaterialBuffer         = {};
	MaterialBufferCapacity = 0;
	MaterialRecords.clear();
	MaterialLive.clear();
	// W2B.4: the raster surface is index-aligned with the two tables above, so it dies with them. Every W2B.4
	// pipeline goes too (the render service owns the compiled objects; the handles are this module's).
	MaterialRaster.clear();
	ReleaseVgClosedLoopPipelines();
	// W3.2: the MegaLights sampler's two pipelines (same ownership rule as the W2B.4 nine).
	ReleaseMegaLightsPipelines();

	CullPipeline     = {};
	ScatterPipeline  = {};
	// B2b / W4: the pack kernel's pipeline is ALSO the renderer's (a PSO-cache handle), and its SPIR-V is
	// ours. The queued packs die with the device that would have consumed them: keeping them would let a
	// re-initialised module dispatch a buffer from a destroyed one.
	PackSkinnedPoolPipeline = {};
	PackSkinnedPoolSpirv.clear();
	PendingSkinnedPacks.clear();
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
		// B2b / W4: a frame that records nothing must DROP any queued GPU-skinning pack. Carrying it into
		// the next frame would pack a pose the producer's palette no longer holds (the buffers are
		// per-frame state), and the queue would grow without bound.
		PendingSkinnedPacks.clear();
		return;
	}

	// The SPIR-V target every variant of this frame is resolved for. Resolved ONCE per frame: the platform
	// is a device property, and it is an INPUT of the resolver's verdict (the bindless axis is illegal on
	// the Vulkan 1.1 track), so every view must be judged against the same one.
	const EShaderPlatformType ShaderPlatform = ResolveShaderPlatform();

	const std::size_t Slot = (std::min)(static_cast<std::size_t>(Adv.Slot),
		(SlotCount > 0) ? (SlotCount - 1u) : 0u);
	LastCullSlot = Slot;

	// 鈹€鈹€ W0.2 / M10-G1: publish the nine L2 SH coefficients + the sampling tuning 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// 192 bytes into THIS ring slot's mapped uniform buffer, in the exact `std140` layout the fragment
	// stage declares (`uSkySh[9]`, `uGiParams`, `uGiParams2`, `uGiParams3`). Doing it here -- once per
	// slot, before any pass is recorded -- is what makes the block current without a blocking upload: the
	// buffer is `CpuToGpu`, so this is a memcpy through the mapped pointer.
	if (bSurfaceCacheGiSwitch && SurfaceCacheGi.IsUsable() && EnsureSurfaceCacheGiBlock(Slot))
	{
		// The flat word table is sized and indexed by the GENERATED block: `KSurfaceCacheGiWords` is the
		// `.block`'s byte size over the `vec4` stride and `KSurfaceCacheGiWord*` are its offsets over the
		// same stride, so appending a field to `Shaders/Blocks/SurfaceCacheGi.block` moves this writer
		// instead of leaving it one word short of the declaration the fragment stage reads.
		std::array<FVec4, KSurfaceCacheGiWords> Words{};
		for (std::uint32_t Index = 0u; Index < KSurfaceCacheGiWordGiParams; ++Index)
		{
			Words[KSurfaceCacheGiWordSkySh + Index] = FVec4{ SurfaceCacheGi.SkySh.Coefficient[Index][0],
				SurfaceCacheGi.SkySh.Coefficient[Index][1], SurfaceCacheGi.SkySh.Coefficient[Index][2],
				0.0f };
		}
		Words[KSurfaceCacheGiWordGiParams]  = FVec4{ static_cast<float>(SurfaceCacheGi.CardCount),
			 static_cast<float>(SurfaceCacheGi.ObjectCount), SurfaceCacheGi.AtlasSize,
			 SurfaceCacheGi.DepthTolerance };
		Words[KSurfaceCacheGiWordGiParams2] = FVec4{ SurfaceCacheGi.CardRadianceScale, SurfaceCacheGi.SkyShScale,
			SurfaceCacheGi.SkyShCosThetaAO, 0.0f };
		// Gap #2 / 2.2: the two screen-probe constants the fragment stage cannot derive from a
		// `textureSize` (the octahedron edge and the pixels one probe covers). `z` is the ARMED flag the
		// shader branches on, `w` stays reserved for the next append.
		Words[KSurfaceCacheGiWordGiParams3] = FVec4{ static_cast<float>(SurfaceCacheGi.ScreenProbeOctahedronResolution),
			static_cast<float>(SurfaceCacheGi.ScreenProbeDownsampleFactor),
			SurfaceCacheGi.IsIndirectLightingUsable() ? 1.0f : 0.0f, 0.0f };
		(void)RHI->UploadBuffer(SurfaceCacheGiBlocks[Slot],
			std::as_bytes(std::span<const FVec4>(Words.data(), Words.size())));
	}

	// ---- NM-12: the DELAYED counter channel, before anything is recorded --------------------------
	//
	// The counter blocks of the previous frames are drained here, gated by `IsFrameEpochComplete` --never
	// by `WaitIdle`. A drain that is not provably safe is DEFERRED (and counted), which keeps this path at
	// zero blocking readbacks: the mirror is `GpuToCpu`, so a completed drain is an invalidate + memcpy.
	// The overflow numbers land in `FGPUDrivenFrameStats`, in the `Diag` overflow counter and in a
	// throttled warning, and a non-zero overflow raises the next frame's capacity by `ceil(peak * 1.25)`.
	DrainCountStats();

	// W3-4 / Stage 3: the two EPOCH-GATED `GpuToCpu` drains (never a blocking readback). The material bin
	// table and the clustered-light counter mirror are read with an invalidate + memcpy once the submission
	// that filled them is provably complete, exactly like the counter blocks above.
	DrainMaterialBins();
	DrainClusteredLightStats();

	// The Wave-3 PASS observables restart every frame: "the pass recorded" is a property of THIS frame, never
	// a sticky flag that would keep reporting a mechanism the device stopped executing.
	bHierarchyPassRecorded    = false;
	bSwRasterPassRecorded     = false;
	bEmitDepthRecorded        = false;
	bThinNormalRecorded       = false;
	bClusteredLightPassRecorded = false;
	// W0.2 / M10-G1: "the GI variant recorded" is a per-frame property for exactly the same reason. The
	// per-view setup below re-arms it the moment a colour view selects the variant.
	bSurfaceCacheGiActive     = false;
	// Wave 2A: "the VSM variant recorded" is a per-frame property for the same reason.
	bVirtualShadowMapActive   = false;
	HierarchyDispatchThreads  = 0u;
	// W2B.4f: the decal target is re-armed by the view loop below, so a frame that never records a
	// linear-HDR colour view 0 cannot inherit the previous frame's handed-over handles.
	bDecalViewValid = false;

	// Hand the epoch-gated queue its one flush per frame: handles retired on an earlier frame are released
	// as soon as their submission is provably complete (never inline, never after a `WaitIdle`).
	if (RHI != nullptr)
	{
		(void)DeferredDestroy.Flush(*RHI);
	}

	// ---- The streaming pump runs FIRST: this slot's fence has been waited, so its feedback buffer (which
	//      the PREVIOUS use of this slot filled) is readable WITHOUT any `WaitIdle`. Reading it, streaming
	//      pages in and evicting LRU victims all happen before a single pass is recorded, so a page that
	//      came in this frame is visible to THIS frame's cull.
	if (HasStreamingWork())
	{
		PumpStreaming(Slot);
	}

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
		// A frame that records nothing must still DROP its queued packs: the producer's buffers are
		// per-frame state, so carrying them into the next frame would pack a pose the palette no longer
		// holds (and the queue would grow without bound on a host that publishes no work).
		PendingSkinnedPacks.clear();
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
		// When multiple large full-scene batches accumulate while a ring slot is catching up (e.g.
		// two back-to-back 150k-cluster publishes within K frames), concatenating them can exceed
		// `MaxInstances`, which overflows the fixed `MaxInstances * 128 B` `DeltaBuffers[Slot]`.
		// Replacing the replay with a single deduplicated full-scene snapshot guarantees the scatter
		// payload never exceeds `InstanceCount <= MaxInstances` and carries the exact latest state.
		if (ScatterUpload.size() > MaxInstances)
		{
			BuildScatterBatch(true);
			ScatterUpload = DeltaScratch;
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
					List.PushComputeConstants(ScatterPipeline, 0, Detail::KScatterPushBlockBytes,
						&ScatterPush);
					List.Dispatch(ScatterGroups, 1, 1);
				};
			});
	}

	// -- Stage 3: `GPUDriven.ClusteredLightCull` -- the ONE light base the 3A pipeline shares --------
	//
	// Recorded ONCE per frame, BEFORE any view, because every view's opaque shading (and
	// `ForwardTranslucent`, which shades the SAME pixels) looks its lights up in this grid. Building it after
	// the views would make them read the PREVIOUS frame's grid -- a one-frame light lag on a moving camera,
	// which is exactly the artefact a clustered grid exists to avoid.
	ClusteredLightViewProj = (ViewCount > 0u) ? Views[0].ViewProj : FMat4::Identity();
	if (ClusteredLightCount > 0u)
	{
		const FTaskHandle LightTask = AddClusteredLightCullPass(RDG);
		if (LightTask.IsValid())
		{
			bClusteredLightPassRecorded = true;
			bClusteredLightsDirty       = false;
			bClusteredLightStatsPending = true;
			ClusteredLightStatsEpoch    = (RHI != nullptr) ? (RHI->GetCurrentFrameEpoch() + 1u) : 0u;
			ClusteredLightStatsSlot     = (std::min)(LastCullSlot, KMaxSlots - 1u);
		}
	}

	// Per view: cull the shared scene, then ONE MDI draw into that view's own targets.
	static constexpr const char* KCullNames[KGPUDrivenMaxViews] = { "GPUDriven.Cull.0",
		"GPUDriven.Cull.1", "GPUDriven.Cull.2", "GPUDriven.Cull.3", "GPUDriven.Cull.4",
		"GPUDriven.Cull.5", "GPUDriven.Cull.6", "GPUDriven.Cull.7" };
	static constexpr const char* KDrawNames[KGPUDrivenMaxViews] = { "GPUDriven.Draw.0",
		"GPUDriven.Draw.1", "GPUDriven.Draw.2", "GPUDriven.Draw.3", "GPUDriven.Draw.4",
		"GPUDriven.Draw.5", "GPUDriven.Draw.6", "GPUDriven.Draw.7" };
	static constexpr const char* KDraw2Names[KGPUDrivenMaxViews] = { "GPUDriven.Draw2.0",
		"GPUDriven.Draw2.1", "GPUDriven.Draw2.2", "GPUDriven.Draw2.3", "GPUDriven.Draw2.4",
		"GPUDriven.Draw2.5", "GPUDriven.Draw2.6", "GPUDriven.Draw2.7" };

	// ---- Prepare: the dirty uploads and the scatter have been recorded ----
	RecordStageHooks(RDG, EGPUDrivenStageType::Prepare, Payload);

	// ── B2b / W4: `GPUDriven.PackSkinnedPool`, immediately after the `Prepare` hooks ──────────────
	//
	// The ORDER here is the mechanism: the `Prepare` hooks are where a GPU-skinning producer records ITS
	// dispatch, so this pass -- which reads that dispatch's output buffer -- must be recorded after them;
	// and every view's `Cull` / `DepthPrepass` / `Draw` below reads the pool streams this pass rewrites, so
	// it must be recorded before them. The RDG derives the first edge from the two imports (write in the
	// hook's pass, read here) and the second from the task dependency chained into the cull below.
	//
	// A frame with no queued packs records NOTHING (`PendingSkinnedPacks` is empty), which is what keeps a
	// static scene's pass list byte-identical to the pre-W4 one.
	const FTaskHandle PackSkinnedPoolTask = AddPackSkinnedPoolPass(RDG);

	// ONE geometry snapshot per frame: every view derives its own pipeline layout from it through the
	// ACTIVE factory, so a depth-only view and the opaque pass consume the same streams but bind one vs.
	// five. The mask is what selects the vertex/fragment shader variant of the default pass.
	const FMeshGeometry  PoolGeometry = BuildPoolGeometry();
	const IVertexFactory* const ActiveFactory = GetActiveVertexFactory();
	const std::uint32_t StreamMask = MakeStreamMask(PoolGeometry);

	// -- 1B: the TLAS reaches the device HERE, and ONLY when it changed ----------------------------
	//
	// A blocking staged upload is a frame-boundary cost, so it must never happen in a steady-state frame:
	// `bTlasUploadPending` is set by `SetInstances` (a rebuild) and by `UpdateInstances` (a refit), and
	// cleared the moment the nodes are on the device. A frame that only renders therefore uploads ZERO
	// bytes -- the G1 gate the 100k benchmark asserts.
	(void)UploadSceneTlasIfPending();
	BvhStats.bActive = false;

	// 鈹€鈹€ The VIEW ORDER: the depth-only casters are recorded FIRST 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// Views are published in the order the GAME thinks about them (view 0 = the camera that takes the
	// picture, views 1..N = whatever auxiliary passes that camera needs), but a frame graph has to
	// execute a caster BEFORE its receiver. A depth-only view is by construction a caster (a shadow
	// cascade, a depth prepass), and the colour views sample what it wrote -- so the casters are
	// recorded first and the colour views afterwards, both keeping their ORIGINAL indices (every
	// per-view buffer, uniform block and pass name is keyed by that index).
	std::uint32_t ViewOrder[KGPUDrivenMaxViews] = {};
	std::uint32_t ViewOrderCount = 0u;
	for (std::uint32_t Pass = 0u; Pass < 2u; ++Pass)
	{
		const bool bWantDepthOnly = (Pass == 0u);
		for (std::uint32_t Index = 0u; Index < ViewCount && ViewOrderCount < KGPUDrivenMaxViews; ++Index)
		{
			if (Views[Index].bActive && (Views[Index].bDepthOnly == bWantDepthOnly))
			{
				ViewOrder[ViewOrderCount++] = Index;
			}
		}
	}

	for (std::uint32_t OrderIndex = 0u; OrderIndex < ViewOrderCount; ++OrderIndex)
	{
		const std::uint32_t         ViewIndex = ViewOrder[OrderIndex];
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

		// THE stream mask / formats of this view: a depth-only view binds ONE stream and uses a pipeline with
		// no colour attachment and no fragment stage; every other view uses the full multi-stream policy of
		// the active factory. The factory PASS TYPE is not spelled here at all any more: it is the
		// `PassType` axis's meaning, and `AddDrawPass` derives it from the resolution.
		const std::uint32_t          ViewStreamMask = View.bDepthOnly ? 0u : StreamMask;
		const ERHIFormat             ColorFormat =
			View.bDepthOnly ? ERHIFormat::Unknown : RDG.GetTextureFormat(Color);
		const ERHIFormat             DepthFormat = RDG.GetTextureFormat(Depth);

		// -- The draw AXES this view needs (M2-A / F4a) -------------------------------------------
		//
		// Every `if` below that cannot create a resource CLEARS the axis it stood for, and nothing past this
		// block reads a view field again. The resolved `FGpuDrivenDrawResolution` is then the only input of
		// the two stage sources, the descriptor-set counts, the bind slots, the compiled state and the key.
		bool bViewShadowed = !View.bDepthOnly && View.HasShadowAtlas();
		// The atlas as a FRAME-GRAPH resource: importing the persistent target by NAME makes this pass
		// ordered AFTER the cascade casters and forces the `Depth -> ShaderRead` barrier. A caller that
		// owns its atlas outside the renderer publishes no name and keeps the raw-handle contract.
		FRDGTextureHandle ShadowAtlasGraph{};
		if (bViewShadowed && !View.ShadowAtlasTargetName.empty())
		{
			ShadowAtlasGraph = RDG.ImportRenderTarget(View.ShadowAtlasTargetName);
			if (!ShadowAtlasGraph.IsValid())
			{
				// The named target is gone (the kit disabled its HDR chain this frame): drop the shadow
				// axis rather than sampling an image with no declared state.
				bViewShadowed = false;
			}
		}
		FGpuDrivenDrawAxes ViewAxes = MakeViewAxes(View, ViewStreamMask, bBindlessMaterials, ShaderPlatform);
		if (bViewShadowed)
		{
			ViewAxes.ShadowAtlas = EGpuDrivenDrawShadowAtlasType::CascadeAtlas;
		}
		// Local lights: only when the frame really published them (an armed variant with an empty table would
		// spend a storage slot and a loop bound on nothing).
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical && View.bEnableClusteredLights
			&& ClusteredLightCount > 0u)
		{
			ViewAxes.LocalLightMode = EGpuDrivenDrawLocalLightType::FlatTable;
		}
		// The sub-viewport this view rasterises into (`0` == the whole target).
		FGPUDrivenPassOptions PassOptions{};
		PassOptions.ViewportX = View.ViewportX;
		PassOptions.ViewportY = View.ViewportY;
		PassOptions.ViewportWidth = View.ViewportWidth;
		PassOptions.ViewportHeight = View.ViewportHeight;
		PassOptions.bStandardDepthCompare = View.bStandardDepthCompare;
		if (PassOptions.HasSubViewport())
		{
			const FRHIExtent2D TargetExtent =
				View.bDepthOnly ? RDG.GetTextureExtent(Depth) : RDG.GetTextureExtent(Color);
			// A quadrant that leaves the target is clamped instead of rejected: a projection that lands on
			// the very edge (x + w == extent) is legal and must still draw its cascade.
			if (PassOptions.ViewportX + PassOptions.ViewportWidth > TargetExtent.Width
				|| PassOptions.ViewportY + PassOptions.ViewportHeight > TargetExtent.Height)
			{
				PassOptions.ViewportWidth  = (PassOptions.ViewportX < TargetExtent.Width)
					? (TargetExtent.Width - PassOptions.ViewportX) : 0u;
				PassOptions.ViewportHeight = (PassOptions.ViewportY < TargetExtent.Height)
					? (TargetExtent.Height - PassOptions.ViewportY) : 0u;
			}
			if (!PassOptions.HasSubViewport())
			{
				PassOptions = FGPUDrivenPassOptions{};
				PassOptions.bStandardDepthCompare = View.bStandardDepthCompare;
			}
		}

		// Upload this view's cascade block BEFORE the draw pass is recorded (the pass body reads the mapped
		// bytes, and the buffer is per view / per slot so two parallel recordings never race).
		FRHIBufferHandle ViewShadowBlock{};
		if (bViewShadowed && EnsureShadowBuffer(ViewIndex, Slot))
		{
			const FRHIBufferHandle Buffer = ShadowBuffers[ViewIndex][Slot];
			FGPUDrivenShadowBlock  Block{};
			for (std::uint32_t Cascade = 0; Cascade < KGPUDrivenCsmCascades; ++Cascade)
			{
				Block.ViewProj[Cascade] = View.ShadowViewProj[Cascade];
				Block.Splits[Cascade]   = View.ShadowSplits[Cascade];
			}
			// `x` = cascade count, `y` = reserved, `z` = strength, `w` = ambient lift. The shader derives the
			// atlas texel size from `textureSize(uShadowAtlas, 0)`, so the CPU never has to know the atlas
			// resolution and a caller is free to pick any power-of-two 2x2 atlas.
			Block.Params = FVec4{ static_cast<float>(View.ShadowCascadeCount), 0.0f,
				View.ShadowStrength, View.ShadowAmbient };
			if (RHI->UploadBuffer(Buffer,
					std::as_bytes(std::span<const FGPUDrivenShadowBlock>(&Block, 1))))
			{
				ViewShadowBlock = Buffer;
			}
		}
		if (bViewShadowed && !ViewShadowBlock.IsValid())
		{
			// The block could not be created / uploaded: drop the shadow axis for this frame instead of
			// compiling a variant whose uniform buffer would be bound uninitialised (an unbound descriptor is
			// a validation error, and sampling last frame's cascades would put a wrong shadow on screen).
			bViewShadowed = false;
			ViewAxes.ShadowAtlas = EGpuDrivenDrawShadowAtlasType::Off;
		}

		// 鈹€鈹€ W0.1: the FROXEL grid (slot 4 / `binding = 16`) -- decided BEFORE the environment block 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// F1 (the ordering bug this block exists to fix): the grid arm used to be evaluated AFTER the
		// environment block, so `bGridArmed` below read a variant bit that could not have been set yet. The
		// block therefore always uploaded `Misc.zw == (0, 0)`, `GDFroxelIndexFromWorld()` always answered
		// `KGDInvalidFroxel`, and the fragment stage silently fell back to the flat `KGDMaxLocalLights == 96`
		// loop -- which is exactly why a 601-lamp level only lit the first ~96 lamps. THE DECISION (and the
		// handle it hands the pass) must be made HERE, before `MakeEnvironmentBlock` reads it.
		//
		// Armed only when
		//   * the light table itself is armed (the grid indexes that table), and
		//   * THIS frame really recorded `GPUDriven.ClusteredLightCull` (a grid whose headers were never
		//     cleared is a read of last frame's cells), and
		//   * the grid buffer exists, and
		//   * this is view 0 -- the grid partitions `Views[0].ViewProj`; any other colour view would look its
		//     pixels up in a frustum it was not binned for.
		// Every condition is COMPILED into the PSO (a `#define`), so a frame that loses any of them recompiles
		// the four-slot variant and falls back to the bounded flat-table loop instead of shading the wrong cell.
		FRHIBufferHandle ViewLightGrid{};
		if (ViewAxes.LocalLightMode != EGpuDrivenDrawLocalLightType::None && ViewIndex == 0u
			&& bClusteredLightPassRecorded && ClusteredLightGridBuffer.IsValid()
			&& ClusteredLightGridNear > 0.0f && ClusteredLightGridFar > ClusteredLightGridNear)
		{
			ViewAxes.LocalLightMode = EGpuDrivenDrawLocalLightType::FroxelGrid;
			ViewLightGrid = ClusteredLightGridBuffer;
		}
		if (ViewAxes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid && !ViewLightGrid.IsValid())
		{
			// A grid without its table is a shader that cannot shade (`GD_FROXEL_LIGHT_GRID` indexes
			// `uLights[]`), so the ONE axis value drops back to the flat table it subsumes.
			ViewAxes.LocalLightMode = EGpuDrivenDrawLocalLightType::FlatTable;
		}
		// F1: ONE line per process, emitted on the first frame the decision exists, so a run can state
		// whether the froxel grid was really armed (and with which window) instead of inferring it from a
		// darker picture. This is the observable behind "96-light truncation is gone".
		if (!bFroxelGridArmLogged && ViewIndex == 0u
			&& ViewAxes.LocalLightMode != EGpuDrivenDrawLocalLightType::None)
		{
			bFroxelGridArmLogged = true;
			// `[[maybe_unused]]`: `MAHO_LOG_INFO` compiles out in Shipping, so this value exists only for
			// that one diagnostic line and must not warn when it does not.
			[[maybe_unused]] const bool bArmed =
				ViewAxes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid;
			MAHO_LOG_INFO("GPUDriven",
				"froxel light grid: armed={} near={} far={} lights={} cullRecorded={} buffer={}",
				bArmed ? 1 : 0, ClusteredLightGridNear, ClusteredLightGridFar, ClusteredLightCount,
				bClusteredLightPassRecorded ? 1 : 0, ClusteredLightGridBuffer.IsValid() ? 1 : 0);
		}

		// 鈹€鈹€ The PHYSICAL environment block (3A) 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// Uploaded per view per slot, BEFORE the draw pass is recorded, for exactly the same reason the cascade
		// block is: the pass body reads the mapped bytes and two parallel recordings must never race on one
		// block. When it cannot be created the ENVIRONMENT + LOCAL-LIGHT bits are dropped (and the shader
		// recompiles its pre-3A linear fallback) instead of drawing against an unbound uniform buffer.
		FRHIBufferHandle ViewEnvironmentBlock{};
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical
			&& EnsureEnvironmentBuffer(ViewIndex, Slot))
		{
			const FRHIBufferHandle Buffer = EnvironmentBuffers[ViewIndex][Slot];
			// The grid range travels in `Misc.zw`; `0` / `0` is how a view says "shade from the flat table".
			// F1: this reads an axis decided ABOVE, so a frame with a live grid really publishes `(Near, Far)`
			// and the fragment stage looks its pixels up in the froxel cells.
			const bool bGridArmed =
				ViewAxes.LocalLightMode == EGpuDrivenDrawLocalLightType::FroxelGrid;
			// The debug view is a VIEWER property: it travels in `GroundBounce.w` and the fragment stage
			// substitutes the selected channel for the shaded radiance. One log line per process, emitted
			// the first block that really carries a non-`None` view, so "asked for but not armed" (an
			// out-of-range ordinal, a CVar registered after this frame) is visible instead of invisible.
			const EGPUDrivenDebugViewType ViewDebugView = GetDebugView();
			if (ViewDebugView != EGPUDrivenDebugViewType::None && !bDebugViewLogged)
			{
				bDebugViewLogged = true;
				MAHO_LOG_INFO("GPUDriven",
					"shader debug view armed: view={} ({}; GroundBounce.w={}), the fragment stage writes "
					"this channel instead of the shaded radiance",
					Maho::GpuDrivenDebugViewTypeName(ViewDebugView),
					static_cast<std::uint32_t>(ViewDebugView),
					static_cast<std::uint32_t>(ViewDebugView));
			}
			FGPUDrivenEnvironmentBlock Block = View.MakeEnvironmentBlock(ClusteredLightCount,
				bGridArmed ? ClusteredLightGridNear : 0.0f,
				bGridArmed ? ClusteredLightGridFar : 0.0f, ViewDebugView);
			// W3-R3: the probe table + the clipmap metadata ride the SAME block (see
			// `FGPUDrivenEnvironmentBlock`): a probe costs no descriptor, and the DFAO cascade metadata is a
			// handful of `vec4` rows beside the two sampled 3D slots. Both sections are ZEROED here when the
			// producer published nothing, which is the "analytic gradient / `SunShadow` proxy" fallback.
			FillIndirectRadianceAux(Block, static_cast<std::uint32_t>(Slot));
			if (RHI->UploadBuffer(Buffer,
					std::as_bytes(std::span<const FGPUDrivenEnvironmentBlock>(&Block, 1))))
			{
				ViewEnvironmentBlock = Buffer;
			}
		}
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical
			&& !ViewEnvironmentBlock.IsValid())
		{
			// No environment block: the local-light table and the grid it indexes disappear with it. The
			// OUTPUT axis stays as the view asked (the GLSL keeps its pre-3A linear fallback for a frame
			// that emits `GD_LINEAR_OUTPUT` without `GD_ENVIRONMENT`), so this degradation is exactly the
			// one the pre-M2-A code performed.
			ViewAxes.Environment    = EGpuDrivenDrawEnvironmentType::Off;
			ViewAxes.LocalLightMode = EGpuDrivenDrawLocalLightType::None;
			ViewLightGrid           = {};
		}
		// The shared local-light record for this ring slot (the SAME buffer `ClusteredLightCull` bins into).
		FRHIBufferHandle ViewLocalLights{};
		if (ViewAxes.LocalLightMode != EGpuDrivenDrawLocalLightType::None
			&& Slot < ClusteredLightBuffers.size())
		{
			ViewLocalLights = ClusteredLightBuffers[Slot];
		}
		if (ViewAxes.LocalLightMode != EGpuDrivenDrawLocalLightType::None && !ViewLocalLights.IsValid())
		{
			ViewAxes.LocalLightMode = EGpuDrivenDrawLocalLightType::None;
			ViewLightGrid           = {};
		}

		// 鈹€鈹€ W0.2 / M10-G1: the SurfaceCache + L2 sky SH INDIRECT channel 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// Armed only when ALL of the following hold, and every one of them is a COMPILED property of the
		// PSO (a `#define` plus a descriptor count), so a frame that loses any of them recompiles the plain
		// variant instead of binding a descriptor the layout does not have:
		//   * the global A/B switch is on AND the producer's own `bEnabled` is on;
		//   * the producer published usable handles (both SSBOs, both atlases, a sane SH);
		//   * this is a COLOUR view (a shadow cascade has no indirect light to compute);
		//   * the PHYSICAL (environment) variant is armed -- the GI term replaces its hemisphere ambient;
		//   * the SH uniform block for this ring slot could be created.
		FRHIBufferHandle           ViewGiBlock{};
		FGPUDrivenSurfaceCacheGiBinding ViewGiBinding{};
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical && !View.bDepthOnly
			&& bSurfaceCacheGiSwitch && SurfaceCacheGi.IsUsable()
			&& EnsureSurfaceCacheGiBlock(Slot))
		{
			ViewAxes.IndirectDiffuse = EGpuDrivenDrawGiType::SurfaceCache;
			ViewGiBinding = MakeSurfaceCacheGiBinding(Slot,
				ViewAxes.ShadowAtlas == EGpuDrivenDrawShadowAtlasType::CascadeAtlas);
			ViewGiBlock = ViewGiBinding.Block;
			// The pass that will be recorded from `ViewGiBinding` below is what makes the channel ACTIVE;
			// publishing it here (setup thread) keeps the observable race-free and exact.
			if (ViewGiBinding.bArmed)
			{
				bSurfaceCacheGiActive = true;
			}
			else
			{
				ViewAxes.IndirectDiffuse = EGpuDrivenDrawGiType::Off;
			}
		}
		if (!ViewGiBinding.bArmed)
		{
			ViewAxes.IndirectDiffuse = EGpuDrivenDrawGiType::Off;
		}
		// 鈹€鈹€ Gap #2 / 2.2: SPG + HYBRID REFLECTIONS, armed on top of the GI channel 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// The two radiance sources answer a question the cards cannot ("what is in that DIRECTION from
		// here"), and they are only meaningful where the physical arm also runs, which is why arming is
		// `bArmed && IsIndirectLightingUsable()`. Everything about them is a COMPILED property (two more
		// sampled slots), so an unarmed frame compiles the exact pre-Gap-#2 source.
		if (ViewGiBinding.bArmed && SurfaceCacheGi.IsIndirectLightingUsable())
		{
			ViewAxes.IndirectSpecular = EGpuDrivenDrawSpecularType::ScreenProbe;
			ViewGiBinding.bIndirect     = true;
			ViewGiBinding.ScreenProbe   = SurfaceCacheGi.ScreenProbeRadiance;
			ViewGiBinding.Reflection    = SurfaceCacheGi.ReflectionColor;
			// The SLOT is deliberately NOT computed here: the virtual-shadow-map decision is made a few
			// lines BELOW, and the two sources sit after the pool when it is armed. The bind call in
			// `AddDrawPass` derives it from the FINAL bits (`Vsm.bArmed`) with the same function the
			// `#define` and the layout use.
			ViewGiBinding.IndirectSlot  = 0u;
			ViewGiBinding.IndirectParams = FVec4{
				static_cast<float>(SurfaceCacheGi.ScreenProbeOctahedronResolution),
				static_cast<float>(SurfaceCacheGi.ScreenProbeDownsampleFactor), 1.0f, 0.0f };
		}
		else
		{
			ViewAxes.IndirectSpecular = EGpuDrivenDrawSpecularType::Off;
		}
		// One line per process, emitted on the first frame the producer's switch is ON: that is when the
		// DECISION (armed or not, and why) is meaningful, and it makes a "switch on but not active" state
		// self-explaining instead of a silent fallback.
		if (!bSurfaceCacheGiArmLogged && bSurfaceCacheGiSwitch)
		{
			bSurfaceCacheGiArmLogged = true;
			MAHO_LOG_INFO("GPUDriven",
				"GI arm decision: view={} depthOnly={} usable={} envVariant={} cards={} objects={} armed={}",
				ViewIndex, View.bDepthOnly ? 1 : 0, SurfaceCacheGi.IsUsable() ? 1 : 0,
				(ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical) ? 1 : 0,
				SurfaceCacheGi.CardCount,
				SurfaceCacheGi.ObjectCount, ViewGiBinding.bArmed ? 1 : 0);
		}

		// 鈹€鈹€ Wave 2A / S1..S7: the VIRTUAL SHADOW MAP channel 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// Armed only when ALL of the following hold, and every one of them is a COMPILED property of the PSO
		// (a `#define`, a descriptor count and the width of the storage group), so a frame that loses any of
		// them recompiles the CSM / plain variant instead of binding a descriptor the layout does not have:
		//   * the global A/B switch is on AND the producer's own `bEnabled` is on;
		//   * the producer published a usable page table + physical pool + projection table;
		//   * this is a COLOUR view (a shadow caster has no shadow to consume);
		//   * the PHYSICAL (environment) variant is armed -- the VSM term replaces ITS sun shadow;
		//   * the projection block for this ring slot could be created.
		FGPUDrivenVirtualShadowMapBinding ViewVsmBinding{};
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical && !View.bDepthOnly
			&& bVirtualShadowMapSwitch && VirtualShadowMap.IsUsable()
			&& EnsureVirtualShadowMapBlock(Slot))
		{
			ViewAxes.SunShadow = EGpuDrivenDrawSunShadowType::VirtualShadowMap;
			// The sampled pool slot is the resolver decision: it follows the cascade atlas and the two GI
			// atlases, so the binding cannot disagree with the layout the PSO was built from.
			const FGpuDrivenDrawResolution VsmSlotResolution = ResolveGpuDrivenDrawVariant(
				EGpuDrivenDrawShaderType::DrawFragment, ViewAxes, ShaderPlatform);
			ViewVsmBinding = MakeVirtualShadowMapBinding(Slot,
				VsmSlotResolution.Layout.VsmPoolRelativeSlot);
			if (ViewVsmBinding.bArmed)
			{
				// The pass recorded from `ViewVsmBinding` below is what makes the channel ACTIVE; publishing it
				// here (setup thread) keeps the observable race-free and exact.
				bVirtualShadowMapActive = true;
			}
			else
			{
				ViewAxes.SunShadow = EGpuDrivenDrawSunShadowType::Off;
			}
		}
		if (!ViewVsmBinding.bArmed)
		{
			ViewAxes.SunShadow = EGpuDrivenDrawSunShadowType::Off;
		}
		if (!bVirtualShadowMapArmLogged && bVirtualShadowMapSwitch)
		{
			bVirtualShadowMapArmLogged = true;
			MAHO_LOG_INFO("GPUDriven",
				"VSM arm decision: view={} depthOnly={} usable={} envVariant={} projections={} levels={} "
				"locals={} armed={}",
				ViewIndex, View.bDepthOnly ? 1 : 0, VirtualShadowMap.IsUsable() ? 1 : 0,
				(ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical) ? 1 : 0,
				VirtualShadowMap.ProjectionCount, VirtualShadowMap.ClipmapLevelCount,
				VirtualShadowMap.LocalShadowLightCount, ViewVsmBinding.bArmed ? 1 : 0);
		}

		// 鈹€鈹€ W3-R3: the VoxelSDF DFAO channel 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// Armed LAST, because its sampled slots follow every other sampled group (the cascade atlas, the two
		// GI atlases, the VSM pool and the two screen-probe sources): the slot is a pure function of the FINAL
		// variant bits, and so is the number of cascades the layout can hold. The five conditions are:
		//   * the PHYSICAL (environment) variant is armed -- the DFAO modulates its sky term;
		//   * this is a COLOUR view;
		//   * the producer published a usable cascade set (`IsUsable()`) AND the module's own fallback 3D
		//     texture exists (a `sampler3D` slot must never hold a 2D view);
		//   * at least ONE cascade fits in the sampled group (a full group binds none, and the channel then
		//     reports itself inactive instead of drawing against an unbound descriptor);
		//   * the module's own global switch is on.
		std::uint32_t ViewVoxelSdfCascades = 0u;
		FGPUDrivenVoxelSdfBinding ViewVoxelSdfBinding{};
		if (ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical && !View.bDepthOnly
			&& VoxelSdfAo.IsUsable() && EnsureSdfFallbackTexture())
		{
			// The FIRST free sampled slot and the number of cascades that fit are the RESOLVER numbers: the
			// clipmaps follow every other sampled channel, so the slot is a pure function of the axes.
			//
			// They must be asked with the DFAO channel ARMED. `ComputeGpuDrivenDrawLayout` derives the
			// cascade count from the AO axis itself
			// (`VoxelSdfCascadeCount = bAo ? min(4, VoxelCapacity) : 0`), and the axes published for this
			// view still say `AmbientOcclusion == Off` at this point -- arming it is precisely the decision
			// this block is making. Querying with `ViewAxes` therefore answered `0 cascades` however many
			// sampled slots were free, and the channel disarmed itself by printing "the Set 0 sampled group
			// is full (first free slot 1 of 8)": a FULL group reported for a group with seven free slots,
			// on every factory frame, which is why the DFAO / `MinSkyVisibility` channel never armed there.
			// `ProbeAxes` is the axis set the draw really compiles once the answer is yes, so the slot and
			// the count read here are the ones `EnsureDrawPipeline` and the bind call then use.
			FGpuDrivenDrawAxes ProbeAxes = ViewAxes;
			ProbeAxes.AmbientOcclusion   = EGpuDrivenDrawAoType::VoxelSdf;
			const FGpuDrivenDrawResolution VoxelSlotResolution = ResolveGpuDrivenDrawVariant(
				EGpuDrivenDrawShaderType::DrawFragment, ProbeAxes, ShaderPlatform);
			const std::uint32_t FirstSlot = VoxelSlotResolution.Layout.VoxelSdfFirstRelativeSlot;
			// An ILLEGAL probe resolution has no layout to trust: the enclosing block already guarantees the
			// physical / colour pair legality needs, so this is a belt-and-braces gate that keeps the
			// channel from binding against a layout the device refused.
			ViewVoxelSdfCascades = (VoxelSlotResolution.Legality == EVariantLegalityType::Legal)
				? VoxelSlotResolution.Layout.VoxelSdfCascadeCount
				: 0u;
			if (ViewVoxelSdfCascades > 0u)
			{
				ViewAxes.AmbientOcclusion = EGpuDrivenDrawAoType::VoxelSdf;
				IndirectRadianceStats.VoxelSdfFirstSlot = FirstSlot;
				IndirectRadianceStats.Cones = (std::min)((std::max)(VoxelSdfAo.ConeCount, 1u), 9u);
				IndirectRadianceStats.Steps = (std::min)((std::max)(VoxelSdfAo.StepsPerCone, 1u), 10u);
				bVoxelSdfAoActive = true;
				// The binding set the draw binds: the SAME slot and count the layout and the `#define` use.
				ViewVoxelSdfBinding.bArmed       = true;
				ViewVoxelSdfBinding.FirstSlot    = FirstSlot;
				ViewVoxelSdfBinding.CascadeCount = ViewVoxelSdfCascades;
				ViewVoxelSdfBinding.Fallback     = SdfFallbackTexture;
				for (std::uint32_t CascadeIndex = 0; CascadeIndex < ViewVoxelSdfCascades; ++CascadeIndex)
				{
					ViewVoxelSdfBinding.Textures[CascadeIndex] = VoxelSdfAo.Cascades[CascadeIndex].ClipmapTexture;
				}
			}
			else if (!bVoxelSdfAoWarned)
			{
				bVoxelSdfAoWarned = true;
				MAHO_LOG_WARN("GPUDriven",
					"the Set 0 sampled group is full (first free slot {} of {}): the VoxelSDF DFAO channel "
					"stays DISARMED this frame instead of binding an unbound `sampler3D`",
					FirstSlot, KMaxSampledTextureBindings);
			}
		}
		if (ViewVoxelSdfCascades == 0u)
		{
			ViewAxes.AmbientOcclusion = EGpuDrivenDrawAoType::Off;
			if (ViewIndex == 0u)
			{
				bVoxelSdfAoActive = false;
				IndirectRadianceStats.VoxelSdfFirstSlot = 0xFFFFFFFFu;
			}
		}
		// One line per process, emitted the first frame a channel is REALLY armed (not the first colour view,
	// which on a level that publishes its probes a frame later would report `0 probes` and go quiet -- the
	// "switch on but not active" state this line exists to rule out).
		if (!bReflectionProbeArmLogged
			&& ViewAxes.Environment == EGpuDrivenDrawEnvironmentType::Physical
			&& (!ReflectionProbes.empty()
				|| ViewAxes.AmbientOcclusion != EGpuDrivenDrawAoType::Off))
		{
			bReflectionProbeArmLogged = true;
			MAHO_LOG_INFO("GPUDriven",
				"indirect radiance arm decision: view={} probes={} dfao={} cascades={} slot={}", ViewIndex,
				ReflectionProbes.size(),
				(ViewAxes.AmbientOcclusion != EGpuDrivenDrawAoType::Off) ? 1 : 0,
				ViewVoxelSdfCascades, IndirectRadianceStats.VoxelSdfFirstSlot);
		}

		// -- The Visibility-Buffer mode (P3.5a) ------------------------------------------------
		//
		// A view that asked for it gets the two-pass pipeline INSTEAD of the forward draw: the visibility
		// target becomes Pass 1's colour attachment and the resolve pass is the only writer of `Color`.
		// Anything the device cannot do (no BDA / no indirect / no bindless) falls back to Forward silently.
		bool bVisRecording = View.bUseVisibilityBuffer && !View.bDepthOnly && IsVisibilityBufferSupported();
		FRHIPipelineHandle DrawPipeline{};
		// The colour pipeline's resolved variant: it owns the descriptor layout, the compiled state and the
		// bind slots every `AddDrawPass` of this view reads. Declared HERE (not inside the pipeline branch)
		// because the visibility-buffer path also needs it, and because two resolutions of one view would be
		// two truths.
		FGpuDrivenDrawResolution DrawResolution{};
		// The transparent bucket's PSO for THIS view: the same axes with `BlendMode == Alpha` -- hardware
		// alpha blending and no depth write. Empty for a depth-only view, and empty (with one warning) when
		// the device could not build it -- `AddDrawPass` then draws bucket 1 opaque.
		FRHIPipelineHandle BlendPipeline{};
		// Gap #1 / 1.1: the additive and premultiplied buckets' PSOs. Same contract as `BlendPipeline` --
		// the SAME variant plus one bit, so only the COMPILED blend recipe differs. Empty for a depth-only
		// view (a shadow cascade must never draw a glow card) and empty when the device could not build it,
		// in which case the bucket is drawn with the opaque PSO exactly as it was before this wave.
		FRHIPipelineHandle AdditivePipeline{};
		FRHIPipelineHandle PremultipliedPipeline{};
		FRHIPipelineHandle VisBufferPipeline{};
		FRHIPipelineHandle VisResolvePipeline{};
		if (bVisRecording)
		{
			const FRHIExtent2D VisExtent = RDG.GetTextureExtent(Color);
			// The identity index buffer and the combined vertex stream track the POOL's capacity, so they are
			// re-validated every frame a view uses the mode: a pool that grew (a new mesh, a streamed page)
			// must never leave the pass reading a window the buffer does not have yet.
			bVisRecording = EnsureVisibilityTargets(VisExtent.Width, VisExtent.Height, ViewIndex)
				&& EnsureVisibilityStreams() && EnsureVisBufferPipeline(DepthFormat)
				&& EnsureVisResolvePipeline(ColorFormat);
			if (!bVisRecording)
			{
				MAHO_LOG_WARN("GPUDriven",
					"view {} asked for the visibility buffer but the device could not build it: falling back "
					"to the forward draw",
					ViewIndex);
			}
			else
			{
				VisBufferPipeline  = FindVisBufferPipeline(DepthFormat);
				VisResolvePipeline = FindVisResolvePipeline(ColorFormat);
				bVisRecording      = VisBufferPipeline.IsValid() && VisResolvePipeline.IsValid();
			}
		}
		if (!bVisRecording)
		{
			if (!EnsureDrawPipeline(PoolGeometry, ColorFormat, DepthFormat, ViewAxes))
			{
				continue;
			}
			DrawPipeline = FindDrawPipeline(ColorFormat, DepthFormat, ViewAxes);
			if (!DrawPipeline.IsValid())
			{
				continue;
			}
			// 鈹€鈹€ THE RESOLVED VARIANT the whole view shares 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
			//
			// The type that owns the pipeline layout is the FRAGMENT stage for a colour view and the
			// DEPTH-ONLY stage otherwise (there is no fragment stage then); the two resolutions of one axis
			// record differ only in their define list, which `AddDrawPass` never reads. The blended buckets
			// below are the SAME axes with a different `BlendMode`.
			DrawResolution = ResolveGpuDrivenDrawVariant(
				View.bDepthOnly ? EGpuDrivenDrawShaderType::DepthOnlyVertex
								: EGpuDrivenDrawShaderType::DrawFragment,
				ViewAxes, ShaderPlatform);
			if (DrawResolution.Legality != EVariantLegalityType::Legal)
			{
				MAHO_LOG_ERROR("GPUDriven", "the colour draw variant is illegal: {}",
					DrawResolution.Reason.data());
				continue;
			}
			// The blended buckets are the SAME axes with a different `BlendMode`, so the descriptor layout, the
			// vertex layout, the push range and the SPIR-V are identical and only the compiled blend /
			// depth-write state differs.
			const auto WithBlend = [&ViewAxes](EGpuDrivenDrawBlendType Mode)
			{
				FGpuDrivenDrawAxes Blended = ViewAxes;
				Blended.BlendMode = Mode;
				return Blended;
			};
			if (!View.bDepthOnly)
			{
				const FGpuDrivenDrawAxes BlendAxes = WithBlend(EGpuDrivenDrawBlendType::Alpha);
				if (EnsureDrawPipeline(PoolGeometry, ColorFormat, DepthFormat, BlendAxes))
				{
					BlendPipeline = FindDrawPipeline(ColorFormat, DepthFormat, BlendAxes);
				}
				if (!BlendPipeline.IsValid() && !bBlendPipelineLossLogged)
				{
					bBlendPipelineLossLogged = true;
					MAHO_LOG_WARN("GPUDriven",
						"the transparent-bucket PSO (AlphaBlend + no depth write) could not be built: bucket "
						"{} will be drawn with the opaque pipeline (windows / lamp shades will look solid)",
						KGPUDrivenTransparentBucket);
				}
				// 鈹€鈹€ Gap #1 / 1.1: the ADDITIVE + PREMULTIPLIED buckets' PSOs 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
				//
				// Two more recipes out of the same `K_BUCKETS == 4` command windows. Both are ARMED
				// unconditionally on a colour view for the same reason the alpha-blend one is: whether a
				// bucket holds any instance is a per-frame data question the GPU cull answers, not
				// something this setup code could know. A failure is again a COUNTED degradation -- the
				// affected bucket falls back to the opaque PSO, which is the pre-Gap-#1 picture.
				const auto EnsureBlendRecipe = [&](EGpuDrivenDrawBlendType Recipe, FRHIPipelineHandle& OutPipeline,
					std::uint32_t Bucket, const char* RecipeName)
				{
					// `Bucket` / `RecipeName` are consumed ONLY by the warning, which a Shipping build compiles
					// out entirely: the explicit `(void)` is what keeps `/W4` at zero warnings there.
					(void)Bucket;
					(void)RecipeName;
					const FGpuDrivenDrawAxes RecipeAxes = WithBlend(Recipe);
					if (EnsureDrawPipeline(PoolGeometry, ColorFormat, DepthFormat, RecipeAxes))
					{
						OutPipeline = FindDrawPipeline(ColorFormat, DepthFormat, RecipeAxes);
					}
					if (!OutPipeline.IsValid() && !bBlendRecipeLossLogged)
					{
						bBlendRecipeLossLogged = true;
						MAHO_LOG_WARN("GPUDriven",
							"the '{}' bucket PSO could not be built: bucket {} will be drawn with the opaque "
							"pipeline (its surfaces will read as opaque cut-outs)",
							RecipeName, Bucket);
					}
				};
				EnsureBlendRecipe(EGpuDrivenDrawBlendType::Additive, AdditivePipeline,
					KGPUDrivenAdditiveBucket, "additive");
				EnsureBlendRecipe(EGpuDrivenDrawBlendType::Premultiplied, PremultipliedPipeline,
					KGPUDrivenPremultipliedBucket, "premultiplied");
			}
		}
		if (ActiveFactory == nullptr)
		{
			continue;
		}

		// -- The view's PIXEL extent + the Wave-3 arming (one value every Wave-3 pass shares) ---------
		//
		// The extent is derived ONCE, here, instead of once per pass further down: a software rasteriser that
		// sized its 64-bit target from the depth extent and a bridge that dispatched from the colour extent
		// would disagree by exactly the pixels the two targets differ in.
		const FRHIExtent2D Extent = View.bDepthOnly ? RDG.GetTextureExtent(Depth)
												   : RDG.GetTextureExtent(Color);

		// The per-(instance, range) candidate mask: ONE bit per pair, packed into `uint32` words. It lives in
		// the tail of this view's command buffer (after the four bucket windows and the shared deferred
		// queue), and the SW job window follows it -- so the cull and the software rasteriser derive the SAME
		// offsets from `uParams` alone, with no CPU-published base to drift.
		//
		// A mask that does not fit its byte budget disables BOTH mechanisms for this view: the flag bits stay
		// clear, the flat cull runs and the hardware rasteriser owns every cluster. That is a COUNTED,
		// logged degradation (slower, never wrong), not a silent one.
		const std::uint64_t MaskBits = static_cast<std::uint64_t>(InstanceTable.size()) * Ranges.size();
		const std::uint32_t MaskWordsRaw = static_cast<std::uint32_t>((MaskBits + 31ull) / 32ull);
		const bool bMaskFits = MaskWordsRaw > 0u
			&& (static_cast<std::uint64_t>(MaskWordsRaw) * 4ull <= KMaxHierarchyMaskBytes);

		const bool bViewHierarchy = bHierarchyTraversal && HierarchyNodeCount > 0u && bMaskFits
			&& !View.bDepthOnly;

		// The visibility target is imported HERE, before the cull, so the HW/SW split is armed only when the
		// pass that CONSUMES its software half can really record. Arming it from `bVisRecording` alone would
		// let an import failure (the frame graph's external budget is finite) drop every micro cluster: the
		// cull would have moved them into the SW window and no pass would rasterise them.
		FRDGTextureHandle VisGraph{};
		if (bVisRecording)
		{
			FRHITextureDesc VisDesc{};
			VisDesc.Width     = Extent.Width;
			VisDesc.Height    = Extent.Height;
			VisDesc.MipLevels = 1;
			VisDesc.Format    = ERHIFormat::R32G32_UInt;
			VisDesc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
				| ERHITextureUsage::Storage;
			VisGraph = RDG.ImportExternalTexture("GPUDriven.VisBuffer", VisBufferTextures[ViewIndex],
				VisDesc, ERHITextureState::Undefined);
		}

		// The SOFTWARE rasteriser needs ALL of: the caller's switch, the visibility-buffer view, the imported
		// visibility target itself, a device that really executes 64-bit storage-buffer atomics, a resident
		// 64-bit target and its two pipelines.
		const bool bViewSwRaster = !View.bDepthOnly && bSwRasterEnabled && bVisRecording && bMaskFits
			&& VisGraph.IsValid()
			&& RHI != nullptr && RHI->GetCapabilities().bShaderBufferInt64Atomics
			&& EnsureVisBuffer64(Extent.Width, Extent.Height, ViewIndex)
			&& EnsureSwRasterPipelines(DepthFormat);

		// The material tile classifier is a MAIN-VIEW structure: a shadow cascade shades no materials.
		const bool bViewClassify = !View.bDepthOnly && bMaterialTileBinning && bVisRecording
			&& ViewIndex == 0u;

		const std::uint32_t CommandCapacity   = BucketCapacity();
		const std::uint32_t MaskWordsAllocated = (bViewHierarchy || bViewSwRaster) ? MaskWordsRaw : 0u;
		const std::uint32_t InstanceCapacity   = static_cast<std::uint32_t>(InstanceTable.size());

		// Plan B: are there NanoMesh OBJECT instances to expand for THIS frame? Scanning the CPU mirror is
		// O(instances) once per view and is what makes "no NanoObject" a true zero-cost frame (no pass, no
		// extra command-buffer bytes, no extra barriers).
		const std::size_t NanoObjectCount = static_cast<std::size_t>(std::count_if(
			InstanceTable.begin(), InstanceTable.end(), [](const FGPUDrivenInstanceGpu& Instance)
			{
				return (Instance.MaterialId & KInstanceFlagNanoObject) != 0u;
			}));
		const bool bViewNano = bNanoObjectQueue && NanoObjectCount > 0u && HierarchyNodeCount > 0u;

		FRHIBufferDesc CountDesc{};
		CountDesc.SizeBytes = sizeof(std::uint32_t) * KGPUDrivenCountWordCount;
		CountDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
			| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
		CountDesc.DebugName = "GPUDriven.DrawCount";
		const FRDGBufferHandle Count = RDG.ImportExternalBuffer("GPUDriven.DrawCount",
			CountBuffers[ViewIndex][Slot], CountDesc, ERHIBufferState::StorageReadWrite);

		FRHIBufferDesc CommandDesc{};
		// Four command windows of `BucketCapacity()` entries (20 B each), then the deferred list (4 B per
		// entry, one shared queue sized by the same capacity). NM-12: the windows follow the EFFECTIVE
		// capacity rather than the instance cap, so a pinned capacity genuinely bounds the command table
		// and the cull's `(Bucket * capacity + Slot) * 5` arithmetic can never reach past it.
		//
		// W3-4 APPENDS two regions after them, and they are sized HERE because this plugin owns the layout:
		//   * the node-layer candidate mask (`MaskWordsAllocated` words);
		//   * the software-raster job window (`InstanceCapacity` x 128 B), aligned to 256 B so
		//     `BindStorageBuffer(..., Offset, ...)` stays legal (Vulkan's guaranteed offset alignment).
		const std::uint32_t HeadWords = CommandCapacity * 21u + MaskWordsAllocated;
		const std::uint32_t TotalWords = bViewSwRaster
			? (SwJobBaseWords(CommandCapacity, MaskWordsAllocated) + InstanceCapacity * KSwJobWords)
			: HeadWords;
		// Plan B APPENDS the queue region (header + two node ping-pong queues + the cluster queue) at a
		// 256 B boundary, so `BindStorageBuffer(..., Offset, ...)` stays legal. Offsets above are untouched.
		const std::uint32_t NanoQueueBaseWords = bViewNano ? ((TotalWords + 63u) & ~63u) : 0u;
		const std::uint32_t TotalWithNano = bViewNano
			? (NanoQueueBaseWords + KNanoWorkWords) : TotalWords;
		CommandDesc.SizeBytes = static_cast<std::uint64_t>((std::max)(TotalWithNano, 1u)) * 4ull;
		CommandDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::Indirect
			| ERHIBufferUsage::TransferDst | ERHIBufferUsage::TransferSrc;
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
		// `FGPUDrivenCullView` is one fixed 208 B block (the cull and the Phase-2 re-test both index it, and
		// the TLAS gate's `BvhParams` was APPENDED so no existing offset moved), and the two kernels read
		// the threshold out of the ONE place the CPU already uploads once per view.
		ViewBlock.CameraPos  = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z,
			LodErrorThreshold };

		// W3-4 (NM-18 / NM-13 / NM-20): the per-view LOD tuple. It MUST be filled: `uLod.x` is a multiplier
		// on the Cluster-LOD cut, so an all-zero block would collapse the threshold to its 1e-4 floor and cull
		// the whole scene (the exact class of silent regression this tuple is written once per view to avoid).
		FillWave3LodParams(View, ViewBlock.LodParams);

		FGPUDrivenCullPush CullPush{};
		// NM-12: `y` is the EFFECTIVE per-bucket capacity (`BucketCapacity()`), not the instance cap: the
		// cull lays its command windows out at that stride and the draw stage derives the same stride from
		// this one word, so a capacity override / growth can never desynchronize producer and consumer.
		CullPush.Params = FVec4{ static_cast<float>(InstanceTable.size()),
			static_cast<float>(BucketCapacity()), static_cast<float>(Ranges.size()),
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

		// -- The Wave-3 flag bits this view publishes to the cull kernel ------------------------------
		//
		// `uLod.w` is the ONE register the cull reads to decide which optional work it may do, and every bit
		// here was EARNED by a resource that really exists (a resident node table, a 64-bit target, a pipeline
		// triple): a bit that is set without its resource would make the kernel read a buffer nobody wrote.
		std::uint32_t LodFlags = static_cast<std::uint32_t>((std::max)(ViewBlock.LodParams.W, 0.0f));
		if (bViewHierarchy)
		{
			LodFlags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullHierarchyMask;
		}
		if (bViewSwRaster)
		{
			LodFlags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullSwRaster;
		}
		if (bViewClassify)
		{
			LodFlags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullClassify;
		}
		ViewBlock.LodParams.W = static_cast<float>(LodFlags);

		// The HW/SW split tuple: `x` = the caller's per-view bias in PIXELS, `y` = the pixels one normalized
		// screen unit spans, `z` / `w` = the view's extent. The CPU is the only place that knows all three.
		ViewBlock.SwParams = FVec4{ (std::max)(View.LodScaleHW, 1.0e-4f),
			static_cast<float>(Extent.Height) * 0.5f, static_cast<float>(Extent.Width),
			static_cast<float>(Extent.Height) };
		// Plan B: where the queue lives inside THIS view's command buffer (0 when disarmed, and the
		// kernel is never dispatched then, so the value is only read by a real plan-B pass).
		ViewBlock.NanoParams = FVec4{ static_cast<float>(NanoQueueBaseWords),
			static_cast<float>(KNanoMaxNodes), static_cast<float>(KNanoMaxClusters),
			bViewNano ? 1.0f : 0.0f };

		FWave3PassContext Wave3{};
		Wave3.Scene        = Scene;
		Wave3.MeshRanges   = MeshRangesGraph;
		Wave3.Commands     = Commands;
		Wave3.Count        = Count;
		Wave3.ViewBlock    = ViewBlock;
		Wave3.Extent       = Extent;
		Wave3.Occluder     = OccluderGraph;
		Wave3.Color        = Color;
		Wave3.Depth        = Depth;
		Wave3.Slot         = Slot;
		Wave3.ViewIndex    = ViewIndex;
		Wave3.BucketCapacity = CommandCapacity;
		Wave3.MaskWords    = MaskWordsAllocated;
		Wave3.bOcclusion   = bViewOcclusion;
		Wave3.bHierarchy   = bViewHierarchy;
		Wave3.bNano        = bViewNano;
		Wave3.bSwRaster    = bViewSwRaster;
		Wave3.bClassify    = bViewClassify;
		Wave3.bLodDither   = bLodDither;
		if (bHierarchyTraversal && HierarchyNodeCount > 0u && !bMaskFits && !View.bDepthOnly)
		{
			MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventHierarchyMask, KDiagWarnIntervalFrames,
				"GPUDriven: the node-layer candidate mask for this scene exceeds its byte budget, so "
				"GPUDriven.HierarchyCull is NOT recorded and the flat cull runs (slower, never wrong)");
		}

		// -- 1B: THE HIERARCHY TRAVERSE for THIS view, recorded BEFORE the flat cull consumes it -----
		//
		// One thread per internal TLAS node tests that node's two inlined child AABBs and writes the
		// candidate bit of every leaf band that survives. Every instance owns exactly ONE such bit (it is
		// in exactly one leaf band of exactly one node), so the mask is fully rewritten each frame and the
		// texture needs no clear -- which is why it is imported with `Undefined` initial state.
		FRDGTextureHandle BvhMaskGraph{};
		FTaskHandle       BvhCullTask{};
		{
			const std::uint32_t MaskRows = static_cast<std::uint32_t>(
				(InstanceTable.size() + BvhMaskWidth - 1u) / BvhMaskWidth);
			// A DEPTH-ONLY view (a sun-CSM caster) skips the hierarchy gate on purpose.
			//
			// The gate costs one full-resolution `R32_UInt` mask texture per view, imported as an EXTERNAL
			// RDG resource -- and the frame graph's external budget (16 per slot) is shared with every other
			// mechanism in the frame (the atmosphere's volumes, the post chain's ping-pong targets, the
			// cloud history). Four cascade casters would spend a quarter of that budget to gate a cull whose
			// own frustum is already the tightest conservative bound there is: a caster view is culled
			// against the LIGHT's cascade volume, which is exactly the set of instances that can land in the
			// tile. The cull therefore falls back to its disarmed 1x1 mask ("every instance is a candidate")
			// and still frustum-tests every one of them -- a slightly larger candidate list, never a wrong
			// pixel.
			if (!View.bDepthOnly && bHierarchicalCulling && !SceneTlas.Nodes.empty() && TlasNodeBuffer.IsValid()
				&& TlasPrimBuffer.IsValid() && EnsureBvhCullPipeline()
				&& EnsureBvhMaskTexture(ViewIndex, Slot, MaskRows))
			{
				FRHITextureDesc MaskDesc{};
				MaskDesc.Width     = BvhMaskWidth;
				MaskDesc.Height    = BvhMaskHeights[ViewIndex][Slot];
				MaskDesc.MipLevels = 1;
				MaskDesc.Format    = ERHIFormat::R32_UInt;
				MaskDesc.Usage     = ERHITextureUsage::Storage | ERHITextureUsage::Sampled;
				BvhMaskGraph = RDG.ImportExternalTexture("GPUDriven.BvhMask",
					BvhMaskTextures[ViewIndex][Slot], MaskDesc, ERHITextureState::Undefined);
			}
			if (BvhMaskGraph.IsValid())
			{
				ViewBlock.BvhParams = FVec4{ 1.0f, static_cast<float>(BvhMaskWidth),
					static_cast<float>(SceneTlas.GetNodeCount()),
					static_cast<float>(BvhMaskHeights[ViewIndex][Slot]) };
				const std::uint32_t BvhGroups =
					static_cast<std::uint32_t>((SceneTlas.GetNodeCount() + 63u) / 64u);
				const FRHITextureHandle MaskTexture = BvhMaskTextures[ViewIndex][Slot];
				const FRHIBufferHandle  NodeBuffer  = TlasNodeBuffer;
				const FRHIBufferHandle  PrimBuffer  = TlasPrimBuffer;
				BvhCullTask = RDG.AddPass("GPUDriven.BvhCull",
					[this, BvhMaskGraph, MaskTexture, NodeBuffer, PrimBuffer, BvhGroups, ViewBlock,
						ViewIndex, Slot](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						Pass.WriteTexture(BvhMaskGraph, ERHITextureState::StorageWrite);
						return [this, MaskTexture, NodeBuffer, PrimBuffer, BvhGroups, ViewBlock,
								   ViewIndex, Slot](const FRDGPassContext& Context)
						{
							IRHICommandList& List = Context.CommandList;
							if (!BvhCullPipeline.IsValid() || !NodeBuffer.IsValid() || !PrimBuffer.IsValid())
							{
								return;
							}
							const FRHIBufferHandle ViewBuffer = CullViewBuffers[ViewIndex][Slot];
							if (!ViewBuffer.IsValid() || RHI == nullptr)
							{
								return;
							}
							// The cull pass below SKIPS its own upload when the hierarchy is armed (this
							// pass already published the exact same block), which keeps one writer per
							// frame -- two parallel recordings must never memcpy the same buffer.
							(void)RHI->UploadBuffer(ViewBuffer,
								std::as_bytes(std::span<const FGPUDrivenCullView>(&ViewBlock, 1)));
							List.BindComputePipeline(BvhCullPipeline);
							List.BindUniformBuffer(0, ViewBuffer);
							List.BindStorageBuffer(0, NodeBuffer);
							List.BindStorageBuffer(1, PrimBuffer);
							List.BindStorageTexture(0, MaskTexture);
							List.Dispatch(BvhGroups, 1u, 1u);
						};
					});
				if (!BvhCullTask.IsValid())
				{
					// The pass could not be recorded: disarm, so the cull binds the 1x1 fallback instead
					// of a mask nobody wrote this frame.
					BvhMaskGraph        = {};
					ViewBlock.BvhParams = FVec4{};
				}
			}
			if (BvhCullTask.IsValid())
			{
				BvhStats.bActive = true;
			}
		}

		// -- NM-02: the node-layer candidate mask, recorded AFTER the view block is final and BEFORE the
		//         flat cull consumes it. It runs after the TLAS traverse (when that one is armed) so exactly
		//         ONE pass of this frame uploads the view block, and both passes see the same bytes. -----
		Wave3.ViewBlock          = ViewBlock;
		Wave3.Dependency         = BvhCullTask;
		Wave3.bViewBlockUploaded = BvhCullTask.IsValid();
		const FTaskHandle HierarchyTask = AddHierarchyCullPass(RDG, Wave3);
		if (HierarchyTask.IsValid())
		{
			bHierarchyPassRecorded   = true;
			HierarchyDispatchThreads = static_cast<std::uint32_t>(InstanceTable.size()) * 64u;
		}
		// Exactly ONE pass owns the view-block upload for this (view, slot) this frame.
		const bool bOwnsViewBlockUpload = !BvhCullTask.IsValid() && !HierarchyTask.IsValid();

		const FTaskHandle CullTask = RDG.AddPass(KCullNames[ViewIndex],
			[this, Scene, MeshRangesGraph, Count, Commands, CullPush, Groups, ViewBlock, ViewIndex, Slot,
				OccluderGraph, BvhMaskGraph, BvhCullTask, HierarchyTask, bOwnsViewBlockUpload,
				MaskWordsAllocated, PackSkinnedPoolTask](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (HierarchyTask.IsValid())
				{
					Pass.GetTaskBuilder().DependsOn(HierarchyTask);
				}
				if (BvhCullTask.IsValid())
				{
					Pass.GetTaskBuilder().DependsOn(BvhCullTask);
				}
				// B2b / W4: "packed before drawn", by construction. The pack pass rewrites the pool's
				// position / normal streams, and EVERY consumer below hangs off this cull -- the depth
				// prepass (`DrawDependency == DepthPrepassTask ?: CullTask`), the colour draw and the
				// visibility-buffer pass. Chaining the pack here therefore orders all of them without a
				// second dependency edge in each of them, and without any of them having to know that a
				// skinned mesh exists.
				if (PackSkinnedPoolTask.IsValid())
				{
					Pass.GetTaskBuilder().DependsOn(PackSkinnedPoolTask);
				}
				if (BvhMaskGraph.IsValid())
				{
					Pass.ReadTexture(BvhMaskGraph, ERHITextureState::ShaderRead);
				}
				if (OccluderGraph.IsValid())
				{
					Pass.ReadTexture(OccluderGraph, ERHITextureState::ShaderRead);
				}
				Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
				Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
				Pass.WriteBuffer(Commands, ERHIBufferState::StorageReadWrite);
				Pass.WriteBuffer(Count, ERHIBufferState::StorageReadWrite);

				return [this, Scene, MeshRangesGraph, Count, Commands, CullPush,
						   Groups, ViewBlock, ViewIndex, Slot, OccluderGraph,
						   BvhMaskGraph, bOwnsViewBlockUpload, MaskWordsAllocated](
					const FRDGPassContext& Context)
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
					// NM-12: the whole block (bucket windows + deferred + the two overflow slots) is zeroed,
					// so every word the drain below reports belongs to THIS frame.
					List.FillBuffer(CountBuffer, 0, sizeof(std::uint32_t) * KGPUDrivenCountWordCount, 0u);
					List.BufferBarrier(CountBuffer, ERHIBufferState::TransferDst,
						ERHIBufferState::StorageReadWrite);

					// NM-10: the SOFTWARE job window is cleared in the SAME transfer window. A slot the cull
					// does not fill therefore reads `InstanceId + 1 == 0`, which is the "EMPTY" sentinel the
					// rasteriser returns on immediately -- that is what lets it dispatch over the whole window
					// without reading a GPU-side counter it has no descriptor slot for.
					const bool bSwWindowOwned =
						(static_cast<std::uint32_t>((std::max)(ViewBlock.LodParams.W, 0.0f)) & 32u) != 0u;
					if (bSwWindowOwned)
					{
						const std::uint64_t SwBaseBytes = static_cast<std::uint64_t>(SwJobBaseWords(
							static_cast<std::uint32_t>((std::max)(ViewBlock.Params.Y, 1.0f)),
							MaskWordsAllocated)) * 4ull;
						const std::uint64_t SwBytes = static_cast<std::uint64_t>(
							static_cast<std::uint32_t>((std::max)(ViewBlock.Params.X, 0.0f))) * KSwJobBytes;
						List.BufferBarrier(CommandBuffer, ERHIBufferState::StorageReadWrite,
							ERHIBufferState::TransferDst);
						List.FillBuffer(CommandBuffer, SwBaseBytes, SwBytes, 0u);
						List.BufferBarrier(CommandBuffer, ERHIBufferState::TransferDst,
							ERHIBufferState::StorageReadWrite);
					}

					// The slot's cull-view buffer was fenced by the admission task, so a mapped write here is
					// stall-free (the same argument the instance scatter uses). When the TLAS traverse or the
					// node-layer traversal is ARMED, that pass already published this exact block -- one writer
					// per (view, slot) per frame, which is why the ownership is a setup-time bool.
					if (bOwnsViewBlockUpload && CullViewBuffers[ViewIndex][Slot].IsValid() && RHI != nullptr)
					{
						(void)RHI->UploadBuffer(CullViewBuffers[ViewIndex][Slot],
							std::as_bytes(std::span<const FGPUDrivenCullView>(&ViewBlock, 1)));
					}

					List.BindComputePipeline(CullPipeline);
					List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
					List.BindSampledTexture(0, OccluderGraph.IsValid()
							? Context.GetRHITexture(OccluderGraph) : HzbFallback,
						ERHISamplerType::NearestClamp);
					// Sampled slot 1 = the TLAS candidate mask (the all-ones fallback when disarmed).
					List.BindSampledTexture(1, BvhMaskGraph.IsValid()
							? Context.GetRHITexture(BvhMaskGraph) : BvhMaskFallback,
						ERHISamplerType::NearestClamp);
					List.BindStorageBuffer(0, InstanceBuffer);
					List.BindStorageBuffer(1, RangeBuffer);
					List.BindStorageBuffer(2, CommandBuffer);
					List.BindStorageBuffer(3, CountBuffer);
					List.Dispatch(Groups, 1, 1);

					// NM-12: copy the counter block into its host-visible mirror so the CPU can drain it
					// WITHOUT a staging readback. Phase 2 appends to the same counters and records the same
					// copy once more, so the mirror always ends up holding the frame's FINAL totals.
					RecordCountDrain(List, ViewIndex, Slot, CountBuffer);
				};
			});

		// -- GPU PAGE FEEDBACK (P3.5b) ---------------------------------------------------------
		//
		// A SEPARATE minimal kernel, not a branch inside the cull: the cull already uses all four Set 0
		// storage-buffer slots, and a residency request is not a cull decision. One lane per instance means
		// the frustum test uses that instance's real world bound, so a page is requested only when the object
		// that owns it is actually on screen. The buffer is `GpuToCpu` and PERSISTENTLY MAPPED, so next
		// frame's read is an invalidate + memcpy: zero `WaitIdle`, zero staging, zero blocking readback.
		// Plan B: the NanoObject passes run AFTER the flat cull (which clears the shared counter block and
		// appends the whole-mesh commands) and BEFORE the draw, so their cluster commands share the same
		// `DrawIndexedIndirectCount` windows. `GPUDriven.NanoInstanceCull` -> `NanoNodeBfs` ->
		// `NanoClusterCull` is a strict chain; the draw gains the last task as an extra dependency.
		FTaskHandle NanoTask{};
		if (bViewNano)
		{
			Wave3.Dependency = CullTask;
			NanoTask = AddNanoObjectPasses(RDG, Wave3, NanoQueueBaseWords, KNanoWorkWords);
			if (NanoTask.IsValid())
			{
				NanoStats.bActive = true;
				NanoStats.NanoObjectCount = static_cast<std::uint32_t>(NanoObjectCount);
			}
		}
		else
		{
			NanoStats = FGPUDrivenNanoObjectStats{};
			NanoStats.bEnabled = bNanoObjectQueue;
		}

		if (ViewIndex == 0u && bIndirectSupported && HasStreamingWork() && EnsureStreamingResources(Slot))
		{
			FRHIBufferDesc FeedbackDesc{};
			FeedbackDesc.SizeBytes = StreamingFeedbackCapacityBytes;
			FeedbackDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			FeedbackDesc.DebugName = "GPUDriven.StreamingFeedback";
			const FRDGBufferHandle FeedbackGraph = RDG.ImportExternalBuffer("GPUDriven.StreamingFeedback",
				StreamingFeedbackBuffers[Slot], FeedbackDesc, ERHIBufferState::StorageReadWrite);
			if (FeedbackGraph.IsValid())
			{
				const std::uint32_t FeedbackGroups =
					static_cast<std::uint32_t>((InstanceTable.size() + 63u) / 64u);
				(void)RDG.AddPass("GPUDriven.StreamingFeedback",
					[this, Scene, MeshRangesGraph, FeedbackGraph, CullTask, ViewIndex, Slot,
						FeedbackGroups](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						Pass.GetTaskBuilder().DependsOn(CullTask);
						Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
						Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
						Pass.WriteBuffer(FeedbackGraph, ERHIBufferState::StorageReadWrite);

						return [this, Scene, MeshRangesGraph, FeedbackGraph, ViewIndex, Slot,
								   FeedbackGroups](const FRDGPassContext& Context)
						{
							IRHICommandList& List = Context.CommandList;
							const FRHIBufferHandle InstanceBuffer = Context.GetRHIBuffer(Scene);
							const FRHIBufferHandle RangeBuffer    = Context.GetRHIBuffer(MeshRangesGraph);
							const FRHIBufferHandle FeedbackBuffer = Context.GetRHIBuffer(FeedbackGraph);
							if (!InstanceBuffer.IsValid() || !RangeBuffer.IsValid()
								|| !FeedbackBuffer.IsValid() || !StreamingFeedbackPipeline.IsValid()
								|| FeedbackGroups == 0u)
							{
								return;
							}
							// Zero the request COUNT (not the ring): the kernel's `atomicAdd` starts from 0.
							List.BufferBarrier(FeedbackBuffer, ERHIBufferState::StorageReadWrite,
								ERHIBufferState::TransferDst);
							List.FillBuffer(FeedbackBuffer, 0u, sizeof(std::uint32_t), 0u);
							List.BufferBarrier(FeedbackBuffer, ERHIBufferState::TransferDst,
								ERHIBufferState::StorageReadWrite);

							List.BindComputePipeline(StreamingFeedbackPipeline);
							List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
							List.BindStorageBuffer(0, InstanceBuffer);
							List.BindStorageBuffer(1, RangeBuffer);
							List.BindStorageBuffer(2, FeedbackBuffer);
							List.Dispatch(FeedbackGroups, 1u, 1u);
						};
					});
			}
		}

		FGPUDrivenDrawPush DrawPush{};
		DrawPush.ViewProj  = View.ViewProj;
		DrawPush.LightDir  = FVec4{ View.LightDir.X, View.LightDir.Y, View.LightDir.Z, 0.0f };
		DrawPush.CameraPos = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z, 1.0f };

		// (`Extent` was derived ONCE above, together with the Wave-3 arming: every pass of this view -- the
		// cull, the software rasteriser, the depth bridge and the resolve -- sizes itself from that ONE value.)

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

		// ══ THE SINGLE-TRACK FRAME ORDER: depth prepass -> Draw hooks -> colour draw ═══════════════════
		//
		// The order is the one `docs/MAHO_M4_VSM_GPU_PIPELINE_EXECUTION_PLAN.md` §2 (M4-A) fixes for the
		// shadow page marking: the marker kernel walks `Desc.DepthTexture` -- THIS frame's `Scene3DDepth` --
		// through `InvViewProj` and marks one page per shaded pixel (`VirtualShadowMapPageMarking.usf:403-473`),
		// so the depth it reads has to be the image the opaque rasteriser is about to shade. Anything later
		// (the colour draw) is "the depth of the frame before", i.e. one frame stale. The three recordings
		// below therefore hold by CONSTRUCTION, not by luck:
		//
		//   1. the depth prepass -- position only, bucket 0 only, depth attachment only: this block,
		//      recorded for colour view 0 BEFORE anything shades the view;
		//   2. `RecordStageHooks(Draw)` -- `MeshFeature`'s `VirtualShadowMap` page marking reads (1);
		//   3. the colour draw (`AddDrawPass`, or the visibility-buffer resolve) -- shades the image (1) has
		//      already given an exact depth for.
		//
		// The prepass is the SAME primitive the CSM cascades already use (`PassType == PositionOnly`,
		// `bDepthOnly == true`, no colour attachment); what is new is only its PLACE in the frame. It is
		// recorded for the MAIN view alone (`ViewIndex == 0`), because page marking is a view-0 structure for
		// the same reason the HZB chain and the material bins are (`bViewClassify` above), and because a
		// depth-only view is by definition a CASTER, never the receiver whose depth gets marked.
		FTaskHandle DepthPrepassTask{};
		if (!View.bDepthOnly && ViewIndex == 0u)
		{
			// The cache key is the one the depth-only views use: `PositionOnly` compacts the layout to the
			// single position stream and compiles NO fragment stage, and the two variant bits below are this
			// view's own depth CONVENTION (`bStandardDepthCompare`) and depth bias. A prepass that compared
			// with a different operator (or with a different bias) than the colour draw would leave the
			// colour pass re-testing against a depth image it did not author.
			// The prepass axes: depth-only, ONE position stream, no Set 1, and this view own depth
			// convention / bias -- everything else defaults off, which is exactly what the depth pipeline
			// declared before this batch.
			FGpuDrivenDrawAxes PrepassAxes{};
			PrepassAxes.Pass            = EGpuDrivenDrawPassType::DepthOnly;
			PrepassAxes.DepthConvention = View.bStandardDepthCompare
				? EGpuDrivenDrawDepthType::Standard : EGpuDrivenDrawDepthType::ReverseZ;
			PrepassAxes.DepthBias       = View.bDepthBias ? EGpuDrivenDrawBiasType::On
														  : EGpuDrivenDrawBiasType::Off;
			const FGpuDrivenDrawResolution PrepassResolution = ResolveGpuDrivenDrawVariant(
				EGpuDrivenDrawShaderType::DepthOnlyVertex, PrepassAxes, ShaderPlatform);
			(void)EnsureDrawPipeline(PoolGeometry, ERHIFormat::Unknown, DepthFormat, PrepassAxes);
			// `FindDrawPipeline` is the AUTHORITY on whether the PSO really exists: `EnsureDrawPipeline`
			// also answers `false` for a factory that cannot serve this geometry, and the cache may already
			// hold the very PSO a CSM cascade compiled for this depth format.
			const FRHIPipelineHandle PrepassPipeline = FindDrawPipeline(ERHIFormat::Unknown, DepthFormat,
				PrepassAxes);
			if (PrepassPipeline.IsValid())
			{
				// `Color = {}` + `bDepthOnly = true`: ZERO colour attachments (the PSO was compiled with
				// `ColorFormat == Unknown`, and an attachment array of one against that is a validation
				// error). `AddDrawPass` already narrows a depth-only pass to the OPAQUE window, so a blended
				// surface can never occlude.
				//
				// `bClear` is the view's OWN clear contract, unchanged: a view that cleared its targets
				// upstream (`bClearTargets == false`, which is what the game's main view publishes) is
				// LOADED here, and a view that owns its clear has the depth cleared HERE -- at the frame's
				// first depth write, which is exactly why this pass has to precede every other depth
				// consumer.
				//
				// The colour pass below keeps its own `bClear` untouched on purpose. `AddDrawPass` carries
				// ONE `bClear` for BOTH attachments, so "clear the colour, load the depth" is not
				// expressible through it; the two options are (a) a colour pass that still clears the depth
				// it was handed -- the prepass's work is then redundant for a view that owns its own clear,
				// while the PICTURE is unchanged -- or (b) a colour pass that stops clearing, which would
				// leave the colour target holding the previous frame. (a) is the one that cannot change what
				// an existing view draws, and the game's main view (`bClearTargets == false`) never clears
				// here at all, so it never pays for the redundancy.
				DepthPrepassTask = AddDrawPass(RDG, FRDGTextureHandle{}, Depth, Scene, MeshRangesGraph,
					Commands, Count, CullTask, DrawPush, ViewBlock, Extent, View.bClearTargets,
					"GPUDriven.DepthPrepass", PrepassPipeline, FRHIPipelineHandle{}, FRHIPipelineHandle{},
					FRHIPipelineHandle{}, PoolGeometry, ActiveFactory, PrepassResolution, PassOptions);
			}
			else
			{
				// ONE warning per process, never one per frame: the failure lives in the PSO cache, so it
				// would otherwise repeat verbatim on every frame of the run.
				//
				// The degradation is bounded and is what the message says: the Draw hook then reads the
				// colour pass's depth image instead of a prepass image, so the VSM page marking can only
				// cover what that image already covers (near-field pages are the ones lost). NOTHING about
				// the colour pass changes -- a frame without a prepass draws exactly what it drew before.
				static bool bDepthPrepassLossWarned = false;
				if (!bDepthPrepassLossWarned)
				{
					bDepthPrepassLossWarned = true;
					MAHO_LOG_WARN("GPUDriven",
						"no prepass depth: the vertex factory '{}' could not provide a PositionOnly pipeline "
						"for this depth format, so VSM page marking degrades to the colour-pass depth and "
						"near-field pages are not marked (the colour draw is unchanged)",
						(ActiveFactory != nullptr) ? ActiveFactory->GetName() : std::string_view{});
				}
			}
		}
		// The colour work hangs off the prepass when it recorded: the prepass is the frame's FIRST depth
		// writer, so every pass that clears or re-tests that depth has to run AFTER it. Chaining the prepass
		// (which itself depends on the cull) keeps the original cull ordering transitively, so no consumer
		// loses a dependency it had before this pass existed.
		const FTaskHandle DrawDependency = DepthPrepassTask.IsValid() ? DepthPrepassTask : CullTask;

		// ---- Draw: the consumer's shading hook, between the prepass that produced this frame's depth and
		// the colour pass that shades it. It moved HERE from after the draw because `MeshFeature`'s VSM page
		// marking reads `Scene3DDepth`: it has to see the PREPASS image, and the colour pass below is the
		// first consumer that may load (or clear) that same image afterwards. ----
		RecordStageHooks(RDG, EGPUDrivenStageType::Draw, Payload);

		// -- The two-pass VISIBILITY BUFFER, or the single forward draw ------------------------
		FTaskHandle Draw1Task{};
		// Phase 2's second colour draw, when the occlusion chain recorded one: it is the LAST writer of
		// this view's `Color`, so the decal composite (below) must be ordered behind IT and not behind
		// `Draw1Task`. Empty whenever the chain stood down, and then `Draw1Task` really is the last writer.
		FTaskHandle Phase2Task{};
		if (bVisRecording)
		{
			// The visibility target was imported (and its descriptor built) BEFORE the cull, so the HW/SW split
			// could only arm itself against a target this frame really owns -- see the arming block above.
			if (VisGraph.IsValid())
			{
				static constexpr const char* KVisNames[KGPUDrivenMaxViews] = { "GPUDriven.VisBuffer.0",
					"GPUDriven.VisBuffer.1", "GPUDriven.VisBuffer.2", "GPUDriven.VisBuffer.3",
					"GPUDriven.VisBuffer.4", "GPUDriven.VisBuffer.5", "GPUDriven.VisBuffer.6",
					"GPUDriven.VisBuffer.7" };
				static constexpr const char* KResolveNames[KGPUDrivenMaxViews] = { "GPUDriven.VisResolve.0",
					"GPUDriven.VisResolve.1", "GPUDriven.VisResolve.2", "GPUDriven.VisResolve.3",
					"GPUDriven.VisResolve.4", "GPUDriven.VisResolve.5", "GPUDriven.VisResolve.6",
					"GPUDriven.VisResolve.7" };

				// Pass 1 CLEARS the visibility target and the depth when the view owns its clear; a scene that
				// cleared them upstream publishes `bClearTargets == false` and the `{0,0}` of the previous
				// frame would be wrong, so the clear is forced for the DATA attachment (it holds no history).
				const FTaskHandle VisTask = AddVisBufferPass(RDG, VisGraph, Depth, Scene, MeshRangesGraph,
					Commands, Count, DrawDependency, DrawPush, Extent, true, KVisNames[ViewIndex],
					VisBufferPipeline, PoolGeometry, ActiveFactory, BucketCapacity());

				// -- NM-10 / NM-16a: the SOFTWARE rasteriser and the DEPTH BRIDGE ---------------------
				//
				// Recorded BETWEEN the hardware pass and the resolve, in exactly the order the data flows:
				//   HW raster (writes depth + VisBuffer) -> SW raster (writes VisBuffer64)
				//   -> bridge (merges VisBuffer64 back into the SAME depth + VisBuffer) -> resolve.
				// The resolve therefore always reads a visibility buffer that already carries BOTH halves.
				Wave3.VisBuffer  = VisGraph;
				Wave3.Dependency = VisTask;
				const FTaskHandle SwTask = AddSwRasterPass(RDG, Wave3);
				if (SwTask.IsValid())
				{
					bSwRasterPassRecorded = true;
					Wave3.Dependency = SwTask;
				}
				const FTaskHandle EmitDepthTask = AddEmitDepthTargetsPass(RDG, Wave3);
				if (EmitDepthTask.IsValid())
				{
					bEmitDepthRecorded = true;
					Wave3.Dependency   = EmitDepthTask;
				}

				// -- NM-16b/c: the MATERIAL TILE CLASSIFIER ------------------------------------------
				//
				// It walks the FINAL visibility buffer (both raster paths merged), so a bin count and a tile
				// bin list describe the pixels the resolve is about to shade. It runs beside the resolve:
				// neither writes what the other reads.
				const FTaskHandle ClassifyTask = AddMaterialClassifyPass(RDG, Wave3);
				if (ClassifyTask.IsValid())
				{
					bMaterialBinsPending = true;
					MaterialBinEpoch     = (RHI != nullptr) ? (RHI->GetCurrentFrameEpoch() + 1u) : 0u;
					MaterialBinSlot      = Slot;
				}

				// Pass 2's block: the camera matrices + the INLINE material table. The four vertex/index
				// streams ride the four Set 0 storage slots instead (see `FGPUDrivenVisResolveView`), which is
				// what keeps this pass inside the engine's fixed descriptor ABI.
				FGPUDrivenVisResolveView ResolveView{};
				ResolveView.ViewProj  = View.ViewProj;
				ResolveView.LightDir  = FVec4{ View.LightDir.X, View.LightDir.Y, View.LightDir.Z, 0.0f };
				ResolveView.CameraPos = FVec4{ View.CameraPos.X, View.CameraPos.Y, View.CameraPos.Z, 1.0f };
				// `Reserved.x` is the resolve's `bLinearOutput` switch: the pass shades each visible pixel
				// ONCE, so it has to agree with the forward path about which transfer function the caller
				// wants (a double-gamma here is exactly the same grey-film bug, one pass later).
				ResolveView.Reserved   = FVec4{ View.bLinearOutput ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
				ResolveView.ScreenSize = FVec4{ static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height),
					(Extent.Width > 0u) ? 1.0f / static_cast<float>(Extent.Width) : 0.0f,
					(Extent.Height > 0u) ? 1.0f / static_cast<float>(Extent.Height) : 0.0f };
				const std::size_t ResolveMaterials = (std::min)(MaterialRecords.size(),
					static_cast<std::size_t>(KVisResolveMaterialCapacity));
				ResolveView.MaterialParams = FVec4{ static_cast<float>(ResolveMaterials), 0.0f, 0.0f, 0.0f };
				// NM-16a: the resolve validates a visibility word against the REAL counters instead of the
				// hard-coded 4096 it used to compare `RangeId` against. `x` = instances, `z` = ranges.
				ResolveView.Params = FVec4{ static_cast<float>(InstanceTable.size()), 0.0f,
					static_cast<float>(Ranges.size()), 0.0f };
				LastResolveRangeCounts[ViewIndex] = static_cast<std::uint32_t>(Ranges.size());
				for (std::size_t Material = 0; Material < ResolveMaterials; ++Material)
				{
					const FGPUDrivenMaterialGpu& Source = MaterialRecords[Material];
					FGPUDrivenVisMaterial&       Target = ResolveView.Materials[Material];
					Target.BaseColor = Source.BaseColor;
					Target.Emissive  = Source.Emissive;
					Target.Roughness = Source.Roughness;
					Target.Metalness = Source.Metalness;
					Target.AlbedoSlot = Source.AlbedoSlot;
					Target.NormalSlot = Source.NormalSlot;
					Target.OrmSlot    = Source.OrmSlot;
					Target.Flags      = Source.Flags;
					// 3A-3 / F3: the emissive bindless slot travels with the record, or the resolve would
					// shade the imported level without its lamps while the forward path lit them.
					Target.EmissiveExtra = Source.EmissiveExtra;
					// 3A-2: the resolve block must carry the SAME shading-model surface as the forward
					// SSBO, or a visibility-buffer frame would shade every material as `DefaultLit` while
					// the forward path coloured it correctly -- two tracks, two pictures.
					Target.ShadingModel        = Source.ShadingModel;
					Target.BlendMode           = Source.BlendMode;
					Target.ShadowTintAndDirect = Source.ShadowTintAndDirect;
					Target.SurfaceExtra        = Source.SurfaceExtra;
					// Wave 2 / E3: the aux tail (the toon ramp LUT's bindless slot + the packed generic-slot
					// bindings). Without it a `StylizedToon` surface would band analytically on the
					// visibility-buffer track while the forward track sampled its ramp -- two tracks, two
					// pictures, which is exactly the class of defect this copy exists to prevent.
					Target.AuxExtra            = Source.AuxExtra;
				}

				Draw1Task = AddVisResolvePass(RDG, VisGraph, Color, Scene, Wave3.Dependency, ResolveView,
					Extent, Slot, ViewIndex, View.bClearTargets, KResolveNames[ViewIndex], VisResolvePipeline);

				// -- The OPTIONAL Thin Normal + Roughness auxiliary target --------------------------
				//
				// `FRHIGraphicsPipelineDesc` carries exactly ONE `ColorFormat`, so an MRT resolve is not
				// expressible through this RHI; the documented alternative is this lightweight full-screen
				// pass AFTER the colour resolve, which is why it depends on `Draw1Task` (it shares the resolve's
				// uniform block, and that block is uploaded by the resolve's own body).
				if (View.ThinNormalRoughnessTarget.IsValid() && ViewIndex < KGPUDrivenMaxViews)
				{
					FRHITextureDesc ThinDesc{};
					ThinDesc.Width     = Extent.Width;
					ThinDesc.Height    = Extent.Height;
					ThinDesc.MipLevels = 1;
					ThinDesc.Format    = View.ThinNormalRoughnessFormat;
					ThinDesc.Usage     = ERHITextureUsage::ColorAttachment
						| ERHITextureUsage::Sampled;
					const FRDGTextureHandle ThinGraph = RDG.ImportExternalTexture(
						"GPUDriven.ThinNormalRoughness", View.ThinNormalRoughnessTarget, ThinDesc,
						ERHITextureState::Undefined);
					if (ThinGraph.IsValid())
					{
						Wave3.Dependency = Draw1Task;
						Wave3.VisBuffer  = VisGraph;
						const FTaskHandle ThinTask = AddThinNormalRoughnessPass(RDG, Wave3, ThinGraph,
							ResolveView);
						bThinNormalRecorded = ThinTask.IsValid();
					}
				}
				Wave3.Dependency = VisTask;
				Wave3.VisBuffer  = {};
			}
			else
			{
				// The import failed: draw the view with the forward path instead of leaving it black.
				Draw1Task = AddDrawPass(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count, DrawDependency,
					DrawPush, ViewBlock, Extent, View.bClearTargets, KDrawNames[ViewIndex], DrawPipeline,
					BlendPipeline, AdditivePipeline, PremultipliedPipeline, PoolGeometry, ActiveFactory,
					DrawResolution, PassOptions,
					bViewShadowed ? View.ShadowAtlas : FRHITextureHandle{},
					bViewShadowed ? ViewShadowBlock : FRHIBufferHandle{}, ViewEnvironmentBlock,
					ViewLocalLights, ShadowAtlasGraph, ViewLightGrid, ViewGiBinding, ViewVsmBinding, NanoTask,
					ViewVoxelSdfBinding);
			}
		}
		else
		{
			Draw1Task = AddDrawPass(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count, DrawDependency,
				DrawPush, ViewBlock, Extent, View.bClearTargets, KDrawNames[ViewIndex], DrawPipeline,
				BlendPipeline, AdditivePipeline, PremultipliedPipeline, PoolGeometry, ActiveFactory,
				DrawResolution, PassOptions,
				bViewShadowed ? View.ShadowAtlas : FRHITextureHandle{},
				bViewShadowed ? ViewShadowBlock : FRHIBufferHandle{}, ViewEnvironmentBlock,
				ViewLocalLights, ShadowAtlasGraph, ViewLightGrid, ViewGiBinding, ViewVsmBinding, NanoTask,
					ViewVoxelSdfBinding);
		}

		// A depth-only view has no colour attachment, so the two-phase colour loop (depth -> HZB -> Phase-2
		// recovery -> second colour draw) does not apply to it at all. The visibility-buffer mode owns no
		// deferred set either: Pass 2 shades the FINAL depth, so there is nothing left to recover.
		if (!bVisRecording && ViewIndex == 0u && !bOccluderExplicit && !View.bDepthOnly)
		{
			// The handle is the LAST pass that will write `Color` for this view (the Phase-2 second
			// draw), or invalid when the chain did not record. It is kept because the DECAL composite
			// has to be ordered behind it -- see where `DecalDrawTask` is published below.
			Phase2Task = AddOcclusionChainAndPhase2(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count,
				Draw1Task, PreviousHzbGraph, DrawPush, Extent, ViewBlock, ViewIndex, Slot, ChainParity,
				bViewChainReady, KDraw2Names[ViewIndex], DrawPipeline, BlendPipeline, AdditivePipeline,
				PremultipliedPipeline, PoolGeometry,
				ActiveFactory, DrawResolution, PassOptions,
				bViewShadowed ? View.ShadowAtlas : FRHITextureHandle{},
				bViewShadowed ? ViewShadowBlock : FRHIBufferHandle{}, ViewEnvironmentBlock,
				ViewLocalLights, ShadowAtlasGraph, ViewLightGrid, ViewGiBinding, ViewVsmBinding,
				ViewVoxelSdfBinding);
		}

		// 鈹€鈹€ W2B.4f: hand the DECAL pass this view's targets 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
		//
		// The decal pass is recorded AFTER the loop (it composites onto what the LAST colour view wrote), so
		// the loop has to publish the graph handles it imported. Only view 0's LINEAR-HDR colour pass
		// qualifies: a legacy `[0,1]`-encoded view has no HDR radiance to composite a decal into, and a
		// depth-only view owns no colour attachment at all.
		if (ViewIndex == 0u && !View.bDepthOnly && View.bLinearOutput)
		{
			bDecalViewValid       = true;
			DecalColorGraph       = Color;
			DecalDepthGraph       = Depth;
			DecalExtent           = Extent;
			DecalViewProj         = View.ViewProj;
			DecalEnvBlock         = ViewEnvironmentBlock;
			// W3-R3: the same ring-slot light TABLE the opaque draw shades with, so a decal painted on a floor
			// under a ceiling lamp is lit by that lamp instead of by the sun + hemisphere alone.
			DecalLocalLights      = ViewLocalLights;
			DecalShadowBlock      = bViewShadowed ? ViewShadowBlock : FRHIBufferHandle{};
			DecalShadowAtlas      = bViewShadowed ? View.ShadowAtlas : FRHITextureHandle{};
			DecalShadowAtlasGraph = bViewShadowed ? ShadowAtlasGraph : FRDGTextureHandle{};
			// THE DEPENDENCY IS THE LAST COLOUR WRITER, not the first one. Both the Phase-2 second draw and
			// this pass claim `Color` as a writer, and the RDG's claim tracking orders read-after-write and
			// write-after-read; two WRITERS are not ordered by a claim, they are ordered by the dependency
			// the caller states. Handing the composite `Draw1Task` alone left it free to run BEFORE the
			// Phase-2 draw appended the recovered instances, which then painted over it -- "the decals were
			// recorded, the pass was not skipped, and the frame still shows no marking".
			DecalDrawTask         = Phase2Task.IsValid() ? Phase2Task : Draw1Task;
		}
	}

	// 鈹€鈹€ W2B.4f: `GPUDriven.DeferredDecals` -- after the opaque geometry, before post-process 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// The pass writes the SAME colour resource the draw wrote, so the frame graph serialises the two
	// writers and orders every post-process READER behind this pass: the decals are in the HDR image before
	// the tone mapper ever sees it, with no manual dependency to maintain. A frame with no decals records
	// nothing at all (the call returns an invalid handle without touching the graph).
	{
		const FTaskHandle DecalTask = AddDecalPass(RDG, DecalDrawTask);
		if (!DecalTask.IsValid())
		{
			// Either there was nothing to draw or the pass could not be armed this frame; the captured view
			// state must not leak into the next frame's decision.
			DecalDrawTask = {};
		}
	}

	// -- Stage 3: the clustered light grid was recorded BEFORE the views (see above) -----------------
	//
	// (Nothing to do here: the grid has to be final before the first view's opaque shading looks a light up.)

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

FTaskHandle FGPUDrivenModule::AddOcclusionChainAndPhase2(IRDGBuilder& RDG, FRDGTextureHandle Color,
	FRDGTextureHandle Depth, FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph,
	FRDGBufferHandle Commands, FRDGBufferHandle Count, FTaskHandle Draw1Task,
	FRDGTextureHandle PreviousHzbGraph, const FGPUDrivenDrawPush& DrawPush,
	FRHIExtent2D Extent, const FGPUDrivenCullView& ViewBlock, std::uint32_t ViewIndex,
	std::size_t Slot, std::size_t ChainParity, bool bChainReady, std::string_view SecondDrawName,
	FRHIPipelineHandle Pipeline, FRHIPipelineHandle BlendPipeline,
	FRHIPipelineHandle AdditivePipeline, FRHIPipelineHandle PremultipliedPipeline,
	const FMeshGeometry& Geometry,
	const IVertexFactory* Factory, const FGpuDrivenDrawResolution& Variant,
	const FGPUDrivenPassOptions& Options, FRHITextureHandle ShadowAtlas,
	FRHIBufferHandle ShadowBlock, FRHIBufferHandle EnvironmentBlock, FRHIBufferHandle LocalLights,
	FRDGTextureHandle ShadowAtlasGraph, FRHIBufferHandle LightGrid,
	const FGPUDrivenSurfaceCacheGiBinding& Gi, const FGPUDrivenVirtualShadowMapBinding& Vsm,
	const FGPUDrivenVoxelSdfBinding& VoxelSdf)
{
	const std::uint32_t MipCount = (std::min)(HzbPyramidMipLevels,
		static_cast<std::uint32_t>(KMaxHzbLevels));
	if (!bChainReady || ViewIndex != 0u || MipCount == 0u || !HzbPyramid[ChainParity].IsValid()
		|| RHI == nullptr || !DepthToColorPipeline.IsValid() || !HzbPipeline.IsValid()
		|| !Phase2Pipeline.IsValid() || !PreviousHzbGraph.IsValid())
	{
		return {};
	}

	const std::uint32_t ExtentW = Extent.Width;
	const std::uint32_t ExtentH = Extent.Height;
	if (ExtentW == 0u || ExtentH == 0u)
	{
		return {};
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
		return {};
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
				List.PushComputeConstants(DepthToColorPipeline, 0, Detail::KDepthToColorPushBlockBytes,
					Params);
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
					List.PushComputeConstants(HzbPipeline, 0, Detail::KHzbPushBlockBytes, LevelParams);
					List.Dispatch((DstW + 7u) / 8u, (DstH + 7u) / 8u, 1u);
				}
			};
		});
	if (!HzbBuildTask.IsValid())
	{
		return {};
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
		return {};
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

				// NM-12: Phase 2 APPENDS to the same per-bucket counters, so the mirror is refreshed here -
				// after the last writer of the frame --and the CPU's drain therefore reports the FINAL totals
				// (recovered instances included) instead of Phase 1's partial ones.
				RecordCountDrain(List, ViewIndex, Slot, CountBuffer);
			};
		});

	const FTaskHandle SecondDrawTask = AddDrawPass(RDG, Color, Depth, Scene, MeshRangesGraph, Commands, Count, Phase2Task, DrawPush,
		ViewBlock, Extent, false, SecondDrawName, Pipeline, BlendPipeline, AdditivePipeline,
		PremultipliedPipeline, Geometry, Factory, Variant, Options,
		ShadowAtlas, ShadowBlock, EnvironmentBlock, LocalLights, ShadowAtlasGraph, LightGrid, Gi, Vsm,
		FTaskHandle{}, VoxelSdf);
	return SecondDrawTask;
}


// =================================================
// P3.5a --the VISIBILITY BUFFER: Pass 1 rasterizes two integers, Pass 2 shades each pixel ONCE.
// =================================================
//
// The two passes are the whole point of the "Nanite terminal form", and each one is a SEPARATE PSO so the
// cost model is visible in the code: Pass 1 owns a depth attachment and a `PositionOnly` 8 B vertex stream
// and writes NO material / texture / light; Pass 2 owns no vertex buffer at all, reads the `R32G32_UInt`
// target with `texelFetch`, and reaches SEVEN pool buffers through buffer-device-address pointers in its
// uniform block (so it consumes ZERO of the four Set 0 storage-buffer slots).

bool FGPUDrivenModule::IsVisibilityBufferSupported() const noexcept
{
	// BDA is NOT required: the resolve consumes its data through the four Set 0 storage slots (see
	// `KVisResolveMaterialCapacity` for the one closed bound it adds). What the mode does need is a real
	// indirect draw path and the bindless albedo table the resolve samples.
	if (!bResourcesReady || !bIndirectSupported || RHI == nullptr || Render == nullptr || !bBindlessMaterials)
	{
		return false;
	}
	std::size_t LiveMaterials = 0;
	for (const bool bLive : MaterialLive)
	{
		LiveMaterials += bLive ? 1u : 0u;
	}
	return LiveMaterials <= KVisResolveMaterialCapacity;
}

bool FGPUDrivenModule::EnsureVisibilityTargets(std::uint32_t Width, std::uint32_t Height,
	std::uint32_t ViewIndex)
{
	if (RHI == nullptr || Width == 0u || Height == 0u || ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	FRHITextureHandle& Texture = VisBufferTextures[ViewIndex];
	if (Texture.IsValid() && VisBufferWidths[ViewIndex] == Width
		&& VisBufferHeights[ViewIndex] == Height)
	{
		return true;
	}
	if (Texture.IsValid())
	{
		// W0-1 / NM-16a: the resize happens at a frame boundary, but the PREVIOUS frames may still be
		// sampling this image on the GPU, so the retirement goes through the epoch-gated queue instead of an
		// inline `DestroyTexture` (which is only safe after a `WaitIdle` this path must not perform).
		if (RHI != nullptr && RHI->IsInitialized())
		{
			DeferredDestroy.EnqueueTexture(Texture, RHI->GetCurrentFrameEpoch(), *RHI);
		}
		else if (RHI != nullptr)
		{
			RHI->DestroyTexture(Texture);
		}
	}
	Texture = {};

	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = 1;
	Desc.Format    = ERHIFormat::R32G32_UInt;
	// `Storage` is not used by the two passes today, but the usage bit is what lets a CONSUMER (a deferred /
	// VT shading pass) bind it as a storage image without the plugin having to re-create it.
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::Storage;
	Desc.DebugName = "GPUDriven.VisBuffer";
	Texture        = RHI->CreateTexture(Desc);
	if (!Texture.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "visibility buffer creation failed ({}x{})", Width, Height);
		return false;
	}
	VisBufferWidths[ViewIndex]  = Width;
	VisBufferHeights[ViewIndex] = Height;
	return true;
}

FRHIPipelineHandle FGPUDrivenModule::FindVisBufferPipeline(ERHIFormat DepthFormat) const noexcept
{
	for (const FVisBufferPipelineEntry& Entry : VisBufferPipelines)
	{
		if (Entry.DepthFormat == DepthFormat)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

bool FGPUDrivenModule::EnsureVisBufferPipeline(ERHIFormat DepthFormat)
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	for (const FVisBufferPipelineEntry& Entry : VisBufferPipelines)
	{
		if (Entry.DepthFormat == DepthFormat)
		{
			return Entry.Pipeline.IsValid();
		}
	}
	const IVertexFactory* const Factory = GetActiveVertexFactory();
	(void)Factory; // the visibility pass does its own software vertex pull: no vertex input at all
	const FMeshGeometry Geometry = BuildPoolGeometry();
	(void)Geometry;

	FVisBufferPipelineEntry Entry{};
	Entry.DepthFormat = DepthFormat;
	if (!CompileGpuDrivenStage(Detail::BuildVisBufferVertexShaderSource(),
			EShaderStageType::Vertex, "GPUDriven.VisBufferVertex", VisBufferVertexSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the visibility-buffer vertex stage failed to compile");
		return false;
	}
	if (!CompileGpuDrivenStage(Detail::BuildVisBufferFragmentShaderSource(),
			EShaderStageType::Fragment, "GPUDriven.VisBufferFragment", VisBufferFragmentSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the visibility-buffer fragment stage failed to compile");
		return false;
	}

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv       = std::span<const std::uint32_t>(VisBufferVertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(VisBufferFragmentSpirv);
	// NO vertex bindings and NO attributes: the pass draws an IDENTITY index buffer and pulls every vertex
	// from the SSBOs, which is what lets it derive the primitive id without `gl_PrimitiveID`.
	Desc.ColorFormat       = ERHIFormat::R32G32_UInt;
	Desc.DepthFormat       = DepthFormat;
	Desc.PushConstantBytes = KDrawPushBytes;
	Desc.StorageBufferBindingCount = 4; // 12 = instances, 13 = ranges, 14 = indices, 15 = the vertex stream
	Desc.bDepthTest        = true;
	Desc.bDepthWrite       = true;
	// Reverse-Z: near == 1.0, far == 0.0, so the closer fragment (greater depth) wins. `GreaterOrEqual`,
	// NOT `Greater`: this pass writes the SAME `Scene3DDepth` the frame's `GPUDriven.DepthPrepass` already
	// filled with the identical `pc.uViewProj * (Inst.Model * vec4(Local, 1.0))`, so a strict `>` tested
	// every one of its own fragments against a depth it authored itself and rejected all of them (the
	// visibility buffer came out empty). The `GreaterOrEqual` contract is the forward colour pass's own
	// (`ComputeGpuDrivenDrawPipelineState`, UE `CF_DepthNearOrEqual`) -- one convention per depth image.
	Desc.DepthCompareOp    = ERHICompareOp::GreaterOrEqual;
	Desc.CullMode          = ERHICullMode::None;
	Desc.DebugName         = "GPUDriven.VisBuffer";
	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the visibility-buffer pipeline could not be created");
		return false;
	}
	Entry.Pipeline = Created;
	VisBufferPipelines.push_back(Entry);
	return true;
}

FRHIPipelineHandle FGPUDrivenModule::FindVisResolvePipeline(ERHIFormat ColorFormat) const noexcept
{
	for (const FVisResolvePipelineEntry& Entry : VisResolvePipelines)
	{
		if (Entry.ColorFormat == ColorFormat)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

bool FGPUDrivenModule::EnsureVisResolvePipeline(ERHIFormat ColorFormat)
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	for (const FVisResolvePipelineEntry& Entry : VisResolvePipelines)
	{
		if (Entry.ColorFormat == ColorFormat)
		{
			return Entry.Pipeline.IsValid();
		}
	}
	if (!bBindlessMaterials)
	{
		return false; // the resolve shades through the Set 1 bindless albedo table
	}

	// The stage is assembled from its header + its body with the GENERATED `ResolveView` block
	// (`Shaders/Blocks/ResolveView.block`, 3 744 B = 160 B of view rows + 32 x 112 B inline material records)
	// spliced at the marker the body leaves exactly where it used to declare the block and `struct
	// Material` by hand. Slot 0 is the ONE `FGPUDrivenVisResolveView` upload per view per frame; the
	// auxiliary thin-normal pass binds the very same bytes.
	const std::string FragmentSource = Detail::BuildVisResolveFragmentSource();
	if (!CompileGpuDrivenStage(Detail::BuildVisResolveVertexShaderSource(),
			EShaderStageType::Vertex, "GPUDriven.VisResolveVertex", VisResolveVertexSpirv)
		|| !CompileGpuDrivenStage(FragmentSource, EShaderStageType::Fragment,
			"GPUDriven.VisResolveFragment", VisResolveFragmentSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the visibility RESOLVE stages failed to compile (BDA / int64 / "
									"descriptor indexing)");
		return false;
	}

	FVisResolvePipelineEntry Entry{};
	Entry.ColorFormat = ColorFormat;
	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv       = std::span<const std::uint32_t>(VisResolveVertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(VisResolveFragmentSpirv);
	// NO vertex bindings and NO attributes: the pass issues `Draw(3, 1, 0, 0)`.
	Desc.ColorFormat       = ColorFormat;
	Desc.DepthFormat       = ERHIFormat::Unknown;
	Desc.PushConstantBytes = 0;
	Desc.UniformBindingCount        = 1; // binding 0 = FGPUDrivenVisResolveView (matrices + inline materials)
	Desc.SampledTextureBindingCount = 1; // binding 4 = the `usampler2D` visibility buffer
	Desc.StorageBufferBindingCount  = 4; // 12 = instances, 13 = ranges, 14 = indices, 15 = vertices
	Desc.bUseBindlessSet1  = true;
	Desc.bDepthTest        = false;
	Desc.bDepthWrite       = false;
	Desc.CullMode          = ERHICullMode::None;
	Desc.DebugName         = "GPUDriven.VisResolve";
	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the visibility RESOLVE pipeline could not be created");
		return false;
	}
	Entry.Pipeline = Created;
	VisResolvePipelines.push_back(Entry);
	return true;
}

FTaskHandle FGPUDrivenModule::AddVisBufferPass(IRDGBuilder& RDG, FRDGTextureHandle VisTexture,
	FRDGTextureHandle Depth, FRDGBufferHandle Scene, FRDGBufferHandle MeshRangesGraph,
	FRDGBufferHandle Commands, FRDGBufferHandle Count, FTaskHandle Dependency,
	const FGPUDrivenDrawPush& DrawPush, FRHIExtent2D Extent, bool bClear, std::string_view Name,
	FRHIPipelineHandle Pipeline, const FMeshGeometry& Geometry, const IVertexFactory* Factory,
	std::uint32_t BucketCapacity)
{
	const IVertexFactory* const FactoryPtr = Factory;
	return RDG.AddPass(Name,
		[this, VisTexture, Depth, Scene, MeshRangesGraph, Commands, Count, Dependency, DrawPush, Extent,
			bClear, Pipeline, Geometry, FactoryPtr, BucketCapacity](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadBuffer(Commands, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Count, ERHIBufferState::IndirectRead);
			Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(MeshRangesGraph, ERHIBufferState::ShaderRead);
			Pass.WriteTexture(VisTexture, ERHITextureState::ColorAttachment);
			Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

			return [this, VisTexture, Depth, Scene, MeshRangesGraph, Commands, Count, DrawPush, Extent,
					   bClear, Pipeline, Geometry, FactoryPtr, BucketCapacity](const FRDGPassContext& Context)
			{
				IRHICommandList& List = Context.CommandList;
				const FRHIBufferHandle InstanceBuffer = Context.GetRHIBuffer(Scene);
				const FRHIBufferHandle CommandBuffer  = Context.GetRHIBuffer(Commands);
				const FRHIBufferHandle CountBuffer    = Context.GetRHIBuffer(Count);
				const FRHIBufferHandle RangeBuffer    = Context.GetRHIBuffer(MeshRangesGraph);
				if (!InstanceBuffer.IsValid() || !CommandBuffer.IsValid() || !CountBuffer.IsValid()
					|| !RangeBuffer.IsValid() || !IndexBuffer.IsValid() || !VisVertexBuffer.IsValid()
					|| !IdentityIndexBuffer.IsValid() || !Pipeline.IsValid() || FactoryPtr == nullptr
					|| !bIndirectSupported)
				{
					return;
				}

				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture  = Context.GetRHITexture(VisTexture);
				ColorAttachment.LoadOp   = bClear ? ERHILoadOp::Clear : ERHILoadOp::Load;
				ColorAttachment.StoreOp  = ERHIStoreOp::Store;
				// An INTEGER attachment is cleared with `uint32` words: `{0, 0}` is the documented "no
				// geometry" encoding the resolve pass tests before shading.
				ColorAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 0.0f };

				FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture    = Context.GetRHITexture(Depth);
				DepthAttachment.LoadOp     = bClear ? ERHILoadOp::Clear : ERHILoadOp::Load;
				DepthAttachment.StoreOp    = ERHIStoreOp::Store;
				// Reverse-Z: clear to the FAR plane (0.0); the pipeline compares with `Greater`.
				DepthAttachment.ClearDepth = 0.0f;

				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = &DepthAttachment;
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				List.SetScissor(0, 0, Extent.Width, Extent.Height);

				List.BindPipeline(Pipeline);
				List.BindStorageBuffer(0, InstanceBuffer);
				List.BindStorageBuffer(1, RangeBuffer);
				List.BindStorageBuffer(2, IndexBuffer);
				List.BindStorageBuffer(3, VisVertexBuffer);
				// The IDENTITY index buffer: `identity[i] == i`, so the vertex stage's `gl_VertexIndex` is
				// `VertexBase + FirstIndex + corner` and the triangle index falls out with one subtraction
				// (see `KVisBufferVertexShader`). The REAL indices are read through slot 14.
				List.BindIndexBuffer(IdentityIndexBuffer, 0, true);
				List.PushConstants(Pipeline, 0, KDrawPushBytes, &DrawPush);
				constexpr std::uint32_t KBucketStride =
					static_cast<std::uint32_t>(sizeof(FRHIDrawIndexedIndirectCommand));
				// NM-12: the same effective capacity the cull published (see `AddDrawPass`).
				const std::uint32_t WindowCapacity = (std::max)(1u, BucketCapacity);
				const std::uint64_t BucketWindowBytes =
					static_cast<std::uint64_t>(WindowCapacity) * KBucketStride;
				for (std::uint32_t Bucket = 0; Bucket < KGPUDrivenBucketCount; ++Bucket)
				{
					List.DrawIndexedIndirectCount(CommandBuffer, BucketWindowBytes * Bucket, CountBuffer,
						static_cast<std::uint64_t>(sizeof(std::uint32_t)) * Bucket, WindowCapacity,
						KBucketStride);
				}
				List.EndRendering();
			};
		});
}

FTaskHandle FGPUDrivenModule::AddVisResolvePass(IRDGBuilder& RDG, FRDGTextureHandle VisTexture,
	FRDGTextureHandle Color, FRDGBufferHandle Scene, FTaskHandle Dependency,
	const FGPUDrivenVisResolveView& ResolveView, FRHIExtent2D Extent, std::size_t Slot,
	std::uint32_t ViewIndex, bool bClear, std::string_view Name, FRHIPipelineHandle Pipeline)
{
	return RDG.AddPass(Name,
		[this, VisTexture, Color, Scene, Dependency, ResolveView, Extent, Slot, ViewIndex, bClear,
			Pipeline](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadTexture(VisTexture, ERHITextureState::ShaderRead);
			Pass.ReadBuffer(Scene, ERHIBufferState::ShaderRead);
			Pass.WriteTexture(Color, ERHITextureState::ColorAttachment);

			return [this, VisTexture, Color, Scene, ResolveView, Extent, Slot, ViewIndex, bClear,
					   Pipeline](const FRDGPassContext& Context)
			{
				IRHICommandList& List = Context.CommandList;
				const FRHITextureHandle VisRhi = Context.GetRHITexture(VisTexture);
				const FRHITextureHandle ColorRhi = Context.GetRHITexture(Color);
				const FRHIBufferHandle  SceneBuffer = Context.GetRHIBuffer(Scene);
				if (!VisRhi.IsValid() || !ColorRhi.IsValid() || !SceneBuffer.IsValid()
					|| !Pipeline.IsValid() || !VisResolveBuffers[ViewIndex][Slot].IsValid()
					|| !MeshRangeBuffer.IsValid() || !IndexBuffer.IsValid() || !VisVertexBuffer.IsValid())
				{
					return;
				}

				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture  = ColorRhi;
				ColorAttachment.LoadOp   = bClear ? ERHILoadOp::Clear : ERHILoadOp::Load;
				ColorAttachment.StoreOp  = ERHIStoreOp::Store;
				ColorAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

				FRHIRenderingInfo Info{};
				Info.RenderArea       = Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = nullptr; // the resolve owns no depth attachment at all
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				List.SetScissor(0, 0, Extent.Width, Extent.Height);

				// The block is persistently mapped, so this is a memcpy + flush: no staging, no wait.
				if (RHI != nullptr)
				{
					(void)RHI->UploadBuffer(VisResolveBuffers[ViewIndex][Slot],
						std::as_bytes(std::span<const FGPUDrivenVisResolveView>(&ResolveView, 1)));
				}
				List.BindPipeline(Pipeline);
				List.BindUniformBuffer(0, VisResolveBuffers[ViewIndex][Slot]);
				List.BindSampledTexture(0, VisRhi, ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, SceneBuffer);
				List.BindStorageBuffer(1, MeshRangeBuffer);
				List.BindStorageBuffer(2, IndexBuffer);
				List.BindStorageBuffer(3, VisVertexBuffer);
				List.Draw(3u, 1u, 0u, 0u);
				List.EndRendering();
			};
		});
}

// =================================================
// P3.5b --the VIRTUAL-GEOMETRY PAGE POOL: Root Page resident, GPU feedback, budgeted LRU streaming.
// =================================================

bool FGPUDrivenModule::EnsureVisibilityStreams()
{
	if (RHI == nullptr || VertexCapacity == 0u || IndexCapacity == 0u)
	{
		return false;
	}

	// The COMBINED 16 B vertex stream (position + normal + UV0) the resolve reads as ONE storage buffer.
	if (!VisVertexBuffer.IsValid() || VisVertexCapacity < VertexCapacity)
	{
		if (VisVertexBuffer.IsValid())
		{
			RHI->DestroyBuffer(VisVertexBuffer);
			VisVertexBuffer = {};
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(VertexCapacity) * KVisVertexBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.VisVertices";
		VisVertexBuffer   = RHI->CreateBuffer(Desc);
		VisVertexCapacity = static_cast<std::uint32_t>(VertexCapacity);
		if (!VisVertexBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the combined visibility vertex stream could not be created");
			return false;
		}
		// A full fill is only ever needed at (re)creation: the window uploads below keep it in sync.
		std::vector<FGPUDrivenVisVertex> Packed(VertexCapacity);
		for (std::size_t Index = 0; Index < VertexCapacity; ++Index)
		{
			Packed[Index].Position = Index < PoolPositions.size() ? PoolPositions[Index]
																  : FGPUDrivenQuantizedPosition{};
			Packed[Index].Normal   = Index < PoolNormals.size() ? PoolNormals[Index]
																: FGPUDrivenQuantizedNormal{};
			Packed[Index].UV0      = Index < PoolUV0.size() ? PoolUV0[Index] : 0u;
		}
		if (!RHI->UploadBuffer(VisVertexBuffer,
				std::as_bytes(std::span<const FGPUDrivenVisVertex>(Packed.data(), Packed.size()))))
		{
			MAHO_LOG_ERROR("GPUDriven", "the combined visibility vertex stream upload failed");
			return false;
		}
	}

	// The IDENTITY index buffer the visibility pass draws with: `identity[i] == i`.
	if (!IdentityIndexBuffer.IsValid() || IdentityIndexCapacity < IndexCapacity)
	{
		if (IdentityIndexBuffer.IsValid())
		{
			RHI->DestroyBuffer(IdentityIndexBuffer);
			IdentityIndexBuffer = {};
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = static_cast<std::uint64_t>(IndexCapacity) * sizeof(std::uint32_t);
		Desc.Usage     = ERHIBufferUsage::Index | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.IdentityIndices";
		IdentityIndexBuffer   = RHI->CreateBuffer(Desc);
		IdentityIndexCapacity = static_cast<std::uint32_t>(IndexCapacity);
		if (!IdentityIndexBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the identity index buffer could not be created");
			return false;
		}
		std::vector<std::uint32_t> Identity(IndexCapacity);
		for (std::size_t Index = 0; Index < IndexCapacity; ++Index)
		{
			Identity[Index] = static_cast<std::uint32_t>(Index);
		}
		if (!RHI->UploadBuffer(IdentityIndexBuffer,
				std::as_bytes(std::span<const std::uint32_t>(Identity.data(), Identity.size()))))
		{
			MAHO_LOG_ERROR("GPUDriven", "the identity index buffer upload failed");
			return false;
		}
	}
	return true;
}

void FGPUDrivenModule::SetGeometryPoolBudgetBytes(std::uint64_t MaxBytes)
{
	StreamingPoolBudgetBytes = MaxBytes;
	StreamingStats.PoolBudgetBytes = MaxBytes;
}

bool FGPUDrivenModule::HasStreamingWork() const noexcept
{
	for (const FStreamingAsset& Asset : StreamingAssets)
	{
		if (Asset.bLive)
		{
			return true;
		}
	}
	return false;
}

void FGPUDrivenModule::RefreshStreamingStats() noexcept
{
	StreamingStats.ResidentPages   = 0;
	StreamingStats.TotalPages      = 0;
	StreamingStats.PoolUsedBytes   = 0;
	StreamingStats.PoolBudgetBytes = StreamingPoolBudgetBytes;
	for (const FStreamingAsset& Asset : StreamingAssets)
	{
		if (!Asset.bLive)
		{
			continue;
		}
		for (const FStreamingPage& Page : Asset.Pages)
		{
			StreamingStats.TotalPages += 1u;
			if (Page.bResident)
			{
				StreamingStats.ResidentPages += 1u;
				StreamingStats.PoolUsedBytes += Page.PoolBytes;
			}
		}
	}
}

bool FGPUDrivenModule::EnsureStreamingResources(std::size_t Slot)
{
	if (RHI == nullptr || Render == nullptr || Slot >= KMaxSlots)
	{
		return false;
	}
	if (!StreamingFeedbackPipeline.IsValid())
	{
		// The kernel plus the generated per-view block: `BuildStreamingFeedbackShaderSource` splices
		// `Detail::KCullViewBlockGlsl` (`Shaders/Blocks/CullView.block`) at the kernel's marker, so the
		// declaration lands where it always was and no binding number is written into shader text.
		const std::string StreamingFeedbackSource = Detail::BuildStreamingFeedbackShaderSource();
		if (!CompileGpuDrivenStage(StreamingFeedbackSource, EShaderStageType::Compute,
				"GPUDriven.StreamingFeedback", StreamingFeedbackSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the streaming feedback kernel failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv             = StreamingFeedbackSpirv;
		Desc.PushConstantBytes        = 0;
		Desc.UniformBindingCount      = 1; // binding 0 = the view block (planes + counts)
		Desc.StorageBufferBindingCount = 3; // 12 = instances, 13 = ranges, 14 = the feedback ring
		Desc.DebugName                = "GPUDriven.StreamingFeedback";
		StreamingFeedbackPipeline     = Render->GetOrCreateComputePipeline(Desc);
		if (!StreamingFeedbackPipeline.IsValid())
		{
			return false;
		}
	}
	if (!StreamingFeedbackBuffers[Slot].IsValid())
	{
		FRHIBufferDesc Desc{};
		// word 0 = request count, words 1.. = `(AssetId << 16) | PageIndex`.
		Desc.SizeBytes = static_cast<std::uint64_t>(KStreamingFeedbackCapacity + 1u) * sizeof(std::uint32_t);
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		// `GpuToCpu` is PERSISTENTLY MAPPED: the CPU read-back is an invalidate + memcpy with zero device
		// transfer, which is exactly why the whole pipeline never needs a `WaitIdle` or a staging buffer.
		Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
		Desc.DebugName = "GPUDriven.StreamingFeedback";
		StreamingFeedbackBuffers[Slot] = RHI->CreateBuffer(Desc);
		if (!StreamingFeedbackBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "streaming feedback buffer creation failed (slot={})", Slot);
			return false;
		}
		StreamingFeedbackCapacityBytes = Desc.SizeBytes;
	}
	return true;
}

bool FGPUDrivenModule::UploadStreamingRanges(std::uint32_t FirstRangeId, std::uint32_t Count)
{
	if (RHI == nullptr || !MeshRangeBuffer.IsValid() || Count == 0u)
	{
		return false;
	}
	if (static_cast<std::uint64_t>(FirstRangeId) + Count > Ranges.size())
	{
		return false;
	}
	return RHI->UploadBuffer(MeshRangeBuffer,
		std::as_bytes(std::span<const FGPUDrivenMeshRangeGpu>(Ranges.data() + FirstRangeId, Count)),
		static_cast<std::uint64_t>(FirstRangeId) * sizeof(FGPUDrivenMeshRangeGpu));
}

void FGPUDrivenModule::RefreshStreamingRangeFlags(FStreamingAsset& Asset)
{
	if (!Asset.Handle.IsValid() || Asset.Handle.FirstRangeId >= Ranges.size())
	{
		return;
	}
	const FNanoMeshAsset& Meta = Asset.Meta;

	// W3-4 / NM-05: the dirty window is collected HERE and uploaded ONCE at the end. The previous version
	// uploaded the asset's WHOLE range run (`ClusterCount x 80 B`, i.e. 800 KB for a 10k-cluster asset) on
	// every single residency change; this one pays for the records it really rewrote.
	StreamDirtyRanges.Clear();

	for (std::uint32_t ClusterIndex = 0; ClusterIndex < Meta.Clusters.size(); ++ClusterIndex)
	{
		const std::size_t Slot = static_cast<std::size_t>(Asset.Handle.FirstRangeId) + ClusterIndex;
		if (Slot >= Ranges.size())
		{
			break;
		}
		const std::uint32_t PageIndex = FindPageOfCluster(Asset, ClusterIndex);
		++Wave3PageMapHits;
		if (PageIndex == KGPUDrivenInvalidMeshId || PageIndex >= Asset.Pages.size())
		{
			continue;
		}
		const FStreamingPage& Page = Asset.Pages[PageIndex];
		FGPUDrivenMeshRangeGpu& Range = Ranges[Slot];
		std::uint32_t Flags = KMeshRangeFlagCluster | ((PageIndex & 0xFFFFu) << 8u)
			| ((Asset.AssetId & 0xFFu) << 24u);
		if (!Page.bResident)
		{
			Flags |= KMeshRangeFlagNotResident;
			// A range whose page is out of the pool must never be drawn: a zero index count makes the
			// indirect command a no-op even if a future kernel forgot to test the flag.
			Range.IndexCount = 0u;
			Range.VertexBase = 0u;
		}
		else
		{
			const FNanoCluster& Cluster = Meta.Clusters[ClusterIndex];
			Range.FirstIndex = Page.IndexBase + (Cluster.FirstIndex - Page.FirstIndex);
			Range.IndexCount = Cluster.IndexCount;
			Range.VertexBase = Page.VertexBase;
		}

		// The hole-free fallback: a cluster whose finer clusters are still streaming keeps covering them.
		//
		// W3-4 / NM-04: the CHILD page lookup is the same O(1) map, so this loop is no longer the
		// `O(Clusters x Groups x Pages)` quadratic scan it used to be.
		const FNanoCluster& Cluster = Meta.Clusters[ClusterIndex];
		if (Cluster.GeneratingGroupId != KNanoMeshInvalidGroup
			&& Cluster.GeneratingGroupId < Meta.Groups.size())
		{
			const FNanoClusterGroup& Group = Meta.Groups[Cluster.GeneratingGroupId];
			for (std::uint32_t Member = 0; Member < Group.ClusterCount; ++Member)
			{
				const std::uint32_t Child = Group.FirstCluster + Member;
				const std::uint32_t ChildPage = FindPageOfCluster(Asset, Child);
				if (ChildPage == KGPUDrivenInvalidMeshId || ChildPage >= Asset.Pages.size()
					|| !Asset.Pages[ChildPage].bResident)
				{
					Flags |= KMeshRangeFlagHasUnresidentChildren;
					break;
				}
			}
		}
		Range.Flags = Flags;

		// One `Add` per page-equivalent run; `FDirtyRangeList` coalesces the adjacent ones.
		StreamDirtyRanges.Add(static_cast<std::uint32_t>(Slot), 1u);
	}

	StreamDirtyRanges.Finalize();
	for (const GPUDrivenStreaming::FDirtyRange& Dirty : StreamDirtyRanges.GetRanges())
	{
		(void)UploadStreamingRanges(Dirty.FirstRangeId, Dirty.Count);
	}
	Wave3DirtyRangeBytes += static_cast<std::uint64_t>(StreamDirtyRanges.GetUploadedRecords())
		* sizeof(FGPUDrivenMeshRangeGpu);
}

bool FGPUDrivenModule::StreamPageIn(FStreamingAsset& Asset, FStreamingPage& Page,
	std::span<const std::byte> Prefetched)
{
	if (RHI == nullptr || Page.bResident || Page.VertexCount == 0u || Page.IndexCount == 0u)
	{
		return false;
	}

	// 鈹€鈹€ 1) The page's bytes come from its own file range when the asset has a VFS path 鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€鈹€
	//
	// The whole streaming contract is "one page == one `ReadFileRange`", never a whole-file load. WHAT the
	// bytes mean depends on the payload version the descriptor declares:
	//   * W0.3 / NM-06 -- `PayloadVersion >= 3`: a COMPRESSED, SELF-CONTAINED `"NMPG"` block of
	//     `DiskBytes`, decoded by `DecodeNanoMeshPageV3` (`<NanoMesh/NanoMeshPageDecode.h>`). The block
	//     carries the page's own quantized, page-local vertices AND its compressed indices, so no global
	//     vertex stream is touched at all -- that is exactly what makes the payload 2-4x smaller;
	//   * otherwise -- the historical v2 payload: a bare little-endian `uint32` index array of `ByteSize`
	//     bytes, with the vertices taken from the asset's GLOBAL float streams below. Byte for byte what
	//     this path always did, which is what keeps an already-cooked v2 asset streaming unchanged.
	const bool          bCompressed = IsCompressedPage(Page);
	const std::uint64_t ReadBytes   = PageReadBytes(Page);

	std::vector<std::byte> PageBytes;
	std::vector<std::uint32_t> PageIndices;
	Maho::FNanoMeshPageData    DecodedPage;

	if (ReadBytes > 0u)
	{
		if (!Prefetched.empty() && Prefetched.size() == ReadBytes)
		{
			// W3-4 / NM-05: the ASYNCHRONOUS path already produced these bytes on a worker thread, so the
			// recording thread does no disk IO at all. A size mismatch falls through to the inline read
			// rather than decoding a truncated page.
			PageBytes.assign(Prefetched.begin(), Prefetched.end());
			StreamingBytesRead += Prefetched.size();
		}
		else if (!Asset.VirtualPath.empty())
		{
			if (Maho::IVirtualFileSystem* Vfs = Maho::GetVFS())
			{
				std::vector<std::byte> Bytes;
				if (Vfs->ReadFileRange(Asset.VirtualPath, Page.FileOffset,
						static_cast<std::size_t>(ReadBytes), Bytes)
					&& Bytes.size() == static_cast<std::size_t>(ReadBytes))
				{
					PageBytes = std::move(Bytes);
					StreamingBytesRead += PageBytes.size();
				}
			}
		}
	}

	if (bCompressed)
	{
		if (PageBytes.empty())
		{
			MAHO_LOG_WARN("GPUDriven",
				"streaming page {} of '{}' is a v3 payload but its {} byte block could not be read",
				Page.PageIndex, Asset.VirtualPath, Page.DiskBytes);
			return false;
		}
		if (!Maho::DecodeNanoMeshPageV3(PageBytes, DecodedPage))
		{
			MAHO_LOG_WARN("GPUDriven", "streaming page {} of '{}' is not a decodable v3 page block",
				Page.PageIndex, Asset.VirtualPath);
			return false;
		}
		// The BLOCK is the authority on what it contains, and the page directory is the authority on how
		// the ranges address it: a disagreement means the asset and its payload are not the same cook, so
		// the page is refused instead of being installed at the wrong offset.
		if (DecodedPage.PageIndex != Page.PageIndex || DecodedPage.VertexCount != Page.VertexCount
			|| DecodedPage.IndexCount != Page.IndexCount
			|| DecodedPage.ClusterCount != Page.ClusterCount)
		{
			MAHO_LOG_WARN("GPUDriven",
				"streaming page {} of '{}' disagrees with its v3 block ({} / {} vertices, {} / {} indices, "
				"{} / {} clusters)",
				Page.PageIndex, Asset.VirtualPath, Page.VertexCount, DecodedPage.VertexCount,
				Page.IndexCount, DecodedPage.IndexCount, Page.ClusterCount, DecodedPage.ClusterCount);
			return false;
		}
	}
	else
	{
		if (!PageBytes.empty() && (PageBytes.size() % sizeof(std::uint32_t)) == 0u)
		{
			PageIndices.resize(PageBytes.size() / sizeof(std::uint32_t));
			std::memcpy(PageIndices.data(), PageBytes.data(), PageBytes.size());
		}
		if (PageIndices.empty())
		{
			// In-memory asset (no VFS path) or a failed range read: the CPU mirror is the fallback source.
			PageIndices.assign(Asset.Meta.Indices.begin() + Page.FirstIndex,
				Asset.Meta.Indices.begin() + Page.FirstIndex + Page.IndexCount);
		}
		if (PageIndices.size() != Page.IndexCount)
		{
			MAHO_LOG_WARN("GPUDriven", "streaming page {} of '{}' decoded {} indices, expected {}",
				Page.PageIndex, Asset.VirtualPath, PageIndices.size(), Page.IndexCount);
			return false;
		}
	}

	// 2) The physical window.
	std::size_t VertexBase = 0;
	std::size_t IndexBase  = 0;
	if (!AcquirePoolWindow(Page.VertexCount, Page.IndexCount, VertexBase, IndexBase))
	{
		return false;
	}

	// 3) Quantize the page's vertex span with the ASSET's AABB (the same `(Min, Extent)` every cluster range
	//    carries), so a vertex that two pages share encodes to the SAME 8 bytes -- and so a v3 page and a v2
	//    page of the same object dequantize to the same pool bytes.
	//
	//    W0.3: a v3 page's vertices are PAGE LOCAL (`DecodedPage.Positions[Local]`); a v2 page's are the
	//    asset's GLOBAL floats at `Page.FirstVertex + Local`. `VertexBase` is the pool window this page OWNS,
	//    so both branches write `PoolPositions[VertexBase + Local]` and the `VertexBase` offset the cull adds
	//    is the same thing it always was.
	const bool bHasNormals = Asset.Meta.Normals.size() == Asset.Meta.Positions.size();
	const bool bHasUV0     = Asset.Meta.UV0.size() == Asset.Meta.Positions.size();
	for (std::uint32_t Local = 0; Local < Page.VertexCount; ++Local)
	{
		FVec3 Position{};
		FVec3 Normal{ 0.0f, 0.0f, 1.0f };
		FVec2 Uv{};
		if (bCompressed)
		{
			// Page-local addressing: NO global vertex array is involved (NM-06).
			Position = DecodedPage.Positions[Local];
			Normal   = DecodedPage.Normals[Local];
			Uv       = DecodedPage.UV0[Local];
		}
		else
		{
			const std::size_t Source = static_cast<std::size_t>(Page.FirstVertex) + Local;
			if (Source >= Asset.Meta.Positions.size())
			{
				VertexAllocator.Free(VertexBase, Page.VertexCount);
				IndexAllocator.Free(IndexBase, Page.IndexCount);
				return false;
			}
			Position = Asset.Meta.Positions[Source];
			if (bHasNormals)
			{
				Normal = Asset.Meta.Normals[Source];
			}
			if (bHasUV0)
			{
				Uv = Asset.Meta.UV0[Source];
			}
		}
		PoolPositions[VertexBase + Local] = QuantizePosition(Position, Asset.MeshMin, Asset.MeshExtent);
		PoolNormals[VertexBase + Local]   = EncodeOctahedralNormal(Normal);
		PoolUV0[VertexBase + Local]       = PackUV(Uv);
		for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
		{
			if (AuxSlotActive[Slot] && VertexBase + Local < PoolAuxSlots[Slot].size())
			{
				PoolAuxSlots[Slot][VertexBase + Local] = GetGpuDrivenAuxSlotDefault(Slot);
			}
		}
	}

	// 4) REBASE the indices into the page's own vertex window: the indirect draw adds `VertexBase` to each
	//    one, which is what makes a page a self-contained island (`FirstVertex` is asset-global).
	//
	//    A v3 page's decoded indices are ALREADY page local (`< DecodedPage.VertexCount`), which is the
	//    "install a page with zero CPU geometry" promise; a v2 page's are asset-global and are rebased here.
	for (std::uint32_t Local = 0; Local < Page.IndexCount; ++Local)
	{
		const std::uint32_t LocalIndex = bCompressed
			? DecodedPage.Indices[Local]
			: (PageIndices[Local] - Page.FirstVertex);
		if (!bCompressed && PageIndices[Local] < Page.FirstVertex)
		{
			MAHO_LOG_WARN("GPUDriven", "streaming page {} has an index outside its own vertex span",
				Page.PageIndex);
			VertexAllocator.Free(VertexBase, Page.VertexCount);
			IndexAllocator.Free(IndexBase, Page.IndexCount);
			return false;
		}
		if (LocalIndex >= Page.VertexCount)
		{
			MAHO_LOG_WARN("GPUDriven", "streaming page {} has an index outside its own vertex span",
				Page.PageIndex);
			VertexAllocator.Free(VertexBase, Page.VertexCount);
			IndexAllocator.Free(IndexBase, Page.IndexCount);
			return false;
		}
		PoolIndices[IndexBase + Local] = LocalIndex;
	}

	if (!UploadPoolWindow(VertexBase, Page.VertexCount, IndexBase, Page.IndexCount))
	{
		VertexAllocator.Free(VertexBase, Page.VertexCount);
		IndexAllocator.Free(IndexBase, Page.IndexCount);
		return false;
	}

	Page.VertexBase   = static_cast<std::uint32_t>(VertexBase);
	Page.IndexBase    = static_cast<std::uint32_t>(IndexBase);
	Page.bResident    = true;
	Page.LastUsedFrame = FrameCounter;
	StreamingPoolUsedBytes += Page.PoolBytes;
	StreamingStats.StreamedInPages += 1u;
	if (bCompressed)
	{
		// W0.3's observable: a page really was decoded from its compressed, self-contained block, and the
		// bytes it did NOT have to read are counted against the legacy form of the same page.
		StreamingStats.V3PagesDecoded += 1u;
		const std::uint64_t LegacyBytes = LegacyPageDiskBytes(Page);
		if (LegacyBytes > Page.DiskBytes)
		{
			StreamingStats.V3DiskBytesSaved += LegacyBytes - Page.DiskBytes;
		}
	}
	RefreshStreamingRangeFlags(Asset);
	RefreshStreamingStats();
	return true;
}

void FGPUDrivenModule::EvictPage(FStreamingAsset& Asset, FStreamingPage& Page)
{
	if (!Page.bResident)
	{
		return;
	}
	VertexAllocator.Free(Page.VertexBase, Page.VertexCount);
	IndexAllocator.Free(Page.IndexBase, Page.IndexCount);
	Page.bResident = false;
	StreamingPoolUsedBytes = (StreamingPoolUsedBytes > Page.PoolBytes)
		? (StreamingPoolUsedBytes - Page.PoolBytes)
		: 0u;
	// `PageBytes` is kept on purpose: it is a property of the PAGE (its window size), not of its residency,
	// so re-streaming it costs exactly what the first upload did.
	StreamingStats.EvictedPages += 1u;
	RefreshStreamingRangeFlags(Asset);
	RefreshStreamingStats();
}

void FGPUDrivenModule::PumpStreaming(std::size_t Slot)
{
	if (!HasStreamingWork() || RHI == nullptr || !bResourcesReady)
	{
		return;
	}

	// -- 1) NON-BLOCKING feedback read: the buffer is `GpuToCpu` + persistently mapped, so this is an
	//       invalidate + memcpy. NO `WaitIdle`, NO staging buffer, NO `BlockingReadbackCounter` increment.
	std::vector<std::uint32_t> Requests;
	if (StreamingFeedbackBuffers[Slot].IsValid())
	{
		std::vector<std::byte> Bytes(
			static_cast<std::size_t>(KStreamingFeedbackCapacity + 1u) * sizeof(std::uint32_t));
		if (RHI->ReadbackBuffer(StreamingFeedbackBuffers[Slot], Bytes))
		{
			std::uint32_t Count = 0;
			std::memcpy(&Count, Bytes.data(), sizeof(Count));
			Count = (std::min)(Count, KStreamingFeedbackCapacity);
			if (Count > 0u)
			{
				Requests.resize(Count);
				std::memcpy(Requests.data(), Bytes.data() + sizeof(std::uint32_t),
					static_cast<std::size_t>(Count) * sizeof(std::uint32_t));
			}
		}
	}

	// A page request names `(AssetId, PageIndex)`; the fold keys on `(AssetSlot << 16) | PageIndex` so two
	// assets that both own a page 3 stay distinct.
	const auto EncodePage = [](std::uint32_t AssetSlot, std::uint32_t PageIndex) noexcept
	{
		return ((AssetSlot & 0xFFFFu) << 16u) | (PageIndex & 0xFFFFu);
	};

	// -- 2) FOLD the raw hits (NM-04): one entry per page, strongest priority wins, the parent travels at
	//       `Priority + 1`. The previous implementation scanned "all assets x all pending pages" twice per
	//       hit, i.e. `O(Hits x Pages)` with no dedupe at all.
	StreamFold.Reset();
	for (const std::uint32_t Packed : Requests)
	{
		const std::uint32_t AssetId   = (Packed >> 16u) & 0xFFu;
		const std::uint32_t PageIndex = Packed & 0xFFFFu;
		StreamingStats.FeedbackRequestsTotal += 1u;
		for (std::size_t AssetSlot = 0; AssetSlot < StreamingAssets.size(); ++AssetSlot)
		{
			FStreamingAsset& Asset = StreamingAssets[AssetSlot];
			if (!Asset.bLive || Asset.AssetId != AssetId || PageIndex >= Asset.Pages.size())
			{
				continue;
			}
			FStreamingPage& Page = Asset.Pages[PageIndex];
			Page.LastUsedFrame  = FrameCounter;
			Asset.LastUsedFrame = FrameCounter;

			GPUDrivenStreaming::FStreamingRequestFold::FHit Hit;
			Hit.Page     = EncodePage(static_cast<std::uint32_t>(AssetSlot), PageIndex);
			Hit.HitCount = 1u;
			const std::uint32_t ParentPage = Asset.PageParentClosure.Find(PageIndex);
			Hit.ParentPage = (ParentPage == GPUDrivenStreaming::KStreamNoPage)
				? GPUDrivenStreaming::KStreamNoPage
				: EncodePage(static_cast<std::uint32_t>(AssetSlot), ParentPage);
			if (!StreamFold.Add(Hit))
			{
				// A full fold is a DROPPED request, so it is counted by `RejectedByCapacity` rather than
				// vanishing; the next frame re-requests the same page from the feedback buffer.
				MahoDiagAdd(KDiagSubsystem, EDiagCounterType::Overflow);
			}
			break;
		}
	}
	const std::size_t UniquePages = StreamFold.BuildConsumptionOrder(StreamFoldOrder);

	// -- 3) Turn the consumption order into an INSTALL PLAN (NM-05). Only pages that are not resident, in
	//       strongest-priority order, under the per-frame upload budget.
	StreamPlan.Clear();
	std::vector<std::uint32_t> WantedPages;
	std::uint32_t Wanted = 0u;
	for (std::size_t OrderIndex = 0; OrderIndex < UniquePages; ++OrderIndex)
	{
		if (Wanted >= StreamingPagesPerFrame)
		{
			break;
		}
		const std::uint32_t GlobalPage = StreamFoldOrder[OrderIndex];
		const std::uint32_t AssetSlot  = (GlobalPage >> 16u) & 0xFFFFu;
		const std::uint32_t PageIndex  = GlobalPage & 0xFFFFu;
		if (AssetSlot >= StreamingAssets.size())
		{
			continue;
		}
		FStreamingAsset& Asset = StreamingAssets[AssetSlot];
		if (!Asset.bLive || PageIndex >= Asset.Pages.size() || Asset.Pages[PageIndex].bResident)
		{
			continue;
		}
		WantedPages.push_back(GlobalPage);
		++Wanted;
	}

	// -- 4) Make room: LRU-evict until the wanted pages fit. Every eviction is an UNINSTALL of the plan and
	//       is APPLIED HERE, before any install, which is the documented ordering rule ("ALL uninstalls
	//       before ANY install"): an install that ran first could write range records an uninstall then
	//       cleared, leaving a page silently invisible.
	std::uint64_t WantedBytes = 0u;
	for (const std::uint32_t GlobalPage : WantedPages)
	{
		const FStreamingAsset& Asset = StreamingAssets[(GlobalPage >> 16u) & 0xFFFFu];
		WantedBytes += Asset.Pages[GlobalPage & 0xFFFFu].PoolBytes;
	}
	std::vector<std::uint32_t> Evictions;
	while (StreamingPoolUsedBytes + WantedBytes > StreamingPoolBudgetBytes)
	{
		// The least recently USED resident NON-root page goes first. A Root Page is never evicted, which is
		// the invariant that keeps every object's coarse shell resident forever.
		FStreamingAsset* VictimAsset = nullptr;
		FStreamingPage*  VictimPage  = nullptr;
		std::uint64_t    Oldest      = ~0ull;
		for (FStreamingAsset& CandidateAsset : StreamingAssets)
		{
			if (!CandidateAsset.bLive)
			{
				continue;
			}
			for (FStreamingPage& CandidatePage : CandidateAsset.Pages)
			{
				if (!CandidatePage.bResident || CandidatePage.bIsRootPage)
				{
					continue;
				}
				if (CandidatePage.LastUsedFrame < Oldest)
				{
					Oldest      = CandidatePage.LastUsedFrame;
					VictimAsset = &CandidateAsset;
					VictimPage  = &CandidatePage;
				}
			}
		}
		if (VictimPage == nullptr)
		{
			break; // only Root Pages are resident: the remaining pages simply do not fit
		}
		const std::uint32_t VictimSlot = static_cast<std::uint32_t>(VictimAsset - StreamingAssets.data());
		StreamPlan.AddUninstall(GPUDrivenStreaming::FPageChange{ VictimSlot, VictimPage->PageIndex });
		// `EvictPage` is what returns the window AND accounts for the freed bytes, so the loop condition
		// above always reads the real residency.
		EvictPage(*VictimAsset, *VictimPage);
		Evictions.push_back(EncodePage(VictimSlot, VictimPage->PageIndex));
	}

	// -- 5) The reads. With a host task system attached, each page's bytes come from a `ReadFileRange` job
	//       posted NOW and consumed on a LATER frame (one frame of latency, exactly like UE's readback
	//       manager); the install therefore waits for the byte range instead of blocking the recorder. With
	//       NO task system the read happens inline inside `StreamPageIn`, the documented safe fallback.
	std::vector<std::shared_ptr<GPUDrivenStreaming::FPageReadJob>> FinishedReads;
	StreamReads.Collect(FinishedReads);

	std::uint32_t Installed = 0u;
	const auto TryInstall = [&](std::uint32_t GlobalPage, std::span<const std::byte> Prefetched)
	{
		const std::uint32_t AssetSlot = (GlobalPage >> 16u) & 0xFFFFu;
		const std::uint32_t PageIndex = GlobalPage & 0xFFFFu;
		if (AssetSlot >= StreamingAssets.size())
		{
			return;
		}
		FStreamingAsset& Asset = StreamingAssets[AssetSlot];
		if (!Asset.bLive || PageIndex >= Asset.Pages.size() || Asset.Pages[PageIndex].bResident)
		{
			return;
		}
		FStreamingPage& Page = Asset.Pages[PageIndex];
		if (StreamingPoolUsedBytes + Page.PoolBytes > StreamingPoolBudgetBytes)
		{
			return;
		}
		if (StreamPageIn(Asset, Page, Prefetched))
		{
			StreamPlan.AddInstall(GPUDrivenStreaming::FPageChange{ AssetSlot, PageIndex });
			++Installed;
		}
	};

	// 5a) The pages whose ASYNCHRONOUS read finished: install them with the bytes the worker already has.
	for (const std::shared_ptr<GPUDrivenStreaming::FPageReadJob>& Job : FinishedReads)
	{
		if (Job == nullptr || Job->State.load(std::memory_order_acquire) != 1)
		{
			continue; // a failed read is retried from the feedback buffer, never decoded as an empty page
		}
		TryInstall(EncodePage(Job->AssetSlot, Job->PageIndex),
			std::span<const std::byte>(Job->Bytes.data(), Job->Bytes.size()));
	}

	// 5b) Everything still wanted: post a read (task system) or install inline (no task system).
	for (const std::uint32_t GlobalPage : WantedPages)
	{
		const std::uint32_t AssetSlot = (GlobalPage >> 16u) & 0xFFFFu;
		const std::uint32_t PageIndex = GlobalPage & 0xFFFFu;
		if (AssetSlot >= StreamingAssets.size())
		{
			continue;
		}
		FStreamingAsset& Asset = StreamingAssets[AssetSlot];
		if (!Asset.bLive || PageIndex >= Asset.Pages.size() || Asset.Pages[PageIndex].bResident)
		{
			continue;
		}
		FStreamingPage& Page = Asset.Pages[PageIndex];
		// W0.3: a v3 page's payload is its `DiskBytes` self-contained block, not the legacy `ByteSize`
		// index run -- reading the wrong count would decode a truncated block.
		const std::uint64_t ReadBytes = PageReadBytes(Page);
		if (!Asset.VirtualPath.empty() && ReadBytes > 0u && HostTasks != nullptr)
		{
			std::shared_ptr<GPUDrivenStreaming::FPageReadJob> Job = StreamReads.Acquire(
				Asset.VirtualPath, Page.FileOffset, ReadBytes, AssetSlot, PageIndex);
			if (Job != nullptr)
			{
				// ONE chunk, posted to the host's flat task system: never a private thread pool, and the
				// setup itself runs on the submitting thread, so the lambda captures only the job handle.
				IVirtualFileSystem* Vfs = Maho::GetVFS();
				HostTasks->ParallelFor("GPUDriven.PageRead", 1u, 1u,
					[Job, Vfs](FTaskBuilder&)
					{
						return [Job, Vfs](std::size_t, std::size_t)
						{
							(void)GPUDrivenStreaming::FStreamingReadQueue::Execute(*Job, Vfs);
						};
					});
				continue; // the install happens on a later frame, once the job is done
			}
		}
		TryInstall(GlobalPage, {});
	}

	// -- 6) The installs already ran above, in plan order. `StreamPlan` keeps the record of both halves so
	//       the counters below describe ONE batch, and the uninstalls really did precede every install.

	// -- 7) Publish the batch counters (NM-04 / NM-05's observables).
	Wave3StreamRequestsMerged  = StreamFold.GetMergedHits();
	Wave3StreamReadJobsQueued  = static_cast<std::uint32_t>(StreamReads.GetPostedCount());
	Wave3StreamReadJobsDone    = static_cast<std::uint32_t>(StreamReads.GetFinishedCount());
	Wave3StreamInstallBatches += StreamPlan.IsEmpty() ? 0u : 1u;
	Wave3StreamInstalls       += Installed;
	Wave3StreamUninstalls     += static_cast<std::uint32_t>(Evictions.size());

	if (Installed > 0u || !Evictions.empty())
	{
		RefreshStreamingStats();
	}
}

FGPUDrivenNanoMeshHandle FGPUDrivenModule::RegisterStreamingNanoMesh(const FNanoMeshAsset& Asset,
	std::string_view VirtualPath)
{
	FGPUDrivenNanoMeshHandle Handle{};
	if (!bResourcesReady)
	{
		MAHO_LOG_ERROR("GPUDriven", "RegisterStreamingNanoMesh before Initialize");
		return Handle;
	}
	if (!Asset.IsValid() || Asset.Pages.empty() || Asset.RootPageCount == 0u)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterStreamingNanoMesh rejected an asset with no page table");
		return Handle;
	}
	const bool bStreamsAgree = (Asset.Indices.size() % 3u) == 0u
		&& (Asset.Normals.empty() || Asset.Normals.size() == Asset.Positions.size())
		&& (Asset.UV0.empty() || Asset.UV0.size() == Asset.Positions.size());
	if (!bStreamsAgree)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterStreamingNanoMesh rejected an asset whose streams disagree");
		return Handle;
	}
	for (const std::uint32_t Index : Asset.Indices)
	{
		if (static_cast<std::size_t>(Index) >= Asset.Positions.size())
		{
			MAHO_LOG_WARN("GPUDriven", "RegisterStreamingNanoMesh rejected an out-of-range index");
			return Handle;
		}
	}
	// A dense 8-bit asset id travels inside `Flags` bits 24..31 for the feedback kernel.
	std::uint32_t AssetId = 0u;
	for (std::uint32_t Candidate = 1u; Candidate < 256u && AssetId == 0u; ++Candidate)
	{
		bool bTaken = false;
		for (const FStreamingAsset& Existing : StreamingAssets)
		{
			bTaken = bTaken || (Existing.bLive && Existing.AssetId == Candidate);
		}
		if (!bTaken)
		{
			AssetId = Candidate;
		}
	}
	if (AssetId == 0u)
	{
		MAHO_LOG_WARN("GPUDriven", "RegisterStreamingNanoMesh rejected the 256th live asset id");
		return Handle;
	}

	const std::uint32_t ClusterCount = static_cast<std::uint32_t>(Asset.Clusters.size());
	std::uint32_t       FirstRangeId = KGPUDrivenInvalidMeshId;
	if (!FindRangeRun(ClusterCount, FirstRangeId))
	{
		MAHO_LOG_WARN("GPUDriven",
			"RegisterStreamingNanoMesh rejected {} clusters: the range table has no contiguous run",
			ClusterCount);
		return Handle;
	}

	// The CPU mirror is COPIED, so the caller may drop its asset the moment this call returns.
	FStreamingAsset State;
	State.Meta        = Asset;
	State.VirtualPath = std::string(VirtualPath);
	State.AssetId     = AssetId;
	State.bLive       = true;
	State.LastUsedFrame = FrameCounter;
	ComputeExtent(Asset.Positions, State.MeshMin, State.MeshExtent);

	for (const FNanoMeshPageDesc& Descriptor : Asset.Pages)
	{
		FStreamingPage Page;
		Page.PageIndex    = Descriptor.PageIndex;
		Page.FirstCluster = Descriptor.FirstCluster;
		Page.ClusterCount = Descriptor.ClusterCount;
		Page.FirstIndex   = Descriptor.FirstIndex;
		Page.IndexCount   = Descriptor.IndexCount;
		Page.FirstVertex  = Descriptor.FirstVertex;
		Page.VertexCount  = Descriptor.VertexCount;
		Page.FileOffset   = Descriptor.FileOffset;
		Page.ByteSize     = Descriptor.ByteSize;
		Page.bIsRootPage  = Descriptor.bIsRootPage != 0u;
		// W0.3: the payload version / compressed-block size / installed-byte estimate travel with the page,
		// so the residency decision, the read and the decode all agree about WHICH bytes they are looking at.
		Page.PayloadVersion = Descriptor.PayloadVersion;
		Page.DiskBytes      = Descriptor.DiskBytes;
		Page.GpuBytes       = Descriptor.GpuBytes;
		const std::uint64_t PoolWindowBytes = static_cast<std::uint64_t>(Descriptor.VertexCount)
				* KStreamingVertexBytes
			+ static_cast<std::uint64_t>(Descriptor.IndexCount) * sizeof(std::uint32_t);
		// A v3 page declares its own INSTALLED footprint (`GpuBytes`: the unpacked vertex block + the 16-bit
		// reference tables the decoder expands). It is accounted with the LARGER of the two numbers, so the
		// budget can never be under-charged by a page whose estimate is smaller than the window it really
		// takes -- over-charging errs towards evicting, which is the safe direction.
		Page.PoolBytes = (Descriptor.GpuBytes > PoolWindowBytes) ? Descriptor.GpuBytes : PoolWindowBytes;
		State.Pages.push_back(Page);
	}

	// -- W3-4 / NM-04 + NM-05: build the two O(1) accelerators ONCE, from the immutable page table --
	//
	// Both are pure functions of the asset, so building them at registration is what makes the per-frame
	// residency scan a single array index instead of a nested linear search. A page table that does not
	// tile the cluster range is a CORRUPT asset: the run is still walkable, but the map would answer "no
	// page" for the uncovered clusters -- so it is reported once instead of silently drawing holes.
	{
		std::vector<FNanoMeshPageDesc> Descriptors(Asset.Pages.begin(), Asset.Pages.end());
		if (!State.ClusterToPage.Build(ClusterCount,
				std::span<const FNanoMeshPageDesc>(Descriptors.data(), Descriptors.size())))
		{
			MAHO_LOG_WARN("GPUDriven",
				"RegisterStreamingNanoMesh: the page table of '{}' does not tile its {} clusters; the "
				"uncovered clusters stay permanently non-resident",
				State.VirtualPath, ClusterCount);
		}
		State.PageParentClosure.Build(Asset, State.ClusterToPage);
	}

	// Every cluster starts with a valid RANGE (flags + spheres) but NO index window: a non-resident page is
	// `NotResident` and its zero index count makes any stray draw a no-op.
	//
	// NM-01: the SAME component sphere the non-streaming path publishes (`MakeSharedLodBounds`), so a
	// streamed asset and a fully resident one take exactly the same LOD-cut decisions at the same distance.
	const FVec4 SharedLodBounds = MakeSharedLodBounds(State.MeshMin, State.MeshExtent);

	// W3-4 / NM-02: the node table of a PAGED asset is resident from the start (it is the traversal map, not
	// geometry), so the node layer can prune a streamed object whose pages are still arriving -- which is
	// exactly when a cheap reject is worth the most.
	if (Asset.HasHierarchy())
	{
		State.HierarchySlot = AcquireHierarchyAssetSlot(Asset.HierarchyNodes, Asset.HierarchyRootCount,
			ClusterCount, FirstRangeId);
		if (State.HierarchySlot == KGPUDrivenInvalidMeshId)
		{
			MAHO_LOG_WARN("GPUDriven",
				"RegisterStreamingNanoMesh: no free node-table slot; the streamed clusters keep the flat path");
		}
	}

	for (std::uint32_t ClusterIndex = 0; ClusterIndex < ClusterCount; ++ClusterIndex)
	{
		const FNanoCluster& Cluster = Asset.Clusters[ClusterIndex];
		const std::uint32_t PageIndex = FindPageOfCluster(State, ClusterIndex);
		FGPUDrivenMeshRangeGpu Range{};
		Range.FirstIndex  = 0u;
		Range.IndexCount  = 0u;
		Range.VertexBase  = 0u;
		Range.Flags       = KMeshRangeFlagCluster | KMeshRangeFlagNotResident
			| ((PageIndex & 0xFFFFu) << 8u) | ((AssetId & 0xFFu) << 24u);
		Range.Min         = FVec4{ State.MeshMin.X, State.MeshMin.Y, State.MeshMin.Z, Cluster.SelfError };
		Range.Extent      = FVec4{ State.MeshExtent.X, State.MeshExtent.Y, State.MeshExtent.Z,
			Cluster.ParentError };
		Range.LocalBounds = FVec4{ Cluster.Bounds.Center.X, Cluster.Bounds.Center.Y,
			Cluster.Bounds.Center.Z, Cluster.Bounds.Radius };
		Range.ParentBounds = SharedLodBounds;
		// W3-4 (NM-10 / NM-16b): the material / normal-cone row, copied from the builder's own packing so
		// the streamed asset and a fully resident one take exactly the same GPU back-face decisions.
		Range.PackedNormalCone   = Cluster.PackedNormalCone;
		Range.MaterialInstanceId = 0u;
		Range.VertexFactoryType  = static_cast<std::uint32_t>(EGPUDrivenVertexFactoryRoute::GpuDrivenCluster);
		// NM-02: bits 0..7 = the node-table slot + 1 (`0` = no node table, the flat path).
		Range.CustomFlags = (State.HierarchySlot == KGPUDrivenInvalidMeshId)
			? 0u : (State.HierarchySlot + 1u);
		const std::size_t Slot = static_cast<std::size_t>(FirstRangeId) + ClusterIndex;
		if (Slot < Ranges.size())
		{
			Ranges[Slot]           = Range;
			RangeLive[Slot]        = true;
			RangeVertexCount[Slot] = 0;
		}
		else
		{
			Ranges.push_back(Range);
			RangeLive.push_back(true);
			RangeVertexCount.push_back(0);
		}
	}

	State.Handle = FGPUDrivenNanoMeshHandle{ FirstRangeId, ClusterCount };
	bool bStored = false;
	for (FStreamingAsset& Existing : StreamingAssets)
	{
		if (!Existing.bLive)
		{
			Existing = std::move(State);
			bStored  = true;
			break;
		}
	}
	if (!bStored)
	{
		StreamingAssets.push_back(std::move(State));
	}

	// Page 0 (the Root Page) is uploaded NOW; every other page stays `NotResident` until the GPU asks for it.
	for (FStreamingAsset& Candidate : StreamingAssets)
	{
		if (!Candidate.bLive || Candidate.Handle.FirstRangeId != FirstRangeId)
		{
			continue;
		}
		for (FStreamingPage& Page : Candidate.Pages)
		{
			if (Page.bIsRootPage)
			{
				(void)StreamPageIn(Candidate, Page);
			}
		}
		RefreshStreamingRangeFlags(Candidate);
		break;
	}
	RefreshStreamingStats();
	LastStats.MeshRanges = static_cast<std::uint32_t>(Ranges.size());
	Handle.FirstRangeId  = FirstRangeId;
	Handle.ClusterCount  = ClusterCount;
	MAHO_LOG_INFO("GPUDriven",
		"registered a STREAMING NanoMesh: {} clusters / {} pages at ranges [{}, {}), root resident={}",
		ClusterCount, Asset.Pages.size(), FirstRangeId, FirstRangeId + ClusterCount,
		StreamingStats.ResidentPages);
	return Handle;
}

FGPUDrivenStreamingStats FGPUDrivenModule::GetStreamingStats() const noexcept
{
	return StreamingStats;
}

// =================================================
// W3-4 --the Wave-3 switches, the per-view LOD tuple and the counters
// =================================================

void FGPUDrivenModule::SetTaskSystem(FTaskSystem* TaskSystem)
{
	// Stored, never dereferenced from a worker thread: the pump posts jobs on the CALLING thread only.
	HostTasks = TaskSystem;
	MAHO_LOG_INFO("GPUDriven", "page streaming {}", (TaskSystem != nullptr)
			? "moved to the host FTaskSystem (asynchronous reads)"
			: "kept synchronous (no host task system was injected)");
}

void FGPUDrivenModule::SetSwRasterEnabled(bool bEnabled)
{
	const bool bChanged = (bSwRasterEnabled != bEnabled);
	bSwRasterEnabled = bEnabled;
	Wave3Stats.bSwRaster = bEnabled;
	if (bChanged && bEnabled && !IsVisibilityBufferSupported())
	{
		// Zero Silent Failure: the caller asked for the software raster path on a device / view set that cannot
		// consume a visibility buffer at all. The hardware path keeps running, the switch stays as the caller
		// set it, and the state is REPORTED (`Wave3Stats.bSwRaster` is re-derived in `RefreshWave3Stats`).
		MAHO_LOG_WARN("GPUDriven",
			"the software rasteriser was requested but this device has no visibility-buffer support: the "
			"hardware path stays authoritative and `bSwRaster` will report false");
	}
}

bool FGPUDrivenModule::IsSwRasterEnabled() const noexcept
{
	return bSwRasterEnabled;
}

void FGPUDrivenModule::SetHierarchyTraversalEnabled(bool bEnabled)
{
	const bool bChanged = (bHierarchyTraversal != bEnabled);
	bHierarchyTraversal = bEnabled;
	Wave3Stats.bHierarchyTraversal = bEnabled;
	if (bChanged && bEnabled)
	{
		std::uint32_t Nodes = 0u;
		for (const FStreamingAsset& Asset : StreamingAssets)
		{
			if (Asset.bLive)
			{
				Nodes += static_cast<std::uint32_t>(Asset.Meta.HierarchyNodes.size());
			}
		}
		MAHO_LOG_INFO("GPUDriven",
			"node-layer culling requested: {} resident hierarchy node(s) across {} asset(s)",
			Nodes, StreamingAssets.size());
	}
}

bool FGPUDrivenModule::IsHierarchyTraversalEnabled() const noexcept
{
	return bHierarchyTraversal;
}

void FGPUDrivenModule::SetMaterialTileBinningEnabled(bool bEnabled)
{
	bMaterialTileBinning = bEnabled;
	Wave3Stats.bMaterialTileBinning = bEnabled;
}

bool FGPUDrivenModule::IsMaterialTileBinningEnabled() const noexcept
{
	return bMaterialTileBinning;
}

void FGPUDrivenModule::SetPreciseProjectionEnabled(bool bEnabled)
{
	bPreciseProjection = bEnabled;
	Wave3Stats.bPreciseProjection = bEnabled;
}

bool FGPUDrivenModule::IsPreciseProjectionEnabled() const noexcept
{
	return bPreciseProjection;
}

void FGPUDrivenModule::SetNormalConeCullEnabled(bool bEnabled)
{
	bNormalConeCull = bEnabled;
}

bool FGPUDrivenModule::IsNormalConeCullEnabled() const noexcept
{
	return bNormalConeCull;
}

void FGPUDrivenModule::SetLodDitherEnabled(bool bEnabled)
{
	bLodDither = bEnabled;
	Wave3Stats.bLodDither = bEnabled;
}

bool FGPUDrivenModule::IsLodDitherEnabled() const noexcept
{
	return bLodDither;
}

void FGPUDrivenModule::FillWave3LodParams(const FGPUDrivenViewState& View, FVec4& OutLodParams) const noexcept
{
	std::uint32_t Flags = 0u;
	if (View.bOrthographic)
	{
		Flags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullOrthographic;
	}
	if (bPreciseProjection)
	{
		Flags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullPrecise;
	}
	// NM-10: the normal-cone back-face cull has its OWN switch. It is NOT folded into the precise-projection
	// one because the two have different compatibility contracts: the exact footprint can only reject a
	// cluster that is already fully occluded (so it changes no pixel and is safe by default), while the cone
	// removes BACK faces, which the engine's two-sided `CullMode::None` draw really would have shown.
	if (bNormalConeCull)
	{
		Flags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullConeBackFace;
	}
	if (bLodDither)
	{
		Flags |= FGPUDrivenCullView::EWave3CullFlag::Wave3CullLodDither;
	}
	// `x` = the view's LOD scale (`1` keeps the historical cut), `y` = the HW/SW split scale, `z` = the near
	// plane (`0` = unknown, which keeps the conservative near-crossing path), `w` = the flag bits.
	const float LodScale   = (std::max)(View.LodScale, 1.0e-4f);
	const float LodScaleHW = (std::max)(View.LodScaleHW, 1.0e-4f);
	OutLodParams = FVec4{ LodScale, LodScaleHW, (std::max)(View.NearPlane, 0.0f),
		static_cast<float>(Flags) };
}

void FGPUDrivenModule::RefreshWave3Stats() const noexcept
{
	// The node layer: "active" needs the switch, a RESIDENT node table AND a pass that really recorded this
	// frame. All three are separate facts, which is what makes "asked for but unavailable" debuggable instead
	// of indistinguishable from "off".
	Wave3Stats.HierarchyNodes   = HierarchyNodeCount;
	Wave3Stats.HierarchyAssets  = HierarchyAssetCount;
	Wave3Stats.bHierarchyActive = bHierarchyTraversal && HierarchyNodeCount > 0u && bHierarchyPassRecorded;

	// The thread model: the flat path is one lane per CLUSTER-INSTANCE, the node layer is one 64-lane
	// workgroup per INSTANCE. Both numbers below are what a `Dispatch` really launched, so the acceptance
	// assertion compares two REAL counts instead of a cost estimate.
	std::uint32_t Clusters = 0u;
	for (std::size_t Index = 0; Index < Ranges.size(); ++Index)
	{
		if (Index < RangeLive.size() && RangeLive[Index]
			&& (Ranges[Index].Flags & KMeshRangeFlagCluster) != 0u)
		{
			++Clusters;
		}
	}
	const std::uint32_t Instances = static_cast<std::uint32_t>(InstanceTable.size());
	Wave3Stats.CullThreadsFlat = ComputeFlatCullThreads(Clusters, (std::max)(Instances, 1u));
	Wave3Stats.CullThreadsHierarchy = ComputeHierarchyCullThreads(HierarchyNodeCount, Clusters,
		(std::max)(Instances, 1u));
	Wave3Stats.HierarchyDispatchThreads = bHierarchyPassRecorded ? HierarchyDispatchThreads : 0u;
	Wave3Stats.FlatEquivalentThreads    = bHierarchyPassRecorded ? Wave3Stats.CullThreadsFlat : 0u;

	Wave3Stats.bPreciseProjection = bPreciseProjection;
	Wave3Stats.bSwRaster         = bSwRasterEnabled && IsVisibilityBufferSupported();
	Wave3Stats.bMaterialTileBinning = bMaterialTileBinning;
	Wave3Stats.MaterialCeiling   = bMaterialTileBinning
		? static_cast<std::uint32_t>(MaterialRecords.size())
		: KVisResolveMaterialCapacity;

	// -- the Wave-3 GPU PASS observables (each one reports a pass that really recorded) -------------
	Wave3Stats.bSwRasterActive        = bSwRasterPassRecorded;
	Wave3Stats.SwRasterizedClusters   = LastSwClusterCount;
	Wave3Stats.SwClusterCount         = LastSwClusterCount;
	Wave3Stats.HwClusterCount         = LastHwClusterCount;
	Wave3Stats.bEmitDepthTargets      = bEmitDepthRecorded;
	Wave3Stats.bMaterialClassifyActive = bMaterialBinsPending || (MaterialBinning.BinCount > 0u);
	Wave3Stats.MaterialBins           = MaterialBinning.BinCount;
	Wave3Stats.MaterialBinsDispatched = MaterialBinning.TileBinEntries;
	Wave3Stats.MaterialTileBinEntries = MaterialBinning.TileBinEntries;
	Wave3Stats.bThinNormalRoughnessActive = bThinNormalRecorded;
	Wave3Stats.bClusteredLightsActive = bClusteredLightPassRecorded;

	// The resident 64-bit visibility target (view 0 is the one a capture asserts against).
	Wave3Stats.VisBuffer64Bytes = 0u;
	for (std::uint32_t ViewIndex = 0; ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
	{
		if (!VisBuffer64Buffers[ViewIndex].IsValid())
		{
			continue;
		}
		Wave3Stats.VisBuffer64Bytes += static_cast<std::uint64_t>(VisBuffer64Widths[ViewIndex])
			* static_cast<std::uint64_t>(VisBuffer64Heights[ViewIndex]) * sizeof(std::uint64_t);
	}

	// NM-10: the drained normal-cone rejections (saturating, so a very long run cannot wrap the report).
	Wave3Stats.BackFaceCulledClusters = (LastBackFaceCulledClusters > 0xFFFFFFFFull)
		? 0xFFFFFFFFu
		: static_cast<std::uint32_t>(LastBackFaceCulledClusters);

	// NM-13: how many views really culled with the precise projector this frame. A view counts only when the
	// switch is on AND the view is live, which is the same conjunction the `uLod.w` bit expresses on the GPU.
	std::uint32_t PreciseViews = 0u;
	std::uint32_t OrthoViews   = 0u;
	if (bPreciseProjection)
	{
		for (std::uint32_t ViewIndex = 0; ViewIndex < ViewCount && ViewIndex < KGPUDrivenMaxViews; ++ViewIndex)
		{
			if (!Views[ViewIndex].bActive)
			{
				continue;
			}
			++PreciseViews;
			OrthoViews += Views[ViewIndex].bOrthographic ? 1u : 0u;
		}
	}
	Wave3Stats.PreciseCullViews = PreciseViews;
	Wave3Stats.OrthographicViews = OrthoViews;

	// Orthographic views are counted at publish time; the streaming counters come from the shared batch
	// header's fold, which the pump keeps.
	Wave3Stats.StreamRequestsMerged = Wave3StreamRequestsMerged;
	Wave3Stats.StreamReadJobsQueued = Wave3StreamReadJobsQueued;
	Wave3Stats.StreamReadJobsDone   = Wave3StreamReadJobsDone;
	Wave3Stats.StreamInstallBatches = Wave3StreamInstallBatches;
	Wave3Stats.StreamInstalls       = Wave3StreamInstalls;
	Wave3Stats.StreamUninstalls     = Wave3StreamUninstalls;
	Wave3Stats.StreamDirtyRangeBytes = Wave3DirtyRangeBytes;
	Wave3Stats.StreamPageMapHits    = Wave3PageMapHits;
}

FGPUDrivenWave3Stats FGPUDrivenModule::GetWave3Stats() const noexcept
{
	RefreshWave3Stats();
	return Wave3Stats;
}

// Plan B: the NanoObject queue's A/B switch and observables.

void FGPUDrivenModule::SetNanoObjectQueueEnabled(bool bEnabled)
{
	if (bNanoObjectQueue == bEnabled)
	{
		return;
	}
	bNanoObjectQueue = bEnabled;
	// The instance rows encode the flag at MAKE time, so a switch flip must re-derive them from the CPU
	// mirror the caller already published. Without this the rows would keep the old encoding until the
	// next `SetInstances`, i.e. the switch would only take effect on a level load.
	bFullRebuildPending = true;
	MAHO_LOG_INFO("GPUDriven", "plan-B NanoObject queue {}", bEnabled ? "enabled" : "disabled");
}

bool FGPUDrivenModule::IsNanoObjectQueueEnabled() const noexcept
{
	return bNanoObjectQueue;
}

FGPUDrivenNanoObjectStats FGPUDrivenModule::GetNanoObjectQueueStats() const noexcept
{
	FGPUDrivenNanoObjectStats Out = NanoStats;
	Out.bEnabled = bNanoObjectQueue;
	if (!bNanoPassRecorded || RHI == nullptr || !RHI->IsInitialized())
	{
		return Out;
	}
	const FRHIBufferHandle Mirror = NanoStatsMirrors[0];
	if (!Mirror.IsValid())
	{
		return Out;
	}
	// Frame-boundary contract, exactly like `GetGpuVisibleCount`: the caller is a test / a stats overlay
	// and the frame must have finished before the counters mean anything.
	RHI->WaitIdle();
	std::uint32_t Words[KNanoHeaderWords] = {};
	if (!RHI->ReadbackBuffer(Mirror, std::as_writable_bytes(std::span<std::uint32_t>(Words))))
	{
		return Out;
	}
	Out.CandidateNodesPeak    = Words[KNanoWordPeakNodes];
	Out.CandidateClustersPeak = Words[KNanoWordPeakClusters];
	Out.VisibleClustersCount  = Words[KNanoWordVisible];
	Out.NodeOverflowCount     = Words[KNanoWordNodeOverflow];
	Out.ClusterOverflowCount  = Words[KNanoWordClusterOverflow];
	Out.MaxLevelsReached      = Words[KNanoWordMaxLevel];
	Out.BfsLevels             = (Words[KNanoWordMaxLevel] > 0u)
		? (Words[KNanoWordMaxLevel] + 1u) : 0u;
	if (Out.NanoObjectCount == 0u)
	{
		Out.NanoObjectCount = Words[KNanoWordObjects];
	}
	return Out;
}

// =================================================
// W3-4 / Stage 3 -- the FOUR GPU passes: hierarchy, SW raster, depth bridge, classify, clustered lights
// =================================================

// -- NM-02: the resident 4-wide NODE LAYER ------------------------------------------------------

std::uint32_t FGPUDrivenModule::AcquireHierarchyAssetSlot(std::span<const FNanoHierarchyNode> Nodes,
	std::uint32_t RootCount, std::uint32_t ClusterCount, std::uint32_t FirstRangeId)
{
	if (Nodes.empty() || Nodes.size() > KNanoMeshMaxHierarchyNodes || ClusterCount == 0u)
	{
		return KGPUDrivenInvalidMeshId;
	}
	for (std::uint32_t Slot = 0; Slot < KMaxHierarchyAssetSlots; ++Slot)
	{
		FHierarchyAsset& Asset = HierarchyAssets[Slot];
		if (Asset.bLive)
		{
			continue;
		}
		Asset.Nodes.assign(Nodes.begin(), Nodes.end());
		Asset.RootCount = (std::min)((std::max)(RootCount, 1u),
			static_cast<std::uint32_t>(Asset.Nodes.size()));
		Asset.ClusterCount = ClusterCount;
		// The absolute range id: a leaf band's `FirstCluster` is asset-relative, and the candidate mask is
		// indexed by the ABSOLUTE mesh range the flat cull will read (`FirstRangeId + ClusterIndex`).
		Asset.FirstRangeId = FirstRangeId;
		Asset.bLive = true;
		if (!UploadHierarchyNodes())
		{
			Asset.bLive = false;
			Asset.Nodes.clear();
			return KGPUDrivenInvalidMeshId;
		}
		return Slot;
	}
	return KGPUDrivenInvalidMeshId;
}

void FGPUDrivenModule::ReleaseHierarchyAssetSlot(std::uint32_t Slot)
{
	if (Slot >= KMaxHierarchyAssetSlots || !HierarchyAssets[Slot].bLive)
	{
		return;
	}
	HierarchyAssets[Slot].bLive  = false;
	HierarchyAssets[Slot].RootCount = 0;
	HierarchyAssets[Slot].ClusterCount = 0;
	HierarchyAssets[Slot].FirstRangeId = KGPUDrivenInvalidMeshId;
	HierarchyAssets[Slot].Nodes.clear();
	HierarchyAssets[Slot].Nodes.shrink_to_fit();
	(void)UploadHierarchyNodes();
}

bool FGPUDrivenModule::UploadHierarchyNodes()
{
	if (RHI == nullptr)
	{
		return false;
	}

	// The pool is rebuilt WHOLE from the live slots: the descriptor table holds ONE record per slot and the
	// node records follow it, so releasing slot 3 renumbers nothing (the slot is simply marked dead) and a
	// node index is `KMaxHierarchyAssetSlots + runningOffset`. That is what keeps "a released asset can never
	// be reached from a stale range" true without an index remap.
	std::vector<FNanoHierarchyNode> Records;
	std::uint32_t                   Cursor = KMaxHierarchyAssetSlots;
	std::uint32_t                   NodeTotal = 0;
	std::uint32_t                   AssetTotal = 0;
	for (std::uint32_t Slot = 0; Slot < KMaxHierarchyAssetSlots; ++Slot)
	{
		FHierarchyAsset& Asset = HierarchyAssets[Slot];
		if (!Asset.bLive)
		{
			continue;
		}
		Asset.FirstNode = Cursor;
		Cursor += static_cast<std::uint32_t>(Asset.Nodes.size());
		NodeTotal += static_cast<std::uint32_t>(Asset.Nodes.size());
		++AssetTotal;
	}
	Records.assign(static_cast<std::size_t>(Cursor), FNanoHierarchyNode{});
	for (std::uint32_t Slot = 0; Slot < KMaxHierarchyAssetSlots; ++Slot)
	{
		const FHierarchyAsset& Asset = HierarchyAssets[Slot];
		if (!Asset.bLive)
		{
			continue;
		}
		// The DESCRIPTOR is the same 128 B record shape: `Bounds = (FirstNode, NodeCount, RootCount,
		// FirstRangeId)` and `ChildrenStartIndex = ClusterCount`. One GLSL struct therefore serves both roles.
		FNanoHierarchyNode& Desc = Records[Slot];
		Desc = FNanoHierarchyNode{};
		Desc.Bounds = FVec4{ static_cast<float>(Asset.FirstNode),
			static_cast<float>(Asset.Nodes.size()), static_cast<float>(Asset.RootCount),
			static_cast<float>(Asset.FirstRangeId) };
		Desc.ChildrenStartIndex = Asset.ClusterCount;
		std::copy(Asset.Nodes.begin(), Asset.Nodes.end(),
			Records.begin() + static_cast<std::ptrdiff_t>(Asset.FirstNode));
	}

	HierarchyNodeCount = NodeTotal;
	HierarchyAssetCount = AssetTotal;

	const std::uint64_t RequiredBytes = static_cast<std::uint64_t>(Records.size()) * sizeof(FNanoHierarchyNode);
	if (!HierarchyNodeBuffer.IsValid() || HierarchyNodeCapacityBytes < RequiredBytes)
	{
		if (HierarchyNodeBuffer.IsValid())
		{
			RHI->DestroyBuffer(HierarchyNodeBuffer);
			HierarchyNodeBuffer = {};
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = RequiredBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.HierarchyNodes";
		HierarchyNodeBuffer = RHI->CreateBuffer(Desc);
		HierarchyNodeCapacityBytes = RequiredBytes;
		if (!HierarchyNodeBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the hierarchy node pool could not be created ({} B)", RequiredBytes);
			return false;
		}
	}
	if (RequiredBytes == 0u)
	{
		return true;
	}
	// Registration is a FRAME-BOUNDARY call (a level load), so this blocking staging upload is the documented
	// place for it -- never a per-frame cost.
	if (!RHI->UploadBuffer(HierarchyNodeBuffer,
			std::as_bytes(std::span<const FNanoHierarchyNode>(Records.data(), Records.size()))))
	{
		MAHO_LOG_ERROR("GPUDriven", "the hierarchy node pool upload failed ({} records)", Records.size());
		return false;
	}
	MAHO_LOG_INFO("GPUDriven", "node layer: {} node(s) across {} asset(s) resident in the pool ({} B)",
		NodeTotal, AssetTotal, static_cast<unsigned long long>(RequiredBytes));
	return true;
}

bool FGPUDrivenModule::EnsureHierarchyCullPipeline()
{
	if (HierarchyCullPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	const std::string Source = Detail::BuildHierarchyCullShaderSource();
	if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.HierarchyCull",
			HierarchyCullSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the node-layer traversal stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = HierarchyCullSpirv;
	Desc.PushConstantBytes          = 0;
	Desc.UniformBindingCount        = 1; // binding 0 = the view block (shared with the flat cull)
	Desc.SampledTextureBindingCount = 1; // binding 4 = the HZB occluder
	Desc.StorageBufferBindingCount  = 4; // 12 instances, 13 ranges, 14 the mask, 15 the node pool
	Desc.DebugName                  = "GPUDriven.HierarchyCull";
	HierarchyCullPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!HierarchyCullPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the node-layer traversal pipeline could not be created");
		return false;
	}
	return true;
}

FTaskHandle FGPUDrivenModule::AddHierarchyCullPass(IRDGBuilder& RDG, const FWave3PassContext& Context)
{
	if (!Context.bHierarchy || Context.MaskWords == 0u || !HierarchyNodeBuffer.IsValid()
		|| HierarchyNodeCount == 0u || !EnsureHierarchyCullPipeline())
	{
		return {};
	}
	const std::uint32_t InstanceCount =
		static_cast<std::uint32_t>((std::max)(Context.ViewBlock.Params.X, 0.0f));
	if (InstanceCount == 0u)
	{
		return {};
	}
	// The mask lives in the command buffer the flat cull already owns, right after the four bucket windows and
	// the shared deferred queue (`bucketCapacity * 21` words = `4 * capacity * 5` command words + `capacity`).
	const std::uint64_t MaskOffsetBytes = static_cast<std::uint64_t>(Context.BucketCapacity) * 21ull * 4ull;
	const std::uint64_t MaskBytes = static_cast<std::uint64_t>(Context.MaskWords) * 4ull;
	const FRHIBufferHandle NodeBuffer = HierarchyNodeBuffer;
	const std::uint32_t    ViewIndex   = Context.ViewIndex;
	const std::size_t      Slot        = Context.Slot;
	const FTaskHandle      Dependency  = Context.Dependency;
	const bool             bOcclusion  = Context.bOcclusion;

	return RDG.AddPass("GPUDriven.HierarchyCull",
		[this, Context, NodeBuffer, MaskOffsetBytes, MaskBytes, InstanceCount, ViewIndex, Slot, Dependency,
			bOcclusion](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
			Pass.WriteBuffer(Context.Commands, ERHIBufferState::StorageReadWrite);
			if (bOcclusion && Context.Occluder.IsValid())
			{
				Pass.ReadTexture(Context.Occluder, ERHITextureState::ShaderRead);
			}

			return [this, Context, NodeBuffer, MaskOffsetBytes, MaskBytes, InstanceCount, ViewIndex, Slot,
					   bOcclusion](const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle SceneBuffer = PassContext.GetRHIBuffer(Context.Scene);
				const FRHIBufferHandle RangeBuffer = PassContext.GetRHIBuffer(Context.MeshRanges);
				const FRHIBufferHandle CommandBuffer = PassContext.GetRHIBuffer(Context.Commands);
				if (!SceneBuffer.IsValid() || !RangeBuffer.IsValid() || !CommandBuffer.IsValid()
					|| !HierarchyCullPipeline.IsValid() || !CullViewBuffers[ViewIndex][Slot].IsValid())
				{
					return;
				}

				// The view block is uploaded HERE when no earlier pass of this frame claimed it (the TLAS
				// traverse does). Exactly ONE writer per (view, slot): two passes of one frame execute on
				// parallel workers, so two memcpys of the same mapped buffer would publish whichever ran last.
				if (!Context.bViewBlockUploaded)
				{
					(void)RHI->UploadBuffer(CullViewBuffers[ViewIndex][Slot],
						std::as_bytes(std::span<const FGPUDrivenCullView>(&Context.ViewBlock, 1)));
				}

				// Clear the candidate mask: a bit that survives from an earlier frame would let the flat cull
				// draw a cluster the node layer never approved.
				List.BufferBarrier(CommandBuffer, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::TransferDst);
				List.FillBuffer(CommandBuffer, MaskOffsetBytes, MaskBytes, 0u);
				List.BufferBarrier(CommandBuffer, ERHIBufferState::TransferDst,
					ERHIBufferState::StorageReadWrite);

				List.BindComputePipeline(HierarchyCullPipeline);
				List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
				List.BindSampledTexture(0, (bOcclusion && PassContext.GetRHITexture(Context.Occluder).IsValid())
						? PassContext.GetRHITexture(Context.Occluder) : HzbFallback,
					ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, SceneBuffer);
				List.BindStorageBuffer(1, RangeBuffer);
				List.BindStorageBuffer(2, CommandBuffer);
				List.BindStorageBuffer(3, NodeBuffer);
				// ONE WORKGROUP PER INSTANCE (not per cluster): the 64 lanes of a group drain the asset's
				// node queue together, which is why the launched thread count is a function of the instance
				// count instead of `instances x clusters`.
				List.Dispatch(InstanceCount, 1u, 1u);
			};
		});
}

// -- NM-10 / NM-16a: VisBuffer64, the SW rasteriser and the depth bridge ------------------------

// Plan B: the NanoObject queue's pipelines, stats mirror and the three recorded passes.

void FGPUDrivenModule::ReleaseNanoObjectResources(IRHI& Device)
{
	for (FRHIBufferHandle& Mirror : NanoStatsMirrors)
	{
		if (Mirror.IsValid())
		{
			Device.DestroyBuffer(Mirror);
		}
		Mirror = {};
	}
	NanoInstanceCullPipeline = {};
	NanoNodeBfsPipeline     = {};
	NanoClusterCullPipeline = {};
	NanoArgsPipeline        = {};
	NanoInstanceCullSpirv.clear();
	NanoNodeBfsSpirv.clear();
	NanoClusterCullSpirv.clear();
	NanoArgsSpirv.clear();
	bNanoPassRecorded = false;
	NanoStats = FGPUDrivenNanoObjectStats{};
	NanoStats.bEnabled = bNanoObjectQueue;
}

bool FGPUDrivenModule::EnsureNanoStatsMirror(std::uint32_t ViewIndex)
{
	if (RHI == nullptr || ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	if (NanoStatsMirrors[ViewIndex].IsValid())
	{
		return true;
	}
	FRHIBufferDesc Desc{};
	Desc.SizeBytes = static_cast<std::uint64_t>(KNanoHeaderWords) * 4ull;
	Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
	Desc.DebugName = "GPUDriven.NanoStats";
	NanoStatsMirrors[ViewIndex] = RHI->CreateBuffer(Desc);
	if (!NanoStatsMirrors[ViewIndex].IsValid())
	{
		MAHO_LOG_WARN("GPUDriven", "the NanoObject stats mirror could not be created (view {})", ViewIndex);
		return false;
	}
	return true;
}

bool FGPUDrivenModule::EnsureNanoObjectPipelines()
{
	if (NanoInstanceCullPipeline.IsValid() && NanoNodeBfsPipeline.IsValid()
		&& NanoClusterCullPipeline.IsValid() && NanoArgsPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}

	if (!NanoInstanceCullPipeline.IsValid())
	{
		const std::string Source = Detail::BuildNanoInstanceCullShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.NanoInstanceCull",
				NanoInstanceCullSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject instance-cull stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = NanoInstanceCullSpirv;
		Desc.UniformBindingCount       = 1; // binding 0 = the view block
		Desc.SampledTextureBindingCount = 1; // binding 4 = the HZB occluder
		Desc.StorageBufferBindingCount = 4; // 12 instances, 13 ranges, 14 nodes, 15 the queue
		Desc.DebugName                 = "GPUDriven.NanoInstanceCull";
		NanoInstanceCullPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!NanoInstanceCullPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject instance-cull pipeline could not be created");
			return false;
		}
	}
	if (!NanoNodeBfsPipeline.IsValid())
	{
		const std::string Source = Detail::BuildNanoNodeBfsShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.NanoNodeBfs",
				NanoNodeBfsSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject BFS stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = NanoNodeBfsSpirv;
		Desc.UniformBindingCount       = 1;
		Desc.SampledTextureBindingCount = 1;
		Desc.StorageBufferBindingCount = 4; // 12 instances, 13 ranges, 14 the queue, 15 nodes
		Desc.DebugName                 = "GPUDriven.NanoNodeBfs";
		NanoNodeBfsPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!NanoNodeBfsPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject BFS pipeline could not be created");
			return false;
		}
	}
	if (!NanoClusterCullPipeline.IsValid())
	{
		const std::string Source = Detail::BuildNanoClusterCullShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.NanoClusterCull",
				NanoClusterCullSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject cluster-cull stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = NanoClusterCullSpirv;
		Desc.UniformBindingCount       = 1;
		Desc.SampledTextureBindingCount = 1;
		Desc.StorageBufferBindingCount = 4; // 12 instances, 13 ranges, 14 commands, 15 the shared counts
		Desc.DebugName                 = "GPUDriven.NanoClusterCull";
		NanoClusterCullPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!NanoClusterCullPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject cluster-cull pipeline could not be created");
			return false;
		}
	}
	if (!NanoArgsPipeline.IsValid())
	{
		const std::string Source = Detail::BuildNanoArgsShaderSource();
		if (!CompileGpuDrivenStage(Source, EShaderStageType::Compute, "GPUDriven.NanoArgs",
				NanoArgsSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject indirect-argument stage failed to compile");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = NanoArgsSpirv;
		Desc.UniformBindingCount       = 1;
		Desc.StorageBufferBindingCount = 1; // 12 = the queue slice
		Desc.DebugName                 = "GPUDriven.NanoArgs";
		NanoArgsPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!NanoArgsPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the NanoObject indirect-argument pipeline could not be created");
			return false;
		}
	}
	MAHO_LOG_INFO("GPUDriven", "plan-B NanoObject pipeline armed: {} SPIR-V words total",
		NanoInstanceCullSpirv.size() + NanoNodeBfsSpirv.size() + NanoClusterCullSpirv.size()
			+ NanoArgsSpirv.size());
	return true;
}

FTaskHandle FGPUDrivenModule::AddNanoObjectPasses(IRDGBuilder& RDG, const FWave3PassContext& Context,
	std::uint32_t QueueBaseWords, std::uint32_t QueueWords)
{
	if (!Context.bNano || !bNanoObjectQueue || QueueWords == 0u || !EnsureNanoObjectPipelines()
		|| !EnsureNanoStatsMirror(Context.ViewIndex))
	{
		return {};
	}
	const std::uint32_t InstanceCount =
		static_cast<std::uint32_t>((std::max)(Context.ViewBlock.Params.X, 0.0f));
	if (InstanceCount == 0u || !HierarchyNodeBuffer.IsValid())
	{
		return {};
	}

	const std::uint64_t QueueOffsetBytes = static_cast<std::uint64_t>(QueueBaseWords) * 4ull;
	const std::uint64_t QueueBytes       = static_cast<std::uint64_t>(QueueWords) * 4ull;
	const std::uint64_t MirrorBytes      = static_cast<std::uint64_t>(KNanoHeaderWords) * 4ull;
	const FRHIBufferHandle NodeBuffer    = HierarchyNodeBuffer;
	const FRHIBufferHandle StatsMirror   = NanoStatsMirrors[Context.ViewIndex];
	const std::uint32_t ViewIndex        = Context.ViewIndex;
	const std::size_t   Slot             = Context.Slot;
	const FTaskHandle   Dependency       = Context.Dependency;
	const bool          bOcclusion       = Context.bOcclusion;
	const FRDGTextureHandle Occluder     = Context.Occluder;
	const std::uint32_t InstanceGroups   = (InstanceCount + 63u) / 64u;

	FTaskHandle Task;
	{
		Task = RDG.AddPass("GPUDriven.NanoInstanceCull",
			[this, Context, NodeBuffer, QueueOffsetBytes, QueueBytes, InstanceGroups, ViewIndex, Slot,
				Dependency, bOcclusion](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				if (Dependency.IsValid())
				{
					Pass.GetTaskBuilder().DependsOn(Dependency);
				}
				Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
				Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
				Pass.WriteBuffer(Context.Commands, ERHIBufferState::StorageReadWrite);
				if (bOcclusion && Context.Occluder.IsValid())
				{
					Pass.ReadTexture(Context.Occluder, ERHITextureState::ShaderRead);
				}
				return [this, Context, NodeBuffer, QueueOffsetBytes, QueueBytes, InstanceGroups,
						   ViewIndex, Slot, bOcclusion](const FRDGPassContext& PassContext)
				{
					IRHICommandList& List = PassContext.CommandList;
					const FRHIBufferHandle Scene = PassContext.GetRHIBuffer(Context.Scene);
					const FRHIBufferHandle Ranges = PassContext.GetRHIBuffer(Context.MeshRanges);
					const FRHIBufferHandle Command = PassContext.GetRHIBuffer(Context.Commands);
					if (!Scene.IsValid() || !Ranges.IsValid() || !Command.IsValid()
						|| !NanoInstanceCullPipeline.IsValid()
						|| !CullViewBuffers[ViewIndex][Slot].IsValid())
					{
						return;
					}
					// The queue header is THIS pass's to clear: every counter / indirect argument below
					// is therefore owned by the current frame, never a leftover.
					List.BufferBarrier(Command, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::TransferDst);
					List.FillBuffer(Command, QueueOffsetBytes,
						static_cast<std::uint64_t>(KNanoHeaderWords) * 4ull, 0u);
					List.BufferBarrier(Command, ERHIBufferState::TransferDst,
						ERHIBufferState::StorageReadWrite);
					// ONE writer per (view, slot) per frame: the flat cull already published this block
					// (it runs BEFORE this pass), so the Nano pass must not memcpy it again.
					List.BindComputePipeline(NanoInstanceCullPipeline);
					List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
					List.BindSampledTexture(0,
						(bOcclusion && PassContext.GetRHITexture(Context.Occluder).IsValid())
							? PassContext.GetRHITexture(Context.Occluder) : HzbFallback,
						ERHISamplerType::NearestClamp);
					List.BindStorageBuffer(0, Scene);
					List.BindStorageBuffer(1, Ranges);
					List.BindStorageBuffer(2, NodeBuffer);
					List.BindStorageBuffer(3, Command, QueueOffsetBytes, QueueBytes);
					List.Dispatch(InstanceGroups, 1u, 1u);
				};
			});
	}
	if (!Task.IsValid())
	{
		return {};
	}

	// The BFS: 14 bounded layers, each a 1-thread argument publish + an indirect dispatch. There is no
	// cross-workgroup dependency inside a layer, so the only ordering is the explicit barrier pair.
	const FTaskHandle InstanceTask = Task;
	Task = RDG.AddPass("GPUDriven.NanoNodeBfs",
		[this, Context, NodeBuffer, QueueOffsetBytes, QueueBytes, ViewIndex, Slot, bOcclusion,
			InstanceTask](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(InstanceTask);
			Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
			Pass.WriteBuffer(Context.Commands, ERHIBufferState::StorageReadWrite);
			if (bOcclusion && Context.Occluder.IsValid())
			{
				Pass.ReadTexture(Context.Occluder, ERHITextureState::ShaderRead);
			}
			return [this, Context, NodeBuffer, QueueOffsetBytes, QueueBytes, ViewIndex, Slot,
					   bOcclusion](const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle Scene = PassContext.GetRHIBuffer(Context.Scene);
				const FRHIBufferHandle Ranges = PassContext.GetRHIBuffer(Context.MeshRanges);
				const FRHIBufferHandle Command = PassContext.GetRHIBuffer(Context.Commands);
				if (!Scene.IsValid() || !Ranges.IsValid() || !Command.IsValid()
					|| !NanoNodeBfsPipeline.IsValid() || !NanoArgsPipeline.IsValid()
					|| !CullViewBuffers[ViewIndex][Slot].IsValid())
				{
					return;
				}
				const FRHIBufferHandle ViewBuffer = CullViewBuffers[ViewIndex][Slot];
				const FRHITextureHandle Hzb = (bOcclusion
						&& PassContext.GetRHITexture(Context.Occluder).IsValid())
					? PassContext.GetRHITexture(Context.Occluder) : HzbFallback;
				for (std::uint32_t Level = 0u; Level < KNanoMaxLevels; ++Level)
				{
					List.BindComputePipeline(NanoArgsPipeline);
					List.BindUniformBuffer(0, ViewBuffer);
					List.BindStorageBuffer(0, Command, QueueOffsetBytes, QueueBytes);
					List.Dispatch(1u, 1u, 1u);
					// The arguments were just written by a dispatch: the indirect read must observe them.
					List.BufferBarrier(Command, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::IndirectRead);

					List.BindComputePipeline(NanoNodeBfsPipeline);
					List.BindUniformBuffer(0, ViewBuffer);
					List.BindSampledTexture(0, Hzb, ERHISamplerType::NearestClamp);
					List.BindStorageBuffer(0, Scene);
					List.BindStorageBuffer(1, Ranges);
					List.BindStorageBuffer(2, Command, QueueOffsetBytes, QueueBytes);
					List.BindStorageBuffer(3, NodeBuffer);
					List.DispatchIndirect(Command, QueueOffsetBytes
						+ static_cast<std::uint64_t>(KNanoWordBfsArgs) * 4ull);
					// The layer's queue / cluster writes must be visible to the NEXT layer's compute.
					List.BufferBarrier(Command, ERHIBufferState::IndirectRead,
						ERHIBufferState::StorageReadWrite);
				}
				// The final probe sizes the cluster dispatch from the CONVERGED cluster count.
				List.BindComputePipeline(NanoArgsPipeline);
				List.BindUniformBuffer(0, ViewBuffer);
				List.BindStorageBuffer(0, Command, QueueOffsetBytes, QueueBytes);
				List.Dispatch(1u, 1u, 1u);
			};
		});
	if (!Task.IsValid())
	{
		return {};
	}

	// Pass C: the exact per-cluster cut + cone + HZB, writing the SAME bucket windows the flat cull uses.
	const FTaskHandle BfsTask = Task;
	Task = RDG.AddPass("GPUDriven.NanoClusterCull",
		[this, Context, QueueOffsetBytes, QueueBytes, MirrorBytes, StatsMirror, ViewIndex, Slot,
			bOcclusion, BfsTask](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.GetTaskBuilder().DependsOn(BfsTask);
			Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
			Pass.WriteBuffer(Context.Commands, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(Context.Count, ERHIBufferState::StorageReadWrite);
			if (bOcclusion && Context.Occluder.IsValid())
			{
				Pass.ReadTexture(Context.Occluder, ERHITextureState::ShaderRead);
			}
			return [this, Context, QueueOffsetBytes, QueueBytes, MirrorBytes, StatsMirror, ViewIndex,
					   Slot, bOcclusion](const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle Scene = PassContext.GetRHIBuffer(Context.Scene);
				const FRHIBufferHandle Ranges = PassContext.GetRHIBuffer(Context.MeshRanges);
				const FRHIBufferHandle Command = PassContext.GetRHIBuffer(Context.Commands);
				const FRHIBufferHandle Count = PassContext.GetRHIBuffer(Context.Count);
				if (!Scene.IsValid() || !Ranges.IsValid() || !Command.IsValid() || !Count.IsValid()
					|| !NanoClusterCullPipeline.IsValid()
					|| !CullViewBuffers[ViewIndex][Slot].IsValid())
				{
					return;
				}
				// The BFS left the buffer in a shader-read/write state; make that explicit for the
				// consumer below and for validation (a same-state barrier still records the memory edge).
				List.BufferBarrier(Command, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::StorageReadWrite);
				List.BindComputePipeline(NanoClusterCullPipeline);
				List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
				List.BindSampledTexture(0,
					(bOcclusion && PassContext.GetRHITexture(Context.Occluder).IsValid())
						? PassContext.GetRHITexture(Context.Occluder) : HzbFallback,
					ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, Scene);
				List.BindStorageBuffer(1, Ranges);
				List.BindStorageBuffer(2, Command);
				List.BindStorageBuffer(3, Count);
				List.DispatchIndirect(Command, QueueOffsetBytes
					+ static_cast<std::uint64_t>(KNanoWordClusterArgs) * 4ull);

				// Publish the plan-B counters into the small host-visible mirror (never a blocking read).
				if (StatsMirror.IsValid())
				{
					List.BufferBarrier(Command, ERHIBufferState::StorageReadWrite,
						ERHIBufferState::TransferSrc);
					List.CopyBuffer(Command, StatsMirror, MirrorBytes, QueueOffsetBytes, 0u);
					List.BufferBarrier(Command, ERHIBufferState::TransferSrc,
						ERHIBufferState::StorageReadWrite);
				}
			};
		});

	if (Task.IsValid())
	{
		bNanoPassRecorded = true;
	}
	return Task;
}

bool FGPUDrivenModule::EnsureVisBuffer64(std::uint32_t Width, std::uint32_t Height,
	std::uint32_t ViewIndex)
{
	if (RHI == nullptr || Width == 0u || Height == 0u || ViewIndex >= KGPUDrivenMaxViews)
	{
		return false;
	}
	// The whole 64-bit `atomicMax` path is gated on the hardware feature: a device without
	// `shaderBufferInt64Atomics` keeps the hardware rasteriser and never allocates this buffer.
	if (!RHI->GetCapabilities().bShaderBufferInt64Atomics)
	{
		return false;
	}
	FRHIBufferHandle& Buffer = VisBuffer64Buffers[ViewIndex];
	if (Buffer.IsValid() && VisBuffer64Widths[ViewIndex] == Width
		&& VisBuffer64Heights[ViewIndex] == Height)
	{
		return true;
	}
	if (Buffer.IsValid())
	{
		// A resize happens at a frame boundary, but an earlier ring slot may still be `atomicMax`-ing into the
		// old buffer, so the retirement goes through the epoch-gated queue -- never an inline destroy.
		if (RHI->IsInitialized())
		{
			DeferredDestroy.EnqueueBuffer(Buffer, RHI->GetCurrentFrameEpoch(), *RHI);
		}
		else
		{
			RHI->DestroyBuffer(Buffer);
		}
	}
	Buffer = {};

	FRHIBufferDesc Desc{};
	Desc.SizeBytes = static_cast<std::uint64_t>(Width) * static_cast<std::uint64_t>(Height)
		* sizeof(std::uint64_t);
	Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	Desc.Memory    = ERHIMemoryUsage::GpuOnly;
	Desc.DebugName = "GPUDriven.VisBuffer64";
	Buffer = RHI->CreateBuffer(Desc);
	if (!Buffer.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the 64-bit visibility buffer could not be created ({}x{})", Width, Height);
		return false;
	}
	VisBuffer64Widths[ViewIndex]  = Width;
	VisBuffer64Heights[ViewIndex] = Height;
	return true;
}

void FGPUDrivenModule::ReleaseVisBuffer64(IRHI& Device)
{
	for (FRHIBufferHandle& Buffer : VisBuffer64Buffers)
	{
		if (Buffer.IsValid())
		{
			Device.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	VisBuffer64Widths  = {};
	VisBuffer64Heights = {};
	bSwRasterPassRecorded = false;
	bEmitDepthRecorded    = false;
	bThinNormalRecorded   = false;
	LastSwClusterCount    = 0;
	LastHwClusterCount    = 0;
}

bool FGPUDrivenModule::EnsureSwRasterPipelines(ERHIFormat DepthFormat)
{
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	if (!SwRasterPipeline.IsValid())
	{
		// Body + the generated `FGPUDrivenCullView` declaration spliced at the kernel's marker (the SAME
		// 256 B upload the flat cull filled in, so `uSw` is the tuple this frame published).
		const std::string SwRasterSource = Detail::BuildSwRasterShaderSource();
		if (!CompileGpuDrivenStage(SwRasterSource, EShaderStageType::Compute, "GPUDriven.SwRaster",
				SwRasterSpirv))
		{
			MAHO_LOG_ERROR("GPUDriven", "the software rasteriser stage failed to compile (int64 atomics)");
			return false;
		}
		FRHIComputePipelineDesc Desc{};
		Desc.ComputeSpirv              = SwRasterSpirv;
		Desc.UniformBindingCount       = 1; // binding 0 = the view block (shared with the flat cull)
		Desc.StorageBufferBindingCount = 4; // 12 jobs, 13 indices, 14 vertices, 15 the 64-bit target
		Desc.DebugName                 = "GPUDriven.SwRaster";
		SwRasterPipeline = Render->GetOrCreateComputePipeline(Desc);
		if (!SwRasterPipeline.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the software rasteriser pipeline could not be created");
			return false;
		}
	}
	if (FindEmitDepthPipeline(DepthFormat).IsValid())
	{
		return true;
	}
	// The VERTEX stage is the SAME `GPUDriven.VisResolveVertex` program the colour resolve compiles -- one
	// full-screen triangle, same bytes, same content key -- so the library answers it from its cache instead
	// of a third pipeline carrying a second copy of a stage it already has.
	if (!CompileGpuDrivenStage(Detail::BuildVisResolveVertexShaderSource(),
			EShaderStageType::Vertex, "GPUDriven.VisResolveVertex", EmitDepthVertexSpirv)
		|| !CompileGpuDrivenStage(Detail::BuildEmitDepthTargetsFragmentSource(),
			EShaderStageType::Fragment, "GPUDriven.EmitDepthTargetsFragment", EmitDepthFragmentSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the depth-bridge stages failed to compile");
		return false;
	}
	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv   = std::span<const std::uint32_t>(EmitDepthVertexSpirv);
	Desc.FragmentSpirv = std::span<const std::uint32_t>(EmitDepthFragmentSpirv);
	// NO vertex bindings and NO attributes: the pass is `Draw(3, 1, 0, 0)`.
	Desc.ColorFormat       = ERHIFormat::R32G32_UInt;
	Desc.DepthFormat       = DepthFormat;
	Desc.PushConstantBytes = Detail::KEmitDepthPushBlockBytes;
	Desc.StorageBufferBindingCount = 2; // 12 = VisBuffer64, 13 = the instance table
	Desc.bDepthTest        = true;
	Desc.bDepthWrite       = true;
	// Reverse-Z with `GreaterOrEqual`: a software pixel overrides the hardware one only when it is NEARER (or
	// exactly equal), which is the "nearest wins" rule the 64-bit record already encoded.
	Desc.DepthCompareOp    = ERHICompareOp::GreaterOrEqual;
	Desc.CullMode          = ERHICullMode::None;
	Desc.DebugName         = "GPUDriven.EmitDepthTargets";
	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the depth-bridge pipeline could not be created");
		return false;
	}
	EmitDepthPipelines.push_back(FEmitDepthPipelineEntry{ DepthFormat, Created });
	return true;
}

FRHIPipelineHandle FGPUDrivenModule::FindEmitDepthPipeline(ERHIFormat DepthFormat) const noexcept
{
	for (const FEmitDepthPipelineEntry& Entry : EmitDepthPipelines)
	{
		if (Entry.DepthFormat == DepthFormat)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

FTaskHandle FGPUDrivenModule::AddSwRasterPass(IRDGBuilder& RDG, const FWave3PassContext& Context)
{
	if (!Context.bSwRaster || !SwRasterPipeline.IsValid() || !VisBuffer64Buffers[Context.ViewIndex].IsValid()
		|| !IndexBuffer.IsValid() || !VisVertexBuffer.IsValid())
	{
		return {};
	}
	const std::uint32_t InstanceCount =
		static_cast<std::uint32_t>((std::max)(Context.ViewBlock.Params.X, 0.0f));
	if (InstanceCount == 0u)
	{
		return {};
	}
	const std::uint32_t SwBaseWords = SwJobBaseWords(Context.BucketCapacity, Context.MaskWords);
	const std::uint64_t SwOffsetBytes = static_cast<std::uint64_t>(SwBaseWords) * 4ull;
	const std::uint64_t SwWindowBytes  = static_cast<std::uint64_t>(InstanceCount) * KSwJobBytes;
	const std::uint32_t Groups = (InstanceCount + 63u) / 64u;

	FRHIBufferDesc VisDesc{};
	VisDesc.SizeBytes = static_cast<std::uint64_t>(VisBuffer64Widths[Context.ViewIndex])
		* static_cast<std::uint64_t>(VisBuffer64Heights[Context.ViewIndex]) * sizeof(std::uint64_t);
	VisDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	VisDesc.DebugName = "GPUDriven.VisBuffer64";
	const FRDGBufferHandle Vis64 = RDG.ImportExternalBuffer("GPUDriven.VisBuffer64",
		VisBuffer64Buffers[Context.ViewIndex], VisDesc, ERHIBufferState::StorageReadWrite);

	const FRHIBufferHandle Index   = IndexBuffer;
	const FRHIBufferHandle Vertices = VisVertexBuffer;
	const std::uint32_t    ViewIndex = Context.ViewIndex;
	const std::size_t      Slot      = Context.Slot;
	const FTaskHandle      Dependency = Context.Dependency;
	const bool             bOcclusion = Context.bOcclusion;

	return RDG.AddPass("GPUDriven.SwRaster",
		[this, Context, Vis64, SwOffsetBytes, SwWindowBytes, Groups, Index, Vertices, ViewIndex, Slot,
			Dependency, bOcclusion, InstanceCount](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.WriteBuffer(Vis64, ERHIBufferState::StorageReadWrite);
			Pass.ReadBuffer(Context.Commands, ERHIBufferState::ShaderRead);
			if (bOcclusion && Context.Occluder.IsValid())
			{
				Pass.ReadTexture(Context.Occluder, ERHITextureState::ShaderRead);
			}

			return [this, Context, Vis64, SwOffsetBytes, SwWindowBytes, Groups, Index, Vertices, ViewIndex,
					   Slot, InstanceCount](const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle CommandBuffer = PassContext.GetRHIBuffer(Context.Commands);
				const FRHIBufferHandle Vis64Buffer   = PassContext.GetRHIBuffer(Vis64);
				if (!CommandBuffer.IsValid() || !Vis64Buffer.IsValid() || !SwRasterPipeline.IsValid()
					|| !CullViewBuffers[ViewIndex][Slot].IsValid())
				{
					return;
				}
				// The FIRST thing the frame does to the 64-bit target: zero it. Under Reverse-Z `0` IS the far
				// plane, so an all-zero buffer is exactly "no software fragment reached this pixel" -- the
				// clear needs no special value and the bridge tests `packed == 0` for "leave the hardware
				// depth alone".
				List.BufferBarrier(Vis64Buffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
				List.FillBuffer(Vis64Buffer, 0u, 0u, 0u);
				List.BufferBarrier(Vis64Buffer, ERHIBufferState::TransferDst,
					ERHIBufferState::StorageReadWrite);

				List.BindComputePipeline(SwRasterPipeline);
				List.BindUniformBuffer(0, CullViewBuffers[ViewIndex][Slot]);
				// The job window is bound with an OFFSET so job 0 is byte 0 of the view: the window is aligned
				// to 256 B by `SwJobBaseWords`, which is Vulkan's guaranteed offset alignment.
				List.BindStorageBuffer(0, CommandBuffer, SwOffsetBytes, SwWindowBytes);
				List.BindStorageBuffer(1, Index);
				List.BindStorageBuffer(2, Vertices);
				List.BindStorageBuffer(3, Vis64Buffer);
				List.Dispatch(Groups, 1u, 1u);
				(void)InstanceCount;
			};
		});
}

FTaskHandle FGPUDrivenModule::AddEmitDepthTargetsPass(IRDGBuilder& RDG, const FWave3PassContext& Context)
{
	if (!Context.bSwRaster || !VisBuffer64Buffers[Context.ViewIndex].IsValid()
		|| !Context.VisBuffer.IsValid() || !Context.Depth.IsValid())
	{
		return {};
	}
	const FRHIPipelineHandle Pipeline = FindEmitDepthPipeline(RDG.GetTextureFormat(Context.Depth));
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_WARN("GPUDriven",
			"the depth bridge has no pipeline for the view's depth format: the software rasteriser's pixels "
			"stay out of the shared hardware depth this frame");
		return {};
	}
	FRHIBufferDesc VisDesc{};
	VisDesc.SizeBytes = static_cast<std::uint64_t>(VisBuffer64Widths[Context.ViewIndex])
		* static_cast<std::uint64_t>(VisBuffer64Heights[Context.ViewIndex]) * sizeof(std::uint64_t);
	VisDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	VisDesc.DebugName = "GPUDriven.VisBuffer64";
	const FRDGBufferHandle Vis64 = RDG.ImportExternalBuffer("GPUDriven.VisBuffer64",
		VisBuffer64Buffers[Context.ViewIndex], VisDesc, ERHIBufferState::StorageReadWrite);

	const std::uint32_t InstanceCount =
		static_cast<std::uint32_t>((std::max)(Context.ViewBlock.Params.X, 0.0f));
	FGPUDrivenEmitDepthPush Push{};
	Push.Params = FVec4{ static_cast<float>(Context.Extent.Width),
		static_cast<float>(Context.Extent.Height), static_cast<float>(InstanceCount), 0.0f };
	const FTaskHandle Dependency = Context.Dependency;

	return RDG.AddPass("GPUDriven.EmitDepthTargets",
		[this, Context, Vis64, Pipeline, Push, InstanceCount, Dependency](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadBuffer(Vis64, ERHIBufferState::ShaderRead);
			Pass.WriteTexture(Context.VisBuffer, ERHITextureState::ColorAttachment);
			Pass.WriteTexture(Context.Depth, ERHITextureState::DepthStencilAttachment);

			return [this, Context, Vis64, Pipeline, Push, InstanceCount](
				const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle Vis64Buffer = PassContext.GetRHIBuffer(Vis64);
				const FRHIBufferHandle SceneBuffer = PassContext.GetRHIBuffer(Context.Scene);
				const FRHITextureHandle Target     = PassContext.GetRHITexture(Context.VisBuffer);
				const FRHITextureHandle Depth      = PassContext.GetRHITexture(Context.Depth);
				if (!Vis64Buffer.IsValid() || !SceneBuffer.IsValid() || !Target.IsValid() || !Depth.IsValid()
					|| !Pipeline.IsValid())
				{
					return;
				}

				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture  = Target;
				ColorAttachment.LoadOp   = ERHILoadOp::Load; // the hardware pass already wrote the HW ids
				ColorAttachment.StoreOp  = ERHIStoreOp::Store;

				FRHIRenderingDepthAttachment DepthAttachment{};
				DepthAttachment.Texture    = Depth;
				DepthAttachment.LoadOp     = ERHILoadOp::Load; // NEVER clear: the hardware depth stays
				DepthAttachment.StoreOp    = ERHIStoreOp::Store;
				DepthAttachment.ClearDepth = 0.0f;

				FRHIRenderingInfo Info{};
				Info.RenderArea       = Context.Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = &DepthAttachment;
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Context.Extent.Width),
					static_cast<float>(Context.Extent.Height));
				List.SetScissor(0, 0, Context.Extent.Width, Context.Extent.Height);
				List.BindPipeline(Pipeline);
				List.BindStorageBuffer(0, Vis64Buffer);
				List.BindStorageBuffer(1, SceneBuffer);
				List.PushConstants(Pipeline, 0, Detail::KEmitDepthPushBlockBytes, &Push);
				List.Draw(3u, 1u, 0u, 0u);
				List.EndRendering();
			};
		});
}



// -- NM-16b/c: material tile binning + the auxiliary thin normal / roughness resolve ------------

bool FGPUDrivenModule::EnsureMaterialClassifyPipeline()
{
	if (MaterialClassifyPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	if (!CompileGpuDrivenStage(Detail::BuildMaterialClassifyShaderSource(),
			EShaderStageType::Compute, "GPUDriven.MaterialClassify", MaterialClassifySpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the material tile classifier stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv               = MaterialClassifySpirv;
	Desc.PushConstantBytes          = Detail::KClassifyPushBlockBytes;
	Desc.SampledTextureBindingCount = 1; // binding 4 = the visibility buffer
	Desc.StorageBufferBindingCount  = 4; // 12 instances, 13 ranges, 14 bins, 15 the tile bin list
	Desc.DebugName                  = "GPUDriven.MaterialClassify";
	MaterialClassifyPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!MaterialClassifyPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the material tile classifier pipeline could not be created");
		return false;
	}
	return true;
}

FRHIPipelineHandle FGPUDrivenModule::FindThinNormalPipeline(ERHIFormat ColorFormat) const noexcept
{
	for (const FThinNormalPipelineEntry& Entry : ThinNormalPipelines)
	{
		if (Entry.ColorFormat == ColorFormat)
		{
			return Entry.Pipeline;
		}
	}
	return {};
}

bool FGPUDrivenModule::EnsureThinNormalPipeline(ERHIFormat ColorFormat)
{
	if (FindThinNormalPipeline(ColorFormat).IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	// The colour target is ALWAYS `R32G32_UInt` here: this pass reads the visibility buffer and writes the
	// auxiliary `{normal, roughness}` image, never the colour image.
	//
	// The stage is assembled (not compiled as the bare literal) because it splices the SAME generated
	// `ResolveView` block `GPUDriven.VisResolve` splices -- the block is uploaded once per view per frame and
	// both stages read it at `set 0, binding 0`, so the auxiliary pass must not carry a second copy of the
	// layout (it did, together with its own `struct Material`, until this block moved into `Shaders/Blocks/`).
	const std::string FragmentSource = Detail::BuildThinNormalFragmentSource();
	// Same shared `GPUDriven.VisResolveVertex` program (and therefore the same cache entry) as the colour
	// resolve and the depth bridge above.
	if (!CompileGpuDrivenStage(Detail::BuildVisResolveVertexShaderSource(),
			EShaderStageType::Vertex, "GPUDriven.VisResolveVertex", ThinNormalVertexSpirv)
		|| !CompileGpuDrivenStage(FragmentSource, EShaderStageType::Fragment,
			"GPUDriven.EmitThinNormalRoughnessFragment", ThinNormalFragmentSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the auxiliary thin normal / roughness stages failed to compile");
		return false;
	}
	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv       = std::span<const std::uint32_t>(ThinNormalVertexSpirv);
	Desc.FragmentSpirv     = std::span<const std::uint32_t>(ThinNormalFragmentSpirv);
	Desc.ColorFormat       = ColorFormat;
	Desc.DepthFormat       = ERHIFormat::Unknown;
	Desc.PushConstantBytes = 0;
	Desc.UniformBindingCount        = 1; // binding 0 = the SAME resolve block the colour resolve binds
	Desc.SampledTextureBindingCount = 1; // binding 4 = the visibility buffer
	Desc.StorageBufferBindingCount  = 4; // 12 instances, 13 ranges, 14 indices, 15 vertices
	Desc.bDepthTest        = false;
	Desc.bDepthWrite       = false;
	Desc.CullMode          = ERHICullMode::None;
	Desc.DebugName         = "GPUDriven.EmitThinNormalRoughness";
	const FRHIPipelineHandle Created = Render->GetOrCreateGraphicsPipeline(Desc);
	if (!Created.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the auxiliary thin normal / roughness pipeline could not be created");
		return false;
	}
	ThinNormalPipelines.push_back(FThinNormalPipelineEntry{ ColorFormat, Created });
	return true;
}

FTaskHandle FGPUDrivenModule::AddMaterialClassifyPass(IRDGBuilder& RDG, const FWave3PassContext& Context)
{
	if (!Context.bClassify || !Context.VisBuffer.IsValid() || !EnsureMaterialClassifyPipeline())
	{
		return {};
	}
	const std::size_t Slot = Context.Slot;
	if (Slot >= KMaxSlots)
	{
		return {};
	}

	// One record per bin PLUS the counter record the kernel publishes into (`active bins`, `tile-bin
	// entries`, `classified pixels`), which is what keeps this pass at four storage buffers.
	const std::uint64_t BinBytes = static_cast<std::uint64_t>(KGPUDrivenMaterialBinTotal + 1u)
		* sizeof(FGPUDrivenMaterialBinGpu);
	const std::uint32_t TilesX = (Context.Extent.Width + 7u) / 8u;
	const std::uint32_t TilesY = (Context.Extent.Height + 7u) / 8u;
	std::uint64_t TileEntries = static_cast<std::uint64_t>(TilesX) * TilesY
		* KMaterialTileBinEntriesPerTile;
	TileEntries = (std::min)(TileEntries, static_cast<std::uint64_t>(1u) << 20u);
	const std::uint64_t TileBytes = TileEntries * sizeof(std::uint32_t) * 2ull;

	if (!MaterialBinBuffers[Slot].IsValid() || MaterialBinCapacityBytes < BinBytes)
	{
		if (MaterialBinBuffers[Slot].IsValid())
		{
			RHI->DestroyBuffer(MaterialBinBuffers[Slot]);
			MaterialBinBuffers[Slot] = {};
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = BinBytes;
		// `GpuToCpu` + `Storage`: the kernel `atomicAdd`s into it and the CPU drains it with an invalidate +
		// memcpy, which is NOT a blocking readback (see `IRHI::ReadbackBuffer`).
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
		Desc.DebugName = "GPUDriven.MaterialBins";
		MaterialBinBuffers[Slot] = RHI->CreateBuffer(Desc);
		if (!MaterialBinBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the material bin buffer could not be created ({} B)", BinBytes);
			return {};
		}
		MaterialBinCapacityBytes = BinBytes;
	}
	if (!MaterialTileBinBuffers[Slot].IsValid() || MaterialTileBinCapacityBytes < TileBytes)
	{
		if (MaterialTileBinBuffers[Slot].IsValid())
		{
			RHI->DestroyBuffer(MaterialTileBinBuffers[Slot]);
			MaterialTileBinBuffers[Slot] = {};
		}
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = TileBytes;
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.MaterialTileBins";
		MaterialTileBinBuffers[Slot] = RHI->CreateBuffer(Desc);
		if (!MaterialTileBinBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the tile bin list could not be created ({} B)", TileBytes);
			return {};
		}
		MaterialTileBinCapacityBytes = TileBytes;
	}

	FRHIBufferDesc BinDesc{};
	BinDesc.SizeBytes = BinBytes;
	BinDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	BinDesc.DebugName = "GPUDriven.MaterialBins";
	const FRDGBufferHandle Bins = RDG.ImportExternalBuffer("GPUDriven.MaterialBins",
		MaterialBinBuffers[Slot], BinDesc, ERHIBufferState::StorageReadWrite);
	FRHIBufferDesc TileDesc{};
	TileDesc.SizeBytes = TileBytes;
	TileDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	TileDesc.DebugName = "GPUDriven.MaterialTileBins";
	const FRDGBufferHandle TileBins = RDG.ImportExternalBuffer("GPUDriven.MaterialTileBins",
		MaterialTileBinBuffers[Slot], TileDesc, ERHIBufferState::StorageReadWrite);
	if (!Bins.IsValid() || !TileBins.IsValid())
	{
		return {};
	}

	FGPUDrivenClassifyPush Push{};
	Push.Params = FVec4{ static_cast<float>(Context.Extent.Width),
		static_cast<float>(Context.Extent.Height), Context.ViewBlock.Params.X, Context.ViewBlock.Params.Z };
	Push.CameraPos = FVec4{ Context.ViewBlock.CameraPos.X, Context.ViewBlock.CameraPos.Y,
		Context.ViewBlock.CameraPos.Z, 0.0f };
	Push.Extra = FVec4{ Context.ViewBlock.LodParams.Z, static_cast<float>(TileEntries), 0.0f, 0.0f };
	const std::uint32_t GroupsX = (std::max)(1u, TilesX);
	const std::uint32_t GroupsY = (std::max)(1u, TilesY);
	const FTaskHandle   Dependency = Context.Dependency;

	return RDG.AddPass("GPUDriven.MaterialClassify",
		[this, Context, Bins, TileBins, Push, GroupsX, GroupsY, BinBytes, Dependency](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadTexture(Context.VisBuffer, ERHITextureState::ShaderRead);
			Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
			Pass.WriteBuffer(Bins, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(TileBins, ERHIBufferState::StorageReadWrite);

			return [this, Context, Bins, TileBins, Push, GroupsX, GroupsY, BinBytes](
				const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle SceneBuffer = PassContext.GetRHIBuffer(Context.Scene);
				const FRHIBufferHandle RangeBuffer = PassContext.GetRHIBuffer(Context.MeshRanges);
				const FRHIBufferHandle BinBuffer   = PassContext.GetRHIBuffer(Bins);
				const FRHIBufferHandle TileBuffer  = PassContext.GetRHIBuffer(TileBins);
				const FRHITextureHandle VisTexture = PassContext.GetRHITexture(Context.VisBuffer);
				if (!SceneBuffer.IsValid() || !RangeBuffer.IsValid() || !BinBuffer.IsValid()
					|| !TileBuffer.IsValid() || !VisTexture.IsValid() || !MaterialClassifyPipeline.IsValid())
				{
					return;
				}
				// Every counter this frame reports belongs to THIS frame: the bin table is cleared first.
				List.BufferBarrier(BinBuffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
				List.FillBuffer(BinBuffer, 0u, BinBytes, 0u);
				List.BufferBarrier(BinBuffer, ERHIBufferState::TransferDst,
					ERHIBufferState::StorageReadWrite);

				List.BindComputePipeline(MaterialClassifyPipeline);
				List.BindSampledTexture(0, VisTexture, ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, SceneBuffer);
				List.BindStorageBuffer(1, RangeBuffer);
				List.BindStorageBuffer(2, BinBuffer);
				List.BindStorageBuffer(3, TileBuffer);
				List.PushComputeConstants(MaterialClassifyPipeline, 0,
					Detail::KClassifyPushBlockBytes, &Push);
				List.Dispatch(GroupsX, GroupsY, 1u);
			};
		});
}

FTaskHandle FGPUDrivenModule::AddThinNormalRoughnessPass(IRDGBuilder& RDG,
	const FWave3PassContext& Context, FRDGTextureHandle ThinTarget,
	const FGPUDrivenVisResolveView& ResolveView)
{
	if (!ThinTarget.IsValid() || !Context.VisBuffer.IsValid())
	{
		return {};
	}
	const ERHIFormat ColorFormat = RDG.GetTextureFormat(ThinTarget);
	if (ColorFormat == ERHIFormat::Unknown || !EnsureThinNormalPipeline(ColorFormat))
	{
		return {};
	}
	const FRHIPipelineHandle Pipeline = FindThinNormalPipeline(ColorFormat);
	const std::size_t Slot = Context.Slot;
	if (!Pipeline.IsValid() || Slot >= KMaxSlots || !VisResolveBuffers[Context.ViewIndex][Slot].IsValid())
	{
		return {};
	}
	const FGPUDrivenVisResolveView Block = ResolveView;
	const std::uint32_t ViewIndex = Context.ViewIndex;
	const FTaskHandle   Dependency = Context.Dependency;

	return RDG.AddPass("GPUDriven.EmitThinNormalRoughness",
		[this, Context, ThinTarget, Pipeline, Block, ViewIndex, Slot, Dependency](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			if (Dependency.IsValid())
			{
				Pass.GetTaskBuilder().DependsOn(Dependency);
			}
			Pass.ReadTexture(Context.VisBuffer, ERHITextureState::ShaderRead);
			Pass.ReadBuffer(Context.Scene, ERHIBufferState::ShaderRead);
			Pass.ReadBuffer(Context.MeshRanges, ERHIBufferState::ShaderRead);
			Pass.WriteTexture(ThinTarget, ERHITextureState::ColorAttachment);

			return [this, Context, ThinTarget, Pipeline, Block, ViewIndex, Slot](
				const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHITextureHandle VisTexture   = PassContext.GetRHITexture(Context.VisBuffer);
				const FRHITextureHandle ThinTexture  = PassContext.GetRHITexture(ThinTarget);
				const FRHIBufferHandle  SceneBuffer  = PassContext.GetRHIBuffer(Context.Scene);
				const FRHIBufferHandle  RangeBuffer  = PassContext.GetRHIBuffer(Context.MeshRanges);
				const FRHIBufferHandle  BlockBuffer  = VisResolveBuffers[ViewIndex][Slot];
				if (!VisTexture.IsValid() || !ThinTexture.IsValid() || !SceneBuffer.IsValid()
					|| !RangeBuffer.IsValid() || !BlockBuffer.IsValid() || !IndexBuffer.IsValid()
					|| !VisVertexBuffer.IsValid() || !Pipeline.IsValid())
				{
					return;
				}
				// The block is written by the COLOUR resolve (this pass depends on it), so a second writer here
				// would race it: the values are identical, but two memcpys of the same buffer on two workers are
				// not. `Block` is captured for diagnostics and to make that contract explicit.
				(void)Block;

				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture  = ThinTexture;
				ColorAttachment.LoadOp   = ERHILoadOp::Clear;
				ColorAttachment.StoreOp  = ERHIStoreOp::Store;
				// A neutral "facing the camera, mid roughness" clear: a pixel no fragment reached keeps a value
				// a deferred reader can use instead of an uninitialised one.
				ColorAttachment.ClearValue = FRHIClearColor{ 0.5f, 0.5f, 1.0f, 0.5f };

				FRHIRenderingInfo Info{};
				Info.RenderArea       = Context.Extent;
				Info.ColorAttachments = std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);
				Info.DepthAttachment  = nullptr;
				List.BeginRendering(Info);
				List.SetViewport(0.0f, 0.0f, static_cast<float>(Context.Extent.Width),
					static_cast<float>(Context.Extent.Height));
				List.SetScissor(0, 0, Context.Extent.Width, Context.Extent.Height);
				List.BindPipeline(Pipeline);
				List.BindUniformBuffer(0, BlockBuffer);
				List.BindSampledTexture(0, VisTexture, ERHISamplerType::NearestClamp);
				List.BindStorageBuffer(0, SceneBuffer);
				List.BindStorageBuffer(1, RangeBuffer);
				List.BindStorageBuffer(2, IndexBuffer);
				List.BindStorageBuffer(3, VisVertexBuffer);
				List.Draw(3u, 1u, 0u, 0u);
				List.EndRendering();
			};
		});
}

void FGPUDrivenModule::DrainMaterialBins()
{
	if (!bMaterialBinsPending || RHI == nullptr || MaterialBinSlot >= KMaxSlots)
	{
		return;
	}
	const FRHIBufferHandle Buffer = MaterialBinBuffers[MaterialBinSlot];
	if (!Buffer.IsValid())
	{
		bMaterialBinsPending = false;
		return;
	}
	// THE gate: never read a bin table whose submission may still be running (`IsFrameEpochComplete` is a
	// monotone epoch comparison, so this can never be a "usually true" heuristic).
	if (!RHI->IsFrameEpochComplete(MaterialBinEpoch))
	{
		return;
	}
	constexpr std::size_t KWordCount = static_cast<std::size_t>(KGPUDrivenMaterialBinTotal + 1u) * 4u;
	std::uint32_t Words[KWordCount] = {};
	std::byte     Bytes[KWordCount * sizeof(std::uint32_t)] = {};
	if (!RHI->ReadbackBuffer(Buffer, Bytes))
	{
		bMaterialBinsPending = false;
		return;
	}
	std::memcpy(Words, Bytes, sizeof(Words));
	bMaterialBinsPending = false;

	MaterialBinning.TotalPixels = Words[static_cast<std::size_t>(KGPUDrivenMaterialBinTotal) * 4u + 2u];
	MaterialBinning.BinCount    = Words[static_cast<std::size_t>(KGPUDrivenMaterialBinTotal) * 4u + 0u];
	MaterialBinning.TileBinEntries = Words[static_cast<std::size_t>(KGPUDrivenMaterialBinTotal) * 4u + 1u];
	MaterialBinning.EmptyBinCount = (MaterialBinning.BinCount <= KGPUDrivenMaterialBinTotal)
		? (KGPUDrivenMaterialBinTotal - MaterialBinning.BinCount) : 0u;
	MaterialBinning.DistinctMaterials = MaterialBinning.BinCount;
	MaterialBinning.MaxBinPixels = 0u;
	for (std::uint32_t Bin = 0u; Bin < KGPUDrivenMaterialBinTotal; ++Bin)
	{
		MaterialBinning.MaxBinPixels = (std::max)(MaterialBinning.MaxBinPixels, Words[Bin * 4u]);
	}
}

// -- Stage 3: the unified CLUSTERED LIGHT GRID --------------------------------------------------

bool FGPUDrivenModule::EnsureClusteredLightResources()
{
	if (RHI == nullptr || SlotCount == 0u)
	{
		return false;
	}
	if (!ClusteredLightGridBuffer.IsValid())
	{
		FRHIBufferDesc Desc{};
		Desc.SizeBytes = ClusteredLightGridBufferBytes();
		Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
		Desc.Memory    = ERHIMemoryUsage::GpuOnly;
		Desc.DebugName = "GPUDriven.ClusteredLightGrid";
		ClusteredLightGridBuffer = RHI->CreateBuffer(Desc);
		if (!ClusteredLightGridBuffer.IsValid())
		{
			MAHO_LOG_ERROR("GPUDriven", "the clustered light grid buffer could not be created ({} B)",
				static_cast<unsigned long long>(ClusteredLightGridBufferBytes()));
			return false;
		}
	}
	const std::uint64_t LightBytes = static_cast<std::uint64_t>(KMaxClusteredLightCapacity)
		* sizeof(FClusteredLightGpu);
	const std::size_t Slots = (std::min)(SlotCount, KMaxSlots);
	for (std::size_t Slot = 0; Slot < Slots; ++Slot)
	{
		if (!ClusteredLightBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = LightBytes;
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "GPUDriven.ClusteredLights";
			ClusteredLightBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!ClusteredLightBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "the clustered light table could not be created (slot {})", Slot);
				return false;
			}
			ClusteredLightCapacityBytes = LightBytes;
		}
		if (!ClusteredLightBlockBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = KClusteredLightGridBlockBytes;
			Desc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
			Desc.DebugName = "GPUDriven.ClusteredLightBlock";
			ClusteredLightBlockBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!ClusteredLightBlockBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "the clustered light block could not be created (slot {})", Slot);
				return false;
			}
		}
		if (!ClusteredLightCounterBuffers[Slot].IsValid())
		{
			FRHIBufferDesc Desc{};
			Desc.SizeBytes = static_cast<std::uint64_t>(KClusteredLightCounterWords) * sizeof(std::uint32_t);
			Desc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
			Desc.Memory    = ERHIMemoryUsage::GpuToCpu;
			Desc.DebugName = "GPUDriven.ClusteredLightCounters";
			ClusteredLightCounterBuffers[Slot] = RHI->CreateBuffer(Desc);
			if (!ClusteredLightCounterBuffers[Slot].IsValid())
			{
				MAHO_LOG_ERROR("GPUDriven", "the clustered light counter mirror could not be created (slot {})",
					Slot);
				return false;
			}
		}
	}
	return true;
}

bool FGPUDrivenModule::EnsureClusteredLightCullPipeline()
{
	if (ClusteredLightCullPipeline.IsValid())
	{
		return true;
	}
	if (Render == nullptr || RHI == nullptr)
	{
		return false;
	}
	// The froxel kernel plus the generated `FClusteredLightGridBlock` declaration
	// (`Shaders/Blocks/ClusteredLightGrid.block`) spliced at its marker.
	const std::string ClusteredLightCullSource = Detail::BuildClusteredLightCullShaderSource();
	if (!CompileGpuDrivenStage(ClusteredLightCullSource, EShaderStageType::Compute,
			"GPUDriven.ClusteredLightCull", ClusteredLightCullSpirv))
	{
		MAHO_LOG_ERROR("GPUDriven", "the clustered light cull stage failed to compile");
		return false;
	}
	FRHIComputePipelineDesc Desc{};
	Desc.ComputeSpirv              = ClusteredLightCullSpirv;
	Desc.UniformBindingCount       = 1; // binding 0 = the grid block
	Desc.StorageBufferBindingCount = 3; // 12 lights, 13 the grid, 14 the counter mirror
	Desc.DebugName                 = "GPUDriven.ClusteredLightCull";
	ClusteredLightCullPipeline = Render->GetOrCreateComputePipeline(Desc);
	if (!ClusteredLightCullPipeline.IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the clustered light cull pipeline could not be created");
		return false;
	}
	return true;
}

FTaskHandle FGPUDrivenModule::AddClusteredLightCullPass(IRDGBuilder& RDG)
{
	if (ClusteredLightCount == 0u || !EnsureClusteredLightResources() || !EnsureClusteredLightCullPipeline())
	{
		return {};
	}
	const std::size_t Slot = (std::min)(LastCullSlot, KMaxSlots - 1u);
	if (!ClusteredLightBuffers[Slot].IsValid() || !ClusteredLightGridBuffer.IsValid()
		|| !ClusteredLightCounterBuffers[Slot].IsValid() || !ClusteredLightBlockBuffers[Slot].IsValid())
	{
		return {};
	}

	FRHIBufferDesc LightDesc{};
	LightDesc.SizeBytes = ClusteredLightCapacityBytes;
	LightDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	LightDesc.DebugName = "GPUDriven.ClusteredLights";
	const FRDGBufferHandle Lights = RDG.ImportExternalBuffer("GPUDriven.ClusteredLights",
		ClusteredLightBuffers[Slot], LightDesc, ERHIBufferState::StorageReadWrite);

	FRHIBufferDesc GridDesc{};
	GridDesc.SizeBytes = ClusteredLightGridBufferBytes();
	GridDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	GridDesc.DebugName = "GPUDriven.ClusteredLightGrid";
	const FRDGBufferHandle Grid = RDG.ImportExternalBuffer("GPUDriven.ClusteredLightGrid",
		ClusteredLightGridBuffer, GridDesc, ERHIBufferState::StorageReadWrite);

	FRHIBufferDesc CounterDesc{};
	CounterDesc.SizeBytes = static_cast<std::uint64_t>(KClusteredLightCounterWords) * sizeof(std::uint32_t);
	CounterDesc.Usage     = ERHIBufferUsage::Storage | ERHIBufferUsage::TransferDst;
	CounterDesc.DebugName = "GPUDriven.ClusteredLightCounters";
	const FRDGBufferHandle Counters = RDG.ImportExternalBuffer("GPUDriven.ClusteredLightCounters",
		ClusteredLightCounterBuffers[Slot], CounterDesc, ERHIBufferState::StorageReadWrite);
	if (!Lights.IsValid() || !Grid.IsValid() || !Counters.IsValid())
	{
		return {};
	}

	// The block is a PURE FUNCTION of the view 0 projection + the grid constants, so it is built here (setup)
	// and memcpy'd into the slot's mapped buffer by the pass body.
	const float Near = (std::max)(0.1f, Views[0].NearPlane > 0.0f ? Views[0].NearPlane : 0.1f);
	const float Far  = 200.0f;
	FClusteredLightGridBlock Block{};
	Block.ViewProj = ClusteredLightViewProj;
	Block.Grid     = FVec4{ static_cast<float>(KClusteredLightGridX),
		static_cast<float>(KClusteredLightGridY), static_cast<float>(KClusteredLightGridZ),
		static_cast<float>(KClusteredLightMaxPerFroxel) };
	// `w` = `Z / log(far / near)`: the ONE precomputed constant `ClusteredLightViewZToSlice` needs, so the
	// kernel does not evaluate two logarithms per light.
	Block.Range = FVec4{ Near, (std::max)(Far, Near * 1.0001f),
		static_cast<float>(ClusteredLightCount),
		static_cast<float>(KClusteredLightGridZ) / std::log((std::max)(Far, Near * 1.0001f) / Near) };
	Block.Offsets = FVec4{ static_cast<float>(ClusteredLightHeaderBytes()), 0.0f, 0.0f, 0.0f };

	// The SHADING side needs the same window: the fragment stage's froxel lookup re-derives `w -> slice` with
	// exactly these two numbers, so they are published (a) here for the block and (b) into the environment
	// block's `Misc.zw` by the draw setup. One expression, two consumers, no drift.
	ClusteredLightGridNear = Near;
	ClusteredLightGridFar  = (std::max)(Far, Near * 1.0001f);

	const std::uint32_t Groups = (ClusteredLightCount + 63u) / 64u;
	const std::uint64_t HeaderBytes = ClusteredLightHeaderBytes();
	const std::uint64_t CounterBytes = static_cast<std::uint64_t>(KClusteredLightCounterWords)
		* sizeof(std::uint32_t);
	const std::vector<FClusteredLightGpu> LightUpload = ClusteredLightMirror;

	return RDG.AddPass("GPUDriven.ClusteredLightCull",
		[this, LightUpload, Lights, Grid, Counters, Block, Groups, HeaderBytes, CounterBytes, Slot](
			IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.WriteBuffer(Lights, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(Grid, ERHIBufferState::StorageReadWrite);
			Pass.WriteBuffer(Counters, ERHIBufferState::StorageReadWrite);

			return [this, LightUpload, Lights, Grid, Counters, Block, Groups, HeaderBytes, CounterBytes,
					   Slot](const FRDGPassContext& PassContext)
			{
				IRHICommandList& List = PassContext.CommandList;
				const FRHIBufferHandle LightBuffer   = PassContext.GetRHIBuffer(Lights);
				const FRHIBufferHandle GridBuffer    = PassContext.GetRHIBuffer(Grid);
				const FRHIBufferHandle CounterBuffer = PassContext.GetRHIBuffer(Counters);
				if (!LightBuffer.IsValid() || !GridBuffer.IsValid() || !CounterBuffer.IsValid()
					|| !ClusteredLightCullPipeline.IsValid()
					|| !ClusteredLightBlockBuffers[Slot].IsValid() || LightUpload.empty())
				{
					return;
				}
				// The light table is `CpuToGpu`, so this is a memcpy + flush: no staging, no fence wait.
				(void)RHI->UploadBuffer(LightBuffer,
					std::as_bytes(std::span<const FClusteredLightGpu>(LightUpload.data(),
						LightUpload.size())));
				(void)RHI->UploadBuffer(ClusteredLightBlockBuffers[Slot],
					std::as_bytes(std::span<const FClusteredLightGridBlock>(&Block, 1)));

				// The header table is the only part that must be empty on entry (the lists are written by the
				// scatter itself, and a froxel that receives nothing keeps `(0, 0)`).
				List.BufferBarrier(GridBuffer, ERHIBufferState::StorageReadWrite, ERHIBufferState::TransferDst);
				List.FillBuffer(GridBuffer, 0u, HeaderBytes, 0u);
				List.BufferBarrier(GridBuffer, ERHIBufferState::TransferDst,
					ERHIBufferState::StorageReadWrite);
				List.BufferBarrier(CounterBuffer, ERHIBufferState::StorageReadWrite,
					ERHIBufferState::TransferDst);
				List.FillBuffer(CounterBuffer, 0u, CounterBytes, 0u);
				List.BufferBarrier(CounterBuffer, ERHIBufferState::TransferDst,
					ERHIBufferState::StorageReadWrite);

				List.BindComputePipeline(ClusteredLightCullPipeline);
				List.BindUniformBuffer(0, ClusteredLightBlockBuffers[Slot]);
				List.BindStorageBuffer(0, LightBuffer);
				List.BindStorageBuffer(1, GridBuffer);
				List.BindStorageBuffer(2, CounterBuffer);
				List.Dispatch(Groups, 1u, 1u);
			};
		});
}

void FGPUDrivenModule::DrainClusteredLightStats()
{
	ClusteredLightStats.Froxels = KClusteredLightFroxelCount;
	if (!bClusteredLightStatsPending || RHI == nullptr || ClusteredLightStatsSlot >= KMaxSlots)
	{
		return;
	}
	const FRHIBufferHandle Buffer = ClusteredLightCounterBuffers[ClusteredLightStatsSlot];
	if (!Buffer.IsValid())
	{
		bClusteredLightStatsPending = false;
		return;
	}
	if (!RHI->IsFrameEpochComplete(ClusteredLightStatsEpoch))
	{
		return;
	}
	std::uint32_t Words[KClusteredLightCounterWords] = {};
	std::byte     Bytes[sizeof(Words)] = {};
	if (!RHI->ReadbackBuffer(Buffer, Bytes))
	{
		bClusteredLightStatsPending = false;
		return;
	}
	std::memcpy(Words, Bytes, sizeof(Words));
	bClusteredLightStatsPending = false;
	// `Lights` is the count the CALLER published this frame (the kernel only sees the radial ones), so it comes
	// from the CPU side of the contract; every other number is what the kernel really assigned.
	ClusteredLightStats.Lights              = ClusteredLightCount;
	ClusteredLightStats.NonEmptyFroxels     = Words[KClusteredLightCounterWordNonEmpty];
	ClusteredLightStats.AssignedIndices     = Words[KClusteredLightCounterWordAssigned];
	ClusteredLightStats.OverflowFroxels     = Words[KClusteredLightCounterWordOverflow];
	ClusteredLightStats.MaxFroxelLightCount = Words[KClusteredLightCounterWordMaxPerFroxel];
	if (ClusteredLightStats.OverflowFroxels > 0u)
	{
		MahoDiagWarnThrottled(KDiagSubsystem, KDiagEventFroxelOverflow, KDiagWarnIntervalFrames,
			"GPUDriven: a froxel refused a local light (the per-froxel list stride is full); the froxel is "
			"COUNTED in FClusteredLightGridStats::OverflowFroxels");
	}
}

void FGPUDrivenModule::SetSceneLights(std::span<const FClusteredLightGpu> Lights)
{
	ClusteredLightMirror.assign(Lights.begin(), Lights.end());
	if (ClusteredLightMirror.size() > KMaxClusteredLightCapacity)
	{
		MAHO_LOG_WARN("GPUDriven",
			"SetSceneLights truncated {} local light(s) to the {} the grid supports",
			ClusteredLightMirror.size(), KMaxClusteredLightCapacity);
		ClusteredLightMirror.resize(KMaxClusteredLightCapacity);
	}
	ClusteredLightCount = static_cast<std::uint32_t>(ClusteredLightMirror.size());
	bClusteredLightsDirty = true;
}

FRHIBufferHandle FGPUDrivenModule::GetClusteredLightBuffer() const noexcept
{
	const std::size_t Slot = (std::min)(LastCullSlot, KMaxSlots - 1u);
	return ClusteredLightBuffers[Slot];
}

FRHIBufferHandle FGPUDrivenModule::GetClusteredLightGridBuffer() const noexcept
{
	return ClusteredLightGridBuffer;
}

FClusteredLightGridStats FGPUDrivenModule::GetClusteredLightStats() const noexcept
{
	return ClusteredLightStats;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// W0.2 / M10-G1: the SurfaceCache + L2 sky SH INDIRECT channel
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
//
// The channel is deliberately ONE publication plus ONE switch, and the shader variant is armed only when
// the switch, the producer and EVERY resource agree. Three properties make it a real wire rather than a
// decoration:
//   1. the SH lives in a per-ring-slot uniform buffer this module OWNS and uploads, so the fragment stage
//      reads a real L2 tensor (the CPU twin `GPUDrivenEvaluateSkyShIrradiance` grades the same numbers);
//   2. the two SSBOs and the two atlases are the PRODUCER's (`SurfaceCache`), bound at slots 17 / 18 and
//      the two sampled slots that follow the CSM atlas -- the plugin never copies or re-uploads them;
//   3. `bActive` is set by the DRAW PASS itself (it is the pass that records the variant), so "asked for
//      but not active" is a reported state, never a silent fallback.

bool FGPUDrivenModule::EnsureSurfaceCacheGiBlock(std::size_t Slot)
{
	if (RHI == nullptr || Slot >= KMaxSlots)
	{
		return false;
	}
	if (SurfaceCacheGiBlocks[Slot].IsValid())
	{
		return true;
	}
	FRHIBufferDesc Desc{};
	// The nine `vec4` SH rows + the three `vec4` tuning words, sized by the GENERATED block:
	// `Detail::KSurfaceCacheGiBlockBytes` is the end of the last field of
	// `Shaders/Blocks/SurfaceCacheGi.block` rounded up to its largest std140 alignment, produced by the SAME
	// pass that wrote the `layout(offset = N)` of the declaration this buffer is bound against. A
	// hand-counted `12 * 16` used to live here; it is now a build-time fact shared with the shader, so the
	// buffer cannot be born smaller than the block the GLSL declares (a descriptor-range validation error on
	// the first draw) and no field can be appended without this number following.
	Desc.SizeBytes = Detail::KSurfaceCacheGiBlockBytes;
	Desc.Usage     = ERHIBufferUsage::Uniform | ERHIBufferUsage::TransferDst;
	// Persistently mapped: the CPU writes the coefficients straight into the mapped pointer, exactly like
	// the environment / cull blocks (no staging copy, no fence wait, no blocking upload).
	Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "GPUDriven.SurfaceCacheGiBlock";
	SurfaceCacheGiBlocks[Slot] = RHI->CreateBuffer(Desc);
	if (!SurfaceCacheGiBlocks[Slot].IsValid())
	{
		MAHO_LOG_WARN("GPUDriven", "the SurfaceCache GI uniform block could not be created (slot={})", Slot);
		return false;
	}
	return true;
}

void FGPUDrivenModule::SetSurfaceCacheGi(const FGPUDrivenSurfaceCacheGiDesc& Desc)
{
	// The descriptor is a VALUE copy: the producer keeps ownership of every buffer / atlas it names, and a
	// producer that withdraws the channel cannot leave this plugin holding a destroyed handle.
	SurfaceCacheGi = Desc;

	// Sanitise the tuning so a hostile / default-constructed producer cannot divide by zero on the device.
	SurfaceCacheGi.AtlasSize      = (Desc.AtlasSize >= 1.0f) ? Desc.AtlasSize : 0.0f;
	SurfaceCacheGi.DepthTolerance = (Desc.DepthTolerance > 1.0e-4f) ? Desc.DepthTolerance : 1.0e-4f;
	SurfaceCacheGi.CardRadianceScale = (std::isfinite(Desc.CardRadianceScale))
		? (std::max)(Desc.CardRadianceScale, 0.0f) : 1.0f;
	SurfaceCacheGi.SkyShScale = (std::isfinite(Desc.SkyShScale)) ? (std::max)(Desc.SkyShScale, 0.0f)
																 : 0.35f;
	SurfaceCacheGi.SkyShCosThetaAO = std::isfinite(Desc.SkyShCosThetaAO)
		? (std::max)(-1.0f, (std::min)(Desc.SkyShCosThetaAO, 1.0f)) : 0.0f;

	// The two record mirrors are only needed by the CPU twin (`RefreshSurfaceCacheGiStats`); the DEVICE
	// reads the producer's SSBO directly. An unusable descriptor clears them.
	SurfaceCacheGiCardMirror.clear();
	SurfaceCacheGiMeshCardsMirror.clear();
	if (!SurfaceCacheGi.IsUsable() || RHI == nullptr)
	{
		return;
	}
	// A tiny resident copy of the two record tables, purely so the CPU twin can evaluate the probe points
	// of `FGPUDrivenSurfaceCacheGiStats` (the acceptance observable of "the interior receives light").
	// Bounded by the descriptor's own counts, so a hostile count cannot allocate unboundedly.
	const std::uint32_t CardCount = (std::min)(SurfaceCacheGi.CardCount, 4096u);
	const std::uint32_t ObjectCount = (std::min)(SurfaceCacheGi.ObjectCount, 1024u);
	SurfaceCacheGiCardMirror.resize(CardCount);
	SurfaceCacheGiMeshCardsMirror.resize(ObjectCount);
	if (RHI->ReadbackBuffer(SurfaceCacheGi.CardBuffer,
			std::as_writable_bytes(std::span<FGPUDrivenSurfaceCacheCardGpu>(
				SurfaceCacheGiCardMirror.data(), SurfaceCacheGiCardMirror.size())))
		&& RHI->ReadbackBuffer(SurfaceCacheGi.MeshCardsBuffer,
			std::as_writable_bytes(std::span<FGPUDrivenSurfaceCacheMeshCardsGpu>(
				SurfaceCacheGiMeshCardsMirror.data(), SurfaceCacheGiMeshCardsMirror.size()))))
	{
		// The mirrors are only a diagnostic; a refused readback leaves them EMPTY and the probe values at
		// zero rather than failing the frame.
	}
	else
	{
		SurfaceCacheGiCardMirror.clear();
		SurfaceCacheGiMeshCardsMirror.clear();
	}
	RefreshSurfaceCacheGiStats();
}

void FGPUDrivenModule::SetSurfaceCacheGiEnabled(bool bEnabled)
{
	const bool bChanged = (bSurfaceCacheGiSwitch != bEnabled);
	bSurfaceCacheGiSwitch = bEnabled;
	SurfaceCacheGiStats.bSwitch = bEnabled;
	if (!bEnabled)
	{
		// A withdrawn switch stops reporting activity immediately; the next frame's draw pass selects the
		// plain variant and `bActive` stays false from there on.
		bSurfaceCacheGiActive = false;
	}
	if (bChanged)
	{
		MAHO_LOG_INFO("GPUDriven", "the SurfaceCache GI channel was switched {}", bEnabled ? "ON" : "OFF");
	}
}

bool FGPUDrivenModule::IsSurfaceCacheGiEnabled() const noexcept
{
	return bSurfaceCacheGiSwitch;
}

bool FGPUDrivenModule::IsSurfaceCacheGiActive() const noexcept
{
	return bSurfaceCacheGiActive;
}

FGPUDrivenSurfaceCacheGiStats FGPUDrivenModule::GetSurfaceCacheGiStats() const noexcept
{
	// The two PER-FRAME values are published HERE rather than cached: `bActive` is set by this frame's
	// draw-pass setup and cleared by `SetupPassesForFrame`, so a copy taken at the accessor is the only
	// truthful answer. (`SurfaceCacheGiStats` holds what changes with the PRODUCER's publication: the
	// card / object counts, the SH energy and the two CPU-twin probe radiances.)
	FGPUDrivenSurfaceCacheGiStats Result = SurfaceCacheGiStats;
	Result.bActive = bSurfaceCacheGiActive;
	Result.bSwitch = bSurfaceCacheGiSwitch;
	return Result;
}

void FGPUDrivenModule::RefreshSurfaceCacheGiStats()
{
	SurfaceCacheGiStats.bSwitch      = bSurfaceCacheGiSwitch;
	SurfaceCacheGiStats.CardCount    = SurfaceCacheGi.CardCount;
	SurfaceCacheGiStats.ObjectCount  = SurfaceCacheGi.ObjectCount;
	SurfaceCacheGiStats.SkyShEnergy  = SurfaceCacheGi.SkySh.GetEnergy();
	SurfaceCacheGiStats.VariantCompiles = SurfaceCacheGiVariantCompiles;

	// The two probe points answer "does the indoor / back-facing case really receive indirect light?" on
	// the CPU, i.e. the SAME statement the device shader makes, without needing a readback:
	//   - OPEN: a point high above the scene with an up-facing normal (the sky-only baseline);
	//   - INTERIOR: a point inside the FIRST live object's world AABB, with a normal pointing INTO that
	//     box (the classic "inside a room, back face" case the three-colour constant renders black).
	if (!SurfaceCacheGi.IsUsable() || SurfaceCacheGiCardMirror.empty()
		|| SurfaceCacheGiMeshCardsMirror.empty())
	{
		SurfaceCacheGiStats.ProbeOpenIndirect   = FVec3{};
		SurfaceCacheGiStats.ProbeInteriorIndirect = FVec3{};
		return;
	}
	// A synthetic atlas reader: the CPU mirror has no texel data, so the twin samples "the card's own
	// average radiance", which the caller cannot distinguish from a real atlas tap for the PURPOSE of this
	// probe (a non-zero value proves the lookup resolved a card AND passed the depth gate).
	const auto Radiance = [](float, float) -> FVec3
	{
		return FVec3{ 0.5f, 0.5f, 0.5f };
	};
	const auto Depth = [](float, float) -> float
	{
		return 0.5f; // the middle of the card's depth slab: every card passes the gate
	};

	const FGPUDrivenSurfaceCacheMeshCardsGpu& FirstObject = SurfaceCacheGiMeshCardsMirror.front();
	const FVec3 Center{ FirstObject.WorldBoundsCenter[0], FirstObject.WorldBoundsCenter[1],
		FirstObject.WorldBoundsCenter[2] };
	SurfaceCacheGiStats.ProbeInteriorIndirect = GPUDrivenSampleSurfaceCacheIndirect(SurfaceCacheGi.SkySh,
		std::span<const FGPUDrivenSurfaceCacheMeshCardsGpu>(SurfaceCacheGiMeshCardsMirror),
		std::span<const FGPUDrivenSurfaceCacheCardGpu>(SurfaceCacheGiCardMirror), Center,
		FVec3{ 0.0f, 1.0f, 0.0f }, SurfaceCacheGi, Radiance, Depth).Indirect;
	SurfaceCacheGiStats.ProbeOpenIndirect = GPUDrivenSampleSurfaceCacheIndirect(SurfaceCacheGi.SkySh,
		std::span<const FGPUDrivenSurfaceCacheMeshCardsGpu>(SurfaceCacheGiMeshCardsMirror),
		std::span<const FGPUDrivenSurfaceCacheCardGpu>(SurfaceCacheGiCardMirror),
		Center + FVec3{ 0.0f, 1.0e5f, 0.0f }, FVec3{ 0.0f, 1.0f, 0.0f }, SurfaceCacheGi, Radiance,
		Depth).Indirect;
}

FGPUDrivenSurfaceCacheGiBinding FGPUDrivenModule::MakeSurfaceCacheGiBinding(std::size_t Slot,
	bool bShadowed) const noexcept
{
	FGPUDrivenSurfaceCacheGiBinding Binding;
	// "Armed" is the AND of everything the variant needs. `bActive` is published by the pass itself (see
	// `AddDrawPass`), never inferred here.
	if (!bSurfaceCacheGiSwitch || !SurfaceCacheGi.IsUsable() || Slot >= KMaxSlots
		|| !SurfaceCacheGiBlocks[Slot].IsValid())
	{
		return Binding;
	}
	Binding.bArmed    = true;
	Binding.Block     = SurfaceCacheGiBlocks[Slot];
	Binding.Cards     = SurfaceCacheGi.CardBuffer;
	Binding.MeshCards = SurfaceCacheGi.MeshCardsBuffer;
	Binding.Radiance  = SurfaceCacheGi.RadianceAtlas;
	Binding.Depth     = SurfaceCacheGi.DepthAtlas;
	// The sampled slot rule, mirrored from `BuildDrawFragmentShaderSource`'s `GD_GI_TEX_BINDING`: the CSM atlas
	// owns slot 0, so the two GI textures take slots 1 / 2 when shadowed and 0 / 1 when not.
	Binding.TexSlot = bShadowed ? 1u : 0u;
	return Binding;
}

// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲
// Wave 2A / S1..S7: the virtual-shadow-map channel
// 鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲鈺愨晲

void FGPUDrivenModule::SetVirtualShadowMap(const FGPUDrivenVirtualShadowMapDesc& Desc)
{
	if (RHI == nullptr)
	{
		// Without a device the channel can never be armed: store the withdrawal and let the stats say so.
		VirtualShadowMap    = FGPUDrivenVirtualShadowMapDesc{};
		bVirtualShadowMapActive = false;
		RefreshVirtualShadowMapStats();
		return;
	}
	VirtualShadowMap = Desc;
	// Sanitize the knobs whose degenerate values would make the GLSL divide by zero. Everything else is
	// already bounded by `IsUsable()` and by the fixed array sizes, so no silent clamping is needed there.
	//
	// `RayTuning.X` is the SMRT ray-length SCALE (`RayLength = X * DistanceFromViewOrigin`,
	// `VirtualShadowMapProjectionDirectional.ush:229`), so the only unusable values are a negative or a
	// non-finite one; `0` is legal and is published verbatim, because a `0`-scale ray really is a `0`-length
	// ray. The replacement value when the publication IS corrupt is UE's own cvar default `1.5f`
	// (`VirtualShadowMapArray.cpp:499-506`), not an invented one.
	VirtualShadowMap.RayTuning = FVec4{
		(std::isfinite(Desc.RayTuning.X) && Desc.RayTuning.X >= 0.0f) ? Desc.RayTuning.X : 1.5f,
		(std::isfinite(Desc.RayTuning.Y) && Desc.RayTuning.Y >= 1.0f) ? Desc.RayTuning.Y : 1.0f,
		(std::isfinite(Desc.RayTuning.Z) && Desc.RayTuning.Z >= 1.0f) ? Desc.RayTuning.Z : 1.0f,
		(std::isfinite(Desc.RayTuning.W)) ? Desc.RayTuning.W : 0.0f };
	VirtualShadowMap.RayTuning2 = FVec4{
		(std::isfinite(Desc.RayTuning2.X) && Desc.RayTuning2.X > 0.0f) ? Desc.RayTuning2.X : 1.0f,
		(std::isfinite(Desc.RayTuning2.Y) && Desc.RayTuning2.Y > 0.0f) ? Desc.RayTuning2.Y : 1.0e-3f,
		Desc.RayTuning2.Z, Desc.RayTuning2.W };
	VirtualShadowMap.ProjectionCount = (std::min)(Desc.ProjectionCount, KGPUDrivenVsmMaxProjections);
	VirtualShadowMap.ClipmapLevelCount = (std::min)(Desc.ClipmapLevelCount,
		VirtualShadowMap.ProjectionCount);
	// A lit-but-unusable publication is REPORTED, never converted into a silent fallback.
	RefreshVirtualShadowMapStats();
	if (!VirtualShadowMap.IsUsable())
	{
		bVirtualShadowMapActive = false;
	}
}

void FGPUDrivenModule::SetVirtualShadowMapEnabled(bool bEnabled)
{
	const bool bChanged = (bVirtualShadowMapSwitch != bEnabled);
	bVirtualShadowMapSwitch = bEnabled;
	VirtualShadowMapStats.bSwitch = bEnabled;
	if (!bEnabled)
	{
		// A withdrawn switch stops reporting activity immediately; the next frame's draw pass selects the
		// CSM / plain variant and `bActive` stays false from there on.
		bVirtualShadowMapActive = false;
	}
	if (bChanged)
	{
		MAHO_LOG_INFO("GPUDriven", "the virtual-shadow-map channel was switched {}",
			bEnabled ? "ON" : "OFF");
	}
}

bool FGPUDrivenModule::IsVirtualShadowMapEnabled() const noexcept
{
	return bVirtualShadowMapSwitch;
}

bool FGPUDrivenModule::IsVirtualShadowMapActive() const noexcept
{
	return bVirtualShadowMapActive;
}

FGPUDrivenVirtualShadowMapStats FGPUDrivenModule::GetVirtualShadowMapStats() const noexcept
{
	// The two PER-FRAME values are published HERE rather than cached: `bActive` is set by this frame's
	// draw-pass setup and cleared by `SetupPassesForFrame`, so a copy taken at the accessor is the only
	// truthful answer. Everything else changes with the PRODUCER's publication.
	FGPUDrivenVirtualShadowMapStats Result = VirtualShadowMapStats;
	Result.bActive = bVirtualShadowMapActive;
	Result.bSwitch = bVirtualShadowMapSwitch;
	Result.VariantCompiles = VirtualShadowMapVariantCompiles;
	return Result;
}

void FGPUDrivenModule::RefreshVirtualShadowMapStats() noexcept
{
	VirtualShadowMapStats.bSwitch              = bVirtualShadowMapSwitch;
	VirtualShadowMapStats.ProjectionCount      = VirtualShadowMap.ProjectionCount;
	VirtualShadowMapStats.ClipmapLevelCount    = VirtualShadowMap.ClipmapLevelCount;
	VirtualShadowMapStats.LocalShadowLightCount = VirtualShadowMap.LocalShadowLightCount;
	VirtualShadowMapStats.NearLevelRadius      = VirtualShadowMap.NearLevelRadius;
	VirtualShadowMapStats.RayCount = static_cast<std::uint32_t>(VirtualShadowMap.RayTuning.Y);
	VirtualShadowMapStats.NumSteps = static_cast<std::uint32_t>(VirtualShadowMap.RayTuning.Z);
}

bool FGPUDrivenModule::EnsureVirtualShadowMapBlock(std::size_t Slot)
{
	if (RHI == nullptr || Slot >= KMaxSlots)
	{
		return false;
	}

	// The block is rebuilt from the live publication on EVERY call: the clipmap follows the camera, so the
	// projection matrices change per frame. Only the buffer itself is cached.
	FGPUDrivenVsmBlock Block{};
	Block.Params = FVec4{ static_cast<float>(VirtualShadowMap.ProjectionCount),
		static_cast<float>(VirtualShadowMap.ClipmapLevelCount), VirtualShadowMap.NearLevelRadius,
		(VirtualShadowMap.ClipmapLevelCount > 0u) ? 1.0f : 0.0f };
	Block.RayParams  = VirtualShadowMap.RayTuning;
	Block.RayParams2 = VirtualShadowMap.RayTuning2;
	Block.SunDirection = FVec4{ VirtualShadowMap.SunDirectionTowardLight,
		VirtualShadowMap.TanHalfFieldOfViewY };

	// The per-light lookup: `LocalShadowProjection[i]` is a record index + 1, or 0. The word layout is the
	// `uvec4 LocalShadow[24]` the GLSL declares, i.e. four lights per 16 B word.
	for (std::uint32_t Index = 0; Index < KGPUDrivenVsmMaxLocalLights; ++Index)
	{
		const std::uint32_t Packed = (Index < VirtualShadowMap.LocalShadowProjection.size())
			? VirtualShadowMap.LocalShadowProjection[Index] : 0u;
		Block.LocalShadow[Index >> 2u][Index & 3u] =
			(Packed <= VirtualShadowMap.ProjectionCount) ? Packed : 0u;
	}
	for (std::uint32_t Index = 0; Index < VirtualShadowMap.ProjectionCount
			&& Index < KGPUDrivenVsmMaxProjections; ++Index)
	{
		Block.Projections[Index] = VirtualShadowMap.Projections[Index];
	}

	if (VirtualShadowMapBlocks[Slot].IsValid())
	{
		return RHI->UploadBuffer(VirtualShadowMapBlocks[Slot],
			std::as_bytes(std::span<const FGPUDrivenVsmBlock>(&Block, 1)));
	}

	FRHIBufferDesc Desc{};
	Desc.SizeBytes = sizeof(FGPUDrivenVsmBlock);
	Desc.Usage     = ERHIBufferUsage::Uniform;
	Desc.Memory    = ERHIMemoryUsage::CpuToGpu;
	Desc.DebugName = "GPUDriven.VsmBlock";
	VirtualShadowMapBlocks[Slot] = RHI->CreateBuffer(Desc);
	if (!VirtualShadowMapBlocks[Slot].IsValid())
	{
		MAHO_LOG_ERROR("GPUDriven", "the VSM projection block could not be created ({} B)",
			static_cast<unsigned long long>(sizeof(FGPUDrivenVsmBlock)));
		return false;
	}
	return RHI->UploadBuffer(VirtualShadowMapBlocks[Slot],
		std::as_bytes(std::span<const FGPUDrivenVsmBlock>(&Block, 1)));
}

FGPUDrivenVirtualShadowMapBinding FGPUDrivenModule::MakeVirtualShadowMapBinding(std::size_t Slot,
	std::uint32_t VsmPoolRelativeSlot) const noexcept
{
	FGPUDrivenVirtualShadowMapBinding Binding;
	// "Armed" is the AND of everything the variant needs. `bActive` is published by the pass itself (see
	// `AddDrawPass`), never inferred here.
	if (!bVirtualShadowMapSwitch || !VirtualShadowMap.IsUsable() || Slot >= KMaxSlots
		|| !VirtualShadowMapBlocks[Slot].IsValid())
	{
		return Binding;
	}
	Binding.bArmed   = true;
	Binding.Block    = VirtualShadowMapBlocks[Slot];
	Binding.PageTable = VirtualShadowMap.PageTableBuffer;
	Binding.Pool     = VirtualShadowMap.PhysicalPool;
	// The sampled slot is the RESOLVER's (`FGpuDrivenDrawLayout::VsmPoolRelativeSlot`), i.e. the same number
	// the PSO layout declared and the `GD_VSM_POOL_BINDING` macro carries: the pool follows the cascade
	// atlas and the two SurfaceCache atlases, and one of the three functions that used to derive it here
	// would be a second spelling of the layout.
	Binding.PoolSlot = VsmPoolRelativeSlot;
	Binding.PoolWidth  = VirtualShadowMap.PoolDimTexels;
	Binding.PoolHeight = VirtualShadowMap.PoolDimTexels;
	return Binding;
}


// =================================================
// IGPUDrivenVisibilityAccess
// =================================================

FRHITextureHandle FGPUDrivenModule::GetVisibilityTexture(std::uint32_t ViewIndex) const noexcept
{
	return (ViewIndex < KGPUDrivenMaxViews) ? VisBufferTextures[ViewIndex] : FRHITextureHandle{};
}

FRHIBufferHandle FGPUDrivenModule::GetPoolPositionBuffer() const noexcept { return PositionBuffer; }
FRHIBufferHandle FGPUDrivenModule::GetPoolNormalBuffer() const noexcept { return NormalBuffer; }
FRHIBufferHandle FGPUDrivenModule::GetPoolUV0Buffer() const noexcept { return UVBuffer; }
FRHIBufferHandle FGPUDrivenModule::GetPoolIndexBuffer() const noexcept { return IndexBuffer; }
FRHIBufferHandle FGPUDrivenModule::GetMeshRangeBuffer() const noexcept { return MeshRangeBuffer; }

FRHIBufferHandle FGPUDrivenModule::GetInstanceBuffer(std::size_t Slot) const noexcept
{
	return (Slot < SceneBuffers.size()) ? SceneBuffers[Slot] : FRHIBufferHandle{};
}

std::uint32_t FGPUDrivenModule::GetLastResolveRangeCount(std::uint32_t ViewIndex) const noexcept
{
	return (ViewIndex < KGPUDrivenMaxViews) ? LastResolveRangeCounts[ViewIndex] : 0u;
}

} // namespace Maho::GPUDriven

/// The three plugins this DLL cannot come up without. Every one is resolved through `GetService<T>()`,
/// never through a `.lib`, so this list is a START ORDER requirement and not a link dependency.
static constexpr const char* KGPUDrivenDependencies[] = { "Render", "RHI", nullptr };

MAHO_IMPLEMENT_MODULE(::Maho::GPUDriven::FGPUDrivenModule, "GPUDriven", KGPUDrivenDependencies)