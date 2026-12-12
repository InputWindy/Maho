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
// `Plugins/Rendering/GPUDriven`: the OWNER of the shader debug view (`EGPUDrivenDebugViewType`, pinned by
// `--debug-view=<name>` through `IGPUDrivenService::SetDebugView`, read back by `GetDebugView`). The HDR
// resolve has to know whether THIS frame is a debug-view MEASUREMENT, because that is what decides which
// transfer function it applies (`ERenderKitResolveType`). `GPUDriven.Interfaces` is a HEADER-ONLY target
// and the service is probed anonymously through `Maho::GetGPUDriven()`, so this adds an include path and
// NO import: a host that installs `RenderKit` without `GPUDriven.dll` resolves `Scene` frames only.
#include <GPUDriven/IGPUDriven.h>
#include <Log/ILog.h>
#include <Math/IMath.h>
// Stage 3 / 3A: the shared TONE-CURVE text (`KPostProcessMathGlsl`) the HDR resolve compiles into its own
// fragment stage. `PostProcess.Interfaces` is a HEADER-ONLY target, so this adds an include path and no
// import -- `PostProcess.dll` may be absent and the resolve still works (it uses the free functions, never
// the service, which is what keeps the transfer function applied EXACTLY once).
#include <PostProcess/IPostProcess.h>
// Stage 3 / 3A: the ONE physical sky in the engine. `Atmosphere.Interfaces` is a HEADER-ONLY target (the
// service is probed anonymously through `Maho::GetAtmosphere()`), so this adds an include path and no
// import: a process that ships `RenderKit` without `Atmosphere.dll` degrades to "no sky pass" instead of
// growing a second, project-side sky shader.
#include <Atmosphere/IAtmosphere.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
// F3-F7 / M1: the process's ONE GLSL -> SPIR-V funnel. `Render` still owns the pipelines, but a STAGE is
// compiled by `IShaderProgramLibrary` (`AcquireGlslStage`: content key over the assembled bytes + memory
// LRU + in-flight de-duplication + the disk ShaderDDC), reached anonymously through
// `Maho::GetShaderProgramLibrary()`. HEADER-ONLY -- it arrives via `Render.Interfaces`' own
// `ShaderProgram.Interfaces` -- so `dumpbin /DEPENDENTS RenderKit.dll` gains nothing.
#include <Shader/IShaderProgramLibrary.h>
// Stage 3 / 3A: the camera + the physical environment the HDR resolve reads. Header-only (`SceneMirror` is
// probed anonymously every frame), so a process without the mirror degrades to a default mid-day scene.
#include <SceneMirror/ISceneMirror.h>
#include <StandardAssets/StandardAssets.h>
#include <VFS/IVFS.h>

#include "BuiltinMeshes.h"
#include "LocalVertexFactory.h"
// F2: the HDR resolve's TWO programs as DATA (`RenderKit.HdrResolve.Vertex` / `.Fragment`), plus the
// generated `std140` block's constants and the three frozen `.glsl` snippets. The file also owns the
// `DIAGNOSTIC-ONLY` pre-F2 assembly the sandbox reconciles the desc path against, which is why the
// builders live there and not here: this translation unit has no assembly code of its own any more.
#include "RenderKitShaders.h"

// `MAHO_CHECKF`: the fatal contract assertion `RenderKitShaders.h`'s block-marker splicer reports through
// (the shader contract checks of `Render/ShaderProgramDesc.h` report through it as well). Core is header +
// `MahoCore.dll`, which this plugin already links, so this adds no dependency.
#include <Core/Base/Fatal.h>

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

// ── The GPU parameter block of this plugin: ONE `.block`, spliced at a COMPILE-TIME known position ───
//
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns `Private/Shaders/Blocks/HdrResolve.block` into `HdrResolve.generated.h` in the BUILD tree, and
// that header holds, from ONE std140 pass:
//
//   KHdrResolveBlockBytes      the whole block (176 B)
//   KHdrResolveSet / Binding   the descriptor slot, because the `.block` spells both as numbers
//   KHdrResolveOffset_<Field>  per-field byte offset  } the same numbers the generated GLSL carries
//   KHdrResolveSpan_<Field>    per-field byte span    } as `layout(offset = N)`
//   KHdrResolveBlockGlsl       the GLSL declaration itself
//
// `FHdrResolveUniforms` below pins every one of those numbers against the compiler's own `offsetof`,
// so a reordering on EITHER side is a build failure in this translation unit rather than a silently
// shifted HDR resolve.
//
// WHERE THE GENERATED HEADER IS INCLUDED. In `RenderKitShaders.h`, inside `namespace RenderKitDetail`,
// exactly ONCE: the header carries no `#include` of its own, so it is expanded inside the namespace that
// owns the block's constants (`<cstdint>` is included before it there, which is why it must not be
// pulled in here as well -- `#pragma once` plus a second include under a DIFFERENT namespace is how one
// build ends up with the constants in one namespace and its consumers looking in another).

