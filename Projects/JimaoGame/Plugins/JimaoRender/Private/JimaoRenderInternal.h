/// @file
/// @brief Private GPU ABI of `JimaoRender.dll`: the exact std140 / std430 / push-constant layouts the
///        GLSL in `JimaoRenderShaders.h` declares, plus the small value types the plugin passes around.
///
/// Why this header exists: the shader sources are string literals, so nothing in the compiler checks
/// that a C++ struct matches a `layout(std140)` block. Making the layout an EXPLICIT, documented value
/// type with `static_assert`ed sizes (and a comment per field, in declaration order) is the only thing
/// that keeps a silently-misaligned uniform from producing a wrong image with zero validation errors.
///
/// Set 0 fixed layout (never violated, `IRHI.h` §KMax*Bindings):
///   UniformBuffer   binding  0..3   -> 0 = scene block (one per ring slot)
///   SampledTexture  binding  4..11  -> 8 slots, pipeline-specific meaning (albedo/orm/normal/...)
///   StorageBuffer   binding 12..15  -> 12 = skin matrices, 13 = materials, 14 = particles, 15 = HUD
///   StorageImage    binding 16..19  -> 16 = the procedural sky IBL bake target
///   Push constants                 -> <= 128 B (Mobile 1.1 guaranteed floor)
#pragma once

