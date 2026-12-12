/// @file
/// @brief The project-side 3D render kit (`RenderKit.dll`): the RT names, the service and the one
///        `Setup`-stage feature that turn the pure engine renderer into a game pipeline.
///
/// Why this exists: `Render.dll` is pure mechanism. It has a named persistent render-target registry
/// but no idea what a target means, no built-in mesh, no vertex factory and no clear colour. This
/// plugin supplies all of those for the DEFAULT GAME:
///   - the two RT names every downstream feature shares (`"Scene3DColor"` / `"Scene3DDepth"` ->
///     `"GameCompositeColor"`) -- the literal strings live HERE, once;
///   - `FLocalVertexFactory` (the standard 4-stream / position-only vertex-binding policy);
///   - the three built-in meshes (`Cube` / `Plane` / `Sphere`, ids `0..2`);
///   - the GPU asset mirrors (`ResolveTextureAsset` / `ResolveMeshAsset`), which upload on first use and
///     then drop the CPU payload through `IAssetService::ReleasePayload`;
///   - the per-frame `Setup` stage: consume the asset hub's lifecycle events (`SyncAssetMirrors`), size
///     the named targets from the swapchain, clear 3D colour + depth and default the present source to
///     the pure 3D picture;
///   - the AI / agent EYE: `CaptureFrameToRgba8` / `CaptureFrameToPng`, which read the final presented
///     image back to the CPU and (optionally) encode it as a real PNG on disk.
///
/// A project that wants a different pipeline simply does not install `RenderKit`: `Render.dll` keeps
/// working with whatever named targets that project's own features create.
#pragma once

#include <Asset/IAsset.h>
#include <Math/IMath.h>
// The pure-CPU Cluster-LOD container this kit hands downstream. `NanoMesh.Interfaces` is a HEADER-ONLY
// include path (it names `Math` and the standard library only), so this kit keeps its
// `MahoCore.dll + CRT + KERNEL32.dll` import table even while it speaks `FNanoMeshAsset`.
#include <NanoMesh/INanoMesh.h>
#include <Render/IRender.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The asset-layer static mesh payload `UploadStaticMesh` accepts (forward declared on purpose).
///
/// Naming the type costs nothing, whereas INCLUDING `StandardAssets/StandardAssets.h` here would push the
/// whole payload header into every consumer of the header-only `RenderKit.Interfaces` target -- `SceneRenderer`
/// included, which never touches an asset. A caller that really uploads a mesh includes it itself.
struct FStaticMeshAsset;

/// @brief The PURE 3D colour image every 3D feature draws into (window-sized).
inline constexpr std::string_view KRTScene3DColor = "Scene3DColor";

/// @brief The depth image paired with `KRTScene3DColor`.
inline constexpr std::string_view KRTScene3DDepth = "Scene3DDepth";

/// @brief The 3A HDR intermediate the PHYSICAL pipeline draws into (`R16G16B16A16_SFloat`, LINEAR).
///
/// It exists ONLY while `IsHdrPipelineEnabled()` is true, and it is the reason the 3A pipeline can be
/// switched on without touching the default path: `Scene3DColor` stays the `R8G8B8A8_UNorm` image every
/// pre-existing consumer (`UIFeature`, `CaptureFrameToPng`, the present pass, a test's pixel readback)
/// already samples, and the HDR resolve pass is the ONLY thing that writes it in HDR mode.
///
/// The chain is therefore strictly one-directional and always has been:
///   geometry -> Scene3DColorHdr (linear HDR) -> [sky + exposure + ACES/AgX + sRGB + FXAA] -> Scene3DColor
inline constexpr std::string_view KRTScene3DColorHdr = "Scene3DColorHdr";

/// @brief The 4-cascade sun shadow atlas: a `2 x 2` grid of 1024x1024 `D32_SFloat` tiles in ONE image.
///
/// Same tiling convention as `Atmosphere`'s `AtmosphereShadowAtlasUv` and `GPUDriven`'s
/// `FGPUDrivenViewDesc::ShadowAtlas` (tile = `(c % 2, c / 2)`, `uv = (tile + local) * 0.5`), which is what
/// lets the cascade pass, the terrain, the water and the volumetric fog sample ONE shadow map.
inline constexpr std::string_view KRTScene3DCsmAtlas = "Scene3DCsmAtlas";

/// @brief The HDR scene colour format (`R16G16B16A16_SFloat`: 16-bit float per channel, no clamp).
inline constexpr ERHIFormat KHdrSceneColorFormat = ERHIFormat::R16G16B16A16_SFloat;

/// @brief The CSM atlas format (`D32_SFloat`, the same depth format the Reverse-Z scene target uses).
inline constexpr ERHIFormat KCsmAtlasFormat = ERHIFormat::D32_SFloat;