namespace
{

/// @brief The ring ceiling this kit sizes its own bookkeeping with (mirrors the RDG's fixed array).
inline constexpr std::size_t KMaxKitSlots = 16;

/// @brief Log throttling for the counted CSM-fit degradation (A3): 1 line per 256 failed frames.
///
/// A DIAGNOSTIC cadence, not a rendering constant: the counter itself is exact, and the point of the
/// stride is that "the sky/fog CSM broke" stays visible on a 60 fps log without filling it.
inline constexpr std::uint64_t KCsmFitFailureLogStride = 256;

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

/// @brief The registry key of an externally created texture: the very `{Index, Generation}` pair the
///        handle already carries, packed the same way an asset handle is.
///
/// `Generation` is part of it on purpose: the device recycles a freed texture index, so keying on the index
/// alone would let a stale handle destroy a NEW texture that happens to have inherited its slot.
[[nodiscard]] std::uint64_t TextureHandleKey(Maho::FRHITextureHandle Texture) noexcept
{
	return (static_cast<std::uint64_t>(Texture.Generation) << 32)
		| static_cast<std::uint64_t>(Texture.Index);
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
///
/// @param bSampleable Adds `ERHITextureUsage::Sampled`, which the 3A HDR resolve needs: its sky branch tests
///        `depth == 0.0`, so the depth image is BOUND AS A SAMPLED TEXTURE. The bit is added only while the
///        HDR pipeline is on, so the default path's depth target keeps exactly the descriptor (and the
///        exactly-sized allocation) it always had.
[[nodiscard]] FRHITextureDesc MakeDepthTargetDesc(std::string_view DebugName, FRHIExtent2D Extent,
	bool bSampleable = false)
{
	FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(1u, Extent.Width);
	Desc.Height    = (std::max)(1u, Extent.Height);
	Desc.MipLevels = 1;
	Desc.Format    = KSceneDepthFormat;
	Desc.Usage     = ERHITextureUsage::DepthStencilAttachment;
	if (bSampleable)
	{
		Desc.Usage = Desc.Usage | ERHITextureUsage::Sampled;
	}
	Desc.DebugName = DebugName;
	return Desc;
}

// ── Stage 3 / 3A: the two extra targets the HDR pipeline owns ────────────────────────────────

/// @brief Descriptor of the HDR scene colour (`R16G16B16A16_SFloat`): the geometry pass's linear output.
///
/// `Sampled | TransferSrc` on top of the attachment bit: the HDR resolve SAMPLES it, and the capture path
/// may read it back, so both usages are required (a missing `Sampled` bit is a validation error on the bind,
/// not a slow frame).
[[nodiscard]] FRHITextureDesc MakeHdrColorTargetDesc(std::string_view DebugName, FRHIExtent2D Extent)
{
	FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(1u, Extent.Width);
	Desc.Height    = (std::max)(1u, Extent.Height);
	Desc.MipLevels = 1;
	Desc.Format    = KHdrSceneColorFormat;
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	Desc.DebugName = DebugName;
	return Desc;
}

/// @brief Descriptor of the THIN normal + roughness G-buffer (Gap #4 / 4.3).
///
/// `ColorAttachment` (the producer writes it), `Sampled` (the reflection tracer reads it) and `Storage`
/// (kept available for a future compute resolve that writes it in place). `TransferSrc` is deliberately
/// absent: nothing reads this image back, and asking for a usage nobody uses only widens the format
/// feature surface on the minimum-spec device. It follows the WINDOW, exactly like the HDR colour it
/// accompanies: a reflection trace is per-pixel, so a target whose extent drifted from the viewport would
/// make the tracer sample the wrong pixel.
[[nodiscard]] FRHITextureDesc MakeNormalRoughnessTargetDesc(std::string_view DebugName, FRHIExtent2D Extent)
{
	FRHITextureDesc Desc{};
	Desc.Width     = (std::max)(1u, Extent.Width);
	Desc.Height    = (std::max)(1u, Extent.Height);
	Desc.MipLevels = 1;
	Desc.Format    = KNormalRoughnessFormat;
	Desc.Usage     = ERHITextureUsage::ColorAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::Storage;
	Desc.DebugName = DebugName;
	return Desc;
}

/// @brief Descriptor of the 4-cascade CSM atlas (`D32_SFloat`, `DepthStencilAttachment | Sampled`).
///
/// The atlas is `2 x 2` tiles of `KCsmCascadeResolution`, and it is a STANDARD `[0, 1]` depth map (near `0`,
/// far `1`), not the engine's Reverse-Z one: a classic orthographic light matrix is `[0, 1]`, and
/// `FGPUDrivenViewDesc::bStandardDepthCompare` is what asks the cascade pipeline to clear/compare the
/// matching way. The extent is FIXED (it does not follow the window) on purpose: a shadow map's resolution
/// must not change when the window is resized, or the shadow's texel density would breathe with the UI.
[[nodiscard]] FRHITextureDesc MakeCsmAtlasDesc(std::string_view DebugName)
{
	FRHITextureDesc Desc{};
	Desc.Width     = KCsmAtlasResolution;
	Desc.Height    = KCsmAtlasResolution;
	Desc.MipLevels = 1;
	Desc.Format    = KCsmAtlasFormat;
	Desc.Usage     = ERHITextureUsage::DepthStencilAttachment | ERHITextureUsage::Sampled
		| ERHITextureUsage::TransferSrc;
	Desc.DebugName = DebugName;
	return Desc;
}

/// @brief The HDR resolve's `std140` block (eleven `vec4` rows, 176 B), mirrored by its fragment stage.
///
/// The field list, the order and the byte size belong to `Private/Shaders/Blocks/HdrResolve.block`: the
/// per-field `static_assert`s below pin this record against the generated numbers, so this comment
/// cannot be the only place a stale row count hides.
struct FHdrResolveUniforms
{
	/// @brief `xyz` = the camera's forward axis, `w` = `tan(FovX / 2)`.
	FVec4 CameraForward{ 0.0f, 0.0f, -1.0f, 1.0f };

	/// @brief `xyz` = the camera's right axis, `w` = `tan(FovY / 2)`.
	FVec4 CameraRight{ 1.0f, 0.0f, 0.0f, 0.577f };

	/// @brief `xyz` = the camera's up axis, `w` = the exposure multiplier (linear, not EV).
	FVec4 CameraUp{ 0.0f, 1.0f, 0.0f, 1.0f };

	/// @brief `xyz` = unit vector TOWARDS the sun, `w` = the sun's radiance multiplier.
	FVec4 SunDirection{ 0.35f, 0.86f, 0.36f, 3.14f };

	/// @brief `rgb` = linear sun colour, `w` = the sky's radiance multiplier.
	FVec4 SunColor{ 1.0f, 0.96f, 0.88f, 0.55f };

	/// @brief `rgb` = linear sky colour, `w` = the fog density (unused by the backdrop, kept for parity).
	FVec4 SkyColor{ 0.55f, 0.72f, 0.95f, 0.0f };

	/// @brief `rgb` = the ground bounce, `w` = the bloom intensity.
	FVec4 GroundBounce{ 0.22f, 0.20f, 0.18f, 0.05f };

	/// @brief `rgb` = the fog / horizon colour, `w` = the bloom gather radius in pixels.
	FVec4 FogColor{ 0.50f, 0.54f, 0.56f, 12.0f };

	/// @brief `x` = tone mapper (0 AgX / 1 ACES / 2 Reinhard), `y` = white point, `z` = dither, `w` = sky.
	FVec4 Params{ 1.0f, 4.0f, 1.0f, 1.0f };

	/// @brief `xy` = the target extent in pixels, `zw` = `1 / xy`.
	FVec4 Viewport{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `x` = FXAA blend strength (`0` disables it), `y` = FXAA relative luma threshold,
	///        `z` = FXAA absolute luma threshold, `w` = reserved.
	FVec4 Params2{ 0.75f, 0.166f, 0.0833f, 0.0f };
};

inline constexpr std::uint32_t KHdrResolveUniformBytes =
	RenderKitDetail::KHdrResolveBlockBytes;
static_assert(sizeof(FHdrResolveUniforms) == KHdrResolveUniformBytes,
	"FHdrResolveUniforms must be EXACTLY the generated std140 block: "
	"Private/Shaders/Blocks/HdrResolve.block is the single source of truth for its field list, order "
	"and byte size (eleven vec4 rows)");
static_assert(offsetof(FHdrResolveUniforms, CameraForward)
		== RenderKitDetail::KHdrResolveOffset_CameraForward,
	"CameraForward: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, CameraRight) == RenderKitDetail::KHdrResolveOffset_CameraRight,
	"CameraRight: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, CameraUp) == RenderKitDetail::KHdrResolveOffset_CameraUp,
	"CameraUp: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, SunDirection)
		== RenderKitDetail::KHdrResolveOffset_SunDirection,
	"SunDirection: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, SunColor) == RenderKitDetail::KHdrResolveOffset_SunColor,
	"SunColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, SkyColor) == RenderKitDetail::KHdrResolveOffset_SkyColor,
	"SkyColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, GroundBounce)
		== RenderKitDetail::KHdrResolveOffset_GroundBounce,
	"GroundBounce: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, FogColor) == RenderKitDetail::KHdrResolveOffset_FogColor,
	"FogColor: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, Params) == RenderKitDetail::KHdrResolveOffset_Params,
	"Params: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, Viewport) == RenderKitDetail::KHdrResolveOffset_Viewport,
	"Viewport: the C++ offsetof must equal the generated std140 offset");
static_assert(offsetof(FHdrResolveUniforms, Params2) == RenderKitDetail::KHdrResolveOffset_Params2,
	"Params2: the C++ offsetof must equal the generated std140 offset");
static_assert(RenderKitDetail::KHdrResolveSet == 0u,
	"the HDR resolve declares ONE descriptor set (Set 0), which is the set the bind call uses");
static_assert(std::is_trivially_copyable_v<FHdrResolveUniforms>,
	"the resolve block is one memcpy into a persistently mapped ring slot");

// ── The three frozen GLSL snippets moved to `RenderKitShaders.h` ───────────────────────────────────
//
// `KHdrResolveVertexShader`, `KHdrResolveUniformBlockGlsl` and `KHdrResolveFragmentBody` are included
// THERE, at `Maho::RenderKit` scope, together with the two `FShaderProgramDesc`s that compose them and
// the `static_assert`s that pin each composition at BUILD time. This translation unit no longer assembles
// shader text at all: it asks `BuildHdrResolveVertexSource()` / `BuildHdrResolveFragmentSource()` for the
// bytes of a desc it did not build, which is what makes "the caller decided where `#version` goes" a thing
// of the past. (The `DIAGNOSTIC-ONLY` pre-F2 append sequence those two replaced lives there too, because
// `Samples/Sandbox` is what reconciles against it.)

/// @brief `FRenderSceneEnvironment::ToneMapperType` -> the chain's `EToneMapperType`.
///
/// The scene side stores a plain `std::uint32_t` on purpose (the CPU half of the engine must stay free of
/// the render plugin's types); this is the ONE translation, used by both the initial parameter block and
/// the per-frame sync, so the two can never disagree about what "1" means.
[[nodiscard]] Maho::EToneMapperType ToneMapperFromScene(std::uint32_t Type) noexcept
{
	switch (Type)
	{
	case 0u: return Maho::EToneMapperType::AgX;
	case 2u: return Maho::EToneMapperType::ReinhardExtended;
	case 1u:
	default: return Maho::EToneMapperType::ACESFitted;
	}
}

/// @brief The scene's EV stops as a LINEAR multiplier: `2^ExposureBias`, bounded by the AUTHORABLE domain.
///
/// A4: this is the ONE function BOTH exposure paths call -- the `PostProcess` chain's
/// `ExposureCompensation` and the single-pass fallback resolve's `CameraUp.w`. They used to be two
/// expressions: the chain clamped `2^bias` into `[0.25, 4.0]` (`-2 .. +2` stops) while the fallback applied
/// `exp2(bias)` unbounded, so the SAME authored `+4 EV` was a 4x image through the chain and a 16x image
/// through the fallback -- a two-truth-source defect, not a look decision.
///
/// The bound is UE's own authoring domain for this field, `AutoExposureBias`
/// (`Engine/Classes/Engine/Scene.h:1822`: `UIMin = "-15.0", UIMax = "15.0"`), i.e. `2^-15 .. 2^15`. Inside
/// it the authored value is applied VERBATIM -- there is no `+2`-stop artistic cap left anywhere. The only
/// numeric guard is NaN: `2^NaN` is `NaN` and one NaN multiplier turns the whole frame into a white or a
/// black plate, so an unrepresentable bias resolves to `1.0` (`0 EV`, "no compensation"), exactly as the
/// scene's own default states it. `inf` needs no separate branch: the clamp above is a total order that
/// already sends it to the domain's edge.
[[nodiscard]] float SceneExposureScale(float ExposureBias) noexcept
{
	if (!(ExposureBias == ExposureBias)) // NaN
	{
		return 1.0f;
	}
	constexpr float KMaxAuthoredExposureStops = 15.0f;
	const float     Stops = (std::max)(-KMaxAuthoredExposureStops,
		(std::min)(ExposureBias, KMaxAuthoredExposureStops));
	return std::exp2(Stops);
}

/// @brief Sanitises one authored `EV100` bound of the exposure window.
///
/// The scene publishes a UE `auto_exposure_min/max_brightness` already converted with
/// `log2(brightness)`, so a legitimate value is a small number. The window is nonetheless clamped HARD to
/// `[-20, +20]` stops: `exp2(+-20)` is `1/1 048 576 .. 1 048 576`, which brackets every camera and every
/// authored level with three orders of magnitude of headroom, while a corrupt manifest (`EV100 = 4000`, or
/// a NaN from a missing `log2` guard) can no longer produce an `inf` exposure that would blow the whole
/// frame to white. A NaN falls back to `Default`, i.e. to the pre-fix behaviour of the missing field.
[[nodiscard]] float ClampAuthoredEv100(float Value, float Default) noexcept
{
	if (!(Value == Value)) // NaN
	{
		return Default;
	}
	return (std::max)(-20.0f, (std::min)(Value, 20.0f));
}

/// @brief One authored colour-grade scalar, clamped into the range its control is defined on.
///
/// The engine's `FPostProcessParams` is the destination of a manifest's numbers, and a manifest is AUTHOR
/// DATA: a corrupt `colorGain = 1e9` must not be able to turn one channel into a full-frame white clip, and
/// a `0` gamma would make `pow(x, 0) == 1` (a white image). A NaN falls back to the neutral `1.0`, which is
/// the documented "the level authored nothing" value.
[[nodiscard]] float ClampGradeScalar(float Value, float Low, float High) noexcept
{
	if (!(Value == Value)) // NaN
	{
		return 1.0f;
	}
	return (std::max)(Low, (std::min)(Value, High));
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
			// Stage 3 / 3A: the HDR pipeline switch. DEFAULT `1`: the shipping look is the 3A linear HDR
			// pipeline (R16G16B16A16_SFloat + Cook-Torrance GGX + physical sky + the industrial
			// PostProcess chain), not the 2-RT LDR fallback. `--legacy-ldr` / `r.RenderKit.HdrPipeline=0`
			// restore the old path exactly, which is what keeps the A/B comparison a one-flag operation.
			(void)CVars->RegisterBool("r.RenderKit.HdrPipeline", true,
				"1 = render the 3D scene into a linear R16G16B16A16_SFloat target with a 4-cascade sun shadow "
				"atlas, then resolve it (physical sky + bloom + ACES/AgX + sRGB) back into 'Scene3DColor'. "
				"0 = the 2-RT LDR pipeline.",
				ECVarFlags::Shipping);
			// W1B.3: the temporal anti-aliasing switch. DEFAULT `1`: a jittered camera + a temporal resolve
			// is part of the highest-quality default; `r.RenderKit.Taa=0` falls back to FXAA 3.11.
			(void)CVars->RegisterBool("r.RenderKit.Taa", true,
				"1 = temporal anti-aliasing inside the HDR post chain (Halton(2, 3) jitter + depth "
				"reprojection + YCoCg variance clip + disocclusion rejection). Requires r.RenderKit.HdrPipeline.",
				ECVarFlags::Shipping);
			// W0.7 / UE-GI-OVEREXPOSURE + Gap #3: WHO decides the exposure policy of the chain this kit owns.
			//
			// TRI-STATE (`-1 / 0 / 1`) instead of a bool, because there are now two legitimate owners
			// and the CVar must be able to tell "the user overrode it" from "nobody said anything":
			//   - `-1` (the default) = FOLLOW THE SCENE: `FRenderSceneEnvironment::bAutoExposure`, which
			//     an imported UE level fills from its own manifest (`postProcess.bAutoExposure`). That is
			//     what makes a level that authored "the eye exposes this" render that way, and a level
			//     that authored a fixed exposure keep the exact image its manifest calibrated;
			//   - `0` = FORCE the scene-calibrated MANUAL exposure (`ExposureCompensation = 2^bias`), so
			//     `ExposureBias == 0` is a linear multiplier of exactly `1.0` -- the pre-Gap-#3 default,
			//     still reachable in one flag for a colour-regression run;
			//   - `1` = FORCE the 64-bin histogram with the physical middle grey `KeyValue = 0.18`.
			//
			// (A bool could not express the third state, which is why the historical `false` default would
			// have silently defeated every manifest that asks for automatic exposure.)
			(void)CVars->RegisterInt("r.RenderKit.AutoExposure", -1,
				"-1 (default) = follow FRenderSceneEnvironment::bAutoExposure (a UE manifest's own "
				"postProcess.bAutoExposure). 0 = force the scene-calibrated MANUAL exposure (2^ExposureBias). "
				"1 = force the 64-bin histogram (physical middle grey 0.18, times 2^ExposureBias).",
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

	// ── IRenderKitService: the 3A HDR pipeline (Stage 3, APPENDED) ───────────────────────

	void SetHdrPipelineEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsHdrPipelineEnabled() const noexcept override;
	[[nodiscard]] std::string_view GetHdrColorTargetName() const noexcept override;
	[[nodiscard]] std::string_view GetCsmAtlasTargetName() const noexcept override;
	[[nodiscard]] bool IsHdrUsingPostProcessChain() const noexcept override;
	[[nodiscard]] FRHITextureHandle GetCsmAtlasTexture(std::size_t Slot) const noexcept override;
	[[nodiscard]] FRHITextureHandle CreateTextureFromRgba8(std::string_view DebugName,
		std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8) override;
	[[nodiscard]] FRHITextureHandle CreateTextureFromRgba8Ex(std::string_view DebugName,
		std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8, bool bSrgb,
		bool bGenerateMips) override;
	[[nodiscard]] std::uint32_t UploadStaticMesh(const FStaticMeshAsset& Mesh,
		std::string_view DebugName) override;
	[[nodiscard]] std::uint32_t UploadStaticMeshRaw(const FStaticMeshAsset& Mesh,
		std::string_view DebugName, bool bBuildNanoMesh = true) override;
	[[nodiscard]] std::shared_ptr<const FStaticMeshAsset> GetMeshCpuGeometry(
		std::uint32_t MeshId) const noexcept override;

	// ── W1B.3: the TAA switch + the frame contract it publishes (APPENDED) ───────────────────
	void SetTaaEnabled(bool bEnabled) override;
	[[nodiscard]] bool IsTaaEnabled() const noexcept override;
	[[nodiscard]] bool IsHdrUsingTaa() const noexcept override;
	[[nodiscard]] FVec2 GetTaaJitterPixels() const noexcept override;
	[[nodiscard]] FVec2 GetPrevTaaJitterPixels() const noexcept override;
	[[nodiscard]] std::uint64_t GetTaaFrameIndex() const noexcept override;

	// ── Gap5: the release door for `CreateTextureFromRgba8` (APPENDED) ───────────────────────
	void DestroyTexture(FRHITextureHandle Texture) override;
	[[nodiscard]] std::size_t GetOwnedExternalTextureCount() const noexcept override;

	// ── Gap #4 / 4.3: the thin normal + roughness G-buffer (APPENDED) ────────────────────────
	[[nodiscard]] std::string_view GetNormalRoughnessTargetName() const noexcept override
	{
		return KRTScene3DNormalRoughness;
	}
	[[nodiscard]] FRHITextureHandle GetNormalRoughnessTexture(std::size_t Slot) const noexcept override;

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

	// ── Stage 3 / 3A: the HDR resolve (registered ONLY while the HDR pipeline is on) ───────────────
	//
	// THE COMPATIBILITY STORY IS THIS CLASS. `IRenderService::GetFeatureCount()` is what
	// `MahoAgentHost --headless --frames=20` asserts (`features == 4`), so an always-registered sixth
	// feature would fail that assertion in a process that never asked for HDR. The feature therefore
	// exists as a MEMBER (no allocation, no registration) and is registered by `SetHdrPipelineEnabled(true)`
	// / unregistered by `SetHdrPipelineEnabled(false)` and by `Shutdown`.
	class FHdrResolveFeature final : public IRenderFeature
	{
	public:
		explicit FHdrResolveFeature(FRenderKitModule& InOwner) : Owner(InOwner) {}

		[[nodiscard]] std::string_view GetName() const noexcept override
		{
			return "RenderKit.HdrResolve";
		}

		/// @brief `PostProcess`: it must run AFTER every `Scene3D` feature (it consumes their output) and
		///        BEFORE the `UI` composite (which samples the LDR image it writes).
		[[nodiscard]] ERenderFeatureStage GetStage() const noexcept override
		{
			return ERenderFeatureStage::PostProcess;
		}

		bool InitializeResources(IRenderService& Render, IRHI& RHI) override;
		void ReleaseResources(IRHI& RHI) override;
		void SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Advance) override;

	private:
		FRenderKitModule& Owner;

		/// @brief The resolve pipeline (full-screen triangle, one colour attachment, no depth).
		FRHIPipelineHandle Pipeline{};
		std::vector<std::uint32_t> VertexSpirv;
		std::vector<std::uint32_t> FragmentSpirv;

		/// @brief Per-ring-slot `FHdrResolveUniforms` (persistently mapped, written in the execute body).
		std::array<FRHIBufferHandle, KMaxKitSlots> UniformBuffers{};
		std::size_t SlotCount = 0;
	};

	/// @brief Uploads the three standard meshes and verifies they own ids `0..2`.
	[[nodiscard]] bool UploadBuiltinMeshes();

	/// @brief Sizes / clears the named targets for this frame (the whole `Setup` stage).
	void SetupFrame(IRDGBuilder& RDG);

	/// @brief `true` while THIS frame carries a shader debug view, i.e. while it is a MEASUREMENT frame.
	///
	/// The debug view is `GPUDriven`'s (`EGPUDrivenDebugViewType`), and its fragment stage substitutes the
	/// selected RAW LINEAR channel for the shaded radiance in `Scene3DColorHdr`. That makes the frame an
	/// instrument reading, so the resolve applies the MEASUREMENT transfer function
	/// (`ERenderKitResolveType::Measurement`: `clamp(linear)` -> sRGB -> 8 bit, exposure multiplier exactly
	/// `1.0`, no tone curve / dither / bloom / grade / film curve / vignette) instead of the scene's look.
	///
	/// Frame thread, once per HDR frame. The service is probed ANONYMOUSLY (`Maho::GetGPUDriven()`) and a
	/// process without `GPUDriven.dll` therefore answers `false` -- the scene path, byte for byte.
	[[nodiscard]] bool IsDebugViewMeasurementFrame() const noexcept;

	/// @brief Builds the HDR resolve's uniform block for this frame (camera basis + the scene environment).
	///
	/// Reads `ISceneMirror` anonymously (camera + `GetEnvironment()`) and degrades to a neutral mid-day
	/// default when the mirror is absent, so the resolve never shades from a zeroed / black environment.
	///
	/// @param bMeasurement This frame is a debug-view MEASUREMENT: the block then carries
	///        `Params2.w = 1` (which selects the neutral branch of the fragment body) and publishes
	///        `ResolveRenderKitExposureScale(Measurement, ...)` == `1.0` as the exposure multiplier, so the
	///        value the debug view wrote is the value that reaches the encoder.
	[[nodiscard]] FHdrResolveUniforms BuildHdrResolveUniforms(FRHIExtent2D Extent,
		bool bMeasurement) const;

	/// @brief Advances the Halton phase and returns this frame's TAA contract (W1B.3).
	///
	/// Frame thread, once per HDR frame. It reads the camera from `ISceneMirror` (the same probe
	/// `BuildHdrResolveUniforms` uses, so the two can never disagree about the view), rebuilds the
	/// UNJITTERED `Projection * View`, inverts it, derives the Halton(2, 3) jitter of this frame and stores
	/// the unjittered matrix as the NEXT frame's `PrevViewProj`. It also decides whether this frame has to
	/// drop the history (the first frame, a resize, or an explicit `SetTaaEnabled`).
	struct FTaaFrameContract
	{
		FMat4 CurrInvViewProj = FMat4::Identity();
		FMat4 PrevViewProj    = FMat4::Identity();
		FVec2 JitterPixels{ 0.0f, 0.0f };
		FVec2 PrevJitterPixels{ 0.0f, 0.0f };
		bool  bResetHistory = true;
	};
	[[nodiscard]] FTaaFrameContract AdvanceTaaFrame(FRHIExtent2D Extent);

	/// @brief Makes sure the optional `PostProcess` service is initialized for the HDR chain.
	///
	/// The 3A pipeline's `RenderKit.HdrPostProcess` branch needs a LIVE `IPostProcessService`: an installed
	/// but UN-initialized one records nothing and the LDR target would keep its clear value. So the first
	/// HDR frame (or the explicit `SetHdrPipelineEnabled(true)`) initializes it with the industrial defaults
	/// -- 5-level Karis Bloom, 64-bin log-luminance auto exposure, AgX, IGN dither, and TAA / FXAA selected
	/// by `IsTaaEnabled()`. A service somebody else already initialized is left strictly alone
	/// (`bOwnedPostProcessInit` records which of the two happened).
	void EnsurePostProcessInitialized(FRHIExtent2D Extent);

	/// @brief Pushes the live `FRenderSceneEnvironment` into the chain THIS kit owns (once per frame).
	///
	/// `ExposureCompensation = SceneExposureScale(Environment.ExposureBias)` (the SAME function the fallback
	/// resolve calls -- A4), `ToneMapper` from `Environment.ToneMapperType` (`0 = AgX, 1 = ACES,
	/// 2 = Reinhard`) and `BloomIntensity` from `Environment.BloomIntensity` through the ONE unit
	/// calibration (`AtmosphereUeBloomIntensityToChainWeight` -- A2), so the imported UE scene's ACES /
	/// exposure / bloom calibration is what the chain actually resolves instead of a hard-coded AgX +
	/// `5.0` compensation.
	///
	/// STRICTLY a no-op when the chain belongs to somebody else (`bOwnedPostProcessInit == false`): an
	/// externally tuned chain must never be overwritten from here. The call writes the parameters ONLY when
	/// one of them really changed, and it NEVER touches `Taa.bResetHistory` -- a per-frame parameter sync
	/// that reset the temporal history would turn TAA into "one jittered frame + a fresh history each
	/// frame", i.e. an aliased single-sample image.
	bool SyncPostProcessEnvironment();

	/// @brief Makes sure the engine `Atmosphere` service is initialized for the HDR chain.
	///
	/// `Plugins/WorldFX/Atmosphere` ships the CPU half (transmittance, height fog, CSM) usable with
	/// no device at all, and its GPU half only once `Initialize` created the three LUTs, the Froxel volume and
	/// the frame uniform rings. A host that installs the DLL but never initializes it would render against a
	/// cleared backdrop, so the first HDR frame brings it up -- and only an instance THIS kit brought up is
	/// shut down by `Shutdown` (`bOwnedAtmosphereInit` records which of the two happened, exactly like
	/// `bOwnedPostProcessInit`).
	void EnsureAtmosphereInitialized(FRHIExtent2D Extent);

	/// @brief Pushes the live scene environment into `IAtmosphereService` (sun, sky tint and fog).
	///
	/// The engine's sky is a PHYSICAL model: it integrates Rayleigh + Mie + ozone for the altitude and the
	/// sun direction it is given. What the project owns is the scene's AUTHORED values, so this is the one
	/// translation from `FRenderSceneEnvironment` to `FAtmosphereParams` / `FHeightFogParams`, and it returns
	/// `true` when something really changed (which is also when the LUTs have to be re-baked).
	bool SyncAtmosphereEnvironment();

	/// @brief Builds this frame's `FAtmosphereFrameDesc` (camera basis, depth range, sun, fog, viewport).
	///
	/// Reverse-Z `ViewProj` (unjittered: a sky pass must not inherit the TAA jitter), the camera basis rows of
	/// `FMat4::LookAt`, and `tan(Fov/2)` per axis -- byte-for-byte the block `AtmosphereViewRay` consumes.
	[[nodiscard]] Maho::FAtmosphereFrameDesc BuildAtmosphereFrameDesc(FRHIExtent2D Extent) const;

	/// @brief The scene's local lights, projected onto the Froxel volume's `FAtmosphereLocalLightDesc`.
	///
	/// Gap #3: `RenderFroxelVolume` needs the frame's LIGHTS, not just the sun -- a torch in a foggy hall
	/// produces no halo otherwise. The environment publishes up to 256 ranked point / spot lights; the
	/// volume carries `KAtmosphereMaxLocalLights` (64), so the NEAREST-to-camera ones are taken in the
	/// order `ProjectImporter` already ranked them (`FRenderSceneLight::Color` is the HDR radiance, so no
	/// unit conversion happens here).
	///
	/// @return A shared vector: the frame desc's `LocalLights` span has to outlive the recording call and
	///         the pass body runs at EXECUTE time, so the lambda captures this handle rather than a
	///         stack vector. No GPU resource is involved -- this is the reason a per-frame
	///         `std::vector` cannot be a plain member captured by reference.
	[[nodiscard]] static std::shared_ptr<std::vector<Maho::FAtmosphereLocalLightDesc>>
	BuildAtmosphereLocalLights(const FRenderSceneEnvironment& Environment, const FVec3& CameraPosition);

	/// @brief `true` when this frame's fog belongs to the `Atmosphere` mechanism (Gap #3).
	///
	/// The two fog implementations must never run on the same pixel: `GPUDriven`'s analytic
	/// `GDApplyHeightFog` is the fallback for a host WITHOUT `Atmosphere.dll`, and once the engine's
	/// physical chain owns the frame the project path switches it off (and `SceneRenderer` publishes
	/// `FogDensity = 0` to the forward pass, so the two cannot double up).
	[[nodiscard]] bool IsAtmosphereFogActive() const;

	/// @brief Adds one clear pass over a colour target (+ optional depth) at `Extent`.
	void AddClearPass(IRDGBuilder& RDG, std::string_view PassName, FRDGTextureHandle Color,
		FRDGTextureHandle Depth, FRHIExtent2D Extent, FRHIClearColor ClearColor);

	/// @brief Uploads one RGBA8 block into a NEW `Sampled | TransferDst` texture (`{}` on failure).
	///
	/// @param bSrgb          Upload as `R8G8B8A8_SRGB` (hardware decode in the sampler) instead of
	///                       `R8G8B8A8_UNorm`. This is the SINGLE decision that removes a double gamma: an
	///                       sRGB-encoded albedo map uploaded as UNORM must be decoded by the shader with
	///                       `pow(2.2)`, while the SRGB format decodes in HARDWARE and the shader must not.
	/// @param bGenerateMips  Build the full hardware mip chain (`IRHI::GenerateTextureMipmaps`) right after
	///                       the mip-0 upload. `false` reproduces the historical single-level texture.
	[[nodiscard]] FRHITextureHandle UploadRgba8Texture(std::string_view DebugName, std::uint32_t Width,
		std::uint32_t Height, std::span<const std::byte> Pixels, bool bSrgb = false,
		bool bGenerateMips = false);

	/// @brief Uploads one asset-layer SoA mesh, generating whatever stream the asset does not carry.
	///
	/// @param bBuildNanoMesh When `false` the expensive CPU Cluster-LOD cook is SKIPPED: the GPU mesh is
	///        uploaded exactly as before and the RESOLVED CPU geometry is retained for
	///        `GetMeshCpuGeometry`, which is what lets a large level go straight to `GPUDriven`'s
	///        Whole-Mesh path (1 range + 1 instance per object) instead of expanding into 10k+ clusters
	///        per mesh. When `true` the behaviour is byte-for-byte the historical one.
	[[nodiscard]] std::uint32_t UploadMeshAssetPayload(const FStaticMeshAsset& Asset,
		std::string_view DebugName, bool bBuildNanoMesh = true);

	/// @brief Retains the RESOLVED CPU streams of `MeshId` for the Whole-Mesh path (idempotent).
	///
	/// The copy is normalised: every one of the four streams is present and parallel to `Positions` (the
	/// same generated fallbacks the GPU upload used) and the bounds are measured, so a downstream
	/// `RegisterMesh` can never reject it and a downstream cull bound can never be a zero box.
	///
	/// The generic `AuxSlots` ride along UNCHANGED: they are already validated against `Positions` by
	/// `FStaticMeshAsset::IsValid()`, and the whole-mesh path is where a later consumer (a Wave-2
	/// `FGPUDrivenMeshDesc::AuxSlots`) reads them, so dropping them here would silently delete the layer
	/// from every mesh that reaches the GPU through the one-instance-per-object door.
	void CacheMeshCpuGeometry(std::uint32_t MeshId, const FStaticMeshAsset& Asset,
		std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents);

	/// @brief Forgets the retained CPU geometry of `MeshId` (safe for an id that never had any).
	void DropMeshCpuGeometry(std::uint32_t MeshId);

	/// @brief Cooks one already-resolved CPU mesh into a `FNanoMeshAsset` and caches it under `MeshId`.
	///
	/// The four streams handed in here are exactly what the GPU mirror was uploaded from (the built-in
	/// generators' own output, or the asset plus its generated fallbacks), so the Cluster-LOD asset and the
	/// drawn mesh are the SAME geometry. A process without `NanoMesh.dll` probes a `nullptr` and this is a
	/// no-op: the kit keeps working with zero behavioural change.
	///
	/// @param AuxSlots The mesh's generic `AuxSlots[1..3]` (the `FStaticMeshAsset` layer). Every POPULATED
	///        slot is forwarded into `FNanoMeshBuildInput::ExtraAttributes`, so a QEM edge collapse already
	///        preserves it with the interpolation the slot declares. `AuxSlot0` is deliberately NOT taken
	///        from here: it IS the tangent stream (`location = 3` is where `Tangent` has always lived), and
	///        the caller resolves it into `Tangents` -- see `UploadMeshAssetPayload`.
	void CacheNanoAsset(std::uint32_t MeshId, std::span<const FVec3> Positions,
		std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents,
		std::span<const std::uint32_t> Indices, std::span<const FStaticMeshAuxSlot> AuxSlots,
		std::string_view DebugName);

	/// @brief Forgets the cached NanoMesh asset of `MeshId` (safe for an id that never had one).
	void DropNanoAsset(std::uint32_t MeshId);

	void ReleaseAssetMirrors();

	/// @brief Destroys every `CreateTextureFromRgba8` texture a caller never handed back (`Shutdown`).
	///
	/// The device must be idle before this runs: a submitted command list may still be sampling one of them,
	/// and `vkDestroyImage` on an image a pending submission references is a validation error at best. Returns
	/// the number of textures it destroyed, which is what a leak report names.
	std::size_t DestroyOwnedExternalTextures();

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

	/// @brief EVERY texture `CreateTextureFromRgba8` created and nobody handed back yet (Gap5).
	///
	/// Why a SECOND registry instead of a flag on `AssetTextures`: these textures have no asset handle at all
	/// (`ProjectImporter` decodes a PNG and hands the bytes straight in), so they never enter the mirror map
	/// and `ReleaseAssetMirror` can never find them. Without this set the ONLY object that knows the handle
	/// is the caller, and a caller that drops it leaks the `VkImage` for the life of the device -- which is
	/// exactly what `RHI::Shutdown` reported as "reclaimed N leaked GPU resource handle(s)".
	///
	/// Guarded by `AssetMirrorMutex`: the create / destroy pair runs on the frame thread like every other
	/// mirror operation, and `Shutdown` reads it after the last frame.
	std::unordered_map<std::uint64_t, FRHITextureHandle> ExternalTextures;

	/// @brief The Cluster-LOD asset of every `MeshId` this kit has ever cooked (keyed by `MeshId`).
	///
	/// Separate from the asset-mirror maps on purpose: a BUILT-IN mesh (`0..2`) has no asset handle but
	/// still owns a NanoMesh asset, and an asset mesh outlives its handle because the renderer's geometry
	/// pool keeps the `MeshId` alive until `DestroyMeshGeometry`.
	mutable std::mutex NanoAssetMutex;
	std::unordered_map<std::uint32_t, std::shared_ptr<const FNanoMeshAsset>> MeshNanoAssets;

	/// @brief The RESOLVED CPU geometry of every `MeshId` this kit has ever uploaded (keyed by `MeshId`).
	///
	/// This is the Whole-Mesh door's storage. It exists because the CPU payload the caller handed to
	/// `UploadStaticMesh` dies with the caller's `FStaticMeshAsset`: a level loader parses a `.glb`, uploads
	/// it and drops it. `SceneRenderer` draws the REAL mesh from these streams when no Cluster-LOD asset
	/// exists (a large level skips the cook on purpose) or when the cluster range table is exhausted, so
	/// the alternative to keeping them is drawing a 1 m cube -- or nothing at all.
	///
	/// Guarded by `NanoAssetMutex`: both maps are written by an upload and dropped by
	/// `ReleaseAssetMirror` / `ReleaseAssetMirrors`, which run on the same (frame) thread but are read by
	/// `GetMeshCpuGeometry` from a const / `noexcept` accessor.
	mutable std::unordered_map<std::uint32_t, std::shared_ptr<const FStaticMeshAsset>> MeshCpuGeometries;

	/// @brief THIS consumer's position in the asset hub's lifecycle ring (never shared with anyone).
	std::uint64_t AssetEventCursor = 0;

	// ── Stage 3 / 3A: the HDR pipeline switch and the resolve feature ─────────────────────────────
	//
	// `HdrFeature` is a MEMBER, not an allocation: it is constructed with this module and only ever
	// REGISTERED on demand, so a process that never enables HDR carries zero extra feature, zero extra
	// target and zero extra byte of GPU state -- which is exactly the compatibility contract.
	FHdrResolveFeature HdrFeature{ *this };

	/// @brief The switch (`SetHdrPipelineEnabled`). Guarded by `ControlMutex` like the rest of the state a
	///        non-frame thread may read (`IsHdrPipelineEnabled` is a `noexcept` query).
	bool bHdrPipelineEnabled = false;

	/// @brief `true` once somebody EXPLICITLY called `SetHdrPipelineEnabled` (the API beats the CVar).
	///
	/// The CVar defaults to `1` now, so "read the CVar in Initialize" would silently re-enable the pipeline
	/// after a host deliberately turned it off before `Initialize` (`--legacy-ldr` does exactly that, and a
	/// test that calls `SetHdrPipelineEnabled(false)` first must win). The flag is what makes the
	/// precedence "explicit API call, then CVar" true instead of merely documented.
	bool bHdrExplicitlySet = false;

	/// @brief Set by `SetHdrPipelineEnabled` itself, so `Initialize`'s own `SetHdrPipelineEnabled(true)`
	///        does not count as an explicit caller and cannot pin the state against a later CVar read.
	bool bApplyingHdrFromDefaults = false;

	/// @brief W0.7: `true` when this frame's HDR resolve went through the `PostProcess` chain.
	///
	/// Written by `FHdrResolveFeature::SetupPasses` on the frame thread right before it records either
	/// the chain or the fallback, and read by `IsHdrUsingPostProcessChain()` from the same thread.
	bool bHdrUsesPostProcessChain = false;

	/// @brief `true` while `HdrFeature` really occupies a slot in the renderer's feature list.
	bool bHdrFeatureRegistered = false;

	// ── W1B.3: the temporal anti-aliasing switch and the frame contract it publishes ──────────────
	//
	// THE DEFAULT IS `false` AND EVERY FIELD BELOW IS INERT UNTIL IT IS FLIPPED: the HDR resolve then
	// records the exact `FPostProcessFrameDesc` it recorded before this block existed (no depth, no
	// matrices, no jitter), which is what keeps `--headless --frames=20` byte-identical.

	/// @brief The switch (`SetTaaEnabled`), guarded by `ControlMutex` like the other control state.
	bool bTaaEnabled = false;

	/// @brief `true` once somebody EXPLICITLY called `SetTaaEnabled` (the API beats the CVar).
	bool bTaaExplicitlySet = false;

	/// @brief `true` while `Initialize` is applying its own default, so the flag above stays honest.
	bool bApplyingTaaFromDefaults = false;

	/// @brief `true` when THIS module initialized the `PostProcess` service (`Shutdown` must not fight an
	///        externally owned chain, and the renderer's own feature teardown owns the GPU objects).
	bool bOwnedPostProcessInit = false;

	/// @brief `true` when THIS module initialized the engine `Atmosphere` service (same ownership rule).
	bool bOwnedAtmosphereInit = false;

	/// @brief `true` once the "no atmosphere, no sky pass" warning has been emitted (once per process, not
	///        once per frame: a 60 fps log flood is not a diagnosis).
	bool bAtmosphereSkyWarned = false;

	/// @brief How many frames `IAtmosphereService::ComputeCsmCascades` REJECTED the camera fit (A3).
	///
	/// The count is the observable that separates "the sun CSM is broken" from "the fog is unshadowed by
	/// design": a failed fit publishes zero cascades from the producer, and this counter (plus the throttled
	/// warning it drives) is the only evidence. `mutable` because `BuildAtmosphereFrameDesc` is a `const`
	/// frame-thread query; only the frame thread touches it.
	mutable std::uint64_t CsmFitFailureCount = 0;

	/// @brief `true` when the chain this kit initialized runs the histogram auto exposure
	///        (`r.RenderKit.AutoExposure = -1` follows `FRenderSceneEnvironment::bAutoExposure`).
	bool bAutoExposureEnabled = false;

	/// @brief `true` once the resolved exposure POLICY has been logged (one line per change, not per frame).
	bool bExposurePolicyLogged = false;

	/// @brief Gap #3: the `Atmosphere` Froxel volume + `ApplyFog` really ran on the LAST HDR frame.
	///
	/// Written by `FHdrResolveFeature::SetupPasses` on the frame thread and read by the same thread, so a
	/// plain bool is the whole contract -- exactly like `bHdrUsesPostProcessChain`. It is the observable
	/// an acceptance run asserts on instead of trusting a comment: "the physical fog chain is in the
	/// frame" is either true or it is not.
	bool bAtmosphereFogActive = false;

	/// @brief `true` once the "fog recorded" line has been logged (once per process, not per frame).
	bool bAtmosphereFogLogged = false;

	// ── THE DEBUG-VIEW RESOLVE STATE (see `IsDebugViewMeasurementFrame`) ─────────────────────────
	//
	// These two fields are the LOG's contract, not the render path's: the transfer function is selected
	// from `IsDebugViewMeasurementFrame()` on every frame (a `--debug-view` run can be switched at any
	// time through `IGPUDrivenService::SetDebugView`), while the line prints ONCE per TRANSITION, so a
	// 25-frame capture is a handful of lines instead of 25 -- and a normal run prints nothing new at all.
	//
	// They are the WHOLE description that line prints -- WHICH transfer function, WHICH debug view -- so
	// they are also the state the transition is measured against: switching from one debug channel to
	// another changes what the frame means and must print a line, and that used to be invisible because
	// only the measurement BOOLEAN was tracked. Keeping the pair in the feature (rather than as locals
	// that exist only to be formatted into the `MAHO_LOG_INFO` arguments) is what keeps the line's inputs
	// LIVE in Shipping too, where `MAHO_LOG_INFO` expands to `((void)0)` and such a local is dead code
	// (C4189 at /W4) with no log left to justify it.
	/// @brief The transfer function the last logged line described (`Scene` before the first one).
	Maho::ERenderKitResolveType LastResolveType = Maho::ERenderKitResolveType::Scene;
	/// @brief The debug view the last logged line described (`None` before the first one).
	Maho::EGPUDrivenDebugViewType LastDebugView = Maho::EGPUDrivenDebugViewType::None;

	/// @brief THIS frame's TAA contract, resolved in `SetupFrame` (`Setup` stage) and consumed by
	///        `RenderKit.HdrPostProcess` (`PostProcess` stage).
	///
	/// It is cached for the whole frame on purpose. The jitter phase has to be decided ONCE, before
	/// `Scene3D` runs, because `SceneRenderer::PublishViews` bakes the SAME `JitterPixels` into the main
	/// camera's projection matrix. Advancing the Halton counter later (inside the `PostProcess` stage, which
	/// is what the code used to do) left the geometry written with the PREVIOUS frame's phase while the TAA
	/// pass reprojected against THIS frame's phase -- a one-frame, sub-pixel mismatch on every pixel, i.e. a
	/// permanently soft image instead of an anti-aliased one.
	FTaaFrameContract CurrentTaaContract{};

	/// @brief `true` when `CurrentTaaContract` belongs to the frame currently being built.
	bool bTaaContractValid = false;

	/// @brief `true` when the LAST HDR frame really ran the temporal resolve (`IsHdrUsingTaa`).
	bool bHdrUsesTaa = false;

	/// @brief Monotonic frame index the Halton phase is derived from (0 = never published a frame yet).
	std::uint64_t TaaFrameIndex = 0;

	/// @brief This frame's / the previous frame's jitter in pixels.
	FVec2 TaaJitterPixels{ 0.0f, 0.0f };
	FVec2 PrevTaaJitterPixels{ 0.0f, 0.0f };

	/// @brief The previous frame's UNJITTERED `Projection * View` (what the history was rendered with).
	///
	/// The history reprojection needs exactly this: `PrevViewProj` in the TAA contract is the matrix the
	/// PREVIOUS frame's pixels were produced with, and the jitter is applied separately (as
	/// `PrevJitterPixels`), so it must NOT be folded in here.
	FMat4 PrevTaaViewProj = FMat4::Identity();
	bool  bTaaPrevViewProjValid = false;

	/// @brief The extent `PrevTaaViewProj` was measured at (a resize invalidates the history).
	FRHIExtent2D TaaPrevExtent{};

	/// @brief `true` forces the next published frame to drop the history (enable / resize / explicit reset).
	bool bTaaNeedsReset = true;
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

	// The 3A HDR pipeline is OPT-IN from two places, in this order: an explicit `SetHdrPipelineEnabled(...)`
	// that arrived BEFORE initialization (the switch is remembered AND flagged explicit), then the
	// `r.RenderKit.HdrPipeline` CVar (default `1`). The explicit call wins, which is what makes
	// `--legacy-ldr` able to turn the highest-quality default back off from a command line.
	//
	// W1B.3: TAA is resolved FIRST, because `SetHdrPipelineEnabled(true)` initializes the optional
	// `PostProcess` service -- and that initialization must already see the final `AntiAliasingType` /
	// `Taa.bEnabled`, or the chain would come up as FXAA and the switch would have to patch it afterwards.
	bool bEnableTaa = false;
	if (!bTaaExplicitlySet)
	{
		if (const ICVarRegistry* CVars = GetCVarRegistry())
		{
			if (const IConsoleVariable* Variable = CVars->Find("r.RenderKit.Taa"))
			{
				bEnableTaa = Variable->GetInt() != 0;
			}
		}
	}
	else
	{
		const std::lock_guard Lock(ControlMutex);
		bEnableTaa = bTaaEnabled;
	}
	if (bEnableTaa)
	{
		bApplyingTaaFromDefaults = true;
		SetTaaEnabled(true);
		bApplyingTaaFromDefaults = false;
	}

	bool bEnableHdr = false;
	if (!bHdrExplicitlySet)
	{
		if (const ICVarRegistry* CVars = GetCVarRegistry())
		{
			if (const IConsoleVariable* Variable = CVars->Find("r.RenderKit.HdrPipeline"))
			{
				bEnableHdr = Variable->GetInt() != 0;
			}
		}
	}
	else
	{
		const std::lock_guard Lock(ControlMutex);
		bEnableHdr = bHdrPipelineEnabled;
	}
	if (bEnableHdr)
	{
		bApplyingHdrFromDefaults = true;
		SetHdrPipelineEnabled(true);
		bApplyingHdrFromDefaults = false;
	}
	return true;
}

void FRenderKitModule::Shutdown()
{
	if (Render != nullptr)
	{
		// The HDR resolve feature goes FIRST: it holds the ring buffers the renderer must have stopped
		// walking before they are destroyed.
		if (bHdrFeatureRegistered)
		{
			// `UnregisterFeature` only drops the registration -- it never calls `ReleaseResources` (the
			// renderer does that for the features it still owns at `Render->Shutdown()`). This feature has
			// left that list by then, so its per-ring-slot uniform buffers must be released HERE, while the
			// device is alive: skipping it left `FramesInFlight` 176-byte uniform buffers alive at
			// `RHI::Shutdown` ("Shutdown reclaimed N leaked GPU resource handle(s)").
			if (RHI != nullptr)
			{
				HdrFeature.ReleaseResources(*RHI);
			}
			(void)Render->UnregisterFeature(&HdrFeature);
			bHdrFeatureRegistered = false;
		}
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
		// The 3A targets may or may not exist (they only do while HDR was enabled); the destroy call is a
		// no-op returning `false` for a target that was never created.
		(void)Render->DestroyRenderTarget(KRTScene3DColorHdr);
		(void)Render->DestroyRenderTarget(KRTScene3DCsmAtlas);
		// Gap #4 / 4.3: the thin G-buffer is part of the SAME HDR target set, so it is released by the same
		// two paths. Missing it here is exactly the "window-sized image nobody owns any more" leak the RHI
		// would have to reclaim at `ShutdownDevice`.
		(void)Render->DestroyRenderTarget(KRTScene3DNormalRoughness);
	}

	// ── Gap5: the LAST owner of every externally created texture ─────────────────────────────────────
	//
	// `CreateTextureFromRgba8` hands a raw texture to a caller that is neither a feature nor an asset, so no
	// `ReleaseResources` and no `ReleaseAssetMirror` will ever see it. If that caller does not hand it back,
	// this kit is the only object left that knows the handle -- and the alternative to freeing it here is
	// `RHI::ShutdownDevice` reclaiming it as a leaked handle (582 of them on a converted level).
	//
	// ORDER IS LOAD-BEARING. The device is waited IDLE first: destroying an image a submitted command list
	// still samples is a validation error followed by a GPU fault on some drivers, i.e. the opposite of a
	// leak fix. `WaitIdle` is exactly why this belongs in the kit's shutdown and not in a destructor.
	if (RHI != nullptr)
	{
		RHI->WaitIdle();
		const std::size_t Reclaimed = DestroyOwnedExternalTextures();
		if (Reclaimed > 0)
		{
			MAHO_LOG_INFO("RenderKit",
				"shutdown released {} external texture(s) a caller never handed back", Reclaimed);
		}
	}
	else
	{
		// No live RHI at all: the device is already gone, so the handles are only forgotten (the same rule
		// `DestroyTexture` follows). Clearing them keeps a later `Initialize` from inheriting stale values.
		(void)DestroyOwnedExternalTextures();
	}

	// The optional `PostProcess` chain this module initialized is NOT destroyed here: the plugin owns its
	// GPU objects and releases them from its own `IRenderService` feature (`ReleaseResources`), which the
	// renderer runs BEFORE `RHI::Shutdown`. Only the ownership flag is dropped, so a later re-`Initialize`
	// of this kit can bring a fresh chain up again instead of assuming one still exists.
	bOwnedPostProcessInit = false;

	// The `Atmosphere` service THIS kit brought up owns LUTs, a Froxel volume and two uniform rings on the
	// device, so it is shut down HERE, while the RHI is still alive. An instance somebody else initialized is
	// left strictly alone (`bOwnedAtmosphereInit` records which of the two happened).
	if (bOwnedAtmosphereInit)
	{
		if (Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere())
		{
			Atmosphere->Shutdown();
		}
		bOwnedAtmosphereInit = false;
	}
	bAtmosphereSkyWarned = false;
	// Gap #3: the fog observables die with the device, like every other per-session flag above.
	bAtmosphereFogActive = false;
	bAtmosphereFogLogged = false;

	ReleaseAssetMirrors();
	LocalVertexFactory.reset();

	Render       = nullptr;
	RHI          = nullptr;
	bInitialized = false;
	AssetEventCursor = 0;
	{
		const std::lock_guard Lock(ControlMutex);
		RenderExtent = FRHIExtent2D{};
		bHdrPipelineEnabled = false;
		// W1B.3: the TAA state dies with the device; the next `Initialize` starts from a clean history.
		bTaaEnabled           = false;
		bHdrUsesTaa           = false;
		TaaFrameIndex         = 0;
		TaaJitterPixels       = FVec2{ 0.0f, 0.0f };
		PrevTaaJitterPixels   = FVec2{ 0.0f, 0.0f };
		PrevTaaViewProj       = FMat4::Identity();
		bTaaPrevViewProjValid = false;
		TaaPrevExtent         = FRHIExtent2D{};
		bTaaNeedsReset        = true;
	}
	// The explicit-vs-CVar precedence is per SESSION state, not per device: a fresh `Initialize` reads the
	// CVars again (a re-initializing host may legitimately want the opposite of its first choice).
	bHdrExplicitlySet    = false;
	bTaaExplicitlySet    = false;
	bTaaContractValid    = false;
	CurrentTaaContract   = FTaaFrameContract{};
}

// ── Built-in geometry ───────────────────────────────────────────────────────────────────

namespace
{
/// @brief Maps a mesh-side aux-slot interpolation onto the Cluster-LOD builder's twin enum.
///
/// The two enums carry the SAME four rules under different names (one lives in the asset layer, one in the
/// pure-CPU NanoMesh plugin, neither may include the other), so the mapping is an explicit switch instead of
/// a `static_cast` that would silently follow a future reordering: adding a rule on one side must fail to
/// compile here, not misinterpret a stream.
[[nodiscard]] constexpr ENanoInterpolationType ToNanoInterpolationType(
	EStaticMeshAuxSlotInterpolationType Type) noexcept
{
	switch (Type)
	{
	case EStaticMeshAuxSlotInterpolationType::Linear:
		return ENanoInterpolationType::Linear;
	case EStaticMeshAuxSlotInterpolationType::NormalizedDirection:
		return ENanoInterpolationType::NormalizedVec3;
	case EStaticMeshAuxSlotInterpolationType::TangentVec4:
		return ENanoInterpolationType::TangentVec4;
	case EStaticMeshAuxSlotInterpolationType::Discrete:
		return ENanoInterpolationType::DiscreteDominant;
	}
	return ENanoInterpolationType::Linear;
}
} // namespace

void FRenderKitModule::CacheNanoAsset(std::uint32_t MeshId, std::span<const FVec3> Positions,
	std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents,
	std::span<const std::uint32_t> Indices, std::span<const FStaticMeshAuxSlot> AuxSlots,
	std::string_view DebugName)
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

	// ── The generic auxiliary slots (`AuxSlot1..3`) ────────────────────────────────────────────────────
	//
	// `FNanoMeshBuildInput::ExtraAttributes` is the builder's own generic stream table, so handing a slot
	// over HERE is what makes the layer additive: every QEM edge collapse already carries it with the
	// declared interpolation (unit directions re-normalized, a tangent keeping its discrete handedness,
	// discrete ids never averaged) instead of the renderer inventing a second, private simplification rule.
	//
	// CARRIER IDENTITY: `ENanoAttributeType` mirrors `EVertexAttributeType` and has no `AuxSlot` ordinals,
	// so a slot rides one of its existing carriers. The carrier per slot index is FIXED (a consumer must be
	// able to tell which stream is which) and the `Tangent` / `Color` carriers are deliberately excluded
	// from the generic set: `Tangent` is slot 0 (the values arrived through `Tangents` above) and
	// `Color` is multiplied into `BaseLinear` by the shading path TODAY, so routing a generic slot there
	// would silently turn a baked semantic mask into an RGB tint -- the exact defect the slot layer exists
	// to remove. The three carriers used below are storage-only (no pass reads them yet), which is what
	// lets Wave 2 (`GPUDriven`) re-point them at real slot-indexed pools without a behaviour change here.
	constexpr std::array<ENanoAttributeType, KStaticMeshMaxAuxSlots> KAuxCarriers{ {
		ENanoAttributeType::Tangent,     // slot 0 -- satisfied by the resolved tangent stream above
		ENanoAttributeType::UV1,         // slot 1
		ENanoAttributeType::Custom0,     // slot 2
		ENanoAttributeType::BoneWeights, // slot 3
	} };

	std::array<std::vector<float>, KStaticMeshMaxAuxSlots> AuxData;
	std::array<FNanoAttributeStreamView, KStaticMeshMaxAuxSlots + 1u> ExtraViews{};
	std::size_t                                                      ExtraViewCount = 0;
	if (!TangentData.empty())
	{
		ExtraViews[ExtraViewCount++] = TangentStream;
	}
	for (std::size_t SlotIndex = 1u; SlotIndex < KStaticMeshMaxAuxSlots; ++SlotIndex)
	{
		if (SlotIndex >= AuxSlots.size())
		{
			break;
		}
		const FStaticMeshAuxSlot& Slot = AuxSlots[SlotIndex];
		if (!Slot.IsPopulated() || Slot.Values.size() != Positions.size())
		{
			continue;
		}
		const std::uint32_t Components = (std::min)(Slot.ComponentCount, std::uint8_t{ 4 });
		if (Components == 0u)
		{
			continue;
		}

		std::vector<float>& Data = AuxData[SlotIndex];
		Data.reserve(Slot.Values.size() * Components);
		for (const FVec4& Value : Slot.Values)
		{
			const float Floats[4] = { Value.X, Value.Y, Value.Z, Value.W };
			for (std::uint32_t Component = 0; Component < Components; ++Component)
			{
				Data.push_back(Floats[Component]);
			}
		}

		FNanoAttributeStreamView& View = ExtraViews[ExtraViewCount++];
		View.AttributeType     = KAuxCarriers[SlotIndex];
		View.InterpolationType = ToNanoInterpolationType(Slot.InterpolationType);
		View.ComponentCount    = Components;
		View.Data              = std::span<const float>(Data.data(), Data.size());
	}

	FNanoMeshBuildInput Input{};
	Input.Positions = Positions;
	Input.Normals   = Normals;
	Input.UV0       = UV0;
	Input.Indices   = Indices;
	Input.DebugName = DebugName;
	// An EMPTY span when there is no extra stream: the builder then derives nothing extra and the asset
	// simply carries Normal + UV0, exactly like the legacy two-stream form.
	Input.ExtraAttributes = (ExtraViewCount == 0u)
		? std::span<const FNanoAttributeStreamView>{}
		: std::span<const FNanoAttributeStreamView>(ExtraViews.data(), ExtraViewCount);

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
	[[maybe_unused]] const std::size_t   AttributeStreams = Asset->Attributes.size();
	{
		const std::lock_guard Lock(NanoAssetMutex);
		MeshNanoAssets[MeshId] = std::move(Asset);
	}
	MAHO_LOG_INFO("RenderKit",
		"NanoMesh asset cached for MeshId {} ('{}': {} clusters / {} LODs, tangent stream {}, {} "
		"attribute streams)",
		MeshId, DebugName, ClusterCount, LodCount, bHasTangent, AttributeStreams);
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

		// A1: the generators' geometric contract is re-derived HERE, from the very streams that are about
		// to be uploaded -- outward winding for the vertex normals and `Cross(T, B) == N` per vertex (see
		// `ValidateBuiltinMesh`). The `Plane` generator shipped a `Y = {1, 0, 0}` typo that pointed the
		// ground's normal along `+X` for as long as nobody checked; a generator bug must fail the upload
		// instead of shading wrong on every frame.
		{
			std::size_t BadTriangle = 0;
			std::size_t BadVertex   = 0;
			if (!ValidateBuiltinMesh(Data, BadTriangle, BadVertex))
			{
				MAHO_LOG_ERROR("RenderKit",
					"built-in mesh {} failed its winding / tangent-frame contract (triangle {}, vertex {})",
					Index, BadTriangle, BadVertex);
				return false;
			}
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
		// cooked without re-reading the generator: the GPU mirror has no CPU copy to build from. A built-in
		// mesh has no generic slot layer (its four streams are the whole geometry), hence the empty span.
		CacheNanoAsset(MeshId, std::span<const FVec3>(Data.Positions), std::span<const FVec3>(Data.Normals),
			std::span<const FVec2>(Data.UV0), std::span<const FVec4>(Data.Tangents),
			std::span<const std::uint32_t>(Data.Indices), std::span<const FStaticMeshAuxSlot>{},
			KMeshNames[Index]);

		// `GetMeshCpuGeometry` documents "every `MeshId` this kit has ever uploaded", and a built-in mesh IS
		// uploaded here: retaining its resolved streams is what makes that contract true for ids `0..2`
		// instead of only for asset mirrors (the Whole-Mesh path then draws the SAME geometry as the
		// Cluster-LOD one), and it is also the observable an independent test grades the generators by.
		{
			FStaticMeshAsset Cpu;
			Cpu.Positions = Data.Positions;
			Cpu.Indices   = Data.Indices;
			CacheMeshCpuGeometry(MeshId, Cpu, std::span<const FVec3>(Data.Normals),
				std::span<const FVec2>(Data.UV0), std::span<const FVec4>(Data.Tangents));
		}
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

// ── Stage 3 / 3A: the HDR pipeline switch, the resolve feature and the two new targets ──

void FRenderKitModule::SetHdrPipelineEnabled(bool bEnabled)
{
	// An explicit caller pins the switch: the CVar default (`1`) must never overwrite a deliberate `false`.
	if (!bApplyingHdrFromDefaults)
	{
		bHdrExplicitlySet = true;
	}

	// A kit that is not initialized yet cannot register a feature: the desire is remembered and honoured by
	// the next `Initialize` (`bHdrPipelineEnabled` is the switch; `bHdrFeatureRegistered` is the fact).
	if (Render == nullptr || !bInitialized)
	{
		const std::lock_guard Lock(ControlMutex);
		bHdrPipelineEnabled = bEnabled;
		return;
	}

	const bool bWasRegistered = bHdrFeatureRegistered;
	if (bEnabled == bWasRegistered)
	{
		{
			const std::lock_guard Lock(ControlMutex);
			bHdrPipelineEnabled = bEnabled;
		}
		if (bEnabled)
		{
			// Idempotent second enable: still make sure the chain exists (a `PostProcess` that arrived
			// after this kit initialized would otherwise never be picked up). `ControlMutex` is
			// non-recursive, so the extent read is its OWN scope -- nesting the two guards deadlocks.
			FRHIExtent2D Extent{};
			{
				const std::lock_guard ExtentLock(ControlMutex);
				Extent = RenderExtent;
			}
			EnsurePostProcessInitialized(Extent);
		}
		return;
	}

	if (bEnabled)
	{
		// The optional chain comes up BEFORE the feature: `SetupPasses` reads `IsInitialized()` to decide
		// between `RenderKit.HdrPostProcess` and its own fallback resolve, so a lazily-initialized service
		// would make the very first frame take the fallback and the SECOND frame take the chain -- i.e. a
		// visible one-frame pop and a TAA history built from the wrong image.
		{
			FRHIExtent2D Extent{};
			{
				const std::lock_guard Lock(ControlMutex);
				Extent = RenderExtent;
			}
			EnsurePostProcessInitialized(Extent);
		}
		// `RegisterFeature` initializes the feature when the renderer is already running, so the pipeline and
		// the ring buffers exist before the next frame's SetupPasses can reference them. It is called WITHOUT
		// the control lock held: `InitializeResources` is allowed to query this kit (a non-recursive mutex).
		if (!Render->RegisterFeature(&HdrFeature))
		{
			MAHO_LOG_ERROR("RenderKit", "the HDR resolve feature could not be registered; staying on LDR");
			return;
		}
		bHdrFeatureRegistered = true;
		{
			const std::lock_guard Lock(ControlMutex);
			bHdrPipelineEnabled = true;
		}
		MAHO_LOG_INFO("RenderKit",
			"HDR pipeline enabled: '{}' -> resolve -> '{}' (CSM atlas '{}', {}x{}, {} cascades; thin "
			"normal+roughness G-buffer '{}')",
			KRTScene3DColorHdr, KRTScene3DColor, KRTScene3DCsmAtlas, KCsmAtlasResolution,
			KCsmAtlasResolution, KCsmCascadeCount, KRTScene3DNormalRoughness);
		return;
	}

	(void)Render->UnregisterFeature(&HdrFeature);
	bHdrFeatureRegistered = false;
	// The extra targets go with the feature: leaving them alive would keep a window-sized HDR image AND a
	// 16 MB shadow atlas allocated for a pipeline nobody runs any more.
	(void)Render->DestroyRenderTarget(KRTScene3DColorHdr);
	(void)Render->DestroyRenderTarget(KRTScene3DCsmAtlas);
	(void)Render->DestroyRenderTarget(KRTScene3DNormalRoughness);
	{
		const std::lock_guard Lock(ControlMutex);
		bHdrPipelineEnabled = false;
	}
	// W1B.3: turning the HDR pipeline off takes the TAA switch with it (there is no chain left to resolve
	// into), and the next HDR frame must start from a clean history.
	bTaaNeedsReset = true;
	bHdrUsesTaa    = false;
	MAHO_LOG_INFO("RenderKit", "HDR pipeline disabled: back to the 2-RT LDR path");
}

void FRenderKitModule::EnsurePostProcessInitialized(FRHIExtent2D Extent)
{
	// The service is probed ANONYMOUSLY every time: this plugin never links `PostProcess.lib`, so a host
	// that ships `RenderKit` without the chain keeps the single-pass fallback resolve -- which is exactly
	// the pre-W0.7 behaviour and the reason this call is allowed to be a no-op.
	Maho::IPostProcessService* const Post = Maho::GetPostProcess();
	if (Post == nullptr)
	{
		return;
	}
	if (Post->IsInitialized())
	{
		return; // somebody else owns the chain: never re-initialize (that would drop its history / tuning)
	}
	if (RHI == nullptr || !RHI->IsInitialized())
	{
		// The device must be live: `Initialize` allocates the Bloom pyramid, the histogram buffers and the
		// TAA history. A kit initialized before the device simply tries again on the next HDR frame.
		return;
	}

	Maho::FPostProcessConfig Config{};
	// The ring-sized intermediate follows the swapped extent when it is already known; before the first
	// `SetupFrame` (an explicit `SetHdrPipelineEnabled(true)` from a host) it starts at the class's own
	// default and `RecordPostProcess` re-fits it on the first frame that reports a real extent.
	Config.InitialWidth  = (Extent.Width > 0u) ? Extent.Width : 1280u;
	Config.InitialHeight = (Extent.Height > 0u) ? Extent.Height : 720u;
	// `SceneColorTargetName` / `LdrColorTargetName` stay `nullptr` on purpose: THIS kit records the chain
	// itself inside its `PostProcess`-stage pass (`RecordPostProcess`), so the `PostProcess` plugin's own
	// feature must not record a second copy of the same image.
	Maho::FPostProcessParams& Params = Config.Params;
	const bool                bTaa    = IsTaaEnabled();
	// ── The highest-quality defaults the 3A pipeline asks for ──────────────────────────────────────
	Params.bEnableBloom       = true;    // the 5-level Jimenez/Karis pyramid
	Params.BloomThreshold     = 1.0f;    // only pixels above display white glow
	Params.BloomKnee          = 0.5f;    // a soft window instead of a hard cut (a hard cut bands)
	Params.BloomRadius        = 1.0f;

	// ── The exposure policy: the SCENE decides, the CVar only overrides ─────────────────────────────
	//
	// The historical block was `bAutoExposure = true` + `KeyValue = 0.18` + `ExposureCompensation = 5.0`,
	// i.e. `Target = (0.18 / L_avg) * 5.0 = 0.90 / L_avg`. That formula did not care what the scene MEANT
	// to look like: it drove every frame's average linear luminance to `0.90` (`+2.3 EV` to `+4 EV` over
	// an authored dark interior). Gap #3 restores the two OWNERS the engine actually has:
	//   - the MANUAL branch is the scene's own calibration -- `ManualEV100 = 0` (so `exp2(-0) == 1`)
	//     times `ExposureCompensation = 2^ExposureBias`, i.e. `ExposureBias == 0` is exactly `1.0`;
	//   - the AUTOMATIC branch is the 64-bin histogram with the PHYSICAL middle grey `0.18` and the SAME
	//     scene-calibrated compensation, bounded by `MinEV100 .. MaxEV100` (`-4 .. 12`, the eye's own
	//     range) so a nearly-black frame cannot ask for a `1000x` exposure.
	//
	// WHICH branch runs is `FRenderSceneEnvironment::bAutoExposure` -- the value an imported UE manifest
	// fills from its own `postProcess.bAutoExposure` -- unless `r.RenderKit.AutoExposure` is `0` or `1`,
	// which force one branch explicitly (`-1`, the default, means "follow the scene").
	//
	// The scene the chain is being calibrated against: the mirror's live environment, or the documented
	// mid-day default when this host installed `RenderKit` without a `SceneMirror`.
	FRenderSceneEnvironment Environment{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}
	{
		int AutoExposureChoice = -1;
		if (const ICVarRegistry* CVars = GetCVarRegistry())
		{
			if (const IConsoleVariable* Variable = CVars->Find("r.RenderKit.AutoExposure"))
			{
				AutoExposureChoice = Variable->GetInt();
			}
		}
		const bool bAutoExposure = (AutoExposureChoice == 0) ? false
			: (AutoExposureChoice == 1)      ? true
											 : Environment.bAutoExposure;
		bAutoExposureEnabled = bAutoExposure;
		Params.bAutoExposure = bAutoExposure;
	}

	Params.KeyValue             = 0.18f; // the physical middle grey `k` of the histogram
	Params.LowPercent           = bAutoExposureEnabled ? 0.25f : 0.10f;
	Params.HighPercent          = 0.95f;
	Params.ManualEV100          = 0.0f; // `2^-EV100 == 1`: the multiplier IS the compensation below
	Params.ExposureCompensation = SceneExposureScale(Environment.ExposureBias);
	// ── The AUTHORED window (`PostProcessVolume.autoExposureMin/MaxBrightness`) ──────────────────────
	//
	// This is the number the source level really authored, carried end to end as `EV100` instead of being
	// replaced by an engine opinion. The old hard-coded `-4 .. +12` was the "eye's own range", and its
	// `-4` is a 16x lift: on a night-shift plant authored at 15 lux it dragged the frame's black point up
	// to `luma 15..25` and turned a dark interior into an overcast afternoon. The factory authors
	// `1.0 / 1.0`, i.e. `EV100 0 .. 0` -- a LOCKED 1x exposure -- and that is what makes the cast shadows
	// deep and the hanging lamps the key light again, exactly like the reference frame.
	Params.MinEV100             = ClampAuthoredEv100(Environment.AutoExposureMinEv100, -4.0f);
	Params.MaxEV100             = ClampAuthoredEv100(Environment.AutoExposureMaxEv100, 12.0f);
	// `Min == Max` is the documented LOCKED form: the histogram's target is then bracketed to a single
	// value, so the chain resolves `2^-EV100` and nothing else.
	const bool bExposureLocked = (Params.MinEV100 == Params.MaxEV100);
	// LOCAL EXPOSURE (UE's bilateral `PostProcessLocalExposure`): only meaningful WITH the histogram, and
	// never with a LOCKED window -- its whole job is to lift a shadow / tame a highlight AROUND a moving
	// global average, and applying it to a locked exposure is exactly the "pull the dark room grey" defect
	// this fix removes. Off in the manual branch too, where the scene's own calibration is the answer.
	Params.LocalExposure.bEnabled = bAutoExposureEnabled && !bExposureLocked;
	Params.ToneMapper           = ToneMapperFromScene(Environment.ToneMapperType);
	// A2: the scene authors UE's `bloomIntensity` (a multiplier: `0` off, `1` the authored default,
	// `>1` brighter), while this chain's `BloomIntensity` is the additive composite weight of the
	// pyramid (`0.05` == "a subtle halo"). The two units are NOT the same, and the old
	// `min(Environment.BloomIntensity, 0.25f)` papered over that by silently capping the value at a
	// weight it happened to accept -- a two-layer half-conversion. `AtmosphereUeBloomIntensityToChainWeight`
	// is the ONE calibration (UE `Engine/Source/Runtime/Engine/Private/Scene.cpp:422` default `0.675`,
	// `Engine/Classes/Engine/Scene.h:1533-1535` "0 = off, 1 = default, >1 brighter" up to `UIMax 8`), so
	// nothing is clamped here and the scene's authored number reaches the chain at its own magnitude.
	Params.BloomIntensity       = Maho::AtmosphereUeBloomIntensityToChainWeight(Environment.BloomIntensity);
	// A gentle, colourist-standard split: a little contrast around middle grey so the shadow detail does not
	// read as a grey wash, and a little saturation so the ACES shoulder does not desaturate the whole frame.
	Params.Contrast           = 1.06f;
	Params.Saturation         = 1.08f;
	Params.DitherStrength     = 1.0f;    // one LSB of IGN dither on the 8-bit output
	Params.AntiAliasingType   = bTaa ? Maho::EAntiAliasingType::Taa
									 : Maho::EAntiAliasingType::Fxaa;
	Params.Taa.bEnabled       = bTaa;
	// The very first temporal frame has no valid history, so it must be REPLACED rather than blended with
	// the (uninitialised) ring the chain just allocated. That single-frame drop is owned EXCLUSIVELY by the
	// per-frame contract -- `bTaaNeedsReset` -> `FTaaFrameContract::bResetHistory` ->
	// `FPostProcessFrameDesc::bResetTaaHistory`, consumed and then cleared in `AdvanceTaaFrame`.
	// This block is PERSISTENT state: `PostProcessModule::RecordTaa` folds `Params.Taa.bResetHistory` into
	// EVERY frame's reset decision, and `SyncPostProcessEnvironment` deliberately never clears it -- so
	// publishing `true` here resets the history on every single frame, and the temporal resolve never
	// accumulates (it would blend one jittered sample against an empty history forever). Hence `false`.
	Params.Taa.bResetHistory  = false;

	if (!Post->Initialize(Config))
	{
		MAHO_LOG_ERROR("RenderKit",
			"the PostProcess service refused to initialize; the single-pass HDR resolve stays in charge");
		return;
	}
	bOwnedPostProcessInit = true;
	// Publish the switch into the service's own parameters too, so a consumer that only reads
	// `IPostProcessService::GetParams()` sees the same anti-aliasing mode this kit renders with.
	Post->SetParams(Params);

	MAHO_LOG_INFO("RenderKit",
		"PostProcess chain auto-initialized for the HDR pipeline ({}x{}, {} Bloom levels, {}, AA={}, "
		"compensation {:.3f} from ExposureBias {:.2f})",
		Config.InitialWidth, Config.InitialHeight, Maho::KBloomMipCount,
		bAutoExposureEnabled ? "64-bin auto exposure (KeyValue 0.18)" : "manual exposure (EV100 0)",
		bTaa ? "TAA" : "FXAA", static_cast<double>(Params.ExposureCompensation),
		static_cast<double>(Environment.ExposureBias));
}

bool FRenderKitModule::SyncPostProcessEnvironment()
{
	// A chain somebody else initialized is NEVER overwritten from here: its tuning belongs to its owner,
	// and an acceptance host that configured its own parameters must keep the exact image it configured.
	if (!bOwnedPostProcessInit)
	{
		return false;
	}
	Maho::IPostProcessService* const Post = Maho::GetPostProcess();
	if (Post == nullptr || !Post->IsInitialized())
	{
		return false;
	}

	FRenderSceneEnvironment Environment{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}

	// The three values that carry the scene's AUTHORED look. `2^ExposureBias` is the same linear
	// multiplier `RenderKit.HdrResolve` applies, and the bloom is the manifest's own intensity, converted
	// through the ONE calibration the `Atmosphere` unit block owns (A2) -- the same function
	// `EnsurePostProcessInitialized` uses, so the chain's first frame and every later frame agree about
	// what the scene asked for.
	const Maho::EToneMapperType ToneMapper      = ToneMapperFromScene(Environment.ToneMapperType);
	const float                 BloomIntensity  =
		Maho::AtmosphereUeBloomIntensityToChainWeight(Environment.BloomIntensity);
	const float                 ExposureScale   = SceneExposureScale(Environment.ExposureBias);
	const bool                  bTaa            = IsTaaEnabled();

	Maho::FPostProcessParams Params = Post->GetParams();
	bool                     bChanged = false;
	const auto Assign = [&bChanged](float& Field, float Value) noexcept
	{
		if (Field != Value)
		{
			Field    = Value;
			bChanged = true;
		}
	};

	// ── Gap #3: the EXPOSURE BRANCH is part of the environment sync ───────────────────────────────
	//
	// A level is loaded AFTER this kit initialized the chain (`--load-world`), and its manifest is what
	// says whether the eye or a fixed EV exposes the frame. Resolving the branch only at `Initialize`
	// would freeze whatever scene came first, which is exactly the "parsed but discarded" defect this
	// gap closes -- the switch has to be re-read from the SAME environment the rest of this function
	// already follows. The CVar keeps its tri-state meaning: `-1` follows the scene, `0` / `1` force.
	{
		int AutoExposureChoice = -1;
		if (const ICVarRegistry* CVars = GetCVarRegistry())
		{
			if (const IConsoleVariable* Variable = CVars->Find("r.RenderKit.AutoExposure"))
			{
				AutoExposureChoice = Variable->GetInt();
			}
		}
		const bool bAutoExposure = (AutoExposureChoice == 0) ? false
			: (AutoExposureChoice == 1)      ? true
											 : Environment.bAutoExposure;
		if (Params.bAutoExposure != bAutoExposure)
		{
			Params.bAutoExposure = bAutoExposure;
			bChanged             = true;
		}
		// The percentile window belongs to the branch (the histogram discards the darkest quarter so a
		// black background cannot dominate the average; a manual exposure never looks at the bins).
		Assign(Params.LowPercent, bAutoExposure ? 0.25f : 0.10f);
		// ── The AUTHORED exposure window, re-read from the SAME environment every frame ────────────────
		//
		// A level is loaded AFTER the chain came up (`--load-world`), so the window has to follow the
		// scene exactly like the exposure BRANCH above: freezing it at `Initialize` would be the same
		// "parsed but discarded" defect the branch fix closed. `Min == Max` is the LOCKED form (this
		// factory authors `1.0 / 1.0`, i.e. `0.0 / 0.0` EV100): the histogram's target is then bracketed
		// to a single value and the chain resolves `2^-EV100` and nothing else.
		const float AuthoredMinEv = ClampAuthoredEv100(Environment.AutoExposureMinEv100, -4.0f);
		const float AuthoredMaxEv = ClampAuthoredEv100(Environment.AutoExposureMaxEv100, 12.0f);
		Assign(Params.MinEV100, AuthoredMinEv);
		Assign(Params.MaxEV100, AuthoredMaxEv);
		const bool bExposureLocked = (AuthoredMinEv == AuthoredMaxEv);
		// Local exposure only exists to protect a highlight / lift a shadow AROUND a global average, so it
		// follows the histogram -- and it is NEVER armed against a locked window (see `Initialize`).
		if (Params.LocalExposure.bEnabled != (bAutoExposure && !bExposureLocked))
		{
			Params.LocalExposure.bEnabled = bAutoExposure && !bExposureLocked;
			bChanged                      = true;
		}
		// The branch is worth ONE line per change: a level loaded after the chain came up is exactly when
		// "the manifest asked for eye adaptation" becomes true, and there was previously no way to see
		// whether the switch had been honoured (`--load-world` printed `manual exposure` at init and
		// never said another word).
		if (bAutoExposureEnabled != bAutoExposure || !bExposurePolicyLogged)
		{
			bAutoExposureEnabled = bAutoExposure;
			bExposurePolicyLogged = true;
			if (bAutoExposure)
			{
				MAHO_LOG_INFO("RenderKit",
					"exposure policy: 64-bin histogram auto exposure (KeyValue {}, EV100 window {:.2f}..{:.2f} "
					"{} from the scene's autoExposureMin/MaxBrightness, local exposure {}), compensation "
					"{:.3f} from ExposureBias {:.2f}",
					static_cast<double>(Params.KeyValue), static_cast<double>(Params.MinEV100),
					static_cast<double>(Params.MaxEV100), bExposureLocked ? "LOCKED" : "adaptive",
					Params.LocalExposure.bEnabled ? "ON" : "off",
					static_cast<double>(Params.ExposureCompensation),
					static_cast<double>(Environment.ExposureBias));
			}
			else
			{
				MAHO_LOG_INFO("RenderKit",
					"exposure policy: scene-calibrated MANUAL exposure (EV100 {:.2f}, compensation {:.3f} "
					"from ExposureBias {:.2f}); 64-bin histogram OFF",
					static_cast<double>(Params.ManualEV100),
					static_cast<double>(Params.ExposureCompensation),
					static_cast<double>(Environment.ExposureBias));
			}
		}
	}
	Assign(Params.ExposureCompensation, ExposureScale);
	Assign(Params.BloomIntensity, BloomIntensity);

	// ── W2B.4d: the AUTHORED colour grade + the UE film curve ────────────────────────────────────────
	//
	// The `PostProcessVolume` of a converted level owns the whole image, and this is the ONE place the
	// scene's DESIRE reaches the `PostProcess` mechanism. Everything below is gated on
	// `Environment.bColorGradeAuthored`, which the importer only sets when the manifest's own
	// `authoredOverrides` (or a real grade field) proves the level wrote a grade:
	//
	//   * NOT authored -> the engine's historical look (`1.06` contrast / `1.08` saturation and neutral
	//     white balance). A default scene must keep its exact pixels, which is the compatibility half.
	//   * authored     -> the level's own numbers, with the two VECTOR-typed UE controls reduced to the
	//     engine's scalars by their MEAN. `ColorSaturation` / `ColorContrast` are three per-channel values
	//     in UE and one scalar here; the mean is the reduction that leaves a neutral `1,1,1` at `1.0` and
	//     moves a truly graded `1.2, 1.2, 1.2` to `1.2`, which is the property a per-channel grade needs
	//     from a scalar control. `Gamma` / `Gain` are per-channel on BOTH sides and travel unchanged.
	{
		const bool  bAuthored  = Environment.bColorGradeAuthored;
		const float Contrast   = bAuthored
			? ClampGradeScalar((Environment.ColorContrast.X + Environment.ColorContrast.Y
				  + Environment.ColorContrast.Z) / 3.0f, 0.25f, 4.0f)
			: 1.06f;
		const float Saturation = bAuthored
			? ClampGradeScalar((Environment.ColorSaturation.X + Environment.ColorSaturation.Y
				  + Environment.ColorSaturation.Z) / 3.0f, 0.0f, 4.0f)
			: 1.08f;
		Assign(Params.Contrast, Contrast);
		Assign(Params.Saturation, Saturation);
		if (bAuthored)
		{
			Assign(Params.WhiteBalanceKelvin, Environment.WhiteBalanceKelvin);
			Assign(Params.WhiteBalanceTint, Environment.WhiteBalanceTint);
			Assign(Params.VignetteIntensity, Environment.VignetteIntensity);
			Assign(Params.Gamma.X, ClampGradeScalar(Environment.ColorGamma.X, 0.1f, 10.0f));
			Assign(Params.Gamma.Y, ClampGradeScalar(Environment.ColorGamma.Y, 0.1f, 10.0f));
			Assign(Params.Gamma.Z, ClampGradeScalar(Environment.ColorGamma.Z, 0.1f, 10.0f));
			Assign(Params.Gain.X, ClampGradeScalar(Environment.ColorGain.X, 0.0f, 10.0f));
			Assign(Params.Gain.Y, ClampGradeScalar(Environment.ColorGain.Y, 0.0f, 10.0f));
			Assign(Params.Gain.Z, ClampGradeScalar(Environment.ColorGain.Z, 0.0f, 10.0f));
		}
		// The film curve is its own switch: a level may author a grade without authoring the curve (and the
		// other way round), and `false` is the documented "the chain applies no film curve at all", i.e. the
		// pre-fix pixels.
		if (Params.bEnableFilmCurve != Environment.bFilmCurveAuthored)
		{
			Params.bEnableFilmCurve = Environment.bFilmCurveAuthored;
			bChanged                = true;
		}
		if (Environment.bFilmCurveAuthored)
		{
			Assign(Params.FilmSlope, ClampGradeScalar(Environment.FilmSlope, 1.0e-3f, 4.0f));
			Assign(Params.FilmToe, ClampGradeScalar(Environment.FilmToe, 0.0f, 1.0f));
			Assign(Params.FilmShoulder, ClampGradeScalar(Environment.FilmShoulder, 0.0f, 1.0f));
			Assign(Params.FilmBlackClip, ClampGradeScalar(Environment.FilmBlackClip, 0.0f, 1.0f));
			Assign(Params.FilmWhiteClip, ClampGradeScalar(Environment.FilmWhiteClip, 0.0f, 1.0f));
		}
	}
	if (Params.ToneMapper != ToneMapper)
	{
		Params.ToneMapper = ToneMapper;
		bChanged          = true;
	}
	// Anti-aliasing follows THIS kit's switch, but `Taa.bResetHistory` is deliberately NOT written here. It
	// is PERSISTENT state that must stay `false` -- the chain folds it into EVERY frame's reset decision --
	// while the one legitimate history drop is the per-frame `bTaaNeedsReset` ->
	// `FTaaFrameContract::bResetHistory` -> `FPostProcessFrameDesc::bResetTaaHistory` path. A per-frame
	// sync that forced a reset here would make the temporal resolve blend against an empty history on
	// every frame.
	const Maho::EAntiAliasingType AntiAliasing = bTaa ? Maho::EAntiAliasingType::Taa
													 : Maho::EAntiAliasingType::Fxaa;
	if (Params.AntiAliasingType != AntiAliasing)
	{
		Params.AntiAliasingType = AntiAliasing;
		bChanged                = true;
	}
	if (Params.Taa.bEnabled != bTaa)
	{
		Params.Taa.bEnabled = bTaa;
		bChanged            = true;
	}

	// The write happens ONLY when a parameter really changed: `SetParams` is a full-block publish, and a
	// per-frame call would churn the chain's parameter history for a frame that never moved the sun.
	if (bChanged)
	{
		Post->SetParams(Params);
	}
	return bChanged;
}

void FRenderKitModule::EnsureAtmosphereInitialized(FRHIExtent2D Extent)
{
	(void)Extent;
	Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere();
	if (Atmosphere == nullptr || Atmosphere->IsInitialized())
	{
		// Absent: a host that ships `RenderKit` without the engine's `Atmosphere.dll`. Already initialized:
		// somebody else owns it and its tuning must not be re-created from here.
		return;
	}

	// The DEFAULTS are the industrial ones the plugin documents (Earth-like planet, `80x45x64` Froxel grid,
	// `192x108` sky-view LUT, 4-cascade CSM). The scene's authored sun / fog are pushed in by
	// `SyncAtmosphereEnvironment` on every frame, so nothing scene-specific is frozen into the config.
	const Maho::FAtmosphereConfig Config{};
	if (!Atmosphere->Initialize(Config))
	{
		MAHO_LOG_ERROR("RenderKit",
			"the Atmosphere service refused to initialize; the HDR chain renders without a physical sky");
		return;
	}
	bOwnedAtmosphereInit = true;
	const Maho::FAtmosphereConfig Live = Atmosphere->GetConfig();
	MAHO_LOG_INFO("RenderKit",
		"Atmosphere service initialized for the HDR pipeline (transmittance {}x{}, multi-scattering {}x{}, "
		"sky-view {}x{}, Froxel {}x{}x{}, Froxel {})",
		Live.TransmittanceWidth, Live.TransmittanceHeight, Live.MultiScatteringWidth,
		Live.MultiScatteringHeight, Live.SkyViewWidth, Live.SkyViewHeight, Live.Froxel.GridWidth,
		Live.Froxel.GridHeight, Live.Froxel.GridDepth, Live.Froxel.bEnable ? "on" : "off");
}

bool FRenderKitModule::SyncAtmosphereEnvironment()
{
	Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere();
	if (Atmosphere == nullptr || !Atmosphere->IsInitialized())
	{
		return false;
	}

	FRenderSceneEnvironment Environment{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}

	const FVec3 ToSun = (Environment.SunDirection.LengthSq() > KMathEpsilonSq)
		? Environment.SunDirection.Normalized()
		: FVec3{ 0.0f, 1.0f, 0.0f };
	const float SunScale = (std::max)(Environment.SunIntensity, 0.0f);
	const float SkyScale = (std::max)(Environment.SkyIntensity, 0.0f);

	bool bChanged = false;
	const auto AssignScalar = [&bChanged](float& Field, float Value) noexcept
	{
		if (Field != Value)
		{
			Field    = Value;
			bChanged = true;
		}
	};
	const auto AssignVector = [&bChanged](FVec3& Field, const FVec3& Value) noexcept
	{
		if (Field.X != Value.X || Field.Y != Value.Y || Field.Z != Value.Z)
		{
			Field    = Value;
			bChanged = true;
		}
	};

	// ── The sky: the sun and the planet, in the physical units the service integrates ──────────────
	//
	// The engine's sky is Rayleigh + Mie + ozone integrated per pixel, so its GRADIENT cannot be authored:
	// what a scene can drive is the SUN (direction + HDR illuminance) and the GROUND bounce the multiple-
	// scattering estimate reflects. Everything else stays the documented Earth-like default.
	Maho::FAtmosphereParams Params = Atmosphere->GetParams();
	AssignVector(Params.SunDirection, ToSun);
	AssignVector(Params.SunIlluminance,
		FVec3{ Environment.SunColor.X * SunScale, Environment.SunColor.Y * SunScale,
			Environment.SunColor.Z * SunScale });
	// The ground term has exactly TWO possible sources and a manifest's own switch picks between them:
	// an authored `worldFx.skyAtmosphere.groundAlbedo` is a physical diffuse albedo, while
	// `skyLight.lowerHemisphereColor` is the captured ground bounce this chain has always used. One
	// assignment, never an average -- a second source that might also write the field is how the two drift.
	AssignVector(Params.GroundAlbedo, Environment.bAtmosphereGroundAlbedoAuthored
			? Environment.AtmosphereGroundAlbedo
			: Environment.GroundBounceColor);

	// ── R6B: the AUTHORED PHYSICAL ATMOSPHERE (`worldFx.skyAtmosphere`) ────────────────────────────
	//
	// THIS is the gap the block closes: `FAtmosphereParams` models a planet (Rayleigh + Mie + ozone, with a
	// coefficient, a scale height and a scattering lobe each), and before these fields existed a scene could
	// drive exactly three of its inputs -- the sun, its illuminance and the ground albedo. Every other
	// constant was the engine's Earth default with no way to say otherwise, so a project authored for a thin
	// or polluted atmosphere rendered with Earth's sky.
	//
	// The values are copied VERBATIM in the units both sides already share (`km`, `km^-1`, albedo, `g`):
	// the domain (`>= 0` coefficients, positive scale heights, `|g| < 1`, `top > surface`) was validated at
	// the parse boundary, and repeating it here would be a second set of rules to keep in sync. What this
	// function DOES apply is the numerics the kernels themselves require, written as the header's own
	// expressions (`IAtmosphere.h:804-807`) so there is one definition of each floor:
	//   * a scale height of `0` divides the density profile by zero -> the header's `1e-4` floor;
	//   * a camera BELOW the surface is not a place a camera can be -> the header's `max(..., 0)`;
	//   * a top radius at or below the surface is a zero-thickness shell -> `surface + 1e-3`.
	// A non-authored block leaves every one of these untouched, so an existing scene's sky is unchanged.
	if (Environment.bSkyAtmosphereAuthored)
	{
		AssignVector(Params.RayleighScattering,
			FVec3{ (std::max)(Environment.AtmosphereRayleighScattering.X, 0.0f),
				(std::max)(Environment.AtmosphereRayleighScattering.Y, 0.0f),
				(std::max)(Environment.AtmosphereRayleighScattering.Z, 0.0f) });
		AssignScalar(Params.RayleighScaleHeightKm,
			(std::max)(Environment.AtmosphereRayleighScaleHeightKm, 1.0e-4f));
		AssignScalar(Params.MieScattering, (std::max)(Environment.AtmosphereMieScattering, 0.0f));
		// Extinction is scattering + absorption, so it can never be below the scattering term: a value that
		// is would describe a medium that amplifies the sun. The floor is the scattering coefficient itself,
		// i.e. the purely-scattering limit, which is a physical state and not a clamp of a legal one.
		AssignScalar(Params.MieExtinction,
			(std::max)(Environment.AtmosphereMieExtinction,
				(std::max)(Environment.AtmosphereMieScattering, 0.0f)));
		AssignScalar(Params.MieAnisotropyG,
			(std::max)(-1.0f, (std::min)(Environment.AtmosphereMieAnisotropyG, 1.0f)));
		AssignScalar(Params.MieScaleHeightKm, (std::max)(Environment.AtmosphereMieScaleHeightKm, 1.0e-4f));
		AssignVector(Params.OzoneAbsorption,
			FVec3{ (std::max)(Environment.AtmosphereOzoneAbsorption.X, 0.0f),
				(std::max)(Environment.AtmosphereOzoneAbsorption.Y, 0.0f),
				(std::max)(Environment.AtmosphereOzoneAbsorption.Z, 0.0f) });
		AssignScalar(Params.CameraAltitudeKm, (std::max)(Environment.AtmosphereCameraAltitudeKm, 0.0f));
		// The planet radius is a LENGTH, not an offset: at `0` the surface sits on the ray origin and the
		// march has nothing to intersect. The parser already refuses a non-planetary radius; the only floor
		// applied here is the one that keeps the two radii in a sane ORDER (below), so a producer other than
		// the manifest parser cannot make the shell negative.
		AssignScalar(Params.PlanetRadiusKm, (std::max)(Environment.AtmospherePlanetRadiusKm, 1.0e-3f));
		const float PlanetRadius = (std::max)(Params.PlanetRadiusKm, 1.0e-3f);
		AssignScalar(Params.AtmosphereRadiusKm,
			(std::max)(Environment.AtmosphereRadiusKm, PlanetRadius + 1.0e-3f));
	}

	if (bChanged)
	{
		Atmosphere->SetParams(Params);
		// ── The TWO inputs that define the physical sky, in the log ──────────────────────────────────
		//
		// The sky is a LINEAR function of the sun illuminance (`AtmosphereScaleSkyRadianceBySunIlluminance`
		// is the one statement of that), so "the sky does not look like this scene" and "the sky was fed
		// the wrong illuminance" produce the SAME image and are indistinguishable without this line.
		// It is printed once per CHANGE, not per frame, and it is what makes a D3-style report answerable
		// from the run log alone instead of from a re-instrumented build.
		//
		// R6B appends the ATMOSPHERE the bake runs with: when a level authored its own physics, the four
		// numbers that define its air (the two scale heights, the two coefficients) plus the geometry it
		// marches are what a reviewer needs in order to tell "the author asked for this" from "the engine
		// default leaked in".
		MAHO_LOG_INFO("RenderKit",
			"atmosphere synced: sunIlluminance=({}, {}, {}) towards=({:.4f}, {:.4f}, {:.4f}) "
			"groundAlbedo=({}, {}, {}) [{}]; air rayleigh=({}, {}, {})/km H={} km mie={} ext={} g={} "
			"H={} km ozone=({}, {}, {})/km; planet={} km top={} km cameraAlt={} km [{}]",
			Params.SunIlluminance.X, Params.SunIlluminance.Y, Params.SunIlluminance.Z, ToSun.X, ToSun.Y,
			ToSun.Z, Params.GroundAlbedo.X, Params.GroundAlbedo.Y, Params.GroundAlbedo.Z,
			Environment.bAtmosphereGroundAlbedoAuthored ? "authored groundAlbedo" : "skyLight bounce",
			Params.RayleighScattering.X, Params.RayleighScattering.Y, Params.RayleighScattering.Z,
			Params.RayleighScaleHeightKm, Params.MieScattering, Params.MieExtinction,
			Params.MieAnisotropyG, Params.MieScaleHeightKm, Params.OzoneAbsorption.X,
			Params.OzoneAbsorption.Y, Params.OzoneAbsorption.Z, Params.PlanetRadiusKm,
			Params.AtmosphereRadiusKm, Params.CameraAltitudeKm,
			Environment.bSkyAtmosphereAuthored ? "authored skyAtmosphere" : "engine Earth default");
	}

	// ── The analytic height fog: the scene's own density / falloff / start distance ────────────────
	//
	// `FHeightFogParams` is in METERS (world units) and integrates the exponential height profile in closed
	// form, so this is a straight unit-preserving copy of the authored values -- no fudge factor, which is
	// exactly the kind of "calibration" that used to hide an engine-side gap.
	Maho::FHeightFogParams Fog = Atmosphere->GetHeightFogParams();
	AssignScalar(Fog.BaseDensity, (std::max)(Environment.FogDensity, 0.0f));
	AssignScalar(Fog.HeightFalloff, (std::max)(Environment.FogHeightFalloff, 0.0f));
	AssignScalar(Fog.ReferenceHeight, Environment.FogBaseHeight);
	AssignScalar(Fog.StartDistance, (std::max)(Environment.FogStartDistance, 0.0f));
	// The AMBIENT in-scattering is the scene's sky tint scaled by its sky intensity (the only legitimate
	// place an authored "sky colour" can act in a physically integrated atmosphere), and the DIRECTIONAL
	// lobe is the scene's sun, so back-lit haze stays warm.
	AssignVector(Fog.InscatteringColor,
		FVec3{ Environment.SkyColor.X * SkyScale, Environment.SkyColor.Y * SkyScale,
			Environment.SkyColor.Z * SkyScale });
	AssignVector(Fog.DirectionalInscatteringColor,
		FVec3{ Environment.SunColor.X * SunScale, Environment.SunColor.Y * SunScale,
			Environment.SunColor.Z * SunScale });
	AssignVector(Fog.SunDirection, ToSun);
	Atmosphere->SetHeightFogParams(Fog);
	return bChanged;
}

Maho::FAtmosphereFrameDesc FRenderKitModule::BuildAtmosphereFrameDesc(FRHIExtent2D Extent) const
{
	Maho::FAtmosphereFrameDesc Frame{};

	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);

	// The camera comes from the mirror's newest snapshot -- the SAME view `SceneRenderer` rasterises this
	// frame with, which is what makes the sky's horizon land exactly on the geometry's.
	FRenderCamera Camera{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		if (const std::shared_ptr<const FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot())
		{
			Camera = Snapshot->Camera;
		}
	}

	// The UNJITTERED Reverse-Z projection: the sky is a per-pixel LUT fetch against the same depth image the
	// geometry pass wrote, so folding the TAA phase in here would shift the horizon every frame.
	const FMat4 Projection = FMat4::Perspective(Camera.FovYRadians, Aspect, Camera.NearZ, Camera.FarZ);
	Frame.ViewProj = Projection * Camera.ViewMatrix;

	Frame.CameraPosition = Camera.Position;
	// A `LookAt` view matrix' mathematical rows are `[right; up; back]`, and the matrices are COLUMN-major, so
	// row `r` is `At(m, r)` over the column index `m` -- the same recovery `SceneRenderer` publishes with.
	Frame.CameraRight = FVec3{ Camera.ViewMatrix.At(0, 0), Camera.ViewMatrix.At(1, 0),
		Camera.ViewMatrix.At(2, 0) };
	Frame.CameraUp = FVec3{ Camera.ViewMatrix.At(0, 1), Camera.ViewMatrix.At(1, 1),
		Camera.ViewMatrix.At(2, 1) };
	Frame.CameraForward = FVec3{ -Camera.ViewMatrix.At(0, 2), -Camera.ViewMatrix.At(1, 2),
		-Camera.ViewMatrix.At(2, 2) };

	const float TanHalfY = std::tan((std::max)(Camera.FovYRadians, 1.0e-3f) * 0.5f);
	Frame.TanHalfFovY = TanHalfY;
	Frame.TanHalfFovX = TanHalfY * Aspect;
	Frame.NearZ       = (std::max)(Camera.NearZ, 0.001f);
	Frame.FarZ        = (std::max)(Camera.FarZ, Frame.NearZ + 1.0f);
	Frame.ViewportWidth  = Extent.Width;
	Frame.ViewportHeight = Extent.Height;

	FRenderSceneEnvironment Environment{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}
	Frame.SunDirection = (Environment.SunDirection.LengthSq() > KMathEpsilonSq)
		? Environment.SunDirection.Normalized()
		: FVec3{ 0.0f, 1.0f, 0.0f };
	// ── THE SUN'S VOLUMETRIC SHARE ──────────────────────────────────────────────────────────────────
	//
	// `volumetric_scattering_intensity` is the directional light's OWN share of the participating medium,
	// and this factory authors it as `0.0`: the sun contributes NO Froxel in-scattering at all. It used to
	// be ignored, so the full `15.0 lux` of `[1.0, 0.30, 0.08]` was poured into every voxel of the volume
	// -- and because the fog pass used to zero `Frame.CascadeCount` on the consumer side (A3: that is gone,
	// the consumer now passes this function's fit through untouched), each of those voxels also took
	// `Shadow = 1.0` through the roof of a sealed building. The two mistakes together are the entire
	// "orange fog wash" the reference comparison never had.
	//
	// The multiplier is applied to the SUN term only: the atmosinherent sky radiance, the local-light
	// injection and the direct sun (which is the forward BRDF's own business, not the fog's) are separate
	// terms, exactly as UE defines the parameter.
	const float SunVolumetricScale = (std::max)(Environment.SunVolumetricScatteringIntensity, 0.0f);
	Frame.SunIlluminance = FVec3{ Environment.SunColor.X * (std::max)(Environment.SunIntensity, 0.0f),
		Environment.SunColor.Y * (std::max)(Environment.SunIntensity, 0.0f),
		Environment.SunColor.Z * (std::max)(Environment.SunIntensity, 0.0f) };
	Frame.SunIlluminance = FVec3{ Frame.SunIlluminance.X * SunVolumetricScale,
		Frame.SunIlluminance.Y * SunVolumetricScale,
		Frame.SunIlluminance.Z * SunVolumetricScale };

	// ── THE REAL SUN CASCADE ATLAS, END TO END (Top-3 fix) ─────────────────────────────────────────
	//
	// The Froxel scatter kernel gates its sun term on `AtmosphereCsmShadow(uShadowAtlas, World, ...)`, and
	// `uAtmosphereCsmParams.x` is `Frame.CascadeCount`. Publishing NEITHER the atlas NOR the cascades --
	// which is what this function used to do -- made `x == 0`, so the kernel skipped the lookup entirely
	// and treated the interior of a sealed plant as if it were in the open: every voxel between the camera
	// and the far wall received the whole sun, unoccluded, at full strength. A `--load-world` factory
	// therefore carried a solid orange haze on its left half that the source project does not have.
	//
	// The fit is NOT re-derived here: `AtmosphereDefaultCsmConfig` is the ONE configuration the caster
	// (`SceneRenderer`'s four cascade views) also uses, and `ComputeCsmCascades` is a pure function of the
	// camera + config, so the matrices published below are the ones the atlas was rasterised with. The
	// atlas itself is the same render target the cascade views write (`KRTScene3DCsmAtlas`, slot 0 --
	// the slot the geometry pass samples too), and the fog pass is recorded after them in the frame graph.
	if (Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere();
		Atmosphere != nullptr && Atmosphere->IsInitialized() && Render != nullptr)
	{
		const FRHITextureHandle CsmAtlas = GetCsmAtlasTexture(0);
		if (CsmAtlas.IsValid())
		{
			Maho::FCsmConfig                  CsmConfig = Maho::AtmosphereDefaultCsmConfig(KCsmCascadeResolution);
			Maho::FCsmCascadeData             Cascades[Maho::KCsmMaxCascades]{};
			std::uint32_t                     CascadeCount = 0u;
			const bool bFit = Atmosphere->ComputeCsmCascades(Camera.ViewMatrix, Camera.FovYRadians, Aspect,
				Camera.NearZ, Camera.FarZ, Frame.SunDirection, CsmConfig,
				std::span<Maho::FCsmCascadeData>(Cascades, Maho::KCsmMaxCascades));
			if (bFit)
			{
				CascadeCount = (std::min)(CsmConfig.CascadeCount, Maho::KCsmMaxCascades);
			}
			else
			{
				// A3: a failed fit DEGRADES here, in the producer, and says so. `ShadowMap` / `CascadeCount`
				// keep their default-constructed "no cascade" values, which the `Atmosphere` plugin
				// documents as its unshadowed volume path -- a visible, honest degrade. It is COUNTED
				// because "the fog is unshadowed" is otherwise indistinguishable from "the CSM broke": one
				// line per occurrence would be a 60 fps log flood, so the first failure and every
				// `KCsmFitFailureLogStride`-th one print the running count.
				++CsmFitFailureCount;
				if (CsmFitFailureCount == 1u
					|| (CsmFitFailureCount % KCsmFitFailureLogStride) == 0u)
				{
					MAHO_LOG_WARN("RenderKit",
						"Atmosphere::ComputeCsmCascades rejected the camera fit ({} frame(s) so far): the "
						"volumetric fog runs UNSHADOWED until the fit succeeds",
						CsmFitFailureCount);
				}
			}
			if (CascadeCount > 0u)
			{
				Frame.ShadowMap    = CsmAtlas;
				Frame.CascadeCount = CascadeCount;
				for (std::uint32_t Index = 0; Index < CascadeCount; ++Index)
				{
					Frame.Cascades[Index] = Cascades[Index];
				}
			}
		}
	}
	Frame.Fog = (Maho::GetAtmosphere() != nullptr) ? Maho::GetAtmosphere()->GetHeightFogParams()
												 : Maho::FHeightFogParams{};
	Frame.Fog.SunDirection = Frame.SunDirection;
	return Frame;
}

std::shared_ptr<std::vector<Maho::FAtmosphereLocalLightDesc>>
FRenderKitModule::BuildAtmosphereLocalLights(const FRenderSceneEnvironment& Environment,
	const FVec3& CameraPosition)
{
	// The volume carries at most `KAtmosphereMaxLocalLights` (64) lights in ONE std430 SSBO, so the
	// selection is a NEAREST-FIRST truncation over the ranked table the scene already published. The
	// ranking is not re-derived here: `ProjectImporter` (and any host) publishes `Lights` nearest-first,
	// and re-sorting would contradict the table the forward pass draws with.
	auto Lights = std::make_shared<std::vector<Maho::FAtmosphereLocalLightDesc>>();
	Lights->reserve((std::min)(Environment.Lights.size(),
		static_cast<std::size_t>(Maho::KAtmosphereMaxLocalLights)));
	for (const FRenderSceneLight& Source : Environment.Lights)
	{
		if (Lights->size() >= Maho::KAtmosphereMaxLocalLights)
		{
			break;
		}
		Maho::FAtmosphereLocalLightDesc Light{};
		Light.Position  = Source.Position;
		Light.Color     = Source.Color;
		Light.Intensity = 1.0f;
		// A light without an authored radius would light the whole volume: the Froxel window is
		// `(1 - (d/R)^4)^2 / d^2`, and at `R -> 0` it is exactly zero, which is the safe direction.
		Light.Radius    = (std::max)(Source.Radius, 0.01f);
		Light.bSpotLight = (Source.Type == 1u);
		if (Light.bSpotLight)
		{
			const FVec3 Direction = Source.Direction.Normalized();
			Light.Direction = (Direction.LengthSq() > KMathEpsilonSq) ? Direction
																	  : FVec3{ 0.0f, -1.0f, 0.0f };
			// The scene publishes the COSINES; the volume's ABI carries ANGLES (and converts them back
			// exactly once in `AtmospherePackLocalLight`). `acos` here is the single inverse, kept next
			// to the only place that needs it.
			const float CosOuter = (std::max)(-1.0f, (std::min)(Source.CosOuterCone, 1.0f));
			const float CosInner = (std::max)(-1.0f, (std::min)(Source.CosInnerCone, 1.0f));
			Light.OuterConeAngleRad = std::acos(CosOuter);
			Light.InnerConeAngleRad = (std::min)(std::acos(CosInner), Light.OuterConeAngleRad);
		}
		Light.ProjectionWeight = 1.0f;
		Lights->push_back(Light);
	}
	(void)CameraPosition; // the ranking already happened; kept in the signature for a future re-rank
	return Lights;
}

bool FRenderKitModule::IsAtmosphereFogActive() const
{
	// THREE conditions, and all three are load-bearing:
	//   1. the engine's service is installed AND initialized (otherwise there is no volume to sample);
	//   2. the scene ASKED for it -- `bVolumetricFog` (a UE manifest's own `heightFog.bVolumetricFog`) or
	//      a non-zero height-fog density (a scene that never set the flag but authored fog still gets it);
	//   3. ... and nothing else has to be true: the fog is a POST pass over the shaded scene, so it needs
	//      no caster, no light budget and no cooperation from the geometry pass.
	Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere();
	if (Atmosphere == nullptr || !Atmosphere->IsInitialized())
	{
		return false;
	}
	FRenderSceneEnvironment Environment{};
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}
	return Environment.bVolumetricFog || (Environment.FogDensity > 0.0f);
}

bool FRenderKitModule::IsHdrPipelineEnabled() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return bHdrPipelineEnabled;
}

std::string_view FRenderKitModule::GetHdrColorTargetName() const noexcept
{
	return IsHdrPipelineEnabled() ? KRTScene3DColorHdr : KRTScene3DColor;
}

std::string_view FRenderKitModule::GetCsmAtlasTargetName() const noexcept
{
	return KRTScene3DCsmAtlas;
}

bool FRenderKitModule::IsHdrUsingPostProcessChain() const noexcept
{
	// `bHdrUsesPostProcessChain` is written on the frame thread by the resolve feature's `SetupPasses`
	// and read here by a test on the same thread, so a plain bool is the whole synchronisation contract.
	return bHdrPipelineEnabled && bHdrUsesPostProcessChain;
}

FRHITextureHandle FRenderKitModule::GetCsmAtlasTexture(std::size_t Slot) const noexcept
{
	return (Render != nullptr) ? Render->GetRenderTargetTexture(KRTScene3DCsmAtlas, Slot)
							   : FRHITextureHandle{};
}

FRHITextureHandle FRenderKitModule::GetNormalRoughnessTexture(std::size_t Slot) const noexcept
{
	// The registry answers `{}` for a target that was never created (HDR off, or before the first `Setup`
	// frame), which is exactly the "producer absent" answer the reflection tracer documents -- so a caller
	// can ask unconditionally and skip on an invalid handle instead of guessing from the switch.
	return (Render != nullptr) ? Render->GetRenderTargetTexture(KRTScene3DNormalRoughness, Slot)
							   : FRHITextureHandle{};
}

// ── W1B.3: the temporal anti-aliasing switch + the frame contract ────────────────────────────

void FRenderKitModule::SetTaaEnabled(bool bEnabled)
{
	// An explicit caller pins the switch: the CVar default (`1`) must never overwrite a deliberate `false`.
	if (!bApplyingTaaFromDefaults)
	{
		bTaaExplicitlySet = true;
	}
	{
		const std::lock_guard Lock(ControlMutex);
		if (bTaaEnabled == bEnabled)
		{
			return; // idempotent: a second enable must not throw the history away
		}
		bTaaEnabled = bEnabled;
	}
	// Drop the history on the FIRST frame of the new mode: enabling mid-session would otherwise blend the
	// new (jittered) frame with a pre-TAA image, and disabling would leave a stale one behind.
	bTaaNeedsReset = true;
	bHdrUsesTaa    = false;

	// The mode lives in the ENGINE's post-process parameters, not in a kit-local copy: that is what makes
	// `Params.AntiAliasingType == Taa` mean "the chain resolves temporally" for every consumer that samples
	// the chain's output, and what switches FXAA off (running both would blur the resolved image twice).
	if (Maho::IPostProcessService* const Post = Maho::GetPostProcess())
	{
		Maho::FPostProcessParams Params = Post->GetParams();
		Params.AntiAliasingType = bEnabled ? Maho::EAntiAliasingType::Taa : Maho::EAntiAliasingType::Fxaa;
		Params.Taa.bEnabled      = bEnabled;
		// `Taa.bResetHistory` is PERSISTENT state, not a one-shot request: publishing `true` here would
		// stick and make `PostProcessModule::RecordTaa` drop the history on EVERY frame, while a mode change
		// only ever needs the single frame that `bTaaNeedsReset` above already flags (the frame contract
		// then reaches the chain as `FPostProcessFrameDesc::bResetTaaHistory`, the ONE reset authority).
		Params.Taa.bResetHistory = false;
		Post->SetParams(Params);
	}

	MAHO_LOG_INFO("RenderKit",
		"TAA {} (Halton(2, 3) jitter + depth reprojection + YCoCg variance clip + disocclusion rejection)",
		bEnabled ? "enabled" : "disabled");
}

bool FRenderKitModule::IsTaaEnabled() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return bTaaEnabled;
}

