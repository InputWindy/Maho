/// @file
/// @brief 《几猫》(JimaoGame) render-pipeline ABI: the stable, pure-value contract between the
///        `JimaoRender.dll` render plugin and the game layers above it (`JimaoWorld` in S3.2,
///        `Jimao3A.exe` in S3.3, and `JimaoRenderTest.exe` in S3.1).
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **Pure values only.** Every struct is trivially constructible / copyable data plus
///     `std::vector` / `std::string` for the batched arrays; no GPU handle is exposed, no `vulkan.h`,
///     no third-party type. A caller can build a whole frame scene on any thread and hand it over.
///   - **Zero app assumption.** The header never mentions an entity, a level, a camera component or a
///     game mode: it speaks about meshes, material presets, particles and HUD primitives, and the game
///     layer decides what those mean.
///   - **Zero `DefaultGame` dependency.** `FPCGMeshData` / `FPCGImage2D` / `FPCGGroundDetailPair` are
///     the engine's own PCG value types (`Plugins/GameEngine/PCG`), never a project type, so
///     `JimaoRender.dll` stays completely decoupled from `Projects/DefaultGame/`.
///   - **Every category enum and every category field is called `Type`**, never `Kind`.
///   - **Frozen `std::uint8_t` ordinals** for the two enums: an S3.3 script binding packs the ordinal
///     into a number, so reordering a value is an ABI break.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <PCGGeom/IPCGGeom.h>
#include <PCGTex2D/IPCGTex2D.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ── Render-target names (the named persistent targets the plugin owns / resizes every frame) ─────

/// @brief `R16G16B16A16_SFloat` scene colour: every 3D and VFX pass accumulates HDR here.
inline constexpr const char* KJimaoRTHdrColor = "JimaoHdrColor";

/// @brief `D32_SFloat` main depth, `DepthStencilAttachment | Sampled` (SSAO / soft particles read it).
inline constexpr const char* KJimaoRTDepth = "JimaoDepth";

/// @brief `D32_SFloat` sun shadow map (2048x2048 by default, `DepthStencilAttachment | Sampled`).
inline constexpr const char* KJimaoRTShadow = "JimaoShadowMap";

/// @brief `R8G8B8A8_UNorm` final LDR image: the RDG present source AND the readback/capture target.
///
/// Created with `ColorAttachment | Sampled | TransferSrc`, so `IRHI::ReadbackTexture` can grab a real
/// PNG-able frame at any ring slot without perturbing the graph.
inline constexpr const char* KJimaoRTLdrOut = "JimaoLdrOut";

/// @brief How many interior boxes one frame may declare (ship holds, factories, the relay core room).
inline constexpr std::size_t KJimaoMaxInteriorBoxes = 4;

/// @brief How many skin matrices one frame may push through the per-slot SSBO.
inline constexpr std::size_t KJimaoMaxSkinMatrices = 1024;

/// @brief How many particle records one frame may push through the per-slot SSBO.
inline constexpr std::size_t KJimaoMaxParticles = 8192;

/// @brief How many HUD instances (expanded primitives / glyph quads) one frame may push.
inline constexpr std::size_t KJimaoMaxHudInstances = 8192;

/// @brief What a particle billboard/beam/decal represents (drives blending + shading in one shader).
///
/// The ordinal is a frozen script ABI value.
enum class EJimaoParticleType : std::uint8_t
{
	/// @brief Lit smoke puff: premultiplied alpha, receives the frame's sun + ambient.
	SmokeLit = 0,
	/// @brief Emissive fire: premultiplied alpha, `ColorHdr` is the emission (tone-mapped later).
	FireEmissive = 1,
	/// @brief Additive spark / flare / tracer head.
	AdditiveSpark = 2,
	/// @brief Velocity-stretched tracer beam along `AxisOrNormal`.
	TracerBeam = 3,
	/// @brief Surface decal (bullet hole): `AxisOrNormal` is the surface normal, depth-biased.
	Decal = 4,
};