/// @brief The THIN normal + roughness G-buffer (`R16G16B16A16_SFloat`, LINEAR): `xyz` = world normal,
///        `w` = perceptual roughness (Gap #4 / 4.3).
///
/// Why one 8-byte target instead of a classic 4-target G-buffer: the only thing the engine's hybrid
/// reflection tracer (`SurfaceCache::RecordHybridReflections`) reads besides depth and colour is a
/// per-pixel WORLD NORMAL and a ROUGHNESS. A `R16G16B16A16_SFloat` image is 4-8x cheaper than a full
/// G-buffer and is exactly the "thin" auxiliary UE's Lumen trace consumes when a level has no deferred
/// pass -- which is the shape this engine's forward pipeline has.
///
/// It exists ONLY while `IsHdrPipelineEnabled()` is true (the same rule as `Scene3DColorHdr` and the CSM
/// atlas): the reflection channel is a 3A-pipeline feature, so a default LDR frame must not pay a
/// window-sized allocation for a target nothing reads.
inline constexpr std::string_view KRTScene3DNormalRoughness = "Scene3DNormalRoughness";

/// @brief The thin G-buffer's format (the encoding `SurfaceCache`'s reflection trace decodes).
inline constexpr ERHIFormat KNormalRoughnessFormat = ERHIFormat::R16G16B16A16_SFloat;

/// @brief Side of ONE cascade tile in texels (`2 x 2` tiles make the 2048x2048 atlas).
inline constexpr std::uint32_t KCsmCascadeResolution = 1024;

/// @brief Side of the whole atlas in texels (`KCsmCascadeResolution * 2`).
inline constexpr std::uint32_t KCsmAtlasResolution = KCsmCascadeResolution * 2;

/// @brief How many cascades the atlas holds (`2 x 2`).
inline constexpr std::uint32_t KCsmCascadeCount = 4;

/// @brief The image the GAME UI is composited into: it SAMPLES `KRTScene3DColor` while writing this.
///
/// Two physically distinct targets, in that direction only: no pass ever samples the image it writes,
/// so there is no Vulkan read/write feedback loop anywhere in the chain. When no UI feature runs, the
/// RDG's present source simply stays the raw 3D colour target.
inline constexpr std::string_view KRTGameComposite = "GameCompositeColor";

/// @brief The default window backplate (the deep blue-grey 3D backdrop of a game process).
inline constexpr FRHIClearColor KDefaultSceneClearColor{ 0.08f, 0.10f, 0.14f, 1.0f };

/// @brief Stable identity of the standard vertex factory, for `TypeToken<FLocalVertexFactoryTag>()`.
///
/// An empty tag type is deliberate: it is never instantiated, it only gives `TypeToken<T>()` a name to
/// intern, so `IRenderService::FindVertexFactory` can be asked for this factory without the caller
/// knowing the factory's C++ type (which lives inside `RenderKit.dll`).
struct FLocalVertexFactoryTag {};

/// @brief The number of built-in meshes (`Cube=0`, `Plane=1`, `Sphere=2`); they own ids `0..2`.
inline constexpr std::uint32_t KBuiltinMeshCount = 3;

// ── THE DEBUG-VIEW MEASUREMENT CONTRACT (`--debug-view=<name>`) ───────────────────────────────────
//
// A shader debug view (`EGPUDrivenDebugViewType`: albedo / normal / orm / direct / indirect / shadow /
// emissive / lights) writes the RAW LINEAR channel value into `Scene3DColorHdr` -- see
// `GPUDriven`'s fragment stage, which substitutes the selected channel for the shaded radiance. It is a
// MEASUREMENT of that channel, so the frame carrying it must not be exposed, tone-mapped, graded,
// bloomed, dithered or vignetted: those are the SCENE's look, and applying a look to an instrument is
// exactly how a bare linear `1.0` became `0..3/255` and a shadow mask was read as "the shadows are
// almost black" (Round 6C).
//
// INDUSTRIAL PROVENANCE. UE 5.6 does not tone-map a visualization frame either: `IsPostProcessingEnabled`
// returns false for a whole set of visualization show flags (`ShaderComplexity`, `VisualizeShadingModels`,
// `VisualizeDistanceFieldAO`, `VisualizeVolumetricCloud*`, ...) at
// `Engine/Source/Runtime/Renderer/Private/PostProcess/PostProcessing.cpp` (`IsPostProcessingEnabled`, the
// SM5 branch), and a buffer-visualization view is routed through its own settings instead of the level's
// look (`Engine/Source/Runtime/Engine/Private/SceneView.cpp`,
// `FSceneView::ConfigureBufferVisualizationSettings`, called from the `AllowDebugViewmodes()` gate).
// The decision below is that same decision expressed for THIS kit's resolve: ONE flag picks the transfer
// function for the frame, and the measurement one is display encoding and nothing else.
//
// WHERE IT LIVES. `RenderKit.HdrResolve` (`Private/Shaders/KHdrResolveFragmentBody.glsl`) is the pass
// that turns `Scene3DColorHdr` into the `R8G8B8A8_UNorm` picture, so it is the ONE place that owns the
// transfer function -- both when the `PostProcess` chain is installed (the chain is NOT recorded for a
// measurement frame; this pass is) and when it is absent. The three declarations below are the CPU half
// of that shader, and `Tests/Private/DebugViewExposureTests.cpp` grades them against the compiled kernel
// text so the two halves cannot drift.

/// @brief Which transfer function the HDR resolve applies to one frame.
enum class ERenderKitResolveType : std::uint32_t
{
	/// The authored SCENE look: exposure (`uHdr.CameraUp.w`) -> tone curve -> sRGB -> IGN dither, plus,
	/// when the `PostProcess` chain owns the frame, bloom / grade / film curve / vignette / TAA / FXAA.
	Scene = 0,