bool FRenderKitModule::IsHdrUsingTaa() const noexcept
{
	return IsHdrPipelineEnabled() && bHdrUsesTaa;
}

FVec2 FRenderKitModule::GetTaaJitterPixels() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return TaaJitterPixels;
}

FVec2 FRenderKitModule::GetPrevTaaJitterPixels() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return PrevTaaJitterPixels;
}

std::uint64_t FRenderKitModule::GetTaaFrameIndex() const noexcept
{
	const std::lock_guard Lock(ControlMutex);
	return TaaFrameIndex;
}

FRenderKitModule::FTaaFrameContract FRenderKitModule::AdvanceTaaFrame(FRHIExtent2D Extent)
{
	FTaaFrameContract Contract;

	// The camera, probed exactly like `BuildHdrResolveUniforms` probes it: an absent `SceneMirror` keeps the
	// neutral default pose, which is a valid (if boring) view-projection rather than a degenerate one.
	float       FovYRadians = 60.0f * KDegToRad;
	float       NearZ       = 0.1f;
	float       FarZ        = 500.0f;
	Maho::FMat4 ViewMatrix  = Maho::FMat4::Identity();
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		if (const std::shared_ptr<const FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot())
		{
			FovYRadians = Snapshot->Camera.FovYRadians;
			NearZ       = Snapshot->Camera.NearZ;
			FarZ        = Snapshot->Camera.FarZ;
			ViewMatrix  = Snapshot->Camera.ViewMatrix;
		}
	}

	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	// The SAME Reverse-Z perspective the 3D features build (`SceneRenderer` calls exactly this with the same
	// camera fields), so the depth buffer the kit publishes is the one this matrix reconstructs.
	const Maho::FMat4 Projection = Maho::FMat4::Perspective(FovYRadians, Aspect, NearZ, FarZ);
	const Maho::FMat4 ViewProj   = Projection * ViewMatrix;

	std::lock_guard Lock(ControlMutex);
	// The phase is a PURE function of the frame counter, so a replay reproduces the exact sequence; the
	// previous frame's phase is whatever this field held, which is why it is read BEFORE it is overwritten.
	const FVec2 Jitter = Maho::PostProcessHaltonJitter(static_cast<std::uint32_t>(TaaFrameIndex),
		Maho::KPostProcessDefaultJitterPhases, Extent.Width, Extent.Height);
	const FVec2 PreviousJitter = (TaaFrameIndex == 0u) ? Jitter : TaaJitterPixels;
	TaaJitterPixels     = Jitter;
	PrevTaaJitterPixels = PreviousJitter;

	Contract.CurrInvViewProj  = Maho::PostProcessInvertMatrix(ViewProj);
	Contract.PrevViewProj     = bTaaPrevViewProjValid ? PrevTaaViewProj : ViewProj;
	Contract.JitterPixels     = TaaJitterPixels;
	Contract.PrevJitterPixels = PrevTaaJitterPixels;

	// A resize, the first published frame and an explicit enable all invalidate every texel of the history.
	Contract.bResetHistory = bTaaNeedsReset || !bTaaPrevViewProjValid
		|| TaaPrevExtent.Width != Extent.Width || TaaPrevExtent.Height != Extent.Height;

	PrevTaaViewProj       = ViewProj;
	bTaaPrevViewProjValid = true;
	TaaPrevExtent         = Extent;
	bTaaNeedsReset        = false;
	++TaaFrameIndex;
	return Contract;
}