/// @brief One particle / decal record: a single 64-byte value, batched into the particle SSBO.
///
/// The layout is deliberate: `Pos + Size` and `AxisOrNormal + RollRad` are vec4-sized so a C++
/// `memcpy` of the array is already std430-compatible (see `FJimaoParticleGpu`).
struct FJimaoParticle
{
	/// @brief World-space centre.
	FVec3               Pos{};
	/// @brief Billboard half-extent in metres (a decal uses it as its radius).
	float               Size          = 0.1f;
	/// @brief Billboard up axis for smoke/spark, the beam axis for a tracer, the surface normal for a decal.
	FVec3               AxisOrNormal{ 0.0f, 1.0f, 0.0f };
	/// @brief Screen-space roll of the billboard, in radians.
	float               RollRad       = 0.0f;
	/// @brief HDR tint / emission; alpha is the coverage for the smoke and fire types.
	FVec4               ColorHdr{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief Flipbook cell index in `[0, 8)` for the 4x2 smoke / FX atlas.
	float               AtlasFrame    = 0.0f;
	/// @brief Which visual family this record belongs to.
	EJimaoParticleType  Type          = EJimaoParticleType::SmokeLit;
	/// @brief Normalized life in `[0, 1]` (0 = just born, 1 = about to die).
	float               Age01         = 0.0f;
	/// @brief Per-type extra: beam length for a tracer, soft-fade distance for smoke, heat for fire.
	float               Extra         = 0.0f;
};

static_assert(sizeof(EJimaoParticleType) == 1, "EJimaoParticleType is a frozen std::uint8_t ordinal");

/// @brief One 2D HUD primitive (screen-space, zero external font dependency).
///
/// The ordinal is a frozen script ABI value.
enum class EJimaoHudPrimitiveType : std::uint8_t
{
	/// @brief `RectOrEndpoints = {X, Y, Width, Height}` filled with `Color`.
	FilledRect = 0,
	/// @brief `RectOrEndpoints = {X0, Y0, X1, Y1}` stroked with `Thickness`.
	Line = 1,
	/// @brief `RingArc`: centre `(X, Y)`, radius `Z`; swept from `StartAngleRad` to `EndAngleRad`.
	RingArc = 2,
	/// @brief `Text`: `(X, Y, Scale, LetterSpacing)`; the plugin rasterizes the 5x7 vector font itself.
	Text = 3,
};

/// @brief One HUD primitive. `Text` is expanded into one quad per glyph by the plugin.
struct FJimaoHudPrimitive
{
	EJimaoHudPrimitiveType Type = EJimaoHudPrimitiveType::FilledRect;

	/// @brief Rect (`xywh`), line endpoints (`x0y0x1y1`), arc (`cx, cy, radius, 0`), text (`x, y, scale, tracking`).
	FVec4                  RectOrEndpoints{ 0.0f, 0.0f, 0.0f, 0.0f };
	/// @brief Linear RGBA tint (alpha is the coverage).
	FVec4                  Color{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief Stroke width in pixels (line / arc).
	float                  Thickness     = 1.0f;
	/// @brief Arc start angle in radians (0 = +X, growing clockwise on screen).
	float                  StartAngleRad = 0.0f;
	/// @brief Arc end angle in radians.
	float                  EndAngleRad   = 6.2831853f;
	/// @brief Uniform scale for `Text` (1.0 = the 5x7 font's native 7 px cell height).
	float                  Scale         = 1.0f;
	/// @brief The `Text` payload (ASCII; lowercase is folded to uppercase by the 5x7 font).
	std::string            Text;
};

/// @brief One static / dynamic PBR mesh instance.
struct FJimaoDrawItem
{
	std::uint32_t MeshId       = 0;
	std::uint32_t MaterialId   = 0;
	FMat4         Model{};
	FVec4         ColorTint{ 1.0f, 1.0f, 1.0f, 1.0f };
	bool          bCastShadow  = true;
	bool          bAlphaBlend  = false;
};

/// @brief One skinned (enemy soldier) instance; its matrices live in the frame's `SkinMatrices` array.
struct FJimaoSkinnedDrawItem
{
	std::uint32_t MeshId           = 0;
	std::uint32_t MaterialId       = 0;
	FMat4         Model{};
	FVec4         ColorTint{ 1.0f, 1.0f, 1.0f, 1.0f };
	/// @brief First index into `FJimaoFrameScene::SkinMatrices`.
	std::uint32_t BoneMatrixOffset = 0;
	/// @brief How many matrices this instance reads (one per vertex-influence bone slot).
	std::uint32_t BoneCount        = 0;
	bool          bCastShadow      = true;
};

/// @brief Everything one frame needs: the camera, the weather, the geometry and the HUD.
///
/// The struct is a pure value. `JimaoWorld` (S3.2) fills one per tick and calls `SubmitFrameScene`;
/// the plugin keeps the LAST submitted copy and renders it, so a submission never races a frame.
struct FJimaoFrameScene
{
	// ── Camera ─────────────────────────────────────────────────────────────────────────────
	FMat4 ViewMatrix{};
	FVec3 CameraPos{ 0.0f, 1.7f, 0.0f };
	FVec3 CameraForward{ 0.0f, 0.0f, 1.0f };
	FVec3 CameraRight{ 1.0f, 0.0f, 0.0f };
	FVec3 CameraUp{ 0.0f, 1.0f, 0.0f };
	float FovYRadians = 0.9424778f; // 54 degrees
	float NearZ       = 0.08f;
	float FarZ        = 900.0f;

