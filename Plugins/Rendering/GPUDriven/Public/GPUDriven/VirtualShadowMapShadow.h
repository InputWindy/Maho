/// @file
/// @brief The virtual-shadow-map channel `GPUDriven` CONSUMES: one publication (`SetVirtualShadowMap`) plus
///        one global A/B switch, and the `GD_VIRTUAL_SHADOW_MAP` fragment variant that arms from them.
///
/// Why this is a SEPARATE header instead of more fields on `FGPUDrivenViewDesc`: the channel is produced by
/// an INDEPENDENT plugin (`VirtualShadowMap.dll`) that a host may simply never install. The whole handoff is
/// therefore a value the producer publishes and the consumer copies — it is not part of the view contract, and
/// a process without the producer keeps the shipped 4-cascade CSM PCF bit for bit.
///
/// The Set 0 slot table this channel obeys (the Wave 0 rule, never a hand-written literal):
///   | group                  | binding        | what                                        |
///   |------------------------|----------------|---------------------------------------------|
///   | `UniformBuffer`        | 0..3           | +1 slot: the VSM block (projections + tuning) |
///   | `CombinedImageSampler` | 4..11          | +1 slot: the physical page pool             |
///   | `StorageBuffer`        | 12..19         | +1 slot: `19` = the virtual page table      |
///   | `StorageImage`         | 20..23         | untouched                                   |
///
/// The page table is pinned at `binding = 19` because that is where the mechanism's own consumer snippet
/// (`Maho::KVsmSamplingGlsl`, shipped by `VirtualShadowMap.Interfaces`) declares it. The projection records
/// ride the UNIFORM group instead of another SSBO on purpose: `16` / `17` / `18` belong to the froxel light
/// grid and the SurfaceCache GI channel, and a variant that displaced either of them would make the two
/// channels mutually exclusive for no reason. A 41 x 176 B `std140` array is 7 216 B, comfortably inside the
/// 16 KiB a Vulkan implementation is required to offer.
#pragma once

#include <RHI/IRHI.h>

#include <Math/IMath.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The capacity contract (identical on the CPU, the GLSL and the producer's own table)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Projection records one VSM frame may carry.
///
/// The mechanism's own ceiling for the SHIPPED project pipeline: 17 directional clipmap levels
/// (`KVsmClipmapLevelCount`) plus EIGHT local lights' worth of faces (a point light contributes six, a spot
/// one), i.e. `17 + 8 * 6 == 65`. The budget is what `MeshFeature` configures (`FVsmConfig::MaxLocalLights
/// == 8`, the eight nearest casting lamps of an imported level), so a record this table could not hold would
/// mean the eighth lamp's shadows were published into a truncated array -- a light that silently keeps the
/// analytic fallback while the log says it projects.
inline constexpr std::uint32_t KGPUDrivenVsmMaxProjections = 65u;

/// @brief Local-light shadow slots a shading pass may look up (the `KGDMaxLocalLights` loop bound).
inline constexpr std::uint32_t KGPUDrivenVsmMaxLocalLights = 96u;

/// @brief `uvec4` words the per-light projection lookup occupies in the VSM block (96 / 4).
inline constexpr std::uint32_t KGPUDrivenVsmLocalShadowWords = KGPUDrivenVsmMaxLocalLights / 4u;

// `KGPUDrivenVsmProjectionBytes` -- the record's byte count -- is declared BELOW, after the record itself,
// because its value is `sizeof(FGPUDrivenVsmProjectionGpu)`. The ONE authority for the layout is
// `GPUDriven`'s `Shaders/Blocks/VsmBlock.block`, whose generated `KVsmStructBytes_Projections` /
// `KVsmStride_Projections` are `static_assert`ed against this record in `GPUDrivenInternal.h`.

/// @brief The value the per-light lookup stores for "this light does not cast a virtual shadow".
inline constexpr std::uint32_t KGPUDrivenVsmNoProjection = 0u;