FRHITextureHandle FRenderKitModule::CreateTextureFromRgba8(std::string_view DebugName,
	std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8)
{
	// The public door onto the SAME upload path the asset mirrors use: one code path means a texture created
	// here and one created by `ResolveTextureAsset` cannot disagree about format, usage or validation.
	//
	// HISTORICAL CONTRACT, unchanged: `UNorm` (the shader decodes) and a SINGLE mip level. A caller that wants
	// hardware sRGB decoding and/or a mip chain calls `CreateTextureFromRgba8Ex` -- which is why the two are
	// separate doors rather than one door with defaults: this signature is the pre-Gap-#1 behaviour, and every
	// existing caller must keep its exact pixels.
	return CreateTextureFromRgba8Ex(DebugName, Width, Height, Rgba8, /*bSrgb=*/false,
		/*bGenerateMips=*/false);
}

FRHITextureHandle FRenderKitModule::CreateTextureFromRgba8Ex(std::string_view DebugName,
	std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8, bool bSrgb,
	bool bGenerateMips)
{
	const FRHITextureHandle Texture = UploadRgba8Texture(DebugName, Width, Height, Rgba8, bSrgb,
		bGenerateMips);
	if (!Texture.IsValid())
	{
		return {};
	}

	// Gap5: REGISTER what this door created. The mirror map is keyed by ASSET handle and these textures have
	// none, so without this line the handle exists only in the caller's local variable -- and a caller that
	// drops it (or a process that unloads before the caller returns it) leaves the `VkImage` alive until
	// `RHI::ShutdownDevice` reports it as leaked. Tracking it makes the kit the owner of last resort.
	//
	// Gap #1 / 1.2 keeps the SAME registry for the `Ex` door on purpose: a texture is a texture, and a second
	// ledger would be a second thing a `ReleaseWorld` could forget to walk.
	{
		const std::lock_guard Lock(AssetMirrorMutex);
		ExternalTextures.insert_or_assign(TextureHandleKey(Texture), Texture);
	}
	return Texture;
}