	/// A debug-view MEASUREMENT: `clamp(linear)` -> sRGB -> the 8-bit target, nothing else. The exposure
	/// multiplier is `KRenderKitMeasurementExposureScale` BY CONSTRUCTION, so no authored exposure window
	/// (`worldFx.postProcess.minEv100/maxEv100`, auto or locked) can move the number read back.
	Measurement = 1,
};

/// @brief The exposure multiplier a MEASUREMENT frame publishes into `uHdr.CameraUp.w`: exactly `1.0`.
///
/// A multiplier of exactly one is what makes "exposure bypassed" a property of the arithmetic instead of
/// a claim: the value the debug view wrote is the value that reaches the encoder. Scaling a debug value by
/// a large constant would be the R0-forbidden inverse (a tuning knob standing in for the missing bypass).
inline constexpr float KRenderKitMeasurementExposureScale = 1.0f;

/// @brief Selects this frame's transfer function from its debug-view state. The ONE input it may consult.
///
/// @param bDebugView `true` while the frame carries a shader debug view (`IGPUDrivenService::GetDebugView()
///        != EGPUDrivenDebugViewType::None`).
[[nodiscard]] constexpr ERenderKitResolveType SelectRenderKitResolveType(bool bDebugView) noexcept
{
	return bDebugView ? ERenderKitResolveType::Measurement : ERenderKitResolveType::Scene;
}

/// @brief The exposure multiplier `Type` publishes for a frame whose SCENE would use `SceneExposureScale`.
///
/// This is the bypass in one line: a measurement frame answers `1.0` for EVERY window, while a scene frame
/// answers the number the authored look calibrated (`2^ExposureBias`, via `SceneExposureScale`). It takes
/// the scene's value as an argument instead of recomputing it so the two doors -- the `PostProcess`
/// chain's `ExposureCompensation` and this pass's `uHdr.CameraUp.w` -- keep resolving ONE number.
[[nodiscard]] constexpr float ResolveRenderKitExposureScale(ERenderKitResolveType Type,
	float SceneExposureScale) noexcept
{
	return (Type == ERenderKitResolveType::Measurement) ? KRenderKitMeasurementExposureScale
														: SceneExposureScale;
}

/// @brief The MEASUREMENT transfer function, in display-linear: the CPU mirror of the resolve's neutral
///        branch (`clamp(linear, 0, 1)` through the sRGB piecewise curve, and nothing before it).
///
/// The curve is the SAME one `PostProcessLinearToSrgb` (`KPostProcessMathGlsl`) applies -- the code the
/// GPU stage really runs -- so a `1/255`-level agreement between this function and the picture is a real
/// property of the pass and not of a second approximation. A NaN (a channel a shader never wrote) maps to
/// `0`, i.e. "no data", never to a bright pixel.
[[nodiscard]] inline float RenderKitMeasurementDisplayValue(float LinearChannel) noexcept
{
	// `clamp` first: the pass clamps before the curve, so an HDR value above 1.0 reads as "saturated",
	// never as a wrapped / negative number.
	const float Clamped = (LinearChannel != LinearChannel)
		? 0.0f
		: (std::min)(1.0f, (std::max)(0.0f, LinearChannel));
	// `PostProcessLinearToSrgb`: `12.92 * x` below 0.0031308, the `1.055 * x^(1/2.4) - 0.055` above it.
	return (Clamped <= 0.0031308f) ? (Clamped * 12.92f)
								   : (1.055f * std::pow(Clamped, 1.0f / 2.4f) - 0.055f);
}

/// @brief `RenderKitMeasurementDisplayValue` quantised to the `R8G8B8A8_UNorm` attachment the resolve
///        writes: the byte a caller reads back through `--capture-out`, `IRHI::ReadbackTexture` or a PNG.
///
/// An UNorm attachment converts a written float with round-to-nearest (`round(clamp(x, 0, 1) * 255)`),
/// which is the `1/255` the acceptance tolerance is expressed in.
[[nodiscard]] inline std::uint8_t RenderKitMeasurementDisplayByte(float LinearChannel) noexcept
{
	const float Encoded = (std::min)(1.0f, (std::max)(0.0f, RenderKitMeasurementDisplayValue(LinearChannel)));
	return static_cast<std::uint8_t>(static_cast<std::uint32_t>(Encoded * 255.0f + 0.5f));
}

/// @brief The project-side render-kit service (implemented by the anonymous `RenderKit.dll` plugin).
class IRenderKitService
{
public:
	virtual ~IRenderKitService() = default;

	// ── Lifetime ──────────────────────────────────────────────────────────────────────────

	/// @brief Registers the standard vertex factory, uploads the built-in meshes and registers the
	///        `Setup`-stage feature. Call AFTER `IRenderService::Initialize`.
	/// @return `false` when the renderer / RHI is absent or a GPU object could not be created.
	virtual bool Initialize() = 0;

	/// @brief Unregisters the feature / factory and destroys every GPU mirror. Call BEFORE
	///        `IRenderService::Shutdown` (the feature data must be gone while the renderer is alive).
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── Vertex policy / built-in geometry ─────────────────────────────────────────────────