/// @brief One light/view projection record, byte-identical to the mechanism's `FVsmLightProjectionGpu`.
///
/// It is a MIRROR rather than an alias so this header stays self-contained: `GPUDriven` names no type from
/// `VirtualShadowMap.Interfaces` in its public ABI, and `GPUDrivenInternal.h` `static_assert`s the two
/// layouts against each other, which turns a drift into a compile error instead of a wrong shadow.
struct alignas(16) FGPUDrivenVsmProjectionGpu
{
	/// @brief World -> shadow uv (`xy` in `[0, 1]`, `z` = Reverse-Z depth).
	float WorldToShadowUv[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief Shadow view -> clip (the footprint arithmetic).
	float ShadowViewToClip[16] = { 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 0.0f, 1.0f,
		0.0f, 0.0f, 0.0f, 0.0f, 1.0f };

	/// @brief `x` = the page-table base entry, `y` = mip, `z` = level texels, `w` = the flag bits.
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };

	/// @brief `x` = resolution LOD bias, `y` = global LOD bias, `z` = clipmap level / min mip,
	///        `w` = the light's `SourceRadius` in metres for a local light, `0` for a clipmap record.
	///
	/// `w` is UE's `FLightShaderParameters::SourceRadius` (`PointLightComponent.h:39-44`): the angular size
	/// of the lamp, `ConeSin = SourceRadius / DistToLight` (`VirtualShadowMapProjectionSpot.ush:305`), which
	/// is the input of UE's per-ray ray-distance clamp (`:384`, `:278-287`) that ends a local shadow ray at
	/// `DistToLight * 0.75 * saturate(1.5 / (cos + cot(0.03) * sin))`.
	float Params[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Clipmap: `xyz` = the clipmap origin, `w` = the near level radius.
	///        Local:   `xyz` = the light position,    `w` = the light radius.
	float LightParams[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief Bytes of ONE projection record (`mat4 + mat4 + uvec4 + vec4 + vec4`, `std140` clean).
///
/// It is `sizeof` of the record ABOVE rather than a hand-typed `176`, so the number cannot be a third
/// spelling of the layout: the `.block` that the fragment variant splices owns the offsets, and
/// `GPUDrivenInternal.h` pins BOTH `sizeof(FGPUDrivenVsmProjectionGpu)` and this constant against the
/// generated `KVsmStructBytes_Projections` / `KVsmStride_Projections`. This header deliberately includes no
/// build-generated header (it is a PUBLIC ABI header of the plugin and must stay self-contained), which is
/// why the derivation is `sizeof` here and the cross-check lives on the private side.
inline constexpr std::uint32_t KGPUDrivenVsmProjectionBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenVsmProjectionGpu));

static_assert(alignof(FGPUDrivenVsmProjectionGpu) == 16,
	"a projection record must be 16-byte aligned or the std140 array stride would disagree with sizeof");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, ShadowViewToClip) == 64,
	"the second matrix row must sit at byte 64 or the shader reads the wrong field");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, Meta) == 128,
	"the Meta row must sit at byte 128 or the shader reads the wrong field");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, Params) == 144,
	"the Params row must sit at byte 144 or the shader reads the wrong field");
static_assert(offsetof(FGPUDrivenVsmProjectionGpu, LightParams) == 160,
	"the LightParams row must sit at byte 160 or the shader reads the wrong field");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// What the producer publishes
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything one VSM frame hands to the draw pass (the whole channel in ONE plain value).
///
/// `bEnabled` is the producer's own switch; the service ALSO owns a global A/B switch
/// (`SetVirtualShadowMapEnabled`), and the fragment variant is armed only when BOTH say yes AND every handle
/// below is valid. That two-key rule is what makes "the producer withdrew" and "a regression turned the
/// channel off" two different, separately debuggable states.
struct FGPUDrivenVirtualShadowMapDesc
{
	/// @brief The virtual page table SSBO (`uint32` per entry per mip), bound at `binding = 19`.
	///
	/// Producer: `IVirtualShadowMapService::GetPageTableBuffer()`.
	FRHIBufferHandle PageTableBuffer{};