void FRenderKitModule::DestroyTexture(FRHITextureHandle Texture)
{
	if (!Texture.IsValid())
	{
		return;
	}

	const std::lock_guard Lock(AssetMirrorMutex);
	const auto            Existing = ExternalTextures.find(TextureHandleKey(Texture));
	if (Existing == ExternalTextures.end())
	{
		// NOT this kit's texture (an asset mirror, a render target, a handle from another subsystem, or a
		// value already handed back). Destroying it anyway would free somebody else's GPU object, so the
		// call is a documented no-op and the registry stays the single source of truth.
		return;
	}

	// The device may already be gone (the host's device teardown runs before most modules unload). Then the
	// `VkImage` is already reclaimed and the handle is only forgotten: calling into a dead `IRHI` would be a
	// use-after-free rather than a release.
	if (RHI != nullptr && RHI->IsInitialized())
	{
		RHI->DestroyTexture(Texture);
	}
	ExternalTextures.erase(Existing);
}

std::size_t FRenderKitModule::GetOwnedExternalTextureCount() const noexcept
{
	const std::lock_guard Lock(AssetMirrorMutex);
	return ExternalTextures.size();
}

std::size_t FRenderKitModule::DestroyOwnedExternalTextures()
{
	const std::lock_guard Lock(AssetMirrorMutex);
	std::size_t           Destroyed = 0;
	for (const auto& Entry : ExternalTextures)
	{
		if (!Entry.second.IsValid())
		{
			continue;
		}
		if (RHI != nullptr && RHI->IsInitialized())
		{
			RHI->DestroyTexture(Entry.second);
			++Destroyed;
		}
	}
	ExternalTextures.clear();
	return Destroyed;
}