	/// @brief The standard factory this kit registered (`nullptr` before `Initialize`).
	[[nodiscard]] virtual const IVertexFactory* GetLocalVertexFactory() const noexcept = 0;

	/// @brief The `MeshId` of a built-in mesh (`0..2`), or `KInvalidMeshId` out of range.
	[[nodiscard]] virtual std::uint32_t GetBuiltinMeshId(std::uint32_t BuiltinMeshIndex) const noexcept = 0;

	// ── GPU asset mirrors (the DOWNSTREAM half of the asset chain) ────────────────────────

	/// @brief The GPU mirror of a texture asset, uploading it on first use.
	/// @return The cached / freshly created texture, or an INVALID handle when the asset is not `Ready`.
	[[nodiscard]] virtual FRHITextureHandle ResolveTextureAsset(FAssetHandle Handle) = 0;

	/// @brief The GPU mirror of a static-mesh asset, uploading it on first use.
	/// @return A `MeshId` past the built-ins, or `KInvalidMeshId` when the asset is not `Ready`.
	[[nodiscard]] virtual std::uint32_t ResolveMeshAsset(FAssetHandle Handle) = 0;

	/// @brief Returns the pure-CPU NanoMesh Cluster-LOD asset built for `MeshId`
	///        (built-ins 0=Cube / 1=Plane / 2=Sphere and every resolved `FStaticMeshAsset`),
	///        or `nullptr` when `NanoMesh.dll` is not installed or `MeshId` is unknown.
	///
	/// The asset is the SAME geometry the GPU mesh mirror draws -- positions / normals / uv0 plus the
	/// `Tangent` stream the generators / the importer produced -- cooked into a multi-level cluster DAG.
	/// It is built ONCE per `MeshId` (at upload time, while the CPU streams still exist) and cached, so a
	/// downstream `IGPUDrivenService::RegisterNanoMesh` is a pure pointer copy.
	///
	/// Ownership: the kit owns the storage; the returned `shared_ptr` keeps it alive even across a hot
	/// reload of the recording feature, and the entry is dropped by `ReleaseAssetMirror` / `Shutdown`.
	[[nodiscard]] virtual std::shared_ptr<const FNanoMeshAsset> GetMeshNanoAsset(
		std::uint32_t MeshId) const noexcept = 0;

	/// @brief Destroys the GPU texture mirror of `Handle` and forgets both cache entries.
	virtual void ReleaseAssetMirror(FAssetHandle Handle) = 0;

	/// @brief Number of cached asset mirrors (textures + meshes); a regression observable.
	[[nodiscard]] virtual std::size_t GetMirroredAssetCount() const noexcept = 0;

	/// @brief Consumes the asset hub's lifecycle events and makes the GPU mirrors follow them.
	///
	/// This kit is the hardware SPOKE of the Hub-and-Spoke asset design: it owns the GPU copies, so it
	/// is the ONLY place that can free them. The hub pushes nothing (zero `Delegate`); this method reads
	/// its ring through a cursor this kit owns, so a second consumer (audio, a future material cache)
	/// reading the same ring never steals an event from this one.
	///
	///   - `Unloading` -> the slot is already gone: its RHI texture is destroyed and both cache entries
	///     (texture + mesh) are erased, so a stale mirror can never outlive the payload that named it;
	///   - `Reloaded`  -> the payload was swapped on a STABLE handle: the old GPU object is destroyed and
	///     the new bytes are uploaded immediately when they are resident (a rebuild, not a silent drop);
	///   - `Loaded` / `Failed` are not mirror-affecting and are ignored.
	///
	/// `SetupPasses` calls this at the start of every frame, so the normal application never calls it.
	/// Calling it explicitly is supported (and is how a test proves the automatic path).
	/// @return The number of events that actually changed a mirror (`Unloading` + `Reloaded`).
	virtual std::size_t SyncAssetMirrors() = 0;

	// ── The 2-RT pipeline ────────────────────────────────────────────────────────────────

	/// @brief The window / swapchain size of the last frame (the size of every kit target).
	[[nodiscard]] virtual FRHIExtent2D GetRenderExtent() const noexcept = 0;

	[[nodiscard]] virtual ERHIFormat GetSceneColorFormat() const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat GetSceneDepthFormat() const noexcept = 0;

	/// @brief This ring slot's PURE 3D colour image (`"Scene3DColor"`).
	[[nodiscard]] virtual FRHITextureHandle GetScene3DColorTexture(std::size_t Slot) const noexcept = 0;

	/// @brief This ring slot's `"GameCompositeColor"` (3D picture + game UI), or `{}` when absent.
	[[nodiscard]] virtual FRHITextureHandle GetGameCompositeTexture(std::size_t Slot) const noexcept = 0;

	/// @brief Sets the window backplate colour (the `"Scene3DColor"` clear).
	virtual void SetSceneClearColor(FRHIClearColor Color) noexcept = 0;
	[[nodiscard]] virtual FRHIClearColor GetSceneClearColor() const noexcept = 0;

	/// @brief The name of the target the 3D features must draw into this frame (`"Scene3DColor"`).
	[[nodiscard]] virtual std::string_view GetActive3DColorTargetName() const noexcept = 0;
	/// @brief The name of the depth target paired with `GetActive3DColorTargetName`.
	[[nodiscard]] virtual std::string_view GetActive3DDepthTargetName() const noexcept = 0;