#include <JimaoRender/IJimaoRender.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace Maho::JimaoRender
{

// ── Set 0 binding arithmetic (the four fixed groups of `IRHI.h`) ─────────────────────────────
inline constexpr std::uint32_t KSceneUniformBinding = 0;
inline constexpr std::uint32_t KSkinMatrixBinding   = KStorageBufferBindingBase + 0; // 12
inline constexpr std::uint32_t KMaterialBinding     = KStorageBufferBindingBase + 1; // 13
inline constexpr std::uint32_t KParticleBinding     = KStorageBufferBindingBase + 2; // 14
inline constexpr std::uint32_t KHudBinding          = KStorageBufferBindingBase + 3; // 15
inline constexpr std::uint32_t KEnvStorageBinding   = KStorageImageBindingBase + 0;   // 16

/// @brief The four Set 0 storage buffers every 3D pipeline declares (so one layout serves them all).
inline constexpr std::uint32_t KSceneStorageBufferCount = 4;

/// @brief Per-draw push constants: `mat4 + vec4 + uvec4` == 96 B (inside the 128 B Mobile floor).
inline constexpr std::uint32_t KScenePushConstantBytes = 96;

/// @brief Per-batch push constants of the particle / HUD pipelines (`uvec4`).
inline constexpr std::uint32_t KBatchPushConstantBytes = 16;

/// @brief Post-processing push constants (`vec4 + vec4`).
inline constexpr std::uint32_t KPostPushConstantBytes = 32;

/// @brief Cubed-margin safety on every per-slot dynamic buffer.
inline constexpr std::uint32_t KMaxSkinMatrixSlots = static_cast<std::uint32_t>(KJimaoMaxSkinMatrices);
inline constexpr std::uint32_t KMaxParticleSlots   = static_cast<std::uint32_t>(KJimaoMaxParticles);
inline constexpr std::uint32_t KMaxHudSlots        = static_cast<std::uint32_t>(KJimaoMaxHudInstances);
inline constexpr std::uint32_t KMaxMaterialSlots   = 256;

// ── Set 0 `binding = 0`: the per-ring-slot scene block ────────────────────────────────────────

/// @brief Everything a shader needs that is constant for the whole frame (512 + 32 = 544 B).
///
/// Field order is the GLSL block order, verbatim. Every member is a `vec4` or a `mat4`, so std140
/// needs no padding decisions at all — which is exactly why no scalar ever appears here.
struct FSceneUniform
{
	/// @brief `Projection * View` of the main camera.
	FMat4 ViewProj;
	/// @brief The view matrix alone (the sky / sea passes rebuild view directions from it).
	FMat4 View;
	/// @brief World -> sun shadow clip (`LightViewProj`), sampled by the PCSS march.
	FMat4 ShadowMatrix;

	/// @brief `xyz` = camera world position, `w` = 1.
	FVec4 CameraPos;
	/// @brief `xyz` = unit forward, `w` = `tan(fovY / 2)`.
	FVec4 CameraForward;
	/// @brief `xyz` = unit right, `w` = aspect ratio (`width / height`).
	FVec4 CameraRight;
	/// @brief `xyz` = unit up, `w` = near Z.
	FVec4 CameraUp;

	/// @brief `xyz` = unit vector TOWARDS the sun, `w` = far Z.
	FVec4 SunDir;
	/// @brief `rgb` = linear sun radiance, `w` = lightning flash `[0, 2]`.
	FVec4 SunColor;
	/// @brief `x` = time seconds, `y` = rain level, `z` = wetness, `w` = muzzle flash intensity.
	FVec4 Weather;
	/// @brief `xy` = render extent in pixels, `zw` = `1 / extent`.
	FVec4 ScreenParams;

	/// @brief `x` = shadow texel size (uv), `y` = shadow depth range in metres, `z` = map size, `w` = strength.
	FVec4 ShadowParams;
	/// @brief `x` = exposure, `y` = damage vignette, `z` = low health, `w` = screen fade.
	FVec4 PostParams;
	/// @brief `xyz` = muzzle world position, `w` = muzzle flash seed.
	FVec4 MuzzlePos;
	/// @brief `x` = interior box count, `y` = ADS factor, `z` = frame number, `w` = sea level.
	FVec4 MiscParams;

	/// @brief Ground water mask rect: `xy` = world origin, `z` = `1 / worldSize`, `w` = water level.
	FVec4 GroundParams;
	/// @brief Road-marking rect: `xy` = world origin, `zw` = `1 / (worldW, worldH)`.
	FVec4 MarkParams;

	/// @brief Up to four interior volumes (min corner, `w` unused).
	std::array<FVec4, KJimaoMaxInteriorBoxes> InteriorMin;
	/// @brief Up to four interior volumes (max corner, `w` unused).
	std::array<FVec4, KJimaoMaxInteriorBoxes> InteriorMax;
};

inline constexpr std::uint32_t KSceneUniformBytes = 544;
static_assert(sizeof(FSceneUniform) == KSceneUniformBytes,
	"FSceneUniform must stay exactly 544 B: mat4 x3 + vec4 x14 + vec4[4] x2, std140-friendly");
static_assert(std::is_trivially_copyable_v<FSceneUniform>, "the scene block is a raw memcpy upload");

// ── Set 0 `binding = 13`: one material (std430, 64 B stride) ─────────────────────────────────

/// @brief Per-material `src = 0`. Flags live in `Params1.w` (see `FMaterialFlags`).
struct FMaterialGpu
{
	/// @brief Linear base colour tint, `a` = opacity.
	FVec4 BaseColor;
	/// @brief `rgb` = linear emission, `a` = intensity (0 = a plain lit surface).
	FVec4 Emissive;
	/// @brief `x` = roughness scale, `y` = metalness scale, `z` = normal scale, `w` = UV scale X.
	FVec4 Params0;
	/// @brief `x` = UV scale Y, `y` = wet darkening, `z` = wet roughness multiplier, `w` = flags.
	FVec4 Params1;
};

inline constexpr std::uint32_t KMaterialBytes = 64;
static_assert(sizeof(FMaterialGpu) == KMaterialBytes, "FMaterialGpu is a 64 B std430 element");

/// @brief `FMaterialGpu::Params1.w` bit field (a float carrying a bit pattern is NOT used — the value
///        is a plain integer stored as `float`, so the shader compares against exact small integers).
namespace FMaterialFlags
{
inline constexpr float Triplanar  = 1.0f;
inline constexpr float Interior   = 2.0f;
inline constexpr float DoubleSide = 4.0f;
inline constexpr float Untextured = 8.0f;  ///< emissive-only / no albedo triple bound
inline constexpr float Sign       = 16.0f; ///< a sign / decal plate: alpha-cut, no IBL specular
inline constexpr float Water      = 32.0f; ///< the wet ground apron
}

// ── Set 0 `binding = 14`: one particle (std430, 64 B stride) ─────────────────────────────────

/// @brief The GPU mirror of `FJimaoParticle` (vec4-quantized so a `memcpy` is std430-legal).
struct FParticleGpu
{
	/// @brief `xyz` = world centre, `w` = size in metres.
	FVec4 PosSize;
	/// @brief `xyz` = up axis / beam axis / surface normal, `w` = roll (radians).
	FVec4 AxisRoll;
	/// @brief HDR tint, `a` = coverage.
	FVec4 ColorHdr;
	/// @brief `x` = atlas frame, `y` = `EJimaoParticleType` ordinal, `z` = age01, `w` = extra.
	FVec4 Params;
};

inline constexpr std::uint32_t KParticleBytes = 64;
static_assert(sizeof(FParticleGpu) == KParticleBytes, "FParticleGpu is a 64 B std430 element");

// ── Set 0 `binding = 15`: one expanded HUD instance (std430, 80 B stride) ────────────────────

/// @brief One drawable HUD quad: a rect, a line, an arc or one 5x7 glyph cell.
struct FHudInstanceGpu
{
	/// @brief The quad in pixels: `xy` = top-left, `zw` = extent.
	FVec4 Rect;
	/// @brief Linear RGBA tint.
	FVec4 Color;
	/// @brief `x` = thickness, `y` = start angle, `z` = end angle, `w` = scale.
	FVec4 Params0;
	/// @brief `x` = `EJimaoHudPrimitiveType` ordinal, `y` = local half extent X, `z` = local half extent Y, `w` = 0.
	FVec4 Params1;
	/// @brief `xy` = glyph UV origin, `zw` = glyph UV extent (the 5x7 font atlas).
	FVec4 Params2;
};

inline constexpr std::uint32_t KHudInstanceBytes = 80;
static_assert(sizeof(FHudInstanceGpu) == KHudInstanceBytes, "FHudInstanceGpu is an 80 B std430 element");

// ── Push constants ───────────────────────────────────────────────────────────────────────────

/// @brief The scene-draw push block (`mat4 + vec4 + uvec4`, 96 B, inside the 128 B Mobile floor).
struct FScenePushConstants
{
	FMat4         Model;
	FVec4         Tint;
	/// @brief `x` = material index, `y` = skin-matrix offset, `z` = flags, `w` = extra scalar.
	std::uint32_t ObjectParams[4] = { 0, 0, 0, 0 };
};

inline constexpr std::uint32_t KScenePushBytes = 96;
static_assert(sizeof(FScenePushConstants) == KScenePushBytes,
	"FScenePushConstants must stay exactly 96 B (Mobile guarantees only 128)");

/// @brief The batch-draw push block (`uvec4`, 16 B): particle range / HUD range + type filter.
struct FBatchPushConstants
{
	std::uint32_t Params[4] = { 0, 0, 0, 0 };
};
static_assert(sizeof(FBatchPushConstants) == 16, "FBatchPushConstants is one uvec4");

/// @brief The post-processing push block (`vec4 x2`, 32 B).
struct FPostPushConstants
{
	FVec4 Params0;
	FVec4 Params1;
};
static_assert(sizeof(FPostPushConstants) == KPostPushConstantBytes, "FPostPushConstants is 32 B");

/// @brief Object-flag bits of `FScenePushConstants::ObjectParams[2]`.
namespace FObjectFlags
{
inline constexpr std::uint32_t Skinned   = 1u << 0; ///< the vertex stage reads the skin SSBO
inline constexpr std::uint32_t ViewModel = 1u << 1; ///< first-person: skip world fog / add droplets
inline constexpr std::uint32_t Unlit     = 1u << 2; ///< pure emission (picket lights, relay core)
}

// ── Named-target / pipeline registry the module owns ────────────────────────────────────────

/// @brief Every graphics pipeline the plugin creates (a closed list, resolved once at Initialize).
enum class EPipelineType : std::uint8_t
{
	Shadow = 0,
	ShadowVertex,
	Opaque,
	Ground,
	Sky,
	Sea,
	VfxAlpha,
	VfxAdditive,
	VfxDecal,
	ViewModel,
	Holosight,
	MuzzleFlash,
	Hud,
	SsaoVolume,
	BloomDown,
	BloomUp,
	ToneMap,
	Fxaa,
	Count,
};

/// @brief One uploaded mesh: the renderer's id plus whether it carries a real skinning stream.
struct FMeshEntry
{
	std::uint32_t MeshId    = 0;
	bool          bSkinned  = false;
};

/// @brief One registered material: the baked texture triple plus its physical parameters.
struct FMaterialEntry
{
	FRHITextureHandle Albedo{};
	FRHITextureHandle Orm{};
	FRHITextureHandle Normal{};
	FMaterialGpu      Gpu{};
	/// @brief `PCGMaterial` preset name when this material came from a preset (empty otherwise).
	std::string       PresetName;
	bool              bBakeResolved = true;
};

} // namespace Maho::JimaoRender