std::uint32_t FRenderKitModule::UploadStaticMesh(const FStaticMeshAsset& Mesh, std::string_view DebugName)
{
	// Same path as `ResolveMeshAsset`, minus the asset-handle bookkeeping: the streams become the GPU mesh
	// AND the Cluster-LOD asset in one call, so an importer never has to cook twice.
	if (Render == nullptr || RHI == nullptr)
	{
		return KInvalidMeshId;
	}
	return UploadMeshAssetPayload(Mesh, DebugName, /*bBuildNanoMesh=*/true);
}

std::uint32_t FRenderKitModule::UploadStaticMeshRaw(const FStaticMeshAsset& Mesh,
	std::string_view DebugName, bool bBuildNanoMesh)
{
	if (Render == nullptr || RHI == nullptr)
	{
		return KInvalidMeshId;
	}
	return UploadMeshAssetPayload(Mesh, DebugName, bBuildNanoMesh);
}

std::shared_ptr<const FStaticMeshAsset> FRenderKitModule::GetMeshCpuGeometry(
	std::uint32_t MeshId) const noexcept
{
	const std::lock_guard Lock(NanoAssetMutex);
	const auto            Existing = MeshCpuGeometries.find(MeshId);
	return (Existing != MeshCpuGeometries.end()) ? Existing->second : nullptr;
}

// ── The camera / environment the HDR resolve shades with ────────────────────────────────

bool FRenderKitModule::IsDebugViewMeasurementFrame() const noexcept
{
	Maho::IGPUDrivenService* const GpuDriven = Maho::GetGPUDriven();
	if (GpuDriven == nullptr)
	{
		return false;
	}
	// `GetDebugView()` is the SAME value the fragment stage receives in `GroundBounce.w` (an explicit
	// `SetDebugView` call pins it; otherwise the live `r.GPUDriven.DebugView` CVar), so "the pass that
	// selected the transfer function" and "the pass that wrote the channel" cannot disagree about which
	// frame is a measurement.
	return GpuDriven->GetDebugView() != Maho::EGPUDrivenDebugViewType::None;
}

FHdrResolveUniforms FRenderKitModule::BuildHdrResolveUniforms(FRHIExtent2D Extent,
	bool bMeasurement) const
{
	FHdrResolveUniforms Uniform{};

	float FovYRadians = 60.0f * KDegToRad;
	FVec3 Forward{ 0.0f, 0.0f, -1.0f };
	FVec3 Right{ 1.0f, 0.0f, 0.0f };
	FVec3 Up{ 0.0f, 1.0f, 0.0f };
	FRenderSceneEnvironment Environment{};

	// The mirror is probed ANONYMOUSLY: a process that installed `RenderKit` without `SceneMirror` (a tool, a
	// capture-only host) gets the default mid-day environment and a neutral camera instead of a black sky.
	if (ISceneMirror* const Mirror = GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
		if (const std::shared_ptr<const FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot())
		{
			const FRenderCamera& Camera = Snapshot->Camera;
			FovYRadians = Camera.FovYRadians;
			// A `LookAt` view matrix is `[right; up; -forward]` with the translation in the last column. The
			// matrices are COLUMN-major, so the mathematical row `r` is `At(m, r)` over the column index `m`.
			Right = FVec3{ Camera.ViewMatrix.At(0, 0), Camera.ViewMatrix.At(1, 0), Camera.ViewMatrix.At(2, 0) };
			Up = FVec3{ Camera.ViewMatrix.At(0, 1), Camera.ViewMatrix.At(1, 1), Camera.ViewMatrix.At(2, 1) };
			Forward = FVec3{ -Camera.ViewMatrix.At(0, 2), -Camera.ViewMatrix.At(1, 2),
				-Camera.ViewMatrix.At(2, 2) };
			// A degenerate / untouched matrix must not produce a zero basis (a zero ray is a NaN in `normalize`).
			if (!(Forward.LengthSq() > KMathEpsilonSq))
			{
				Forward = FVec3{ 0.0f, 0.0f, -1.0f };
			}
			if (!(Right.LengthSq() > KMathEpsilonSq))
			{
				Right = FVec3{ 1.0f, 0.0f, 0.0f };
			}
			if (!(Up.LengthSq() > KMathEpsilonSq))
			{
				Up = FVec3{ 0.0f, 1.0f, 0.0f };
			}
		}
	}

	Forward = Forward.Normalized();
	Right   = Right.Normalized();
	Up      = Up.Normalized();

	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	const float TanHalfY = std::tan((std::max)(FovYRadians, 1.0e-3f) * 0.5f);
	const float TanHalfX = TanHalfY * Aspect;

	Uniform.CameraForward = FVec4{ Forward, TanHalfX };
	Uniform.CameraRight   = FVec4{ Right, TanHalfY };
	// Exposure is published LINEAR so the shader never has to know what an EV stop is. A4: this is the
	// SAME `SceneExposureScale` the `PostProcess` chain's `ExposureCompensation` comes from -- the two
	// doors (chain installed / chain absent) must resolve ONE image for the same scene, and until now this
	// line was a bare `exp2` while the chain clamped to `[0.25, 4.0]`.
	//
	// A MEASUREMENT frame publishes exactly `KRenderKitMeasurementExposureScale` (1.0) for EVERY authored
	// window: `ResolveRenderKitExposureScale` is the bypass, and the fragment body does not even read this
	// lane on that branch. That is what makes the debug view's value independent of
	// `worldFx.postProcess.minEv100/maxEv100` instead of "almost right at some exposures".
	const Maho::ERenderKitResolveType ResolveType = Maho::SelectRenderKitResolveType(bMeasurement);
	const float SceneScale = SceneExposureScale(Environment.ExposureBias);
	Uniform.CameraUp      = FVec4{ Up, Maho::ResolveRenderKitExposureScale(ResolveType, SceneScale) };
	Uniform.SunDirection  = FVec4{ Environment.SunDirection.Normalized(), Environment.SunIntensity };
	Uniform.SunColor      = FVec4{ Environment.SunColor, Environment.SkyIntensity };
	Uniform.SkyColor      = FVec4{ Environment.SkyColor, Environment.FogDensity };
	// The same calibrated weight the chain receives (A2), so the block never carries a second unit.
	Uniform.GroundBounce  = FVec4{ Environment.GroundBounceColor,
		Maho::AtmosphereUeBloomIntensityToChainWeight(Environment.BloomIntensity) };
	Uniform.FogColor      = FVec4{ Environment.FogColor, 12.0f };
	Uniform.Params        = FVec4{ static_cast<float>(Environment.ToneMapperType), 4.0f, 1.0f,
		Environment.bEnableSky ? 1.0f : 0.0f };
	// `Params2.w` IS the resolve type the fragment body branches on (`> 0.5` == MEASUREMENT). The lane was
	// reserved before this round, so the block's 176-byte layout -- and therefore the ring stride, the
	// descriptor range and every `offsetof` assert -- does not move.
	Uniform.Params2       = FVec4{ 0.75f, 0.166f, 0.0833f,
		(ResolveType == Maho::ERenderKitResolveType::Measurement) ? 1.0f : 0.0f };
	const float SafeWidth  = static_cast<float>((std::max)(Extent.Width, 1u));
	const float SafeHeight = static_cast<float>((std::max)(Extent.Height, 1u));
	Uniform.Viewport       = FVec4{ SafeWidth, SafeHeight, 1.0f / SafeWidth, 1.0f / SafeHeight };
	return Uniform;
}

// ── The HDR resolve feature ─────────────────────────────────────────────────────────────

