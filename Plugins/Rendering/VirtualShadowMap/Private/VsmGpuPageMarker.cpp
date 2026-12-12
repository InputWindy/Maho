/// @file
/// @brief M4-A — the GPU per-pixel page MARKER's device half: `Initialize` / `Release` / `Record`.
///
/// Three responsibilities, and nothing else:
///   1. **`Initialize`** compiles `VsmMarkPagesFromPixels` (`VsmGpuPageMarkerShaders.h`), creates the
///      compute pipeline with the Wave 0 Set 0 shape the kernel declares, and creates the one uniform
///      buffer the per-frame parameters live in.
///   2. **`Release`** destroys those two objects. They are the ONLY GPU objects this class owns — the depth
///      texture, the projection table and the request-flag table all belong to the caller, which is what
///      makes "0 leaked handles" a property of two `if (IsValid())` blocks instead of a lifetime puzzle.
///   3. **`Record`** uploads this frame's parameters and records ONE dispatch into the caller's command
///      list. It never submits, never waits, and never transitions a resource: the render graph derives the
///      barriers from the pass's declared reads, exactly like the mechanism's other compute passes.
///
/// Why the dispatch size is computed here and not in the shader: UE computes it on the CPU
/// (`FIntPoint GridSize = DivideAndRoundUp(DivideAndRoundUp(ViewRect.Size(), PixelStride), SLW_TILE_SIZE_XY)`,
/// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2238-2240`) and
/// dispatches that grid with `1` in `z` (`:2265-2270`). The kernel's own viewport rejection
/// (`VirtualShadowMapPageMarking.usf:467-473`) is the second half of the same contract: a grid rounded UP
/// always overshoots the last row / column, and those threads must return instead of marking a page for a
/// pixel that does not exist.
#include "VsmGpuPageMarker.h"

#include "VsmGpuPageMarkerShaders.h"