	// ── Environment / effects ──────────────────────────────────────────────────────────────
	float TimeSeconds     = 0.0f;
	float RainLevel       = 0.65f;
	float Wetness         = 1.0f;
	float LightningFlash  = 0.0f;
	/// @brief Unit vector TOWARDS the sun: 《几猫》 05:42 low dawn sun through the cloud gap.
	FVec3 SunDir{ -0.68f, 0.145f, -0.718f };
	/// @brief Linear sun radiance (warm fire-lit dawn).
	FVec3 SunColor{ 1.0f, 0.66f, 0.36f };

	float Exposure             = 1.0f;
	float DamageVignette       = 0.0f;
	float LowHealth            = 0.0f;
	float AdsFactor            = 0.0f;
	float MuzzleFlashIntensity = 0.0f;
	FVec3 MuzzleWorldPos{};
	float ScreenFade           = 0.0f;

	/// @brief Up to four interior volumes: the sky ambient is compressed and the rain is culled inside.
	std::array<FVec3, KJimaoMaxInteriorBoxes> InteriorBoxMin{};
	std::array<FVec3, KJimaoMaxInteriorBoxes> InteriorBoxMax{};
	std::uint32_t                            InteriorBoxCount = 0;

	// ── Geometry ───────────────────────────────────────────────────────────────────────────
	std::vector<FJimaoDrawItem>        DrawItems;
	std::vector<FJimaoSkinnedDrawItem> SkinnedDrawItems;
	/// @brief The whole frame's skin matrices, uploaded to Set 0 `binding = 12`.
	std::vector<FMat4>                 SkinMatrices;

	// ── First-person view model (PAC-9 + tactical gloves) ──────────────────────────────────
	std::vector<FJimaoDrawItem> ViewModelItems;
	bool                        bShowHolosight = false;
	FMat4                       HolosightModel{};
	bool                        bShowMuzzleFlash = false;
	FMat4                       MuzzleFlashModel{};
	float                       MuzzleFlashSeed  = 0.0f;

	// ── Particles / tracers / decals ───────────────────────────────────────────────────────
	std::vector<FJimaoParticle> Particles;

	// ── 2D vector HUD ──────────────────────────────────────────────────────────────────────
	std::vector<FJimaoHudPrimitive> HudPrimitives;
};

/// @brief The 《几猫》 render plugin service (implemented by `JimaoRender.dll`).
///
/// Threading contract: `Initialize` / `Shutdown` / `UploadPCGMesh` / `Register*` / `SubmitFrameScene`
/// are frame-thread calls (they create GPU objects or publish a frame). The pure queries are safe from
/// any thread.
class IJimaoRenderService
{
public:
	virtual ~IJimaoRenderService() = default;

	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Creates the plugin's pipelines, per-slot uniform/storage buffers and fallback textures.
	///
	/// @param ShadowMapSize  Square edge of `JimaoShadowMap` (clamped into `[512, 4096]`, default 2048).
	/// @param MaterialBakeRes Square edge `PCGMaterial` bakes its procedural sets at (clamped 128..2048).
	/// @return `false` when `IRHI` / `IRenderService` / `IPCGMaterialService` are absent or not
	///         initialized, or when a shader / pipeline failed. Nothing is left half-initialized.
	/// @note With the renderer present but NOT yet initialized this fails on purpose: the PSO cache and
	///       the RDG belong to the renderer, so the renderer (and `PCGMaterial`) must be up first.
	virtual bool Initialize(std::uint32_t ShadowMapSize = 2048, std::uint32_t MaterialBakeRes = 512) = 0;

	/// @brief Releases every GPU object this plugin owns. Idempotent, safe after a failed Initialize.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	// ── Geometry / materials ──────────────────────────────────────────────────────────────

	/// @brief Uploads one `FPCGMeshData` as a multi-stream GPU mesh and returns its `MeshId`.
	///
	/// Streams: Position (loc 0) / Normal (loc 1) / UV0 (loc 2) / Tangent (loc 3) / Color (loc 5), plus
	/// BoneIndices (loc 6) / BoneWeights (loc 7) when the mesh carries skinning. A missing colour stream
	/// is filled with opaque white, a missing tangent is generated from the UV gradient, and a mesh
	/// WITHOUT skinning still gets a neutral bone stream (index 0, weight 1) — so every geometry this
	/// plugin uploads satisfies the SAME seven-attribute vertex contract, and one pipeline serves both
	/// the static and the skinned draws (a push-constant flag selects the skinning path).
	/// @return The render service's dense `MeshId`, or `KInvalidMeshId` on failure.
	virtual std::uint32_t UploadPCGMesh(const FPCGMeshData& Mesh, std::string_view DebugName) = 0;