	/// @brief The physical page pool (`R32_UInt`, `floatBitsToUint(ReverseZ)`), sampled by the fragment stage.
	///
	/// Producer: `IVirtualShadowMapService::GetPhysicalPoolTexture()`.
	FRHITextureHandle PhysicalPool{};

	/// @brief The light direction TOWARD the sun (unit, world) — the SMRT cone's axis for the sun term.
	FVec3 SunDirectionTowardLight{ 0.0f, 1.0f, 0.0f };

	/// @brief `tan(fovY / 2)` of the primary view — the normal-bias scale.
	///
	/// UE's `VirtualShadowMapGetNormalBiasLength` (`VirtualShadowMapProjectionCommon.ush:140-145`) offsets the
	/// shaded point by `max(0.02, NormalBias * DistanceToCamera / cot(halfFov))` along its normal, i.e. by
	/// `NormalBias * Distance * tan(halfFov)`: the bias follows the pixel's own world footprint, which is what
	/// keeps a distant receiver's acne proportional to its projection instead of being a fixed centimetre
	/// that is either nothing at grazing distances or a shadow-detaching step at close ones.
	///
	/// Publisher: the live camera (`FRenderCamera::FovYRadians`). A `<= 0` value is not usable and
	/// `IsUsable()` says so rather than quietly disabling the bias.
	float TanHalfFieldOfViewY = 0.0f;

	/// @brief `x` = `SMRTRayLengthScale` (directional ray length per unit of view depth), `y` = cones per
	///        pixel, `z` = steps per cone, `w` = the normalized Reverse-Z bias.
	///
	/// `x` is **not** a world-space length. UE's directional SMRT derives its ray length from the receiver's
	/// own view depth, every frame, per pixel:
	/// `RayLength = VirtualShadowMap.SMRTRayLengthScale * DistanceFromViewOrigin`
	/// (`Engine/Shaders/Private/VirtualShadowMaps/VirtualShadowMapProjectionDirectional.ush:224-229`, with
	/// `DistanceFromViewOrigin = length(ViewPosition)` at `:186-187`), where the scale is
	/// `r.Shadow.Virtual.SMRT.RayLengthScaleDirectional`, default `1.5f`
	/// (`Engine/Source/Runtime/Renderer/Private/VirtualShadowMaps/VirtualShadowMapArray.cpp:499-506`).
	///
	/// The default here is UE's `1.5f`, and producer-side it is `FVsmConfig::SmrtRayLengthScale`. A `0` scale
	/// is honoured verbatim (a `0`-length ray, i.e. no occlusion found) -- it is never replaced by a constant,
	/// which is exactly what `IsUsable()` below encodes.
	FVec4 RayTuning{ 1.5f, 4.0f, 8.0f, 1.0e-4f };

	/// @brief `x` = the `+/-` depth-history slope clamp, `y` = world size of ONE pixel at 1 m distance
	///        (`2 * tan(fovY / 2) / viewportHeight`), `z` = 1 when SMRT is enabled, `w` = 1 when the local
	///        lights' shadow factors are enabled.
	FVec4 RayTuning2{ 1.0f, 1.0e-3f, 1.0f, 1.0f };

	/// @brief The directional clipmap's projection records, in the order the mechanism published them.
	std::array<FGPUDrivenVsmProjectionGpu, KGPUDrivenVsmMaxProjections> Projections{};

	/// @brief `LocalShadowProjection[LightIndex]` = the projection record's index + 1, or 0 for "no shadow".
	///
	/// The draw pass's local-light loop walks `uLights[0 .. LiveLights)`, which is the SAME order the producer
	/// passed to `IGPUDrivenService::SetSceneLights`; this array is the index the loop needs, pre-resolved by
	/// the producer so the fragment stage never searches a table.
	std::array<std::uint32_t, KGPUDrivenVsmMaxLocalLights> LocalShadowProjection{};

	/// @brief Live projection records (`0` = the producer published nothing usable).
	std::uint32_t ProjectionCount = 0u;