#include <Log/ILog.h>
#include <Render/IRender.h>
#include <Shader/IShaderProgramLibrary.h>
#include <VirtualShadowMap/VsmTypes.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace
{

using namespace Maho;

/// @brief The marker's uniform block (`std140`, 192 B) — the C++ mirror of `VsmPageMarkParams`.
///
/// `mat4` (64) + `mat4` (64) + `vec4` (16) + `vec4` (16) + `vec4` (16) + `uvec4` (16). The `static_assert`
/// is the only thing standing between a reordered field and a shader that silently reads the screen extent
/// where it expects a stride, so it is not decoration: `std140` rounds every one of these members to a
/// 16-byte boundary, and the moment one of them is not 16-byte sized the whole block shifts under the
/// kernel. `ViewToClip` sits IMMEDIATELY after `InvViewProj` because that is their order in the desc and in
/// the GLSL block — the two view matrices are read as a pair, so they are uploaded as a pair.
struct FVsmPageMarkerUniforms
{
	/// @brief Clip -> world of the primary view, COLUMN-major, four floats per column.
	///
	/// `FMat4::M` is column-major (`M[c * 4 + r]`) and `std140`'s `mat4` is column-major too, so the upload
	/// is a straight `memcpy` with no transpose. Writing the transpose here (the `mul(v, M)` habit every UE
	/// shader has) is the single most common way a port like this goes wrong: every shadow ends up mirrored
	/// or sheared and nothing reports an error.
	float InvViewProj[16] = {};

	/// @brief View -> clip of the primary view, COLUMN-major — UE's `View.ViewToClip`.
	///
	/// Read only for the local-light footprint: its diagonal is UE's `_m00_m11` (`RadiusScreen`) and its
	/// depth column turns the receiver's device depth into UE's `DepthScale`
	/// (`VirtualShadowMapProjectionCommon.ush:42-46`). Same `memcpy`, same column-major reasoning as above.
	float ViewToClip[16] = {};

	/// @brief `x, y` = the primary view's extent in pixels, `z, w` = its reciprocal
	///        (UE's `View.ViewSizeAndInvSize`, `VirtualShadowMapProjectionCommon.ush:42`).
	float ViewSizeAndInvSize[4] = {};

	/// @brief `x, y` = the primary view's extent, `z, w` = its reciprocal.
	float ScreenParams[4] = {};

	/// @brief `x` = directional page-dilation border, `y` = local one, `z, w` unused.
	float Dilation[4] = {};

	/// @brief `x` = page-table entries, `y` = projection count, `z, w` = `PixelStride`.
	std::uint32_t Meta[4] = {};
};

static_assert(sizeof(FVsmPageMarkerUniforms) == 192,
	"the marker uniform block must match its std140 mirror (mat4 + mat4 + vec4 + vec4 + vec4 + uvec4); it "
	"must also stay a 16-byte multiple, or every member behind the insertion point slides under the kernel");

// The block's field list, offsets and byte size live in `Shaders/Blocks/VsmPageMarkParams.block`; these
// asserts compare the compiler's own `offsetof` with the generated numbers, so a row inserted in the middle
// of the `.block` is a BUILD failure instead of a kernel that reads the dilation border where it expects
// `PixelStride`.
static_assert(sizeof(FVsmPageMarkerUniforms) == KVsmPageMarkParamsBlockBytes,
	"`FVsmPageMarkerUniforms` must be exactly `KVsmPageMarkParamsBlockBytes` (192 B)");
static_assert(offsetof(FVsmPageMarkerUniforms, InvViewProj) == KVsmPageMarkParamsOffset_InvViewProj
		&& offsetof(FVsmPageMarkerUniforms, ViewToClip) == KVsmPageMarkParamsOffset_ViewToClip
		&& offsetof(FVsmPageMarkerUniforms, ViewSizeAndInvSize)
			== KVsmPageMarkParamsOffset_ViewSizeAndInvSize
		&& offsetof(FVsmPageMarkerUniforms, ScreenParams) == KVsmPageMarkParamsOffset_ScreenParams
		&& offsetof(FVsmPageMarkerUniforms, Dilation) == KVsmPageMarkParamsOffset_Dilation
		&& offsetof(FVsmPageMarkerUniforms, Meta) == KVsmPageMarkParamsOffset_MarkMeta,
	"every `FVsmPageMarkerUniforms` row must equal its generated std140 offset "
	"(0 / 64 / 128 / 144 / 160 / 176)");
static_assert(KVsmPageMarkParamsBinding == 0u && KVsmPageMarkParamsSet == 0u,
	"the marker's uniform block is Set 0 uniform slot 0: it is the ONE uniform descriptor that pipeline "
	"declares (the other two storage slots are the projection table and the request flags)");

/// @brief The DIRECTIONAL page-dilation border, as a fraction of one page (UE's default `0.05`).
///
/// Taken from the mechanism's ONE definition (`FVsmConfig::PageDilationBorderSizeDirectional`, itself UE's
/// `r.Shadow.Virtual.PageDilationBorderSizeDirectional` default,
/// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:118-124`) instead of
/// being typed a second time here. The frozen `FVsmGpuPageMarkerConfig` carries no border field in M4-A, so
/// this default IS the kernel's value; a host that overrides `FVsmConfig`'s border for the CPU half would
/// leave the two halves disagreeing, which is why the follow-up stage that promotes the GPU marker to the
/// default path must add the two borders to the config (an interface addition, not a rewrite).
constexpr float KVsmPageMarkerDilationDirectional = FVsmConfig{}.PageDilationBorderSizeDirectional;

/// @brief The LOCAL-light page-dilation border (`r.Shadow.Virtual.PageDilationBorderSizeLocal`, `0.05`).
///
/// `Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:151-157`; the two
/// borders are separate cvars in UE and separate lanes in the kernel's uniform, even though both default to
/// `0.05`.
constexpr float KVsmPageMarkerDilationLocal = FVsmConfig{}.PageDilationBorderSizeLocal;

/// @brief Lowest legal `PixelStride` component (`1`), from `r.Shadow.Virtual.PageMarkingPixelStrideX/Y`'s
///        `FMath::Clamp(..., 1, 128)` (`VirtualShadowMapArray.cpp:2191-2193`).
constexpr std::uint32_t KVsmPageMarkerStrideMin = 1;

/// @brief Highest legal `PixelStride` component (`128`), same clamp.
constexpr std::uint32_t KVsmPageMarkerStrideMax = 128;

/// @brief `ceil(Value / Divisor)` — UE's `FIntPoint::DivideAndRoundUp` for one axis.
[[nodiscard]] constexpr std::uint32_t VsmDivideAndRoundUp(std::uint32_t Value,
	std::uint32_t Divisor) noexcept
{
	return (Divisor == 0u) ? 0u : ((Value + Divisor - 1u) / Divisor);
}

/// @brief Clamps one `PixelStride` component into `[1, 128]` — UE's own clamp, not a Maho invention.
[[nodiscard]] constexpr std::uint32_t VsmClampStride(std::uint32_t Value) noexcept
{
	return (Value < KVsmPageMarkerStrideMin) ? KVsmPageMarkerStrideMin
		: ((Value > KVsmPageMarkerStrideMax) ? KVsmPageMarkerStrideMax : Value);
}

/// @brief `true` when every element of `Matrix` is exactly `0.0f` — the all-zero shape a caller can write.
///
/// Kept separate from the identity test because the two are DIFFERENT failures with different messages: a
/// zero matrix means "this field was explicitly cleared", while the identity means "this field was never
/// touched" (`FMat4`'s default initializer, `Math/IMath.h:352-356`) — and only the second one is what a
/// caller who simply forgot the field actually produces.
[[nodiscard]] bool VsmIsZeroMatrix(const FMat4& Matrix) noexcept
{
	for (int Index = 0; Index < 16; ++Index)
	{
		if (Matrix.M[Index] != 0.0f)
		{
			return false;
		}
	}
	return true;
}

/// @brief `true` when `Matrix` is exactly the identity, i.e. `FMat4{}` — an UNFILLED desc member.
///
/// The distinction matters here and nowhere else: `FMat4`'s default constructor initializes to the identity
/// (`Math/IMath.h:352-356`), so `FVsmGpuPageMarkerDesc Desc;` without `Desc.ViewToClip = ...` hands this
/// function the identity, not a zero matrix. An identity "view -> clip" describes no camera at all (it would
/// claim a projection scale of `1` and a constant depth of `1`), so it is rejected for the same reason a
/// zero matrix is: it is not a projection, it is the absence of one.
[[nodiscard]] bool VsmIsIdentityMatrix(const FMat4& Matrix) noexcept
{
	for (int Col = 0; Col < 4; ++Col)
	{
		for (int Row = 0; Row < 4; ++Row)
		{
			const float Expected = (Col == Row) ? 1.0f : 0.0f;
			if (Matrix.At(Col, Row) != Expected)
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief `true` when the projection's depth column maps view depth to device depth INJECTIVELY.
///
/// The kernel recovers `clip.w = (C*B - A*D) / (DeviceZ*C - A)` from `A = M(2,2)`, `B = M(3,2)`,
/// `C = M(2,3)`, `D = M(3,3)` (see `VsmGpuPageMarkerShaders.h`). The numerator is `-(A*D - B*C)`, so a zero
/// determinant makes every pixel claim a zero world radius, which drives the footprint to `0`, `log2(0)` to
/// `-inf` and every local light to mip 0 — UE's own page-pool exhaustion failure, reached silently from the
/// CPU side. For every real projection the determinant is non-zero: Maho's `Perspective` gives `B`, its
/// infinite-far variant gives `Near` (`Math/IMath.h:519-586`).
[[nodiscard]] bool VsmHasInvertibleDepth(const FMat4& ViewToClip) noexcept
{
	const float DepthZCoefficient = ViewToClip.At(2, 2);
	const float DepthZConstant    = ViewToClip.At(3, 2);
	const float DepthWCoefficient = ViewToClip.At(2, 3);
	const float DepthWConstant    = ViewToClip.At(3, 3);
	return (DepthZCoefficient * DepthWConstant - DepthZConstant * DepthWCoefficient) != 0.0f;
}

/// @brief Why a desc's `ViewToClip` cannot produce a footprint, or `nullptr` when it can.
///
/// "Not filled => refuse" is the whole point: the local-light footprint has exactly ONE UE-legal source
/// (`VirtualShadowMapProjectionCommon.ush:42-46`) and this build keeps no inverse-projection fallback, so a
/// desc without a usable projection must fail loudly rather than record a marker from an invented radius.
[[nodiscard]] const char* VsmViewToClipRejection(const FMat4& ViewToClip) noexcept
{
	if (VsmIsZeroMatrix(ViewToClip))
	{
		return "it is the zero matrix (the caller never wrote it)";
	}
	if (VsmIsIdentityMatrix(ViewToClip))
	{
		return "it is still FMat4's default identity (the caller never wrote it)";
	}
	if (!VsmHasInvertibleDepth(ViewToClip))
	{
		return "its depth column is singular (M(2,2)*M(3,3) == M(3,2)*M(2,3)), so no device depth maps to a "
			"finite clip.w";
	}
	return nullptr;
}

} // namespace

namespace Maho
{

bool FVsmGpuPageMarker::Initialize(IRHI& Rhi, IRenderService& Render,
	const FVsmGpuPageMarkerConfig& Config)
{
	// The kernel is acquired from the anonymous `IShaderProgramLibrary` by GLSL text, so this unit no
	// longer needs a renderer entry point. The parameter stays (the caller and this class's public
	// signature are unchanged) and is explicitly discarded to keep `/W4` at zero (C4100).
	(void)Render;

	// A second `Initialize` on a live instance would overwrite the handles of a live pipeline. Releasing
	// first makes this call idempotent AND makes every failure path below a clean "nothing is owned".
	Release(Rhi);

	if (Config.PageTableEntries == 0u)
	{
		// Not a warning: the kernel rejects every store when the bound is zero, so an initialized marker
		// with a zero-entry table would be a silent no-op that still costs a full dispatch every frame.
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"a zero-entry page table cannot be marked into (Config.PageTableEntries == 0)");
		return false;
	}

	MarkerConfig = Config;
	MarkerConfig.PixelStride.X = VsmClampStride(Config.PixelStride.X);
	MarkerConfig.PixelStride.Y = VsmClampStride(Config.PixelStride.Y);

	if (MarkerConfig.bUseFroxels)
	{
		// Carried, reported, not silently reinterpreted: this stage implements UE's PIXEL path, which is the
		// same marking restricted to the receivers the primary view can see
		// (`r.Shadow.Virtual.MarkPagesUseFroxels = 0`). The froxel domain (O5) is an alternative INPUT,
		// never a second rule.
		MAHO_LOG_WARN("VirtualShadowMap.PageMarker",
			"bUseFroxels was requested but M4-A implements the pixel marking path only; recording "
			"VsmMarkPagesFromPixels (r.Shadow.Virtual.MarkPagesUseFroxels = 0 semantics)");
	}

	std::vector<std::uint32_t> Spirv;
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(KVsmMarkPagesFromPixelsGlsl, EShaderStageType::Compute,
			"VSM.MarkPagesFromPixels", Spirv)
		|| Spirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker", "the page-marking kernel failed to compile");
		return false;
	}

	// The Wave 0 Set 0 shape, spelled as slot COUNTS because that is what the RHI builds the descriptor-set
	// layout from (`FRHIComputePipelineDesc`): uniform 0, sampled slot 0 (depth), storage slots 0..2
	// (projections / request flags / the reserved page-flags slot), no storage image.
	FRHIComputePipelineDesc PipelineDesc;
	PipelineDesc.ComputeSpirv               = Spirv;
	PipelineDesc.UniformBindingCount        = 1u; // binding 0
	PipelineDesc.SampledTextureBindingCount = 1u; // binding 4
	PipelineDesc.StorageBufferBindingCount  = 3u; // bindings 12, 13 and the reserved 14
	PipelineDesc.StorageImageBindingCount   = 0u;
	PipelineDesc.DebugName                  = "VSM.GpuPageMarker";
	Pipeline = Rhi.CreateComputePipeline(PipelineDesc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker", "the page-marking pipeline could not be created");
		Release(Rhi);
		return false;
	}

	// ── The D32_SFloat sampling variant: the SAME kernel with a `sampler2D` depth carrier ────────
	//
	// Compiled eagerly (one extra glslang job at Initialize, zero per-frame cost) so `Record` can pick it for
	// a `D32_SFloat` frame with no pipeline creation inside a frame's recording. The Set 0 shape is identical,
	// because only the sampled image's TYPE changes.
	std::vector<std::uint32_t> FloatSpirv;
	if (!ShaderLib->AcquireGlslStage(KVsmMarkPagesFromPixelsFloatGlsl, EShaderStageType::Compute,
			"VSM.MarkPagesFromPixelsFloat", FloatSpirv)
		|| FloatSpirv.empty())
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"the D32_SFloat page-marking variant failed to compile");
		Release(Rhi);
		return false;
	}
	FRHIComputePipelineDesc FloatDesc = PipelineDesc;
	FloatDesc.ComputeSpirv = FloatSpirv;
	FloatDesc.DebugName    = "VSM.GpuPageMarkerFloatDepth";
	PipelineFloatDepth = Rhi.CreateComputePipeline(FloatDesc);
	if (!PipelineFloatDepth.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"the D32_SFloat page-marking pipeline could not be created");
		Release(Rhi);
		return false;
	}

	// One persistent host-visible uniform buffer: the per-frame parameters are 192 B, so the upload is a
	// mapped memcpy rather than a staging round trip (`ERHIMemoryUsage::CpuToGpu`).
	FRHIBufferDesc UniformDesc;
	UniformDesc.SizeBytes = sizeof(FVsmPageMarkerUniforms);
	UniformDesc.Usage     = ERHIBufferUsage::Uniform;
	UniformDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
	UniformDesc.DebugName = "VSM.PageMarkerParams";
	UniformBuffer = Rhi.CreateBuffer(UniformDesc);
	if (!UniformBuffer.IsValid())
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker", "the page-marking uniform buffer could not be created");
		Release(Rhi);
		return false;
	}

	bInitialized = true;
	MAHO_LOG_INFO("VirtualShadowMap.PageMarker",
		"M4-A pixel marker live: {} page-table entries, {} projections, stride {}x{}, group {}x{}, depth "
		"variants R32_UInt + D32_SFloat (selected per frame from the live scene-depth format)",
		MarkerConfig.PageTableEntries, MarkerConfig.ProjectionCount, MarkerConfig.PixelStride.X,
		MarkerConfig.PixelStride.Y, KVsmPageMarkerGroupSize, KVsmPageMarkerGroupSize);
	return true;
}