	/// @brief Destroys every GPU buffer of `MeshId` (`IRenderService::DestroyMeshGeometry`).
	virtual bool DestroyPCGMesh(std::uint32_t MeshId) = 0;

	/// @brief Registers (and bakes) one `PCGMaterial` named preset as a drawable material.
	///
	/// The preset's baked `Albedo` (sRGB-gamma-encoded RGB + linear alpha) / `Orm` / `Normal` triple is
	/// remembered together with the preset's physical parameters, and the material gets a dense
	/// `MaterialId`. The bake happens IMMEDIATELY while the plugin is outside the frame loop
	/// (`IPCGMaterialService::BakePresetImmediate`, which takes ring slot 0 for one submission) and is
	/// otherwise QUEUED through `RequestBakePreset` so `PCGMaterial`'s own `Setup` feature bakes it
	/// inside the frame graph — the plugin never steals ring slot 0 from a running frame.
	/// @return `MaterialId` (>0), or 0 when the preset name is unknown / the bake failed.
	virtual std::uint32_t RegisterMaterialPreset(std::string_view PCGPresetName, float UvScaleX = 1.0f,
		float UvScaleY = 1.0f, bool bTriplanar = false, bool bInterior = false) = 0;

	/// @brief Registers an untextured emissive material (harbour beacon, relay core, enemy energy eye).
	virtual std::uint32_t RegisterEmissiveMaterial(const FVec3& EmissiveRgb, float Intensity) = 0;

	/// @brief Registers a sign / decal material backed by one CPU procedural image
	///        (`PCGTex2D::GenerateSignTexture` and friends); uploaded once, sampled with aniso.
	virtual std::uint32_t RegisterSignMaterial(const FPCGImage2D& Image, float Roughness = 0.65f,
		bool bDoubleSided = false) = 0;

	/// @brief Bakes every registered-but-not-yet-baked material ONCE, outside the frame loop.
	///
	/// This is the supported way to guarantee every `RegisterMaterialPreset` returned a live texture
	/// triple before frame 1 when the caller registered materials while a frame loop was already
	/// running. `false` when a bake failed (the offending material then samples the neutral fallback).
	virtual bool PrebakeRegisteredMaterials() = 0;

	// ── Frame submission ──────────────────────────────────────────────────────────────────

	/// @brief Publishes the frame scene the next `BuildFrame` renders (a pure value copy).
	virtual void SubmitFrameScene(const FJimaoFrameScene& Scene) = 0;

	/// @brief Uploads the harbour ground water/mark/detail textures (`PCGTex2D` ground generators).
	virtual bool ConfigureGroundTextures(const FPCGImage2D& Mask, const FPCGImage2D& Marks,
		const FPCGGroundDetailPair& DetailPair) = 0;

	// ── Verification ──────────────────────────────────────────────────────────────────────

	/// @brief Reads back the final LDR image of ring slot `Slot` as tightly packed RGBA8 rows.
	///
	/// This is the AI / agent "eye" for this pipeline: it proves the frame is neither black nor a flat
	/// colour and lets a test dump a PPM/PNG for human inspection. The call blocks (the RHI waits the
	/// device), so call it at a frame boundary — never from inside a pass.
	/// @param Slot One of `IRenderService::GetFramesInFlight()` ring slots.
	virtual bool CaptureLdrFrameToRgba8(std::size_t Slot, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) = 0;

	/// @brief How many distinct `Jimao.*` passes the last built frame recorded (diagnostics).
	[[nodiscard]] virtual std::size_t GetLastFramePassCount() const noexcept = 0;

	/// @brief How many materials / meshes / HUD instances the last frame referenced (diagnostics).
	[[nodiscard]] virtual std::size_t GetMaterialCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetMeshCount() const noexcept = 0;
	[[nodiscard]] virtual std::size_t GetLastHudInstanceCount() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the 《几猫》 render service (`nullptr` when not installed).
[[nodiscard]] inline IJimaoRenderService* GetJimaoRender() noexcept
{
	return GetService<IJimaoRenderService>();
}

static_assert(!std::is_polymorphic_v<FJimaoFrameScene>,
	"FJimaoFrameScene must stay a vtable-free value: a caller memcpys its POD header and moves its "
	"vectors, so no virtual function may ever appear in this ABI");
static_assert(std::is_trivially_copyable_v<FJimaoDrawItem>
		&& std::is_trivially_copyable_v<FJimaoSkinnedDrawItem>,
	"Draw items are POD values copied into the per-frame upload buffer");

} // namespace Maho