	/// @brief How many of the FIRST records are the directional clipmap's levels (S2's `17`).
	std::uint32_t ClipmapLevelCount = 0u;

	/// @brief Local lights in `LocalShadowProjection` that really resolve to a record (`0` = sun only).
	std::uint32_t LocalShadowLightCount = 0u;

	/// @brief The clipmap's first level radius in metres (the `log2` level ladder's base).
	///
	/// Producer: `IVirtualShadowMapService::GetNearLevelRadius()`.
	float NearLevelRadius = 0.0f;

	/// @brief The producer's switch (the service still needs its own A/B switch on top).
	bool bEnabled = false;

	/// @brief The pool's texel edge (the RDG import descriptor needs it; the pool is square).
	///
	/// Producer: `IVirtualShadowMapService::GetPhysicalPoolDimTexels()`.
	std::uint32_t PoolDimTexels = 0u;

	/// @brief `true` when every handle / count / tuning this channel needs is present and sane.
	[[nodiscard]] bool IsUsable() const noexcept
	{
		return bEnabled && PageTableBuffer.IsValid() && PhysicalPool.IsValid() && ProjectionCount > 0u
			&& ProjectionCount <= KGPUDrivenVsmMaxProjections && ClipmapLevelCount > 0u
			&& ClipmapLevelCount <= ProjectionCount && NearLevelRadius > 0.0f
			// `X` is the ray-length SCALE, so `0` is a legal, meaningful value (a zero-length ray). Rejecting it
			// would silently re-introduce a floor the mechanism does not have -- UE's cvar is not clamped
			// (`VirtualShadowMapArray.cpp:499-506`) and the shader multiplies it straight through
			// (`VirtualShadowMapProjectionDirectional.ush:229`). What is NOT usable is a negative or non-finite
			// scale, which this test rejects.
			&& RayTuning.X >= 0.0f && RayTuning.Y >= 1.0f && RayTuning.Z >= 1.0f
			&& RayTuning2.Y > 0.0f && PoolDimTexels > 0u
			// The normal bias is a REQUIRED input, not a tuning knob: without it UE's acne rule cannot run
			// and the alternative would be a fixed offset nobody can justify.
			&& TanHalfFieldOfViewY > 0.0f && SunDirectionTowardLight.LengthSq() > 0.0f;
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVirtualShadowMapDesc>,
	"the VSM descriptor crosses the DLL boundary by value: it must stay a POD");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// What the consumer reports back
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The VSM channel's observable state (`IGPUDrivenService::GetVirtualShadowMapStats`).
///
/// `bActive` is the answer to "did the SHADER VARIANT really record this frame": it is true only when the
/// producer's descriptor is usable, the global switch is on and the draw pass selected the
/// `GD_VIRTUAL_SHADOW_MAP` pipeline. `bSwitch` stays the caller's raw value, so "off" and "asked for but not
/// active" are different, debuggable states.
struct FGPUDrivenVirtualShadowMapStats
{
	bool          bSwitch             = false; ///< `SetVirtualShadowMapEnabled`'s value.
	bool          bActive             = false; ///< The `GD_VIRTUAL_SHADOW_MAP` variant recorded this frame.
	std::uint32_t ProjectionCount     = 0u;    ///< Records the descriptor published.
	std::uint32_t ClipmapLevelCount   = 0u;    ///< Directional levels among them (S2's 17).
	std::uint32_t LocalShadowLightCount = 0u;  ///< Local lights that resolve to a record.
	std::uint32_t VariantCompiles     = 0u;    ///< Distinct VSM PSOs compiled on this device.
	std::uint32_t RayCount            = 0u;    ///< Cones per pixel the variant shades with.
	std::uint32_t NumSteps            = 0u;    ///< Steps per cone.
	float         NearLevelRadius     = 0.0f;  ///< The clipmap ladder's base radius (metres).
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVirtualShadowMapStats>,
	"the VSM stats cross the DLL boundary by value: they must stay a POD");

} // namespace Maho