bool FRenderKitModule::FHdrResolveFeature::InitializeResources(IRenderService& Render, IRHI& RHI)
{
	// Re-initialization after a hot re-plug: drop whatever a previous instance left behind.
	ReleaseResources(RHI);

	// BOTH stages are one `FShaderProgramDesc` each (`RenderKitShaders.h`), walked by the renderer's ONE
	// assembler. The vertex stage is the frozen `.glsl` as its single `Preamble` part; the fragment stage
	// is six typed parts -- `#version` FIRST, then the SHARED tone-curve text (so this pass and
	// `PostProcess.ToneMap` run literally the same AgX / ACES / Reinhard code), then the generated `std140`
	// declaration spliced at the COMPILE-TIME position of its marker, then this pass's body. Nothing here
	// searches text, types a `#version` or knows the order: that is the desc's job.
	//
	// The physical sky is NOT part of this stage: `Atmosphere.SkyPass` (recorded by `SetupPasses`) owns it,
	// so there is exactly ONE sky implementation in the process.
	// F3-F7 / M1: the stage TEXT is this feature's business; the COMPILE belongs to the process's one shader
	// funnel. `AcquireGlslStage` keys the assembled bytes, so the tone-curve text shared with
	// `PostProcess.ToneMap` is compiled once per process and answered from the memory LRU / disk ShaderDDC
	// the next time. No `Render` involvement: a fast build without the compiler fails here with that
	// service's own diagnostic rather than with a bridge in `Render.dll`.
	IShaderProgramLibrary* const ShaderLib = GetShaderProgramLibrary();
	std::string Diagnostic;
	if (ShaderLib == nullptr
		|| !ShaderLib->AcquireGlslStage(BuildHdrResolveVertexSource(), EShaderStageType::Vertex,
			"RenderKit.HdrResolve.Vertex", VertexSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("RenderKit", "the HDR resolve vertex stage failed to compile: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}

	const std::string FragmentSource = BuildHdrResolveFragmentSource();
	if (!ShaderLib->AcquireGlslStage(FragmentSource, EShaderStageType::Fragment,
			"RenderKit.HdrResolve.Fragment", FragmentSpirv, &Diagnostic))
	{
		MAHO_LOG_ERROR("RenderKit", "the HDR resolve fragment stage failed to compile: {}",
			Diagnostic.empty() ? std::string("the ShaderProgram service is not installed") : Diagnostic);
		return false;
	}

	FRHIGraphicsPipelineDesc Desc{};
	Desc.VertexSpirv    = VertexSpirv;
	Desc.FragmentSpirv  = FragmentSpirv;
	// A full-screen pass: no vertex binding, no attribute, one colour attachment (`Scene3DColor`), no depth.
	// `Unknown` for the depth format is what tells the backend "no depth attachment at all".
	Desc.ColorFormat                 = KSceneColorFormat;
	Desc.DepthFormat                 = ERHIFormat::Unknown;
	Desc.PushConstantBytes           = 0;
	Desc.UniformBindingCount         = RenderKitDetail::KHdrResolveBinding + 1u; // binding 0 = `FHdrResolveUniforms`
	Desc.SampledTextureBindingCount  = 1; // binding 4 = the HDR colour of the scene
	Desc.bDepthTest                  = false;
	Desc.bDepthWrite                 = false;
	Desc.CullMode                    = ERHICullMode::None;
	Desc.DebugName                   = "RenderKit.HdrResolve";
	Pipeline = Render.GetOrCreateGraphicsPipeline(Desc);
	if (!Pipeline.IsValid())
	{
		MAHO_LOG_ERROR("RenderKit", "the HDR resolve pipeline could not be created");
		return false;
	}

	const std::size_t FramesInFlight = Render.GetFramesInFlight();
	SlotCount = (std::max)(std::size_t{ 1 }, (std::min)(FramesInFlight, KMaxKitSlots));
	for (std::size_t Slot = 0; Slot < SlotCount; ++Slot)
	{
		FRHIBufferDesc BufferDesc{};
		BufferDesc.SizeBytes = static_cast<std::uint64_t>(KHdrResolveUniformBytes);
		BufferDesc.Usage     = ERHIBufferUsage::Uniform;
		// Persistently mapped: the execute body writes the block directly, exactly like `SceneRenderer`'s scene
		// uniform ring (the renderer already waited this slot's fence, so no GPU read is in flight).
		BufferDesc.Memory    = ERHIMemoryUsage::CpuToGpu;
		BufferDesc.DebugName = "RenderKit.HdrResolveUniform";
		UniformBuffers[Slot] = RHI.CreateBuffer(BufferDesc);
		if (!UniformBuffers[Slot].IsValid())
		{
			MAHO_LOG_ERROR("RenderKit", "the HDR resolve uniform ring could not be created (slot={})", Slot);
			ReleaseResources(RHI);
			return false;
		}
	}

	MAHO_LOG_INFO("RenderKit", "HDR resolve ready ({} ring slots, {} uniform bytes, tone curves shared)",
		SlotCount, KHdrResolveUniformBytes);
	return true;
}

void FRenderKitModule::FHdrResolveFeature::ReleaseResources(IRHI& RHI)
{
	for (FRHIBufferHandle& Buffer : UniformBuffers)
	{
		if (Buffer.IsValid())
		{
			RHI.DestroyBuffer(Buffer);
		}
		Buffer = {};
	}
	// The pipeline belongs to the RENDERER's PSO cache (it survives a hot reload and is released by
	// `IRenderService::Shutdown`), so this feature never destroys it.
	Pipeline    = {};
	VertexSpirv.clear();
	FragmentSpirv.clear();
	SlotCount = 0;
}

void FRenderKitModule::FHdrResolveFeature::SetupPasses(IRDGBuilder& RDG, const FFrameAdvance& Advance)
{
	(void)Advance;

	if (!Pipeline.IsValid() || Owner.Render == nullptr)
	{
		return;
	}

	const FRDGTextureHandle Hdr   = RDG.ImportRenderTarget(KRTScene3DColorHdr);
	const FRDGTextureHandle Depth = RDG.ImportRenderTarget(KRTScene3DDepth);
	const FRDGTextureHandle Ldr   = RDG.ImportRenderTarget(KRTScene3DColor);
	if (!Hdr.IsValid() || !Depth.IsValid() || !Ldr.IsValid())
	{
		return;
	}
	const FRHIExtent2D Extent = RDG.GetTextureExtent(Ldr);
	if (Extent.Width == 0u || Extent.Height == 0u)
	{
		return;
	}

	// ── (0-a) WHICH TRANSFER FUNCTION THIS FRAME RESOLVES THROUGH (`ERenderKitResolveType`) ──────────
	//
	// `--debug-view=<name>` writes a RAW LINEAR channel into `Scene3DColorHdr` (a shadow mask, an albedo,
	// a world normal, ...): the frame is a MEASUREMENT, not a picture of the scene. Everything the scene's
	// look consists of -- the authored exposure window, the tone curve, the film curve, the colour grade,
	// the bloom, the vignette, TAA / FXAA and the IGN dither -- must therefore be gone from it, or the
	// instrument measures the look instead of the channel. Round 6C is what that costs: behind a locked
	// `minEv100 = maxEv100 = 5.6` window a bare linear `1.0` resolved to `0..3/255`, so VSM and CSM
	// produced the SAME "almost black" picture (0.05 % of pixels differed) and every shadow conclusion
	// drawn from it was a conclusion about the exposure curve.
	//
	// The decision is ONE predicate, resolved ONCE here on the frame thread (`IsDebugViewMeasurementFrame`
	// reads `IGPUDrivenService::GetDebugView()`, the same value the fragment stage receives), and it is
	// consumed by the three places below that can move a value: the fog composite (it multiplies the
	// measured channel by transmittance and adds in-scattering), the `PostProcess` chain (exposure /
	// tonemap / grade / bloom / vignette / TAA / FXAA) and this pass's own uniform block.
	Maho::IGPUDrivenService* const DebugViewOwner = Maho::GetGPUDriven();
	const Maho::EGPUDrivenDebugViewType DebugView =
		(DebugViewOwner != nullptr) ? DebugViewOwner->GetDebugView() : Maho::EGPUDrivenDebugViewType::None;
	const bool bMeasurement = Owner.IsDebugViewMeasurementFrame();
	const Maho::ERenderKitResolveType ResolveType = Maho::SelectRenderKitResolveType(bMeasurement);
	// THE TRANSITION IS MEASURED AGAINST THE WHOLE DESCRIBED STATE -- the transfer function AND the debug
	// view -- because that pair is exactly what the lines below print. Both are read on EVERY frame (the
	// comparison and the store are the live use), so this costs nothing in Shipping, where the lines
	// themselves compile away; a pair of locals that existed only as `MAHO_LOG_INFO` arguments would be
	// dead code there and a C4189 at /W4. It is also the more honest predicate: switching from one debug
	// channel to another keeps the measurement branch but changes what the picture MEANS, so it prints.
	if (Owner.LastResolveType != ResolveType || Owner.LastDebugView != DebugView)
	{
		Owner.LastResolveType = ResolveType;
		Owner.LastDebugView   = DebugView;
		if (bMeasurement)
		{
			// The line an acceptance run greps for. It is emitted ONCE per transition, not per frame: a
			// 25-frame capture must not bury the frame's other evidence under 25 identical lines.
			MAHO_LOG_INFO("RenderKit", "debug-view resolve: neutral (exposure bypassed)");
			MAHO_LOG_INFO("RenderKit",
				"debug-view resolve: view '{}' ({}), transfer function {}, exposure multiplier {:.1f} "
				"(the authored EV100 window / tone curve / grade / bloom / vignette / dither are NOT "
				"applied), fog composite skipped",
				std::string(Maho::GpuDrivenDebugViewTypeName(DebugView)),
				static_cast<std::uint32_t>(DebugView),
				(ResolveType == Maho::ERenderKitResolveType::Measurement) ? "Measurement" : "Scene",
				static_cast<double>(Maho::KRenderKitMeasurementExposureScale));
		}
		else
		{
			// The exposure's OWNER is resolved INSIDE the argument list on purpose: in Shipping
			// `MAHO_LOG_INFO` is `((void)0)`, an argument is not compiled at all, whereas a named local
			// would be dead code there -- the C4189 this shape replaced.
			MAHO_LOG_INFO("RenderKit",
				"resolve back to the scene transfer function (exposure {} restored, transfer function {})",
				[]() -> const char*
				{
					Maho::IPostProcessService* const Chain = Maho::GetPostProcess();
					return (Chain != nullptr && Chain->IsInitialized()) ? "chain" : "this pass's";
				}(),
				(ResolveType == Maho::ERenderKitResolveType::Measurement) ? "Measurement" : "Scene");
		}
	}

	// ── (0) THE PHYSICAL SKY: owned by `Plugins/WorldFX/Atmosphere` ───────────────────────
	//
	// `IAtmosphereService::ComputeCsmCascades` / `UpdatePrecomputedLuts` / `RecordSkyPass` ARE the engine's
	// 4-cascade CSM and its Bruneton/Hillaire sky LUTs (transmittance -> multi-scattering -> sky-view). The
	// project side keeps no copy of either: this pass is the ONE place a sky enters `Scene3DColorHdr`.
	//
	// It is recorded BEFORE both branches below -- the `PostProcess` chain and the emergency resolve -- so
	// the image they consume already carries atmospheric radiance instead of LINEAR BLACK at every
	// background pixel. That matters for more than looks: the 64-bin auto-exposure histogram would otherwise
	// be dominated by zero-luminance bins and drag the whole frame's exposure up.
	//
	// A host that ships `RenderKit` without `Atmosphere.dll` gets NO sky pass and keeps the cleared
	// backdrop. That is deliberate, and warned about once: a second, project-side sky shader is exactly the
	// duplication this pass removes.
	Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere();
	if (Atmosphere != nullptr)
	{
		Owner.EnsureAtmosphereInitialized(Extent);
		(void)Owner.SyncAtmosphereEnvironment();
	}
	if (Atmosphere != nullptr && Atmosphere->IsInitialized())
	{
		const Maho::FAtmosphereFrameDesc SkyFrame = Owner.BuildAtmosphereFrameDesc(Extent);
		(void)RDG.AddPass("Atmosphere.SkyPass",
			[Hdr, Depth, SkyFrame](IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				// LOAD/STORE the HDR colour (the geometry pass already wrote it) and keep the depth image as
				// the attachment the Reverse-Z `GreaterOrEqual` test of `Atmosphere.SkyPass` reads.
				Pass.WriteTexture(Hdr, ERHITextureState::ColorAttachment);
				Pass.WriteTexture(Depth, ERHITextureState::DepthStencilAttachment);

				return [Hdr, Depth, SkyFrame](const FRDGPassContext& Context)
				{
					Maho::IAtmosphereService* const Service = Maho::GetAtmosphere();
					IRHI* const Rhi = GetRHI();
					if (Service == nullptr || Rhi == nullptr)
					{
						return;
					}
					// The LUTs are re-baked only when the sun / parameters changed (a static-sun frame pays
					// three ~0.05 ms dispatches at most), and the sky then fetches the view LUT.
					(void)Service->UpdatePrecomputedLuts(*Rhi, Context.CommandList);

					Maho::FAtmosphereSkyPassDesc Desc{};
					Desc.Frame        = SkyFrame;
					Desc.ColorTarget  = Context.GetRHITexture(Hdr);
					Desc.DepthTarget  = Context.GetRHITexture(Depth);
					Desc.ColorFormat  = KHdrSceneColorFormat;
					(void)Service->RecordSkyPass(*Rhi, Context.CommandList, Desc);
				};
			});
	}
	else if (!Owner.bAtmosphereSkyWarned)
	{
		Owner.bAtmosphereSkyWarned = true;
		MAHO_LOG_WARN("RenderKit",
			"IAtmosphereService is absent or uninitialized: the scene renders against the cleared backdrop "
			"(no project-side sky shader exists by design)");
	}

	// ── (0b) THE VOLUMETRIC FOG: the `Atmosphere` Froxel volume + the aerial-perspective composite ────
	//
	// Gap #3. `Atmosphere.SkyPass` above is the sky; this is the AIR. Two things have to happen, in this
	// order and in ONE pass body:
	//   1. `RenderFroxelVolume` scatters + integrates the `80x45x64` volume from the SUN, the CSM atlas and
	//      this frame's LOCAL lights -- which is what makes a lamp-lit factory hall produce real halos
	//      instead of a flat grey plate. Its own bodies manage the volume's image layouts, so the two
	//      calls are sequenced inside ONE recorded body rather than across two RDG passes the graph could
	//      schedule on two worker threads;
	//   2. `RecordApplyFog` composites `Scene * T + Inscattering` (analytic height fog + the Froxel
	//      sample) from `Scene3DColorHdr` into a TRANSIENT HDR target, because the pass reads its source
	//      and writes its destination and they must not be the same image.
	//
	// Everything downstream (both the `PostProcess` chain and the emergency resolve) then consumes the
	// FOGGED image, so there is no second place a fog could be applied.
	//
	// WHY A TRANSIENT TARGET AND NOT `Scene3DColorHdr` IN PLACE: `RDG.CreateTransientTexture` is the
	// renderer's own allocator (it sub-allocates from the frame's transients and releases them when the
	// frame retires), so this costs no persistent GPU memory and no handle that could leak -- which is
	// the property the "0 GPU handle leak" gate is about.
	//
	// A MEASUREMENT frame (a `--debug-view` one) SKIPS the composite. The fog is `Scene * T +
	// Inscattering`: it MULTIPLIES the very channel the debug view is measuring by the air's transmittance
	// and then ADDS light that never touched the surface, so a shadow mask read through it is no longer
	// the shadow mask. That is the same reasoning that skips the tone curve, expressed for a radiance
	// modulation instead of a curve. The sky pass above is deliberately NOT skipped: it only writes pixels
	// whose depth says "no geometry", so it cannot alter a single geometric measurement.
	FRDGTextureHandle HdrForChain = Hdr;
	if (!bMeasurement && Atmosphere != nullptr && Atmosphere->IsInitialized()
		&& Owner.IsAtmosphereFogActive())
	{
		const Maho::FAtmosphereFrameDesc BaseFrame = Owner.BuildAtmosphereFrameDesc(Extent);
		FRenderSceneEnvironment Environment{};
		if (ISceneMirror* const Mirror = GetSceneMirror())
		{
			Environment = Mirror->GetEnvironment();
		}
		// The frame's LOCAL lights: the volume carries `KAtmosphereMaxLocalLights` of them, and the
		// shared handle keeps the span alive until the recorded body has run.
		const std::shared_ptr<std::vector<Maho::FAtmosphereLocalLightDesc>> LocalLights =
			Owner.BuildAtmosphereLocalLights(Environment, BaseFrame.CameraPosition);

		FRHITextureDesc FogDesc{};
		FogDesc.Width     = Extent.Width;
		FogDesc.Height    = Extent.Height;
		FogDesc.Format    = KHdrSceneColorFormat;
		FogDesc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::ColorAttachment;
		FogDesc.DebugName = "RenderKit.Scene3DHdrFogged";
		const FRDGTextureHandle Fogged = RDG.CreateTransientTexture(FogDesc);
		// A3 follow-up (the layout half of "the fog consumes the frame's CSM"): now that the scatter kernel
		// really samples `BaseFrame.ShadowMap`, THIS pass has to DECLARE that read. Without the declaration
		// the atlas keeps whatever layout the cascade caster left it in and every sample is
		// `VUID-vkCmdDraw-None-09600` at submit (the image is "expected in SHADER_READ_ONLY_OPTIMAL, current
		// layout is UNDEFINED"). Declaring it here is also what makes the RDG order the fog after the cascade
		// draws and insert the depth-attachment -> sampled transition.
		const FRDGTextureHandle CsmForFog = BaseFrame.ShadowMap.IsValid()
			? RDG.ImportRenderTarget(KRTScene3DCsmAtlas)
			: FRDGTextureHandle{};
		if (Fogged.IsValid())
		{
			HdrForChain = Fogged;
			(void)RDG.AddPass("Atmosphere.VolumetricFog",
				[Hdr, Depth, Fogged, BaseFrame, LocalLights, Extent, CsmForFog](
					IRDGPassBuilder& Pass) -> FRDGExecuteFn
				{
					// The source and the depth are SAMPLED by `ApplyFog`; the destination is the fogged
					// image. Declaring all three is what orders this pass after the sky (which wrote the
					// depth and the HDR colour) and BEFORE the chain that samples the result.
					Pass.ReadTexture(Hdr, ERHITextureState::ShaderRead);
					Pass.ReadTexture(Depth, ERHITextureState::ShaderRead);
					Pass.WriteTexture(Fogged, ERHITextureState::ColorAttachment);
					if (CsmForFog.IsValid())
					{
						Pass.ReadTexture(CsmForFog, ERHITextureState::ShaderRead);
					}

					return [Hdr, Depth, Fogged, BaseFrame, LocalLights, Extent, CsmForFog](
							   const FRDGPassContext& Context)
					{
						Maho::IAtmosphereService* const Service = Maho::GetAtmosphere();
						IRHI* const Rhi = GetRHI();
						if (Service == nullptr || Rhi == nullptr || !Service->IsInitialized())
						{
							return;
						}
						const FRHITextureHandle Source = Context.GetRHITexture(Hdr);
						const FRHITextureHandle SceneDepth = Context.GetRHITexture(Depth);
						const FRHITextureHandle Color = Context.GetRHITexture(Fogged);
						if (!Source.IsValid() || !SceneDepth.IsValid() || !Color.IsValid())
						{
							return;
						}

						Maho::FAtmosphereFrameDesc Frame = BaseFrame;
						Frame.ViewportWidth  = Extent.Width;
						Frame.ViewportHeight = Extent.Height;
						Frame.LocalLights    = std::span<const Maho::FAtmosphereLocalLightDesc>(
							LocalLights->data(), LocalLights->size());
						// A3: the frame carries `BaseFrame`'s `Cascades` / `CascadeCount` UNCHANGED, and the
						// ATLAS HANDLE comes from the FRAME GRAPH, not from `BaseFrame.ShadowMap`.
						//
						// `BuildAtmosphereFrameDesc` reads the atlas through `GetCsmAtlasTexture(0)` -- slot
						// `0`, which is only the active one when this frame owns ring slot 0. The render
						// targets are a 3-deep ring, so on the other slots that handle names the PREVIOUS
						// frame's image: exactly the image the `Pass.ReadTexture` above did not transition.
						// Resolving the handle from the graph handle this pass declared is what makes the
						// declaration and the sample the SAME resource (and therefore the same layout).
						if (CsmForFog.IsValid())
						{
							const FRHITextureHandle GraphAtlas = Context.GetRHITexture(CsmForFog);
							if (GraphAtlas.IsValid())
							{
								Frame.ShadowMap = GraphAtlas;
							}
						}
						// `Cascades` / `CascadeCount` stay `BaseFrame`'s: `ComputeCsmCascades` already ran
						// against the same camera, the same `AtmosphereDefaultCsmConfig` and the same sun, so
						// those are the matrices the atlas was rasterised with -- the cascade views
						// `SceneRenderer` records and the shadow map this scatter reads are one fit, not two.
						//
						// What used to be here was `Frame.ShadowMap = {}; Frame.CascadeCount = 0u;` justified
						// by "`SceneRenderer` never publishes its cascades". That was false: the matrices are
						// computed by this very function, and the two lines made the Froxel kernel skip its
						// shadow lookup entirely (`AtmosphereCsmShadow` is gated on `CascadeCount`), i.e. every
						// interior voxel received the full, unoccluded sun through a sealed roof -- the "orange
						// fog wash". A consumer must consume; the DEGRADE lives in the producer, which counts
						// the failed fit and publishes zero cascades itself (see `BuildAtmosphereFrameDesc`).

						// 1) the volume. A failure leaves the PREVIOUS frame's integrated volume bound,
						//    which `ApplyFog` then samples -- a stale-but-valid read, never a hole.
						(void)Service->RenderFroxelVolume(Frame, *Rhi, Context.CommandList);

						// 2) the composite into the transient HDR target.
						Maho::FAtmosphereFogPassDesc Desc{};
						Desc.Frame       = Frame;
						Desc.SceneColor  = Source;
						Desc.DepthTexture = SceneDepth;
						Desc.ColorTarget = Color;
						Desc.ColorFormat = KHdrSceneColorFormat;
						(void)Service->RecordApplyFog(*Rhi, Context.CommandList, Desc);
					};
				});
		}
	}
	Owner.bAtmosphereFogActive = HdrForChain != Hdr;
	if (Owner.bAtmosphereFogActive && !Owner.bAtmosphereFogLogged)
	{
		Owner.bAtmosphereFogLogged = true;
		const FRenderSceneEnvironment Environment =
			(GetSceneMirror() != nullptr) ? GetSceneMirror()->GetEnvironment() : FRenderSceneEnvironment{};
		MAHO_LOG_INFO("RenderKit",
			"Atmosphere Froxel volumetric fog + ApplyFog composited into '{}' (Froxel {}x{}x{}, "
			"density {:.6f} 1/m, falloff {:.4f} 1/m, local lights {} of {} published (SSBO cap {}), "
			"GPUDriven height fog OFF)",
			std::string(KRTScene3DColorHdr), Maho::KAtmosphereFroxelWidth, Maho::KAtmosphereFroxelHeight,
			Maho::KAtmosphereFroxelDepth, static_cast<double>(Environment.FogDensity),
			static_cast<double>(Environment.FogHeightFalloff),
			// The number that really reaches the volume: the SSBO carries `KAtmosphereMaxLocalLights` (64)
			// entries and the kernel walks a UNIFORM count, so a frame with more lights is CLAMPED, not
			// looped over -- printing only the published count would claim a volume full of lights it
			// never saw.
			static_cast<std::uint32_t>((std::min)(Environment.Lights.size(),
				static_cast<std::size_t>(Maho::KAtmosphereMaxLocalLights))),
			static_cast<std::uint32_t>(Environment.Lights.size()),
			Maho::KAtmosphereMaxLocalLights);
	}

	// ── W0.7: ONE post-processing chain for the whole engine ─────────────────────────────────────────
	//
	// `Plugins/WorldFX/PostProcess` already owns the industrial chain: 5-level 13-tap/9-tap
	// Karis Bloom, the 64-bin GPU histogram with percentile clipping + eye adaptation, AgX/ACES/Reinhard
	// with luma-in-alpha, and the full 12-step FXAA 3.11. This plugin grew its own 12-tap gather bloom, a
	// shortened directional AA and a hard-coded `1.10 / 1.16` grade, i.e. THREE more looks that disagree
	// with the engine's -- so they are gone.
	//
	// So: when the service is installed AND initialized, the chain OWNS the image and this feature records
	// no resolve at all. When it is absent (a host that ships RenderKit without PostProcess) the thin
	// exposure -> tone map -> sRGB pass below runs, with no bloom / AA / grade of its own.
	//
	// THE ONE EXCEPTION -- A MEASUREMENT FRAME. `--debug-view` is an instrument reading, and the chain is
	// precisely the set of things that must not touch it: the authored exposure window (auto OR the locked
	// `minEv100 == maxEv100` one), the tone curve, the film curve, the colour grade, the white balance, the
	// bloom and the vignette. So a measurement frame is resolved HERE instead, through the neutral branch
	// of this pass's own fragment body -- the same branch, and the same uniform block, whether or not a
	// chain is installed. That is also what keeps one image for one scene: the transfer function is chosen
	// per FRAME, not per process.
	Maho::IPostProcessService* const Post = Maho::GetPostProcess();
	if (Post != nullptr && Post->IsInitialized() && !bMeasurement)
	{
		Owner.bHdrUsesPostProcessChain = true;
		// W0.7 / UE-GI-OVEREXPOSURE: the chain OWNS the image, so the parameters it resolves with must be
		// the SCENE's, not this kit's initial guess. The imported UE manifest authors ACES, a specific
		// `ExposureBias` and its own `BloomIntensity`; the chain used to come up as `AgX` with a hard-coded
		// `ExposureCompensation = 5.0` and never heard about any of the three. The sync is a no-op unless
		// THIS kit initialized the chain, and it publishes only when a value really changed (see
		// `SyncPostProcessEnvironment`), so TAA history and an externally tuned chain are both untouched.
		(void)Owner.SyncPostProcessEnvironment();

		// ── (2) The chain ────────────────────────────────────────────────────────────────────────────
		//
		// ── W1B.3: the TAA contract ────────────────────────────────────────────────────────────────
		//
		// The Halton phase was decided in `SetupFrame` (`Setup` stage), i.e. BEFORE `Scene3D` ran, because
		// `SceneRenderer::PublishViews` bakes the SAME `JitterPixels` into the main camera's projection. This
		// stage therefore only CONSUMES the cached contract -- advancing the counter here is exactly the
		// one-frame phase mismatch this ordering removes.
		const bool bTaa = Owner.IsTaaEnabled() && Owner.bTaaContractValid;
		FRenderKitModule::FTaaFrameContract Contract{};
		if (bTaa)
		{
			Contract = Owner.CurrentTaaContract;
		}
		else
		{
			Owner.bHdrUsesTaa = false;
		}

		const Maho::ERHIFormat LdrFormat = Maho::ERHIFormat::R8G8B8A8_UNorm;
		(void)RDG.AddPass("RenderKit.HdrPostProcess",
			[this, HdrForChain, Depth, Ldr, Extent, LdrFormat, bTaa, Contract](
				IRDGPassBuilder& Pass) -> FRDGExecuteFn
			{
				Pass.ReadTexture(HdrForChain, ERHITextureState::ShaderRead);
				// The depth target is NOT sampled by the chain, but it must not be re-used as a writable
				// attachment while the chain runs: declaring the read is what keeps the RDG honest about
				// the frame's only depth image.
				Pass.ReadTexture(Depth, ERHITextureState::ShaderRead);
				Pass.WriteTexture(Ldr, ERHITextureState::ColorAttachment);

				return [this, HdrForChain, Ldr, Depth, Extent, LdrFormat, bTaa, Contract](
						   const FRDGPassContext& Context)
				{
					Maho::IPostProcessService* const Service = Maho::GetPostProcess();
					IRHI* const Rhi = GetRHI();
					if (Service == nullptr || Rhi == nullptr)
					{
						return;
					}
					Maho::FPostProcessFrameDesc Frame;
					Frame.SceneColor = Context.GetRHITexture(HdrForChain);
					Frame.LdrColor   = Context.GetRHITexture(Ldr);
					Frame.LdrFormat  = LdrFormat;
					Frame.Width      = Extent.Width;
					Frame.Height     = Extent.Height;
					if (bTaa)
					{
						// The depth image is already `ShaderRead` (declared above), which is the contract
						// `FPostProcessFrameDesc::DepthTexture` documents; no velocity buffer is published
						// yet, so the chain derives the static reprojection from depth + the two matrices.
						Frame.DepthTexture     = Context.GetRHITexture(Depth);
						Frame.CurrInvViewProj  = Contract.CurrInvViewProj;
						Frame.PrevViewProj     = Contract.PrevViewProj;
						Frame.JitterPixels     = Contract.JitterPixels;
						Frame.PrevJitterPixels = Contract.PrevJitterPixels;
						Frame.bResetTaaHistory = Contract.bResetHistory;
					}
					// A failure here leaves the LDR target at the frame's clear value, which is a COUNTED
					// degradation the caller can see: `RecordPostProcess` logs its own reason.
					const std::uint64_t TaaPassesBefore = Service->GetStats().TaaPasses;
					(void)Service->RecordPostProcess(*Rhi, Context.CommandList, Frame);
					Owner.bHdrUsesTaa = Service->GetStats().TaaPasses > TaaPassesBefore;
				};
			});
		return;
	}
	Owner.bHdrUsesPostProcessChain = false;
	Owner.bHdrUsesTaa              = false;

	// The camera and the environment are read HERE (frame thread, before the pass is recorded) and captured
	// BY VALUE: the execute body then performs no service call and takes no lock on a worker thread.
	// `bMeasurement` is the SAME predicate the chain branch above consumed, so a frame is resolved by
	// exactly ONE of the two transfer functions -- never by a mixture of them.
	const FHdrResolveUniforms Uniform = Owner.BuildHdrResolveUniforms(Extent, bMeasurement);
	const FRHIPipelineHandle   ResolvePipeline = Pipeline;

	(void)RDG.AddPass("RenderKit.HdrResolve",
		[HdrForChain, Ldr, Extent, Uniform, ResolvePipeline, this](IRDGPassBuilder& Pass) -> FRDGExecuteFn
		{
			Pass.ReadTexture(HdrForChain, ERHITextureState::ShaderRead);
			Pass.WriteTexture(Ldr, ERHITextureState::ColorAttachment);

			return [HdrForChain, Ldr, Extent, Uniform, ResolvePipeline, this](const FRDGPassContext& Context)
			{
				if (!ResolvePipeline.IsValid() || Context.Slot >= SlotCount)
				{
					return;
				}
				const FRHIBufferHandle Buffer = UniformBuffers[Context.Slot];
				if (!Buffer.IsValid())
				{
					return;
				}
				IRHI* const Rhi = GetRHI();
				if (Rhi == nullptr)
				{
					return;
				}

				// The extent is only known HERE (it belongs to the imported target), so the viewport fields are
				// filled at execution time instead of at setup time.
				FHdrResolveUniforms Local = Uniform;
				Local.Viewport = FVec4{ static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height), 1.0f / static_cast<float>(Extent.Width),
					1.0f / static_cast<float>(Extent.Height) };
				(void)Rhi->UploadBuffer(Buffer,
					std::as_bytes(std::span<const FHdrResolveUniforms>(&Local, 1)));

				IRHICommandList& Commands = Context.CommandList;
				FRHIRenderingColorAttachment ColorAttachment{};
				ColorAttachment.Texture    = Context.GetRHITexture(Ldr);
				// `Clear` on purpose: the full-screen triangle covers every pixel, so a clear costs nothing and
				// guarantees no stale LDR content survives a frame where the pass is short-circuited.
				ColorAttachment.LoadOp     = ERHILoadOp::Clear;
				ColorAttachment.StoreOp    = ERHIStoreOp::Store;
				ColorAttachment.ClearValue = FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f };

				FRHIRenderingInfo Info{};
				Info.RenderArea = Extent;
				Info.ColorAttachments =
					std::span<const FRHIRenderingColorAttachment>(&ColorAttachment, 1);

				Commands.BeginRendering(Info);
				Commands.SetViewport(0.0f, 0.0f, static_cast<float>(Extent.Width),
					static_cast<float>(Extent.Height));
				Commands.SetScissor(0, 0, Extent.Width, Extent.Height);
				Commands.BindPipeline(ResolvePipeline);
				Commands.BindUniformBuffer(0, Buffer);
				Commands.BindSampledTexture(0, Context.GetRHITexture(HdrForChain),
					ERHISamplerType::LinearClamp);
				Commands.Draw(3, 1, 0, 0);
				Commands.EndRendering();
			};
		});
}

// ── GPU asset mirrors (the DOWNSTREAM half of the asset chain) ─────────────────────────
FRHITextureHandle FRenderKitModule::UploadRgba8Texture(std::string_view DebugName,
	std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Pixels, bool bSrgb,
	bool bGenerateMips)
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

	// ── Gap #1 / 1.2: the MIP CHAIN ────────────────────────────────────────────────────────────────
	//
	// A single-level texture is the single most expensive visual defect a converted level carries: the GPU
	// then samples ONE texel of a 1024x1024 map for every pixel of a wall ten metres away, so a brick pattern
	// shimmers, a grille aliases into moire and a specular highlight crawls. `IRHI::GenerateTextureMipmaps`
	// already ships the full chain (`vkCmdBlitImage` per level, one blocking one-shot on the RHI thread), so
	// the ONLY thing missing was a caller that asked for it.
	//
	// `floor(log2(max(W, H))) + 1` is the complete chain: 1024 -> 10 levels, down to the 1x1. A 1-pixel axis
	// cannot be halved any further, which is why the guard requires BOTH dimensions above 1 (blitting a
	// 1 x N image would need a non-uniform scale the blit path does not take).
	std::uint32_t MipLevels = 1;
	if (bGenerateMips && Width > 1 && Height > 1)
	{
		std::uint32_t Longest = (Width > Height) ? Width : Height;
		while (Longest > 1)
		{
			Longest >>= 1;
			++MipLevels;
		}
	}

	FRHITextureDesc Desc{};
	Desc.Width     = Width;
	Desc.Height    = Height;
	Desc.MipLevels = MipLevels;
	// The sRGB SELECTION is the whole point of the `bSrgb` parameter: `R8G8B8A8_SRGB` decodes in the sampler
	// (so the shader receives LINEAR rgb), `R8G8B8A8_UNorm` hands the raw sRGB-encoded bytes over (so the
	// shader MUST decode them). Choosing the wrong one is a double gamma or no gamma at all.
	Desc.Format    = bSrgb ? ERHIFormat::R8G8B8A8_SRGB : ERHIFormat::R8G8B8A8_UNorm;
	// `TransferSrc` is what `GenerateTextureMipmaps` blits FROM, so it is declared exactly when a chain is
	// requested: a texture that never needs one keeps the historical two-bit usage (and its cache key).
	Desc.Usage     = ERHITextureUsage::Sampled | ERHITextureUsage::TransferDst;
	if (MipLevels > 1)
	{
		Desc.Usage = Desc.Usage | ERHITextureUsage::TransferSrc;
	}
	Desc.DebugName = DebugName;

	const FRHITextureHandle Texture = RHI->CreateTexture(Desc);
	if (!Texture.IsValid())
	{
		MAHO_LOG_ERROR("RenderKit", "texture creation failed ('{}', {}x{}, {} mip(s), srgb={})", DebugName,
			Width, Height, MipLevels, bSrgb ? 1 : 0);
		return {};
	}

	// The default `FRHITextureCopyRegion{}` has `Extent {0,0,0}` == THE WHOLE MIP, so a 256x256 upload
	// really uploads 256x256 and never one texel. Only mip 0 is written here; every other level is derived.
	if (!RHI->UploadTexture(Texture, Pixels))
	{
		MAHO_LOG_ERROR("RenderKit", "texture upload failed ('{}', {}x{})", DebugName, Width, Height);
		RHI->DestroyTexture(Texture);
		return {};
	}

	// ── Gap #1 / 1.2: derive the chain, NOW, while the device is synchronously in the upload ──────────
	//
	// `UploadTexture` is a BLOCKING one-shot that leaves the image in `ShaderRead`, which is exactly the
	// `CurrentState` this call wants. A failure is counted and NOT fatal: the texture stays a legal single-level
	// image (the pre-Gap-#1 picture) rather than being dropped, because a missing mip chain beats a missing map.
	if (MipLevels > 1)
	{
		if (!RHI->GenerateTextureMipmaps(Texture, ERHITextureState::ShaderRead, ERHITextureState::ShaderRead))
		{
			MAHO_LOG_WARN("RenderKit",
				"mip generation failed ('{}', {}x{}): the texture keeps its single level", DebugName, Width,
				Height);
		}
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
	std::string_view DebugName, bool bBuildNanoMesh)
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

	// ── The TANGENT stream: the asset's own stream, then generic `AuxSlot0`, then a generated frame ────
	//
	// A DCC operator pipeline that declares its own slot bindings emits the tangent as `AuxSlot0` (the
	// canonical binding: `location = 3` is exactly where `Tangent` has always lived), so a mesh whose
	// `Tangents` stream is empty but whose slot 0 IS a `Tangent4` slot already carries a real tangent
	// stream. Substituting the generated orthogonal default there would silently throw away the authored
	// direction AND the handedness (`w`), which is a wrong normal map on every normal-mapped material.
	std::span<const FVec4> Tangents;
	bool                   bTangentFromAuxSlot = false;
	if (!Asset.Tangents.empty())
	{
		Tangents = std::span<const FVec4>(Asset.Tangents);
	}
	else
	{
		const FStaticMeshAuxSlot& TangentSlot = Asset.AuxSlots[0];
		if (TangentSlot.IsPopulated() && TangentSlot.Values.size() == VertexCount
			&& TangentSlot.TransformType == EStaticMeshAuxSlotTransformType::Tangent4)
		{
			Tangents            = std::span<const FVec4>(TangentSlot.Values);
			bTangentFromAuxSlot = true;
		}
	}
	if (Tangents.empty())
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
		Tangents = std::span<const FVec4>(FallbackTangents);
	}

	// `AuxSlot0` IS the tangent slot (`location = 3`), so a mesh carrying BOTH an explicit `Tangents` stream
	// and a `Tangent4` slot 0 is not a conflict at all -- both describe the same frame and the explicit
	// stream simply wins. What IS worth reporting is a populated slot 0 that does NOT declare `Tangent4`: it
	// is not a tangent frame, and it cannot ride the tangent stream, so its values are not forwarded. Saying
	// so is the whole point -- a silently ignored authored channel is the class of defect this layer exists
	// to remove.
	if (!bTangentFromAuxSlot && Asset.AuxSlots[0].IsPopulated()
		&& Asset.AuxSlots[0].TransformType != EStaticMeshAuxSlotTransformType::Tangent4)
	{
		MAHO_LOG_WARN("RenderKit",
			"mesh '{}': AuxSlot0 is populated but does not declare Tangent4, so it cannot ride the "
			"tangent stream (location 3) and is not forwarded ({} values, interpolation {})",
			DebugName, Asset.AuxSlots[0].Values.size(),
			static_cast<std::uint32_t>(Asset.AuxSlots[0].InterpolationType));
	}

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
		{ std::as_bytes(Tangents), sizeof(FVec4), false },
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
		if (bBuildNanoMesh)
		{
			CacheNanoAsset(MeshId, std::span<const FVec3>(Asset.Positions),
				std::span<const FVec3>(Normals), std::span<const FVec2>(Uv0), Tangents,
				std::span<const std::uint32_t>(Asset.Indices),
				std::span<const FStaticMeshAuxSlot>(Asset.AuxSlots), DebugName);
		}
		else
		{
			// The whole point of `bBuildNanoMesh == false`: the level asked for the WHOLE-MESH path, so
			// the (expensive, serial) CPU cluster split is not just wasted -- on a large level it is the
			// 85-second half of the load, and its 13k-cluster-per-mesh result is what overflowed the
			// range table and silently dropped 60% of the scene.
			//
			// A mesh that still carries an asset from an EARLIER upload of the same id must not keep it:
			// the id was recycled, and a stale cluster DAG would draw the previous mesh's triangles.
			DropNanoAsset(MeshId);
		}
		CacheMeshCpuGeometry(MeshId, Asset, std::span<const FVec3>(Normals), std::span<const FVec2>(Uv0),
			Tangents);
	}
	return MeshId;
}

