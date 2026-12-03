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

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <vector>

namespace Maho
{

/// @brief The PURE 3D colour image every 3D feature draws into (window-sized).
inline constexpr std::string_view KRTScene3DColor = "Scene3DColor";

/// @brief The depth image paired with `KRTScene3DColor`.
inline constexpr std::string_view KRTScene3DDepth = "Scene3DDepth";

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
	///                   `IVirtualFileSystem::WriteFile`) or a PHYSICAL path (`"C:/.../frame.png"` or a
	///                   relative one, in which case the parent directory is created). The distinction is
	///                   the leading `'/'`, exactly like `IAssetService`'s own path rule.
	/// @return `false` when the capture, the encode or the write fails (including: no `StandardAssets`
	///         installed, or no writable VFS mount for a virtual path).
	virtual bool CaptureFrameToPng(std::size_t Slot, std::string_view OutputPath) = 0;
};

/// @brief Anonymous cross-DLL lookup of the render kit (`nullptr` when `RenderKit` is not installed).
[[nodiscard]] inline IRenderKitService* GetRenderKit() noexcept
{
	return GetService<IRenderKitService>();
}

} // namespace Maho