	// ── The AI / agent EYE: frame capture ────────────────────────────────────────────────

	/// @brief Reads the frame's FINAL presented image back as tightly packed RGBA8.
	///
	/// "Final" is resolved by the same rule the present pass uses: `"GameCompositeColor"` when the UI
	/// feature composited this slot, otherwise `"Scene3DColor"` (a process with no UI installed still
	/// captures the 3D picture instead of failing). The readback itself is
	/// `IRHI::ReadbackTexture(..., ERHITextureState::TransferSrc)`, which is the layout the present pass
	/// leaves the source image in, so a capture never perturbs the frame's own state tracking.
	///
	/// @param Slot      Ring slot the frame was rendered into (usually the last completed one).
	/// @param OutWidth  Receives the captured width in pixels.
	/// @param OutHeight Receives the captured height in pixels.
	/// @param OutRgba8  Replaced with `OutWidth * OutHeight * 4` bytes of RGBA8.
	/// @return `false` when no target is live for that slot, or the device readback fails.
	/// @note BLOCKING one-shot: it waits the device idle, so call it at a frame boundary.
	virtual bool CaptureFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) = 0;

	/// @brief Captures a slot and writes it to disk as a REAL PNG.
	///
	/// The bytes come from `CaptureFrameToRgba8` and the encoder is
	/// `IStandardAssetCodecs::EncodePngBytes` (`stb_image_write`), so the file is directly viewable by a
	/// human AND consumable by a multimodal model -- that is the entire reason this API exists.
	///
	/// @param Slot       Ring slot the frame was rendered into.
	/// @param OutputPath Destination: a VFS path (`"/Saved/Captures/frame.png"`, written through
	///                   `IVirtualFileSystem::WriteFile`) or a PHYSICAL path (`"<output-dir>/frame.png"` or a
	///                   relative one, in which case the parent directory is created). The distinction is
	///                   the leading `'/'`, exactly like `IAssetService`'s own path rule.
	/// @return `false` when the capture, the encode or the write fails (including: no `StandardAssets`
	///         installed, or no writable VFS mount for a virtual path).
	virtual bool CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath) = 0;

	// ── Stage 3 / 3A: the HDR pipeline switch + the two extra targets it owns (APPENDED) ─────────
	//
	// Appended at the very END of the interface on purpose: inserting a virtual anywhere above would shift
	// the vtable slot of every method declared after it, and every already-built `RenderKit` consumer would
	// dispatch into the wrong body.
	//
	// THE COMPATIBILITY CONTRACT: with the switch left at its default (`false`) NOTHING in this plugin
	// changes -- `Scene3DColor` keeps its format, no extra target is created, and
	// `IRenderService::GetFeatureCount()` stays exactly what it was, because the HDR resolve feature is
	// registered ONLY while the switch is on and unregistered again when it goes off. That is what keeps
	// `MahoAgentHost --headless --frames=20` (which asserts `features == 4`) green.

	/// @brief Turns the 3A HDR pipeline on / off.
	///
	/// On: creates `"Scene3DColorHdr"` + `"Scene3DCsmAtlas"` on the next frame and registers the HDR resolve
	///     feature (`PostProcess` stage), which draws the physical sky for the `depth == 0` pixels and
	///     tone-maps the HDR image back into `"Scene3DColor"`.
	/// Off: unregisters that feature and destroys both targets, so the pipeline is byte-for-byte the default
	///     2-RT one again.
	/// @note Frame thread (it registers a feature and creates GPU objects). Idempotent.
	virtual void SetHdrPipelineEnabled(bool bEnabled) = 0;

	/// @brief Whether the 3A HDR pipeline is enabled (the switch's own value, never "is it active this frame").
	[[nodiscard]] virtual bool IsHdrPipelineEnabled() const noexcept = 0;

	/// @brief The target the 3D features must draw into while HDR is enabled (`"Scene3DColorHdr"`).
	/// @note Returns `"Scene3DColor"` when HDR is disabled, so a caller can bind `GetHdrColorTargetName()`
	///       unconditionally and get the right answer in both modes.
	[[nodiscard]] virtual std::string_view GetHdrColorTargetName() const noexcept = 0;

	/// @brief The 4-cascade sun shadow atlas name (`"Scene3DCsmAtlas"`).
	[[nodiscard]] virtual std::string_view GetCsmAtlasTargetName() const noexcept = 0;

	/// @brief `true` when the LAST recorded HDR frame went through the engine's `PostProcess` chain.
	///
	/// W0.7: the HDR pipeline prefers `Maho::GetPostProcess()`'s full multi-pass chain (5-level Karis
	/// Bloom + 64-bin AutoExposure + ToneMap writing luma-in-alpha + full FXAA 3.11) and only falls back
	/// to the plugin's own single-pass HDR resolve when that service is not installed. This accessor is
	/// how a test proves WHICH of the two ran, instead of inferring it from the pixels.
	/// @note Frame thread. `false` while HDR is disabled and in a process without `PostProcess.dll`.
	[[nodiscard]] virtual bool IsHdrUsingPostProcessChain() const noexcept = 0;

	/// @brief This FRAME RING slot's CSM atlas texture (the whole `"Scene3DCsmAtlas"` image).
	///
	/// `Slot` is the frame ring slot, exactly like `GetScene3DColorTexture` -- NOT a cascade index. The
	/// returned handle is the WHOLE `2048 x 2048` atlas: one cascade rasterises into one quadrant of it via
	/// `FGPUDrivenViewDesc`'s sub-viewport fields, and a receiver picks its quadrant from its own view
	/// distance (`tile = (c % 2, c / 2)`, the convention the material shader and `Atmosphere` share).
	[[nodiscard]] virtual FRHITextureHandle GetCsmAtlasTexture(std::size_t Slot) const noexcept = 0;

	/// @brief Uploads one tightly packed RGBA8 block into a NEW sampled texture and returns its handle.
	///
	/// The public form of the internal mirror path: a caller that decoded a PNG / an importer that produced
	/// an ORM buffer can hand the bytes straight in and receive a `FRHITextureHandle` it may assign to an
	/// `FMeshRenderComponent::NormalTexture` or an `IGPUDrivenMaterialRegistry` material.
	/// @return `{}` on a zero extent, a byte count that disagrees with `Width * Height * 4`, or a device
	///         failure. Ownership: the KIT owns the texture's lifetime from here on. Hand it back with
	///         `DestroyTexture` as soon as nothing samples it any more, and `Shutdown` destroys any survivor
	///         (see the note on `DestroyTexture` at the very end of this interface). The `VkImage` behind the
	///         handle is still the DEVICE's, so it must never be destroyed through `IRHI` directly while the
	///         kit is live -- that is what turns a released texture into a reclaimed-on-shutdown leak report.
	[[nodiscard]] virtual FRHITextureHandle CreateTextureFromRgba8(std::string_view DebugName,
		std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8) = 0;

	/// @brief Uploads one parsed `.glb` mesh into the renderer's geometry pool AND cooks its Cluster-LOD asset.
	///
	/// This is the direct-upload door the importer needs: the streams the asset carries become the GPU mesh
	/// (with the tangent / UV0 / normal fallbacks the four-stream contract requires) and the SAME streams are
	/// cooked into an `FNanoMeshAsset`, so a downstream `IGPUDrivenService::RegisterNanoMesh` is a pointer
	/// copy instead of a second cook.
	/// @return A `MeshId` past the built-ins, or `KInvalidMeshId` when the asset is empty / the upload fails.
	[[nodiscard]] virtual std::uint32_t UploadStaticMesh(const FStaticMeshAsset& Mesh,
		std::string_view DebugName) = 0;

	// ── Whole-Mesh upload + the CPU geometry door (APPENDED) ────────────────────────────────────────
	//
	// Appended at the very END of the interface for the same reason the 3A block above is: inserting a
	// virtual anywhere higher would shift the vtable slot of every method declared after it, and an
	// already-built consumer would dispatch into the wrong body.

	/// @brief Uploads one parsed mesh and chooses whether to COOK its Cluster-LOD asset.
	///
	/// `UploadStaticMesh` above is the historical door and keeps cooking the asset
	/// (`bBuildNanoMesh == true`), which is what the default 48-cube demo, every unit test and every
	/// small scene rely on.
	///
	/// A LARGE converted level passes `false`: the CPU NanoMesh split is the single most expensive part
	/// of a level load (a `Demonstration`-sized factory is ~750 sub-meshes and ~1.3M clusters, i.e.
	/// ~85 s of serial CPU work), and such a level does not WANT cluster instances at all -- `GPUDriven`
	/// draws it faster and smaller as ONE range + ONE instance per object (its Whole-Mesh path, which
	/// `SceneRenderer` drives from `GetMeshCpuGeometry`). Skipping the cook is therefore the difference
	/// between "a minute and a half of loading, half of it silently truncated away" and "a few seconds
	/// with every object on screen".
	///
	/// Either way the mesh's CPU geometry is retained for `GetMeshCpuGeometry`, because the Whole-Mesh
	/// path is built from exactly those streams and a caller must be able to draw the REAL mesh even when
	/// no Cluster-LOD asset exists for it.
	/// @return A `MeshId` past the built-ins, or `KInvalidMeshId` when the asset is empty / the upload fails.
	[[nodiscard]] virtual std::uint32_t UploadStaticMeshRaw(const FStaticMeshAsset& Mesh,
		std::string_view DebugName, bool bBuildNanoMesh = true) = 0;

	/// @brief The CPU geometry of `MeshId` (`nullptr` for an unknown id or a released mirror).
	///
	/// Returned as a SHARED pointer so a caller may hold it across frames without racing the mirror's
	/// lifetime: releasing the asset drops the kit's reference, and the geometry dies only when the last
	/// holder lets go of it.
	///
	/// The streams are the RESOLVED ones -- a stream the uploaded asset omitted is the very same
	/// generated fallback the GPU upload used -- so an `IGPUDrivenService::RegisterMesh` descriptor built
	/// from them can never be rejected for a stream-length mismatch, and the Whole-Mesh path draws
	/// bit-identical geometry to the Cluster-LOD path.
	[[nodiscard]] virtual std::shared_ptr<const FStaticMeshAsset> GetMeshCpuGeometry(
		std::uint32_t MeshId) const noexcept = 0;

	// ── W1B.3: the temporal anti-aliasing switch + the frame contract it publishes (APPENDED) ──────
	//
	// Appended at the very END of the interface for the same reason every block above is: inserting a
	// virtual higher would shift the vtable slot of every method declared after it.
	//
	// THE COMPATIBILITY CONTRACT: with `SetTaaEnabled` never called (the default `false`) nothing changes.
	// `Scene3DColor` keeps its format, the feature count stays 4, the HDR resolve records exactly the same
	// `FPostProcessFrameDesc` it did before (no depth, no matrices, `AntiAliasingType` unchanged) and
	// `MahoAgentHost --headless --frames=20` therefore produces the same pixels it always did.

	/// @brief Turns temporal anti-aliasing on / off (only meaningful while the 3A HDR pipeline is on).
	///
	/// ON:  the kit starts publishing the per-frame TAA contract (`DepthTexture` = `"Scene3DDepth"`,
	///      `CurrInvViewProj`, `PrevViewProj`, the Halton(2, 3) jitter of this and the previous frame) and
	///      switches the engine `PostProcess` chain's `AntiAliasingType` to `Taa` (which turns FXAA off, so
	///      the image is not anti-aliased twice). The history is dropped on the first frame after the
	///      switch, which is what keeps a mid-session enable from ghosting the pre-TAA image.
	/// OFF: the mode returns to `Fxaa` and the kit stops publishing the TAA fields.
	/// @note Frame thread (it edits the post-process params and creates no GPU object). Idempotent.
	virtual void SetTaaEnabled(bool bEnabled) = 0;

	/// @brief Whether temporal anti-aliasing is enabled (the switch's value, not "did it run last frame").
	[[nodiscard]] virtual bool IsTaaEnabled() const noexcept = 0;

	/// @brief `true` when the LAST HDR frame really ran the TAA resolve inside the `PostProcess` chain.
	///
	/// The observable a test uses instead of inferring it from the pixels: `false` while the switch is
	/// off, while the HDR pipeline is off, while `PostProcess.dll` is absent, and on a frame whose depth
	/// target was not yet available.
	[[nodiscard]] virtual bool IsHdrUsingTaa() const noexcept = 0;

	/// @brief This frame's sub-pixel jitter in PIXELS (`PostProcessHaltonJitter(FrameIndex, 8, W, H)`).
	///
	/// A host that renders 3D geometry itself applies it with
	/// `PostProcessApplyProjectionJitter(Projection, Jitter, Width, Height)`; the kit publishes it so the
	/// renderer's projection and the `PostProcess` chain can never disagree about the phase.
	[[nodiscard]] virtual FVec2 GetTaaJitterPixels() const noexcept = 0;

	/// @brief The PREVIOUS frame's jitter in pixels (the history's own phase -- see the TAA contract).
	[[nodiscard]] virtual FVec2 GetPrevTaaJitterPixels() const noexcept = 0;

	/// @brief The monotonic frame index the jitter is derived from (`GetTaaJitterPixels` is a pure
	///        function of it, so a replay can reproduce the exact phase sequence).
	[[nodiscard]] virtual std::uint64_t GetTaaFrameIndex() const noexcept = 0;

	// ── Gap5: the release door for `CreateTextureFromRgba8` (APPENDED) ─────────────────────────────
	//
	// Appended at the very END of the interface for the same reason every block above is: inserting a
	// virtual higher would shift the vtable slot of every method declared after it, and every already
	// built `RenderKit` consumer would dispatch into the wrong body.
	//
	// THE COMPATIBILITY CONTRACT: every existing caller keeps working unchanged. `CreateTextureFromRgba8`
	// still returns a live `FRHITextureHandle` on exactly the same path, and a caller that never asks the
	// question "who frees it" is answered by `Shutdown`, which now destroys whatever was not handed back.
	//
	// THE HOLE THESE TWO CLOSE: the handle `CreateTextureFromRgba8` produces is NOT an asset mirror, so
	// `ReleaseAssetMirror` never knew about it and no feature owned it. `ProjectImporter` uploads a whole
	// converted level's textures through that door (582 of them on the factory scene) and had no way to
	// return them, so `IRHI::ShutdownDevice` reclaimed every single one as a leaked handle. The kit is the
	// only object that can fix that, because it is the only object that knows which handles it created:
	// so it TRACKS them (a registry keyed by the handle value), destroys them on `Shutdown` as a backstop,
	// and offers this explicit door for a caller that wants to free them at the right moment -- i.e. right
	// after the world they belong to is released, while the device is unquestionably still alive.

	/// @brief Destroys one texture `CreateTextureFromRgba8` created and forgets it. Idempotent.
	///
	/// The legal call sites are the ones where the DEVICE is still alive and no submitted frame samples the
	/// texture any more (a released world, a reloaded level, the end of a benchmark). `ProjectImporter`'s
	/// `ReleaseWorld` is the reference caller: it walks the handles its own import created and hands each one
	/// back here, which is what makes an `ImportWorld` / `ReleaseWorld` cycle leak-free in a long-lived host.
	///
	/// A handle this kit does not own (an asset mirror, a render target, `{}`, a stale / recycled value) is
	/// IGNORED rather than destroyed: the kit can only speak for textures it created, and guessing would let
	/// one subsystem free another's GPU object. Without a live RHI the handle is forgotten only -- the device
	/// teardown has already reclaimed the `VkImage`, and calling into a dead `IRHI` would be a crash.
	/// @note Frame thread (it destroys a GPU object). Never a double free: the registry entry is the token.
	virtual void DestroyTexture(FRHITextureHandle Texture) = 0;

	/// @brief How many `CreateTextureFromRgba8` textures the kit still owns (`0` == clean).
	///
	/// This is the regression observable for the hole above: a host asserts it after the importer released
	/// its world (must be `0`, i.e. every texture came back through `DestroyTexture`) and again after
	/// `Shutdown` (must be `0`, i.e. the backstop had nothing left to reclaim). It counts ONLY the externally
	/// created textures -- the asset mirrors keep their own `GetMirroredAssetCount` -- so a non-zero value
	/// names this leak and nothing else.
	[[nodiscard]] virtual std::size_t GetOwnedExternalTextureCount() const noexcept = 0;

	// ── Gap #1 / 1.2: the SEMANTIC upload door (APPENDED) ─────────────────────────────────────────
	//
	// `CreateTextureFromRgba8` above is the historical door and it keeps its exact behaviour: `UNorm` (so the
	// fragment stage decodes the sRGB bytes itself) and ONE mip level. Both of those are wrong for an imported
	// level, and neither can be expressed through that signature:
	//
	//   * HARDWARE sRGB. Uploading an authored sRGB albedo map as `R8G8B8A8_SRGB` makes the SAMPLER return
	//     LINEAR rgb -- 8-bit precision preserved through the whole curve, correct hardware filtering and
	//     correct mip blending. Uploading the same bytes as `UNorm` forces the shader to `pow(rgb, 2.2)`,
	//     which decodes AFTER filtering (so a mip blend happens in the wrong space) and, when a caller ALSO
	//     marks the texture sRGB, decodes twice.
	//   * A REAL MIP CHAIN. A single-level texture makes a wall ten metres away sample one texel of a 1024
	//     map: the brick pattern shimmers, a grille aliases into moire, a highlight crawls. The chain is a
	//     `IRHI::GenerateTextureMipmaps` call away -- it was simply never asked for.
	//
	// Both are SEMANTIC switches, not tuning knobs, so they are explicit parameters rather than a flags word:
	// a caller that gets them wrong produces a visibly wrong frame, and the call site should read like the
	// decision it is. The returned handle belongs to the kit exactly like the one the old door returns
	// (`DestroyTexture` hands it back, `Shutdown` reclaims a survivor).

	/// @brief Uploads one tightly packed RGBA8 block with explicit sRGB and mip-chain semantics.
	///
	/// @param bSrgb          `true` -> `R8G8B8A8_SRGB` (hardware decode), `false` -> `R8G8B8A8_UNorm`.
	///                       A NORMAL map, an ORM / roughness / metallic mask and any other DATA map must
	///                       pass `false`: decoding a normal map's XY destroys the sign of its perturbation.
	/// @param bGenerateMips  `true` -> build the complete chain (`floor(log2(max(W, H))) + 1` levels) via
	///                       `IRHI::GenerateTextureMipmaps`, which needs `TransferSrc` and therefore adds that
	///                       usage bit only when a chain is really requested.
	/// @return `{}` on a zero extent, a byte count that disagrees with `Width * Height * 4`, or a device
	///         failure. Ownership follows `CreateTextureFromRgba8` (kit-owned; hand back with `DestroyTexture`).
	[[nodiscard]] virtual FRHITextureHandle CreateTextureFromRgba8Ex(std::string_view DebugName,
		std::uint32_t Width, std::uint32_t Height, std::span<const std::byte> Rgba8, bool bSrgb,
		bool bGenerateMips = true) = 0;

	// ── Gap #4 / 4.3: the THIN normal + roughness G-buffer (APPENDED) ─────────────────────────
	//
	// Appended at the very END of the interface for the same reason every block above is: inserting a
	// virtual higher would shift the vtable slot of every method declared after it.
	//
	// THE COMPATIBILITY CONTRACT: with the HDR pipeline off, the target is never created and both
	// accessors answer `{}` / `"Scene3DNormalRoughness"` -- a caller that binds unconditionally gets an
	// invalid handle and skips, exactly like the CSM atlas' own "not created yet" answer.

	/// @brief The thin world-normal + roughness image name (`"Scene3DNormalRoughness"`).
	[[nodiscard]] virtual std::string_view GetNormalRoughnessTargetName() const noexcept = 0;

	/// @brief This ring slot's thin G-buffer (`{}` while the HDR pipeline -- its only owner -- is off).
	///
	/// The image is created / resized with the swapchain in the SAME `Setup` pass that sizes
	/// `"Scene3DColorHdr"`, destroyed when the HDR pipeline is disabled, and destroyed again on `Shutdown`;
	/// so its lifetime is the kit's, never a caller's, and a caller only ever SAMPLES it (or writes it
	/// through the frame graph's `ImportRenderTarget`).
	[[nodiscard]] virtual FRHITextureHandle GetNormalRoughnessTexture(std::size_t Slot) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the render kit (`nullptr` when `RenderKit` is not installed).
[[nodiscard]] inline IRenderKitService* GetRenderKit() noexcept
{
	return GetService<IRenderKitService>();
}

} // namespace Maho