void FRenderKitModule::CacheMeshCpuGeometry(std::uint32_t MeshId, const FStaticMeshAsset& Asset,
	std::span<const FVec3> Normals, std::span<const FVec2> UV0, std::span<const FVec4> Tangents)
{
	if (MeshId == KInvalidMeshId || Asset.Positions.empty() || Asset.Indices.empty())
	{
		return;
	}
	// The normalised copy the Whole-Mesh path draws: every stream parallel to `Positions`, so a
	// `IGPUDrivenService::RegisterMesh` descriptor built from it cannot be rejected, and the bounds are
	// MEASURED here -- a zero box would make the downstream cull reject the object at the frustum edge,
	// which is the "wall disappears when you look slightly away" defect.
	auto Geometry = std::make_shared<FStaticMeshAsset>();
	Geometry->Positions = Asset.Positions;
	Geometry->Indices   = Asset.Indices;
	Geometry->Normals.assign(Normals.begin(), Normals.end());
	Geometry->UV0.assign(UV0.begin(), UV0.end());
	Geometry->Tangents.assign(Tangents.begin(), Tangents.end());
	// The generic slot layer is preserved VERBATIM (`FStaticMeshAsset::IsValid()` already proved every
	// populated slot is parallel to `Positions`): the whole-mesh path is a first-class door for a mesh whose
	// Cluster-LOD cook was skipped, so dropping the slots here would delete them from exactly the meshes
	// that need them most (a large level), and the downstream `RegisterMesh` would never see them.
	Geometry->AuxSlots = Asset.AuxSlots;
	Geometry->BoundsMin = Geometry->Positions.front();
	Geometry->BoundsMax = Geometry->Positions.front();
	for (const FVec3& Position : Geometry->Positions)
	{
		Geometry->BoundsMin.X = (std::min)(Geometry->BoundsMin.X, Position.X);
		Geometry->BoundsMin.Y = (std::min)(Geometry->BoundsMin.Y, Position.Y);
		Geometry->BoundsMin.Z = (std::min)(Geometry->BoundsMin.Z, Position.Z);
		Geometry->BoundsMax.X = (std::max)(Geometry->BoundsMax.X, Position.X);
		Geometry->BoundsMax.Y = (std::max)(Geometry->BoundsMax.Y, Position.Y);
		Geometry->BoundsMax.Z = (std::max)(Geometry->BoundsMax.Z, Position.Z);
	}

	const std::lock_guard Lock(NanoAssetMutex);
	MeshCpuGeometries[MeshId] = std::move(Geometry);
}

void FRenderKitModule::DropMeshCpuGeometry(std::uint32_t MeshId)
{
	const std::lock_guard Lock(NanoAssetMutex);
	MeshCpuGeometries.erase(MeshId);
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
		// Same rule for the retained CPU geometry: the Whole-Mesh path draws THESE streams, so a recycled
		// id must never resolve to the previous mesh's vertices.
		DropMeshCpuGeometry(MeshId);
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
		// The retained CPU geometry dies with the meshes as well: a queued `IGPUDrivenService::RegisterMesh`
		// is answered from these streams, and a shutdown that left them behind would keep a whole level's
		// vertex data alive until the process exits.
		MeshCpuGeometries.clear();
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
	const bool bHdr = IsHdrPipelineEnabled();
	if (!Render->CreateOrResizeRenderTarget(KRTScene3DColor,
			MakeColorTargetDesc(KRTScene3DColor, SwapchainExtent))
		|| !Render->CreateOrResizeRenderTarget(KRTScene3DDepth,
			MakeDepthTargetDesc(KRTScene3DDepth, SwapchainExtent, bHdr))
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

	// ── Stage 3 / 3A: the two extra targets, created ONLY while the HDR pipeline is on ──────────────
	//
	// Nothing here runs in the `--legacy-ldr` mode: `bHdrPipelineEnabled` is `false` unless a host asked
	// for the 3A pipeline, so that frame creates exactly the same three targets it always did.
	if (IsHdrPipelineEnabled())
	{
		// The optional chain is (re-)ensured at the frame boundary with THIS frame's real extent: a kit
		// whose device was not live when `SetHdrPipelineEnabled` ran, or a `PostProcess` hot-plugged
		// mid-session, both come up here instead of silently falling back to the single-pass resolve.
		EnsurePostProcessInitialized(SwapchainExtent);

		const bool bTargetsReady =
			Render->CreateOrResizeRenderTarget(KRTScene3DColorHdr,
				MakeHdrColorTargetDesc(KRTScene3DColorHdr, SwapchainExtent))
			&& Render->CreateOrResizeRenderTarget(KRTScene3DCsmAtlas, MakeCsmAtlasDesc(KRTScene3DCsmAtlas))
			// Gap #4 / 4.3: the thin normal + roughness G-buffer the hybrid-reflection tracer reads. It is
			// sized with the SAME extent as the HDR colour in the SAME frame, so a resize can never leave
			// the tracer sampling a stale extent, and it is destroyed by the two paths that own the HDR
			// target set (`SetHdrPipelineEnabled(false)` and `Shutdown`) -- which is what makes "one
			// window-sized image, zero leaked handles" a property of the target set instead of a promise.
			&& Render->CreateOrResizeRenderTarget(KRTScene3DNormalRoughness,
				MakeNormalRoughnessTargetDesc(KRTScene3DNormalRoughness, SwapchainExtent));
		if (!bTargetsReady)
		{
			MAHO_LOG_ERROR("RenderKit",
				"the HDR scene colour / CSM atlas / normal-roughness targets could not be sized for this frame");
		}
		else
		{
			const FRDGTextureHandle HdrColor = RDG.ImportRenderTarget(KRTScene3DColorHdr);
			const FRDGTextureHandle CsmAtlas = RDG.ImportRenderTarget(KRTScene3DCsmAtlas);
			// The HDR colour starts at LINEAR BLACK: the geometry pass draws into it with `bClearTargets =
			// false` (the project owns the clear), and a black linear start is what makes the sky resolve's
			// "depth == 0" branch the only thing that can light an empty pixel.
			AddClearPass(RDG, "RenderKit.HdrSceneClear", HdrColor, FRDGTextureHandle{},
				SwapchainExtent, FRHIClearColor{ 0.0f, 0.0f, 0.0f, 1.0f });

			if (CsmAtlas.IsValid())
			{
				// ONE clear for the whole 2x2 atlas, BEFORE the four cascade views rasterise into their own
				// quadrants: a per-cascade clear would wipe the three tiles already drawn this frame.
				const FRHIExtent2D AtlasExtent{ KCsmAtlasResolution, KCsmAtlasResolution };
				(void)RDG.AddPass("RenderKit.CsmAtlasClear",
					[CsmAtlas, AtlasExtent](IRDGPassBuilder& Pass) -> FRDGExecuteFn
					{
						Pass.WriteTexture(CsmAtlas, ERHITextureState::DepthStencilAttachment);
						return [CsmAtlas, AtlasExtent](const FRDGPassContext& Context)
						{
							FRHIRenderingDepthAttachment DepthAttachment{};
							DepthAttachment.Texture  = Context.GetRHITexture(CsmAtlas);
							DepthAttachment.LoadOp   = ERHILoadOp::Clear;
							DepthAttachment.StoreOp  = ERHIStoreOp::Store;
							// A standard `[0, 1]` cascade compares `LessOrEqual` with near == 0, so its clear
							// is that convention's FAR value: `1.0` (not Reverse-Z's `0.0`).
							DepthAttachment.ClearDepth = 1.0f;

							FRHIRenderingInfo Info{};
							Info.RenderArea      = AtlasExtent;
							Info.DepthAttachment = &DepthAttachment;
							Context.CommandList.BeginRendering(Info);
							Context.CommandList.EndRendering();
						};
					});
			}
		}
	}

	// ── W1B.3: the TAA FRAME PHASE, decided here and only here (`Setup` stage) ──────────────────────
	//
	// The `Setup` stage runs before EVERY `Scene3D` feature, which is the whole reason the Halton advance
	// lives here: `SceneRenderer::PublishViews` bakes `GetTaaJitterPixels()` into the main camera's
	// projection matrix, and `RenderKit.HdrPostProcess` later hands `CurrentTaaContract` (the SAME phase,
	// the SAME matrices) to the chain. Advancing inside the `PostProcess` stage -- which is what this file
	// used to do -- made the geometry render with phase N while the temporal resolve reprojected against
	// phase N+1: a half-pixel mismatch on every pixel of every frame, i.e. a permanently soft image.
	//
	// `bTaaContractValid` is the "this frame really decided a phase" observable the `PostProcess`-stage
	// pass gates on, so a frame where `SetupFrame` bailed out early cannot consume last frame's contract.
	//
	// A MEASUREMENT frame (a `--debug-view` one) is not temporally jittered. The Halton phase moves the
	// sample point by up to half a pixel every frame, and the published jitter is baked into the camera's
	// projection by `SceneRenderer::PublishViews` -- so a value read back from a debug view would depend on
	// WHICH frame the capture landed on, and two runs of the same camera would not be comparable pixel for
	// pixel. UE reaches the same conclusion for a visualization view by leaving `bAllowTemporalJitter`
	// off (`FSceneView`, `Engine/Source/Runtime/Engine/Private/SceneView.cpp`): an instrument does not move
	// its sample point. Nothing consumes a contract on such a frame either, because the `PostProcess`
	// chain is not recorded for it (see `SetupPasses`).
	const bool bMeasurementFrame = IsDebugViewMeasurementFrame();
	if (bHdr && IsTaaEnabled() && !bMeasurementFrame)
	{
		CurrentTaaContract = AdvanceTaaFrame(SwapchainExtent);
		bTaaContractValid  = true;
	}
	else
	{
		bTaaContractValid = false;
		CurrentTaaContract = FTaaFrameContract{};
		if (bMeasurementFrame)
		{
			{
				// Guarded like the getter: another thread may read the published phase.
				const std::lock_guard Lock(ControlMutex);
				TaaJitterPixels     = FVec2{ 0.0f, 0.0f };
				PrevTaaJitterPixels = FVec2{ 0.0f, 0.0f };
			}
			// The first SCENE frame after a measurement run must not blend a history that was last written
			// by a PBR frame which may be many frames (and camera moves) old.
			bTaaNeedsReset = true;
		}
	}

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