void FVsmGpuPageMarker::Release(IRHI& Rhi)
{
	bInitialized = false;

	if (Pipeline.IsValid())
	{
		Rhi.DestroyComputePipeline(Pipeline);
		Pipeline = {};
	}
	if (PipelineFloatDepth.IsValid())
	{
		Rhi.DestroyComputePipeline(PipelineFloatDepth);
		PipelineFloatDepth = {};
	}
	if (UniformBuffer.IsValid())
	{
		Rhi.DestroyBuffer(UniformBuffer);
		UniformBuffer = {};
	}
}

bool FVsmGpuPageMarker::Record(IRHI& Rhi, IRHICommandList& List, const FVsmGpuPageMarkerDesc& Desc)
{
	if (!bInitialized || !UniformBuffer.IsValid())
	{
		return false;
	}

	// WHICH depth variant this frame records is decided HERE, from the LIVE format, never from a build flag:
	//   - `R32_UInt`     -> `uniform usampler2D` + `uintBitsToFloat` (the frozen mechanism contract);
	//   - `D32_SFloat`   -> `uniform sampler2D` + a direct `.r` read (the engine's own `"Scene3DDepth"`).
	// A format the marker has no sampler for is REFUSED: binding a `D32_SFloat` view to a `usampler2D` (or the
	// reverse) is a descriptor-type mismatch, i.e. a validation error, and silently skipping the pass would
	// turn "wrong format" into "no shadow, no message".
	const bool bFloatDepthCarrier = (Desc.DepthFormat == ERHIFormat::D32_SFloat);
	const FRHIComputePipelineHandle ActivePipeline = bFloatDepthCarrier ? PipelineFloatDepth : Pipeline;
	if (!ActivePipeline.IsValid()
		|| (Desc.DepthFormat != ERHIFormat::D32_SFloat && Desc.DepthFormat != ERHIFormat::R32_UInt))
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"the page marker has no sampler for the scene depth format {} (supported: R32_UInt float bits, "
			"D32_SFloat); refusing to record rather than mismatching the descriptor",
			static_cast<int>(Desc.DepthFormat));
		return false;
	}
	if (!Desc.DepthTexture.IsValid() || !Desc.ProjectionBuffer.IsValid() || !Desc.RequestFlags.IsValid())
	{
		// A stale handle means the caller's ring slot was recycled under it; dispatching anyway would sample
		// a destroyed image, which is a device loss rather than a wrong picture.
		return false;
	}

	const float ExtentX    = Desc.ScreenParams.X;
	const float ExtentY    = Desc.ScreenParams.Y;
	const float InvExtentX = Desc.ScreenParams.Z;
	const float InvExtentY = Desc.ScreenParams.W;
	if (!(ExtentX >= 1.0f) || !(ExtentY >= 1.0f) || !(InvExtentX > 0.0f) || !(InvExtentY > 0.0f))
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"the screen params are not a valid view extent ({}, {} with reciprocal {}, {})", ExtentX,
			ExtentY, InvExtentX, InvExtentY);
		return false;
	}

	// ── The primary view's projection: the footprint's ONLY legal source ──────────────────────────
	//
	// `RadiusWorld` is `DepthScale * RadiusScreen`, and both factors are read out of this matrix and the
	// view extent (`VirtualShadowMapProjectionCommon.ush:42-46`). There is deliberately no fallback: the
	// earlier build derived the radius from `InvViewProj`'s derivative, which is a DIFFERENT formula from
	// UE's and therefore picks a different mip for the same receiver. A desc that did not fill the
	// projection is refused here rather than recorded from an invented radius.
	//
	// Checked even when no projection asked for a page this frame, exactly like the handles and the screen
	// params above: a desc that describes no camera is a caller bug on every frame, not only on the frames
	// that happen to have a local light.
	if (const char* Rejection = VsmViewToClipRejection(Desc.ViewToClip))
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"FVsmGpuPageMarkerDesc::ViewToClip is not a usable view->clip matrix: {}; refusing to record the "
			"page marker (the local-light footprint has no approximation path)", Rejection);
		return false;
	}

	const float ViewSizeX    = Desc.ViewSizeAndInvSize.X;
	const float ViewSizeY    = Desc.ViewSizeAndInvSize.Y;
	const float InvViewSizeX = Desc.ViewSizeAndInvSize.Z;
	const float InvViewSizeY = Desc.ViewSizeAndInvSize.W;
	if (!(ViewSizeX >= 1.0f) || !(ViewSizeY >= 1.0f) || !(InvViewSizeX > 0.0f) || !(InvViewSizeY > 0.0f))
	{
		// `RadiusScreen = 1 / (viewSize * projectionScale)` (UE `:42-43`): a zero extent makes it infinite,
		// and an infinite radius drives the footprint past `VSM_MAX_MIP_LEVELS` for every receiver.
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker",
			"the view size and its reciprocal are not a valid extent ({}, {} with reciprocal {}, {})",
			ViewSizeX, ViewSizeY, InvViewSizeX, InvViewSizeY);
		return false;
	}

	if (MarkerConfig.ProjectionCount == 0u)
	{
		// No light asked for a virtual shadow map this frame. Recording a zero-group dispatch is not a legal
		// Vulkan command, and there is nothing to mark, so the pass simply does not exist this frame.
		return true;
	}

	FVsmPageMarkerUniforms Uniforms{};
	std::memcpy(Uniforms.InvViewProj, Desc.InvViewProj.M, sizeof(Uniforms.InvViewProj));
	std::memcpy(Uniforms.ViewToClip, Desc.ViewToClip.M, sizeof(Uniforms.ViewToClip));
	Uniforms.ViewSizeAndInvSize[0] = ViewSizeX;
	Uniforms.ViewSizeAndInvSize[1] = ViewSizeY;
	Uniforms.ViewSizeAndInvSize[2] = InvViewSizeX;
	Uniforms.ViewSizeAndInvSize[3] = InvViewSizeY;
	Uniforms.ScreenParams[0] = ExtentX;
	Uniforms.ScreenParams[1] = ExtentY;
	Uniforms.ScreenParams[2] = InvExtentX;
	Uniforms.ScreenParams[3] = InvExtentY;
	Uniforms.Dilation[0] = KVsmPageMarkerDilationDirectional;
	Uniforms.Dilation[1] = KVsmPageMarkerDilationLocal;
	Uniforms.Dilation[2] = 0.0f;
	Uniforms.Dilation[3] = 0.0f;
	Uniforms.Meta[0] = MarkerConfig.PageTableEntries;
	Uniforms.Meta[1] = MarkerConfig.ProjectionCount;
	Uniforms.Meta[2] = MarkerConfig.PixelStride.X;
	Uniforms.Meta[3] = MarkerConfig.PixelStride.Y;

	if (!Rhi.UploadBuffer(UniformBuffer,
			std::as_bytes(std::span<const FVsmPageMarkerUniforms>(&Uniforms, 1u))))
	{
		MAHO_LOG_ERROR("VirtualShadowMap.PageMarker", "the page-marking parameters could not be uploaded");
		return false;
	}

	// The request flags are PLAIN STORES, so this dispatch must be ordered after whatever wrote the table
	// earlier this frame — the caller's clear, and the coarse pages the CPU path marked before it
	// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:2076-2081`).
	// A same-state barrier records exactly that execution + memory dependency. The projection table needs
	// none: it is a read-only input the caller uploaded before recording began, which is how the
	// mechanism's own marking pass treats it too.
	List.BufferBarrier(Desc.RequestFlags, ERHIBufferState::StorageReadWrite,
		ERHIBufferState::StorageReadWrite);

	List.BindComputePipeline(ActivePipeline);
	List.BindUniformBuffer(0u, UniformBuffer);
	// Sampled slot 0. `texelFetch` ignores the sampler state, so the nearest/clamp choice only has to be a
	// legal descriptor — and clamp is what every other data lookup in this mechanism uses.
	List.BindSampledTexture(0u, Desc.DepthTexture, ERHISamplerType::NearestClamp);
	List.BindStorageBuffer(0u, Desc.ProjectionBuffer);
	List.BindStorageBuffer(1u, Desc.RequestFlags);

	// `ceil(ceil(extent / PixelStride) / 8)` per axis, `1` in `z`
	// (`VirtualShadowMapArray.cpp:2238-2240, 2265-2270`).
	const std::uint32_t ExtentPixelsX = static_cast<std::uint32_t>(ExtentX);
	const std::uint32_t ExtentPixelsY = static_cast<std::uint32_t>(ExtentY);
	const std::uint32_t StridedX = VsmDivideAndRoundUp(ExtentPixelsX, MarkerConfig.PixelStride.X);
	const std::uint32_t StridedY = VsmDivideAndRoundUp(ExtentPixelsY, MarkerConfig.PixelStride.Y);
	const std::uint32_t GroupCountX = VsmDivideAndRoundUp(StridedX, KVsmPageMarkerGroupSize);
	const std::uint32_t GroupCountY = VsmDivideAndRoundUp(StridedY, KVsmPageMarkerGroupSize);
	List.Dispatch(GroupCountX, GroupCountY, 1u);
	return true;
}

} // namespace Maho