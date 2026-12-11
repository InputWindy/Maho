/// @file
/// @brief Pure interface for the GPU-DRIVEN geometry mechanism (`IGPUDrivenService`): one SoA
///        "mega" geometry pool, a per-frame GPU scene of instances, a compute cull pass and ONE
///        multi-draw-indirect call, instead of one CPU draw call per object.
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO app assumption.** Nothing here names an entity, a level, a material, a camera component
///     or a game mode: it speaks about mesh ranges, instances, a view and a draw count. The game side
///     decides what those mean, so `GPUDriven.dll` installs in a CLI / headless process exactly like it
///     does inside the game.
///   - **ZERO GPU type in the ABI.** No `vulkan.h`, no `IRHI` handle, no `IRender` handle: every value
///     below is plain data (`FMat4`, `FVec4`, `uint32`, spans). The plugin owns its own GPU buffers and
///     exposes only counters, so a consumer links the header-only `GPUDriven.Interfaces` target and
///     resolves the service through `Maho::GetService<IGPUDrivenService>()` at run time.
///   - **One pool, N ranges.** All meshes share ONE position / normal / uv0 vertex stream and ONE 32-bit
///     index stream; a mesh is a `(FirstIndex, IndexCount, VertexBase)` window, which is exactly what
///     `VkDrawIndexedIndirectCommand::FirstIndex` / `VertexOffset` address.
///   - **The CPU submits ONE draw.** The cull compute pass decides what is visible and writes the
///     indirect command list + the draw count; the graphics pass issues one
///     `DrawIndexedIndirectCount`. `GetLastFrameStats()` reports what the GPU actually chose.
///   - **Every category enum / field is called `Type`**, never `Kind`.
///
/// @note Vulkan 1.3 baseline contract: `multiDrawIndirect` + `drawIndirectCount` are core, so the GPU
///       cull pass is always the authority. `IsIndirectSupported()` still reports the probed state so a
///       caller never has to probe the device itself.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <bit>
#include <cstdint>
// Stage 3: the unified Clustered Light Grid. PURE VALUES ONLY (`FClusteredLightGpu` is four `vec4` rows of
// plain floats and the grid is integers), so this stays a header-only include with ZERO RHI type and ZERO
// link dependency -- exactly the property that lets the main view, `ForwardTranslucent` and `SurfaceCache`
// all shade from the SAME light record without linking this plugin.
#include <GPUDriven/ClusteredLightGrid.h>
// Wave 3 / W3.2 (M06): the MegaLights stochastic sampler's VALUE ABI (`FMegaLightsConfig`, the 32 B
// `FMegaLightReservoir` and the deterministic sampler primitives). Header-only, `Math` + the standard library
// only, so it adds NO link dependency and no RHI type: the service below publishes a CONFIG, never a buffer.
#include <GPUDriven/MegaLights.h>
// W0.2 / M10-G1: the SurfaceCache + L2 sky SH indirect channel's value ABI (the SH type, the two SSBO
// record mirrors and the CPU twins of the GLSL lookup). Header-only, `Math` + `RHI` + the standard library
// only, so it adds NO link dependency and no `SurfaceCache` include to this plugin.
#include <GPUDriven/SurfaceCacheGi.h>
#include <Math/IMath.h>
// Wave 2A / S1..S7: the virtual-shadow-map channel's value ABI (`FGPUDrivenVsmProjectionGpu` — the 176 B
// `std140` mirror of the mechanism's projection record — plus the publish descriptor and the observables).
// Header-only and `Math` + `RHI` + the standard library only, so it adds NO link dependency: `GPUDriven.dll`
// still imports `MahoCore.dll + CRT + KERNEL32.dll` and the page table / pool are resolved at run time
// through `Maho::GetVirtualShadowMap()`.
#include <GPUDriven/VirtualShadowMapShadow.h>
// `FRHITextureHandle` for the OPTIONAL cascade shadow atlas a view may sample. `RHI.Interfaces` is
// HEADER-ONLY (every handle is a plain value struct), so naming it here adds no `.lib` and leaves the
// plugin's PE import table at `MahoCore.dll + CRT + KERNEL32.dll`. Every value below that is NOT a handle
// (matrices, splits, cascade count) stays plain data, so a consumer that never asks for shadows is
// unaffected by the include.
#include <RHI/IRHI.h>
// The Cluster-LOD DAG a caller hands `RegisterNanoMesh`. Pure values only (`FNanoMeshAsset` is a POD
// container of `FVec3` / `FNanoCluster`), so this stays a ZERO-GPU, ZERO-RHI include: it is exactly the
// header-only `NanoMesh.Interfaces` target, never `NanoMesh.lib` (see `Plugins/Rendering/GPUDriven/CMakeLists.txt`).
#include <NanoMesh/INanoMesh.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <cmath>

namespace Maho
{

/// @brief The host's single flat task system (`Engine/Core/Public/Core/Task/TaskSystem.h`).
///
/// Forward declared on purpose: `IGPUDrivenService::SetTaskSystem` only STORES the pointer, so this header
/// keeps zero task-framework include weight and a CLI / headless process that has no task system simply keeps
/// the synchronous fallback. `Private/GPUDrivenModule.cpp` is the only place that includes the real header,
/// and the streaming jobs it posts never create a private thread pool.
class FTaskSystem;

/// @brief The `MeshId` sentinel `RegisterMesh` answers on failure (`0 .. N-1` are dense and valid).
inline constexpr std::uint32_t KGPUDrivenInvalidMeshId = 0xFFFFFFFFu;

// ── The GENERIC auxiliary vertex slot layer (`AuxSlot0..3`, `location = 3..6`) ─────────────────────
//
// The pool carries THREE fixed base streams (position / normal / uv0) and at most FOUR generic `Float4`
// streams whose MEANING is declared by the material that reads them, never here. The renderer therefore
// knows nothing about "tangent", "vertex colour", "UV1" or "baked semantic mask": those are four different
// interpretations of one physical payload, and the interpretations live on
// `FGPUDrivenMaterialDesc::TangentSlot` / `VertexTintSlot` / `OutlineNormalSlot` (plus whatever a project
// declares for the fourth).
//
// The location arithmetic is the engine's, not this plugin's: `Maho::GetAuxSlotLocation(i)`
// (`<Render/VertexFactory.h>`) is `3 + i`, which is why `AuxSlot0` lands exactly on the historical
// `Tangent` location (3) and `AuxSlot2` exactly on the historical `Color` location (5). That agreement is
// what lets every pre-slot shader and unit test keep working unchanged.

/// @brief How many GENERIC auxiliary vertex slots a mesh may carry (`AuxSlot0..3`).
///
/// The engine's authority is `Maho::KMaxAuxVertexSlots` (`<Render/VertexFactory.h>`), the asset layer's is
/// `Maho::KStaticMeshMaxAuxSlots` (`<StandardAssets/StandardAssets.h>`) and this is the pool's. They are all
/// four because a slot is ONE `Float4` stream bound at `location = 3 + index`, i.e. `3..6`.
inline constexpr std::uint32_t KGPUDrivenMaxAuxSlots = 4u;

/// @brief The "this material does not bind that generic slot" sentinel (`0xFF`).
///
/// `0xFF` and `0` are completely different statements: a material with `VertexTintSlot == 0` MUST have its
/// albedo multiplied by `AuxSlot0.rgb`, while one with `0xFF` must not be touched at all. Material-side
/// fields use this `std::uint8_t` form; the corresponding GPU record word (`RampSlot`,
/// `SlotBindingsPacked`) uses `0xFFFFFFFF` / packed nibbles, and `IGPUDrivenStage.h` owns the conversion.
inline constexpr std::uint8_t KGPUDrivenUnboundSlot = 0xFFu;

// ── The MATERIAL SHADING MODEL / BLEND MODE ABI ──────────────────────────────────────────────────
//
// These two enums are the ONLY thing that turns "453 converted materials" into "453 different
// looking surfaces": every consumer in the chain (`Components` -> `SceneMirror` -> `MeshFeature` ->
// `GPUDriven` -> the fragment stage) carries their ORDINAL, so the value that leaves the converter
// arrives at `Mat.ShadingModel` in `GPUDrivenShaders.h` without ever being re-interpreted.
//
// They are `Type`-suffixed PURE VALUE enums with an explicit `uint32` base for the same reason every
// other category enum in this plugin is: the ordinal IS the GPU ABI (`FGPUDrivenMaterialGpu` stores
// them as two `uint`), so widening or re-ordering them silently re-shades a whole level.
//
// A consumer that owns no `GPUDriven` include path (the game-side `FMeshRenderComponent` /
// `FRenderPrimitive`) carries the same numbers as plain `std::uint32_t` columns and asserts the
// agreement in `MeshFeatureModule.cpp` -- the header stays header-only either way.

/// @brief Which shading model the 3A HDR fragment stage dispatches on.
///
/// ALIGNMENT CONTRACT (Gap #1 / 1.1): these ordinals are a 1:1 MIRROR of
/// `Maho::EShadingModelType` in `Plugins/Rendering/Material/Public/Material/MaterialTypes.h:106-116`, which is the
/// engine-wide authority. The mirror exists because this header must stay free of the `Material` plugin's
/// headers (a `GPUDriven` consumer is not a material author), and it is kept honest by
/// `Private/GPUDrivenMaterialBridge.h`, which `static_assert`s EVERY value on both sides. Adding a model
/// means editing BOTH enumerators AND that bridge -- in that order, and the build refuses otherwise.
///
/// `DefaultLit` is the physical Cook-Torrance GGX path and the value EVERY existing material already
/// had, so a caller that never sets this field keeps the exact pre-existing shading.
enum class EGPUDrivenShadingModelType : std::uint32_t
{
	/// @brief Physical micro-facet PBR (GGX direct + two-lobe IBL + local lights).
	DefaultLit = 0,
	/// @brief Stylised lit surface: a banded `NdotL` ramp tinted by the material's own `ShadowTint`.
	StylizedToon = 1,
	/// @brief Foliage: wrap diffuse + back-lit subsurface transmission + alpha clip.
	SubsurfaceFoliage = 2,
	/// @brief Water: strong Fresnel reflection over a deep, absorbing body colour.
	WaterOptical = 3,
	/// @brief Physical glass: Fresnel refraction / internal absorption + a specular reflection lobe.
	TranslucentGlass = 4,
	/// @brief Emissive / sky / FX: no shadow, no diffuse falloff, the base colour is the answer.
	Unlit = 5,
	/// @brief `CustomLighting`: a sandboxed lighting exit; the shipped stage falls back to `DefaultLit`.
	CustomLighting = 6,
};

/// @brief How the material's albedo alpha is treated.
///
/// ALIGNMENT CONTRACT (Gap #1 / 1.1): a 1:1 MIRROR of `Maho::EMaterialBlendModeType`
/// (`MaterialTypes.h:96-103`), which is the engine-wide authority. `Additive` and `PremultipliedAlpha`
/// exist because the engine's `ERHIBlendModeType` already ships both recipes: an additive glow card and a
/// premultiplied smoke card are DIFFERENT raster states, and folding either onto `Translucent` is what
/// turns a light shaft into a grey plate.
enum class EGPUDrivenBlendModeType : std::uint32_t
{
	/// @brief Fully opaque (the pre-existing behaviour: alpha is ignored by the shading model).
	Opaque = 0,
	/// @brief Alpha TEST: `albedo.a < AlphaCutoff` discards the fragment (foliage, grates, decals).
	Masked = 1,
	/// @brief Alpha BLEND (the caller's bucket decides the raster state; the shader writes `a`).
	Translucent = 2,
	/// @brief ADDITIVE (`SrcAlpha + One`): fire, muzzle flash, light shafts, holograms.
	Additive = 3,
	/// @brief PREMULTIPLIED alpha (`One + OneMinusSrcAlpha`): the colour already carries its opacity.
	PremultipliedAlpha = 4,
};

/// @brief How many shading models / blend modes the ABI defines (the clamp bound for a raw ordinal).
inline constexpr std::uint32_t KGPUDrivenShadingModelCount = 7u;
inline constexpr std::uint32_t KGPUDrivenBlendModeCount    = 5u;

/// @brief A cap on registered mesh ranges (one range per cluster/mesh; the pool grows, the range table doesn't).
///
/// Raised to `262144` for the UE 5.6 Nanite plan-B path: a single industrial hall can own ~222k unique
/// clusters, and the GPU-driven scene must publish every one of them as a range record (a rejected range
/// silently disappears from the picture). The old `131072` ceiling turned exactly that scene into a
/// partially-drawn frame. It is a RANGE-COUNT ceiling, not a memory reservation: the table is uploaded
/// lazily and grows to the caller's configured cap.
inline constexpr std::size_t KGPUDrivenMaxMeshRanges = 262144;

/// @brief A cap on instances per frame (the cull pass dispatches one thread per instance).
/// @brief Hard ceiling on instances (2097152). Large industrial scenes with ~11k multi-slot objects
///        expand into >1M NanoMesh cluster instances; keeping the ceiling at 2M prevents truncation.
inline constexpr std::size_t KGPUDrivenMaxInstances = 1u << 21;

/// @brief How many frustum planes a view declares (left / right / bottom / top / near / far).
inline constexpr std::uint32_t KGPUDrivenFrustumPlaneCount = 6;

/// @brief One quantized object-space position: `UNORM16` xyz inside the mesh's own AABB (+ pad).
///
/// 8 bytes instead of a `Float3`'s 12, at SUB-MILLIMETRE precision for a 20 m mesh: 65535 steps over 20 m is
/// 0.3 mm, so the worst-case error is ~0.15 mm. FP16 was rejected on purpose — its 10-bit mantissa loses
/// centimetres at that scale, which opens visible seams on large geometry.
struct FGPUDrivenQuantizedPosition
{
	std::uint16_t X = 0;
	std::uint16_t Y = 0;
	std::uint16_t Z = 0;
	std::uint16_t Pad = 0;
};

/// @brief Octahedral unit-normal encoding (`SNORM16` x2, 4 bytes).
struct FGPUDrivenQuantizedNormal
{
	std::int16_t X = 0;
	std::int16_t Y = 0;
};

/// @brief The CANONICAL position codec — the vertex stage mirrors this arithmetic exactly.
[[nodiscard]] inline FGPUDrivenQuantizedPosition QuantizePosition(const FVec3& Local, const FVec3& Min,
	const FVec3& Extent) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	FGPUDrivenQuantizedPosition Result;
	Result.X = Unit(Extent.X > 0.0f ? (Local.X - Min.X) / Extent.X : 0.0f);
	Result.Y = Unit(Extent.Y > 0.0f ? (Local.Y - Min.Y) / Extent.Y : 0.0f);
	Result.Z = Unit(Extent.Z > 0.0f ? (Local.Z - Min.Z) / Extent.Z : 0.0f);
	return Result;
}

/// @brief Inverse of `QuantizePosition` (the exact expression the vertex stage evaluates).
[[nodiscard]] inline FVec3 DequantizePosition(const FGPUDrivenQuantizedPosition& Quantized,
	const FVec3& Min, const FVec3& Extent) noexcept
{
	constexpr float KInv = 1.0f / 65535.0f;
	return FVec3{ Min.X + static_cast<float>(Quantized.X) * KInv * Extent.X,
		Min.Y + static_cast<float>(Quantized.Y) * KInv * Extent.Y,
		Min.Z + static_cast<float>(Quantized.Z) * KInv * Extent.Z };
}

/// @brief Octahedral encode of a unit normal (the canonical form both sides share).
[[nodiscard]] inline FGPUDrivenQuantizedNormal EncodeOctahedralNormal(const FVec3& Normal) noexcept
{
	FVec3 Unit = Normal.Normalized();
	float Length = std::fabs(Unit.X) + std::fabs(Unit.Y) + std::fabs(Unit.Z);
	if (!(Length > 1.0e-8f))
	{
		return FGPUDrivenQuantizedNormal{};
	}
	Unit = Unit / Length;
	if (Unit.Z < 0.0f)
	{
		const float SignX = (Unit.X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Unit.Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Unit.Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(Unit.X)) * SignY;
		Unit = FVec3{ FoldX, FoldY, Unit.Z };
	}
	const auto Snap = [](float Value)
	{
		const float Clamped = (Value < -1.0f) ? -1.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::int16_t>(Clamped * 32767.0f + (Clamped >= 0.0f ? 0.5f : -0.5f));
	};
	return FGPUDrivenQuantizedNormal{ Snap(Unit.X), Snap(Unit.Y) };
}

/// @brief Inverse of `EncodeOctahedralNormal` (the vertex stage's exact expression).
[[nodiscard]] inline FVec3 DecodeOctahedralNormal(const FGPUDrivenQuantizedNormal& Quantized) noexcept
{
	constexpr float KInv = 1.0f / 32767.0f;
	float X = static_cast<float>(Quantized.X) * KInv;
	float Y = static_cast<float>(Quantized.Y) * KInv;
	const float Z = 1.0f - std::fabs(X) - std::fabs(Y);
	if (Z < 0.0f)
	{
		const float SignX = (X >= 0.0f) ? 1.0f : -1.0f;
		const float SignY = (Y >= 0.0f) ? 1.0f : -1.0f;
		const float FoldX = (1.0f - std::fabs(Y)) * SignX;
		const float FoldY = (1.0f - std::fabs(X)) * SignY;
		X = FoldX;
		Y = FoldY;
	}
	return FVec3{ X, Y, Z }.Normalized();
}

/// @brief Packs one `float` into IEEE-754 binary16 (`half`) bits, round-to-nearest-even.
///
/// The UV stream used to be `UNORM16x2`: it could only express `[0, 1]`, so every tiling floor / wall
/// (UVs in `[-3.98, +4.46]` on the factory level) was clamped to the border texel and read back as a
/// clamp-to-edge smear. Binary16 keeps the stream at 4 B while holding `[-65504, +65504]` -- and at the
/// `[-16, +16]` range a real level uses, the 10-bit mantissa resolves ~1e-3, i.e. sub-texel at any sane
/// texture size.
///
/// This is the plain IEEE conversion (not a table): it handles the normal range, half SUBNORMALS (so a
/// UV in `[-6e-5, +6e-5]` does not collapse to zero), overflow to infinity, and NaN -- a value the codec
/// cannot represent must never be silently turned into a valid-looking zero.
[[nodiscard]] inline std::uint16_t EncodeHalf(float Value) noexcept
{
	const std::uint32_t Bits = std::bit_cast<std::uint32_t>(Value);
	const std::uint32_t Sign = (Bits >> 16u) & 0x8000u;
	const std::uint32_t Abs  = Bits & 0x7FFFFFFFu;

	if (Abs >= 0x7F800000u)
	{
		// Infinity stays infinity; NaN stays a quiet NaN (a UV that is a NaN is a caller bug, not a 0).
		const std::uint32_t NanBit = (Abs > 0x7F800000u) ? 0x0200u : 0u;
		return static_cast<std::uint16_t>(Sign | 0x7C00u | NanBit);
	}
	if (Abs >= 0x477FF000u) // >= 65520: rounds past the largest finite half
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u);
	}

	const std::uint32_t Exponent = (Abs >> 23u) & 0xFFu;
	if (Exponent < 103u) // |v| < 2^-14: a half SUBNORMAL
	{
		// value = 1.mant24 * 2^(Exponent - 127); half subnormal unit is 2^-24, so the mantissa is right
		// shifted by (127 + 23 - 24) - Exponent == 126 - Exponent, with round-to-nearest.
		const std::uint32_t Mantissa24 = (Abs & 0x7FFFFFu) | 0x800000u;
		const std::uint32_t Shift      = 126u - Exponent;
		if (Shift >= 25u)
		{
			return static_cast<std::uint16_t>(Sign); // below half the smallest half subnormal: rounds to zero
		}
		const std::uint32_t Rounded = (Mantissa24 + (1u << (Shift - 1u))) >> Shift;
		// `0x400` is exactly the smallest normal half; rounding up into it is the correct answer.
		return static_cast<std::uint16_t>(Sign | ((Rounded >= 0x400u) ? 0x400u : Rounded));
	}

	std::uint32_t HalfExponent = Exponent - 112u; // rebias 127 -> 15
	std::uint32_t Mantissa     = (Abs & 0x7FFFFFu) + 0x1000u; // round the 23-bit mantissa to 10 bits
	if ((Mantissa & 0x800000u) != 0u)
	{
		Mantissa      = 0u;
		HalfExponent += 1u;
	}
	if (HalfExponent >= 31u)
	{
		return static_cast<std::uint16_t>(Sign | 0x7C00u); // overflow -> infinity
	}
	return static_cast<std::uint16_t>(Sign | (HalfExponent << 10u) | (Mantissa >> 13u));
}

/// @brief The inverse of `EncodeHalf` (the CPU twin of GLSL's `unpackHalf2x16`).
[[nodiscard]] inline float DecodeHalf(std::uint16_t Half) noexcept
{
	const std::uint32_t Sign = (static_cast<std::uint32_t>(Half) & 0x8000u) << 16u;
	std::uint32_t Exponent   = (static_cast<std::uint32_t>(Half) >> 10u) & 0x1Fu;
	std::uint32_t Mantissa   = static_cast<std::uint32_t>(Half) & 0x3FFu;

	if (Exponent == 0u)
	{
		if (Mantissa == 0u)
		{
			return std::bit_cast<float>(Sign);
		}
		// Subnormal: normalise the 10-bit mantissa into a float normal.
		Exponent = 113u; // 127 + (-14) + 1
		while ((Mantissa & 0x400u) == 0u)
		{
			Mantissa <<= 1u;
			Exponent -= 1u;
		}
		Mantissa &= 0x3FFu;
		return std::bit_cast<float>(Sign | (Exponent << 23u) | (Mantissa << 13u));
	}
	if (Exponent == 31u)
	{
		return std::bit_cast<float>(Sign | 0x7F800000u | (Mantissa << 13u));
	}
	return std::bit_cast<float>(Sign | ((Exponent - 15u + 127u) << 23u) | (Mantissa << 13u));
}

/// @brief Packs a UV pair into two IEEE binary16 channels (4 bytes, `VK_FORMAT_R16G16_SFLOAT`).
///
/// This is the FIX for the tile-UV clamp bug (pillar 3, bug 3A): the old implementation clamped every
/// component into `[0, 1]` before quantizing to `UNORM16`, which turned a tiling floor into border-texel
/// stretch. Binary16 represents the whole tiling range (`[-65504, +65504]`, negative mirrors included)
/// with no branch on the value and no change to the 4-byte stream width, so `FGPUDrivenVisVertex` stays
/// 16 B and every existing `static_assert` holds.
[[nodiscard]] inline std::uint32_t PackUV(const FVec2& UV) noexcept
{
	return static_cast<std::uint32_t>(EncodeHalf(UV.X))
		| (static_cast<std::uint32_t>(EncodeHalf(UV.Y)) << 16u);
}

/// @brief The inverse of `PackUV` (the CPU twin of the vertex / resolve stage's `unpackHalf2x16`).
[[nodiscard]] inline FVec2 DecodeUVHalf2(std::uint32_t Packed) noexcept
{
	return FVec2{ DecodeHalf(static_cast<std::uint16_t>(Packed & 0xFFFFu)),
		DecodeHalf(static_cast<std::uint16_t>(Packed >> 16u)) };
}

/// @brief The LEGACY `UNORM16x2` packer, kept for a caller that really wants the `[0, 1]` clamp.
///
/// The GPU-driven UV stream no longer uses it (see `PackUV`); it survives because `Samples/RHIDemo`'s
/// P1.3 codec test documents the old contract, and deleting it would make that test's numbers lie.
[[nodiscard]] inline std::uint32_t PackUVUnorm16(const FVec2& UV) noexcept
{
	const auto Unit = [](float Value)
	{
		const float Clamped = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
		return static_cast<std::uint16_t>(Clamped * 65535.0f + 0.5f);
	};
	return (static_cast<std::uint32_t>(Unit(UV.X)) | (static_cast<std::uint32_t>(Unit(UV.Y)) << 16u));
}

/// @brief The largest of the three basis-vector lengths of `Matrix` (its maximum scale).
///
/// This is the conservative world-space radius factor: a unit local sphere becomes a sphere of at most
/// `ComputeMaxBasisLength * Radius`, whatever the rotation or the relative scale of the axes.
/// `AppendNanoMeshInstances` uses it for the cull bound, and the LOD kernels use the equivalent expression
/// (`max(length(M[0].xyz), length(M[1].xyz), length(M[2].xyz))`) so the CPU cut and the GPU cut agree.
///
/// The name is deliberately explicit: `MaxBasisLength` already exists as a file-local helper in
/// `MeshFeatureModule.cpp`, and an unqualified call there would become ambiguous through ADL on `FMat4`.
[[nodiscard]] inline float ComputeMaxBasisLength(const FMat4& Matrix) noexcept
{
	const FVec3 BasisX{ Matrix.At(0, 0), Matrix.At(0, 1), Matrix.At(0, 2) };
	const FVec3 BasisY{ Matrix.At(1, 0), Matrix.At(1, 1), Matrix.At(1, 2) };
	const FVec3 BasisZ{ Matrix.At(2, 0), Matrix.At(2, 1), Matrix.At(2, 2) };
	return (std::max)(BasisX.Length(), (std::max)(BasisY.Length(), BasisZ.Length()));
}

// ── NM-01: the Cluster-LOD cut, as ONE pure-math predicate ────────────────────────────────────────
//
// This is the CPU twin of the GLSL snippet `KClusterLodCutGlsl` in `GPUDrivenShaders.h`, and it exists so a
// test can scan 200 camera distances and assert the DAG PARTITION property offline — no device, no SPIR-V.
//
// ## Why the two halves must share ONE denominator
//
// A cluster `C` owns two object-space error bounds:
//   * `SelfError`   — how far C's own triangles are from the exact surface;
//   * `ParentError` — the error of the representation that would REPLACE C. By the builder's invariant
//                     (`NanoMeshBuilder.h`), `ParentError(C)` IS `SelfError(P)` for C's parent `P`, and
//                     every child of a simplification group shares ONE `ParentError`.
//
// The DAG's documented cut is `SelfError <= T < ParentError` — a complete, non-overlapping partition for
// any scalar `T` (exactly what `INanoMeshService::SelectCut` computes). A GPU cull cannot use a scalar
// `T`: it must project each object-space error into normalized screen space, i.e. multiply it by
// `K = MaxScale * ProjScale / max(distance_to_sphere_near_surface, 1e-3)`.
//
// The ORIGINAL bug (NM-01, P0): the `SelfError` half was scaled by `K(LocalBounds)` and the `ParentError`
// half by `K(ParentBounds)` — two DIFFERENT denominators. Writing `K_L` / `K_P` for those two factors, a
// cluster was kept iff `SelfError * K_L <= T < ParentError * K_P`. Along one leaf-to-root path that leaves
// a band `[ParentError * K_L, ParentError * K_P)` where the children have already dropped out and the
// parent has not yet entered: a parent/child double-draw band whose width is `K_P / K_L - 1`.
//
// THE FIX: BOTH halves use the SAME denominator, so the predicate is `SelfError * K <= T < ParentError * K`,
// which is the proven scalar cut with `T / K` substituted for `T`. For that partition to hold ACROSS the
// whole path, `K` must be constant along the path: adjacent levels agree only when
// `ParentError(C) * K_C == SelfError(P) * K_P`, i.e. `K_C == K_P`. Since sibling and ancestor clusters are
// connected through the DAG, one `K` per connected component is the ONLY algebraically invariant choice
// (a per-group `K` still leaves a hole band of width `K(group of parent) / K(group of child) - 1`).
//
// `SharedBounds` is therefore the DAG-COMPONENT joint sphere: `RegisterNanoMesh` / `RegisterStreamingNanoMesh`
// write ONE sphere (the asset's AABB sphere) into EVERY cluster range's `ParentBounds`, so the denominator
// is a per-instance scalar and the cut is exactly the builder's cut scaled by it. `LocalBounds` stays the
// per-cluster sphere because the per-instance CULL bound still needs it (`AppendNanoMeshInstances`).
//
// Root fallback: a top-level cluster carries `ParentError == KNanoMeshRootParentError (1e30)`. Projecting
// that literally would overflow the comparison in the wrong way, so the coarse half short-circuits to
// `1e30 > T`, which keeps the root for every budget — the "never collapses to nothing" end of the chain.
// A range whose shared sphere is missing (`radius <= 0`, e.g. a hand-authored range) falls back to the
// cluster's own sphere so the denominator stays finite; the registration path always writes a strictly
// positive shared sphere, so that branch is only reachable off the cooked path.

/// @brief One cluster's inputs to the single-denominator Cluster-LOD cut.
struct FGPUDrivenClusterLodCutInput
{
	/// @brief The cluster's own geometric error (object space metres).
	float SelfError = 0.0f;

	/// @brief The error of the representation that replaces this cluster (`KNanoMeshRootParentError` for
	///        a root, which is what keeps the coarse end of every path open).
	float ParentError = KNanoMeshRootParentError;

	/// @brief `xyz` = the SHARED (component) sphere centre in object space, `w` = its radius.
	///
	/// Every cluster of one asset carries the SAME value, which is what makes the cut a partition.
	FVec4 SharedBounds{};

	/// @brief `xyz` = this cluster's own sphere centre, `w` = its radius (fallback + not read by the cut
	///        unless `SharedBounds.w <= 0`).
	FVec4 LocalBounds{};

	/// @brief The instance's object-to-world transform.
	FMat4 Model = FMat4::Identity();

	/// @brief The view-projection the cull projects with (`ProjScale = max(|[1][1]|, 0.1)`).
	FMat4 ViewProj = FMat4::Identity();

	/// @brief The camera's world position.
	FVec3 CameraPos{};

	/// @brief The normalized screen-space error budget (`SetLodErrorThreshold`).
	float Threshold = 0.005f;

	/// @brief `true` when `Flags` bit 0 is set (a NanoMesh cluster). A non-cluster range is ALWAYS drawn.
	bool bCluster = true;

	/// @brief `true` when `Flags` bit 2 is set (the finer pages are not resident yet).
	///
	/// Such a cluster is the finest representation that EXISTS on the GPU, so its own error bound must not
	/// exclude it (that would be a hole exactly where the budget asked for more detail). Its parent's bound
	/// still applies, so the fallback is bounded by the same budget and disappears when the page arrives.
	bool bHasUnresidentChildren = false;
};

/// @brief The cut's verdict plus the intermediate values (a test asserts the single-denominator identity).
struct FGPUDrivenClusterLodCutResult
{
	/// @brief `K`: the ONE projection factor both halves are scaled by (`0` for a non-cluster range).
	float ProjectionScale = 0.0f;

	/// @brief `SelfError * K` (the near/fine half).
	float SelfProjected = 0.0f;

	/// @brief `ParentError * K` (`1e30` for a root).
	float ParentProjected = 1.0e30f;

	/// @brief `true` when the cull draws this cluster.
	bool bDraw = true;
};

/// @brief The GPU-accurate Cluster-LOD cut (see the block comment above for why it is a partition).
[[nodiscard]] inline FGPUDrivenClusterLodCutResult EvaluateClusterLodCutSingleDenom(
	const FGPUDrivenClusterLodCutInput& Input) noexcept
{
	FGPUDrivenClusterLodCutResult Result;
	if (!Input.bCluster)
	{
		return Result; // a traditional whole-mesh range: always drawn, K unused
	}

	const float Threshold = (std::max)(Input.Threshold, 1.0e-5f);
	const float MaxScale  = ComputeMaxBasisLength(Input.Model);
	const float ProjScale = (std::max)(std::fabs(Input.ViewProj.At(1, 1)), 0.1f);

	// The SHARED sphere: the same bytes for every cluster of this asset (root fallback = own sphere).
	FVec3 Center{ Input.SharedBounds.X, Input.SharedBounds.Y, Input.SharedBounds.Z };
	float Radius = Input.SharedBounds.W;
	if (!(Radius > 0.0f))
	{
		Center = FVec3{ Input.LocalBounds.X, Input.LocalBounds.Y, Input.LocalBounds.Z };
		Radius = Input.LocalBounds.W;
	}

	const FVec4 World  = Input.Model * FVec4{ Center.X, Center.Y, Center.Z, 1.0f };
	const FVec3 WorldC{ World.X, World.Y, World.Z };
	const float WorldR = Radius * MaxScale;
	const float Dist   = (std::max)((WorldC - Input.CameraPos).Length() - WorldR, 1.0e-3f);

	// ONE denominator for BOTH halves. `MaxScale` is already in it, so the two projected errors are in the
	// same normalized screen-space units as `Threshold`.
	Result.ProjectionScale = (MaxScale * ProjScale) / Dist;
	Result.SelfProjected   = (Input.SelfError <= 0.0f) ? 0.0f : (Input.SelfError * Result.ProjectionScale);
	Result.ParentProjected = (Input.ParentError >= 1.0e29f)
		? 1.0e30f
		: (Input.ParentError * Result.ProjectionScale);

	// Residency fallback: the coarser half only.
	Result.bDraw = Input.bHasUnresidentChildren
		? (Result.ParentProjected > Threshold)
		: ((Result.SelfProjected <= Threshold) && (Result.ParentProjected > Threshold));
	return Result;
}

/// @brief One node of a (synthetic or cooked) DAG, for `EvaluateClusterLodCutPaths`.
struct FGPUDrivenClusterLodPathNode
{
	/// @brief This cluster's own error.
	float SelfError = 0.0f;

	/// @brief The error of the representation that replaces it (`KNanoMeshRootParentError` for a root).
	float ParentError = KNanoMeshRootParentError;

	/// @brief Index of this node's parent in the SAME array, or `KGPUDrivenInvalidMeshId` for a root.
	std::uint32_t Parent = KGPUDrivenInvalidMeshId;

	/// @brief `true` when the finer pages of this cluster are still streaming.
	bool bHasUnresidentChildren = false;
};

/// @brief What one whole-DAG scan produced (the two NM-01 failure modes are counted separately).
struct FGPUDrivenClusterLodPathScan
{
	/// @brief How many clusters the cut selected.
	std::uint32_t DrawnClusters = 0;

	/// @brief How many paths selected TWO OR MORE clusters (the parent/child double-draw band).
	std::uint32_t DoubleDrawnPaths = 0;

	/// @brief How many paths selected NOTHING (the "hole" the old two-denominator cut produced).
	std::uint32_t EmptyPaths = 0;

	/// @brief How many clusters sit on a root-to-leaf path (the numerator a partition must match).
	std::uint32_t PathCount = 0;

	[[nodiscard]] bool IsExactPartition() const noexcept
	{
		return DoubleDrawnPaths == 0u && EmptyPaths == 0u && DrawnClusters == PathCount;
	}
};

/// @brief Evaluates the cut over a whole DAG and reports the partition property (pure CPU, no device).
///
/// The acceptance shape from the W0-6 task: build a 3-level DAG (4 clusters per level, errors 1 / 4 / 16),
/// scan 200 camera distances, and assert `IsExactPartition()` at EVERY one of them — `DrawnClusters` must
/// equal the number of root-to-leaf paths, `DoubleDrawnPaths` and `EmptyPaths` must both stay `0`.
///
/// @param Nodes  The DAG in any order; `Parent` indices must be `>= NodeIndex` or invalid (a parent is
///               always coarser, so the array can be walked bottom-up without a cycle check beyond that).
/// @param Frame  The view side of the cut: model / view-projection / eye / threshold / shared sphere.
[[nodiscard]] inline FGPUDrivenClusterLodPathScan EvaluateClusterLodCutPaths(
	std::span<const FGPUDrivenClusterLodPathNode> Nodes, const FGPUDrivenClusterLodCutInput& Frame) noexcept
{
	FGPUDrivenClusterLodPathScan Scan;
	if (Nodes.empty())
	{
		return Scan;
	}

	std::vector<std::uint8_t>  Drawn(Nodes.size(), std::uint8_t{ 0 });
	std::vector<std::uint32_t> ChildrenOnPath(Nodes.size(), 0u);
	for (std::size_t Index = 0; Index < Nodes.size(); ++Index)
	{
		const FGPUDrivenClusterLodPathNode& Node = Nodes[Index];
		FGPUDrivenClusterLodCutInput Input = Frame;
		Input.SelfError               = Node.SelfError;
		Input.ParentError             = Node.ParentError;
		Input.bHasUnresidentChildren  = Node.bHasUnresidentChildren;
		Input.bCluster                = true;
		Drawn[Index] = EvaluateClusterLodCutSingleDenom(Input).bDraw ? std::uint8_t{ 1 } : std::uint8_t{ 0 };
		Scan.DrawnClusters += Drawn[Index];
		if (Node.Parent < Nodes.size() && Node.Parent != Index)
		{
			ChildrenOnPath[Node.Parent] += 1u;
		}
	}

	// A leaf is a node nothing else points at; walking UP from every leaf and counting the drawn clusters
	// along the path is exactly "how many layers did this path select". Counting downward from the roots
	// would need a reverse adjacency list, which for a DAG of this size is the same information.
	for (std::size_t Index = 0; Index < Nodes.size(); ++Index)
	{
		if (ChildrenOnPath[Index] != 0u)
		{
			continue; // not a leaf
		}
		++Scan.PathCount;
		std::uint32_t Selected = Drawn[Index];
		std::uint32_t Cursor   = Nodes[Index].Parent;
		std::uint32_t Hops     = 0;
		while (Cursor < Nodes.size() && Hops <= Nodes.size())
		{
			Selected += Drawn[Cursor];
			const std::uint32_t Next = Nodes[Cursor].Parent;
			if (Next == Cursor)
			{
				break;
			}
			Cursor = Next;
			++Hops;
		}
		if (Selected == 0u)
		{
			++Scan.EmptyPaths;
		}
		else if (Selected > 1u)
		{
			++Scan.DoubleDrawnPaths;
		}
	}
	return Scan;
}

/// @brief The handle `RegisterNanoMesh` answers: a CONTIGUOUS run of mesh ranges, one per cluster.
///
/// A NanoMesh asset is not one mesh range but `ClusterCount` of them (`Flags` bit 0 == 1), all sharing ONE
/// pool window for the vertex / index streams. The run is contiguous by construction (a released run is
/// reused, otherwise the table's end is appended to) so `MeshId == FirstRangeId + ClusterIndex` is the
/// cluster's range, which is what `AppendNanoMeshInstances` expands into one instance per cluster.
struct FGPUDrivenNanoMeshHandle
{
	/// @brief The range id of cluster 0 (`KGPUDrivenInvalidMeshId` when invalid).
	std::uint32_t FirstRangeId = KGPUDrivenInvalidMeshId;

	/// @brief How many clusters (== how many contiguous mesh ranges) this asset owns.
	std::uint32_t ClusterCount = 0;

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return FirstRangeId != KGPUDrivenInvalidMeshId && ClusterCount > 0u;
	}

	[[nodiscard]] constexpr std::uint32_t GetLastRangeId() const noexcept
	{
		return FirstRangeId + ((ClusterCount > 0u) ? (ClusterCount - 1u) : 0u);
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenNanoMeshHandle>,
	"The NanoMesh handle crosses the DLL boundary by value: it must stay a POD");

/// @brief One mesh to append to the shared pool: SoA vertex streams plus 32-bit indices.
///
/// Every span must agree with `Positions.size()` (except `Indices`, which is 3 per triangle). A mesh
/// whose streams disagree is rejected with `KGPUDrivenInvalidMeshId` instead of being uploaded.
/// @note Register meshes at a frame boundary (level load): it appends to the pool and may re-upload it.
struct FGPUDrivenMeshDesc
{
	/// @brief Object-space positions (one per vertex).
	std::span<const FVec3> Positions;

	/// @brief Unit normals, parallel to `Positions`.
	std::span<const FVec3> Normals;

	/// @brief Texture coordinates, parallel to `Positions`.
	std::span<const FVec2> UV0;

		/// @brief Optional tangents (`xyz` = unit tangent, `w` = handedness +/-1), parallel to `Positions`.
	///
	/// An EMPTY span means "this mesh has no tangent stream": the pool fills the stream's default
	/// `{1, 0, 0, 1}` for its window, so a `Tangent` attribute location still decodes to a usable basis.
	/// The FIRST registration that carries one lazily creates the tangent pool buffer and back-fills the
	/// vertices already resident, which is what keeps a pool that never sees a tangent at zero extra bytes.
	/// @note This is the LEGACY VIEW of `AuxSlots[0]`: `ResolveGpuDrivenAuxSlots` promotes a non-empty
	///       `Tangents` into an empty `AuxSlots[0]`, so an old caller keeps working and a new one has ONE
	///       place to write. Declaring both is not an error -- `AuxSlots[0]` wins.
	std::span<const FVec4> Tangents;

	/// @brief Optional vertex colours (linear RGBA), parallel to `Positions`.
	///
	/// An EMPTY span means "no vertex colour": the pool fills the default opaque white `{1, 1, 1, 1}`,
	/// which is the neutral value a fragment stage multiplies in (so a mesh registered before the colour
	/// stream existed renders exactly as it did). Lazily allocated for the same reason as `Tangents`.
	/// @note This is the LEGACY VIEW of `AuxSlots[2]` (`location = 5`), and the promotion rule is the same
	///       one `Tangents` gets.
	std::span<const FVec4> Colors;

	/// @brief The FOUR generic auxiliary streams, index == `AuxSlot0..3`, bound at `location = 3..6`.
	///
	/// Each populated entry MUST be exactly parallel to `Positions` (`16 B per vertex`); an empty entry is
	/// "this mesh does not carry that slot", so the pool allocates nothing for it. The stream is
	/// PHYSICAL data only -- the pool never interprets it. What the slot MEANS is declared by the material
	/// that reads it (`FGPUDrivenMaterialDesc::TangentSlot` / `VertexTintSlot` / `OutlineNormalSlot`).
	///
	/// @note Legacy compatibility is expressed by `ResolveGpuDrivenAuxSlots`, which promotes `Tangents`
	///       into an empty `AuxSlots[0]` and `Colors` into an empty `AuxSlots[2]`. Keeping the convenience
	///       views costs nothing and let the whole engine migrate one caller at a time without a flag day.
	std::array<std::span<const FVec4>, KGPUDrivenMaxAuxSlots> AuxSlots{};

	/// @brief 32-bit index list (three per triangle), indexing this mesh's OWN vertices (0-based).
	std::span<const std::uint32_t> Indices;

	/// @brief Diagnostic name (`"Crate"`); never a lookup key.
	std::string_view DebugName;

	// ── APPENDED ABI: an EXPLICIT quantization volume ────────────────────────────────────────────────
	//
	// `false` is the historical behaviour and stays byte-identical: the registered volume is the AABB of
	// `Positions` (`ComputeExtent`). That derivation answers "where are the vertices I am handing over",
	// which is the WRONG question for exactly one kind of caller: a DYNAMIC mesh is re-uploaded every
	// frame, so its volume has to cover every FUTURE pose, not the bytes that happened to be in the
	// stream at registration time. Such a caller cannot express that through `Positions` at all --
	// padding the stream with vertices nobody indexes is not a bound, it is a false statement about the
	// mesh (wrong vertex count, and every reader of the stream has to be told to ignore the tail).
	//
	// So the volume becomes its own INPUT, with the same strictness the derived path gets for free:
	//   * every axis must satisfy `BoundsMin <= BoundsMax`; a degenerate axis is widened to the minimum
	//     step (`1e-4 m`) so the decoder's denominator is never 0, and a box with no volume at all (all
	//     three axes degenerate, i.e. a point) is REFUSED -- there is nothing to quantize into;
	//   * every position must lie inside the box (1e-4 m tolerance). An out-of-bounds vertex REFUSES the
	//     registration and logs which vertex and which axis; it is never clamped, because a silent clamp
	//     is a mesh that is silently deformed (a limb flattened onto the box face) instead of a caller
	//     that is told its declaration is false.
	bool  bHasExplicitBounds = false;

	/// @brief Object-space lower corner of the quantization volume (read only when
	///        `bHasExplicitBounds` is `true`).
	FVec3 BoundsMin{};

	/// @brief Object-space upper corner of the quantization volume (read only when
	///        `bHasExplicitBounds` is `true`).
	FVec3 BoundsMax{};
};

// ── The ONE resolution of a descriptor's auxiliary streams ────────────────────────────────────────
//
// Registering a mesh must answer exactly one question about the slot layer: "which `Float4` stream feeds
// `AuxSlot{0..3}` for this mesh". The answer is a VALUE (four spans), not a branch spread over the pool,
// the uploader, the back-fill and the tests -- which is why it is this file's pure function instead of
// four copies of `if (Desc.AuxSlots[i].empty() && ...)`.
//
// The legacy promotion is the ONLY compatibility rule in the whole slot layer, and it is deliberately
// one-directional:
//   * `AuxSlots[0]` empty + non-empty `Tangents`  -> `Tangents`  IS `AuxSlot0`  (location 3, the tangent);
//   * `AuxSlots[2]` empty + non-empty `Colors`    -> `Colors`    IS `AuxSlot2`  (location 5, the colour).
// Nothing is inferred for `AuxSlot1` / `AuxSlot3`: a `TEXCOORD_1`, a baked semantic mask and a smooth
// outline normal are three different things that a `Color` span cannot tell apart, and a guess there is
// exactly the defect the slot layer exists to end (a semantic mask multiplied into `BaseLinear` as if it
// were an RGB vertex tint).

/// @brief The four streams that really feed `AuxSlot0..3` for `Desc` (legacy views promoted).
[[nodiscard]] inline std::array<std::span<const FVec4>, KGPUDrivenMaxAuxSlots> ResolveGpuDrivenAuxSlots(
	const FGPUDrivenMeshDesc& Desc) noexcept
{
	std::array<std::span<const FVec4>, KGPUDrivenMaxAuxSlots> Slots = Desc.AuxSlots;
	if (Slots[0].empty() && !Desc.Tangents.empty())
	{
		Slots[0] = Desc.Tangents;
	}
	if (Slots[2].empty() && !Desc.Colors.empty())
	{
		Slots[2] = Desc.Colors;
	}
	return Slots;
}

/// @brief Which slots `Desc` really populates (`bit i` == `AuxSlot i` carries a stream).
///
/// This is the mask `FGPUDrivenModule` feeds the lazy allocator, so "the mesh carries no auxiliary stream"
/// and "the mesh carries `{0, 0, 0, 0}` values" stay distinguishable: only the former allocates nothing.
[[nodiscard]] inline std::uint32_t GetGpuDrivenAuxSlotMask(const FGPUDrivenMeshDesc& Desc) noexcept
{
	const std::array<std::span<const FVec4>, KGPUDrivenMaxAuxSlots> Slots = ResolveGpuDrivenAuxSlots(Desc);
	std::uint32_t Mask = 0u;
	for (std::uint32_t Slot = 0u; Slot < KGPUDrivenMaxAuxSlots; ++Slot)
	{
		if (!Slots[Slot].empty())
		{
			Mask |= (1u << Slot);
		}
	}
	return Mask;
}

/// @brief The neutral fill of a LAZILY created slot: what a previously-registered vertex reads there.
///
/// Enabling a slot must never change what an already-resident mesh renders, so the back-fill is the
/// slot's MULTIPLICATIVE IDENTITY where one exists:
///   * `AuxSlot0` (`{1, 0, 0, 1}`) -- the tangent-basis default: `xyz` is a usable axis and `w = +1` is the
///     handedness, so a normal map on a mesh that never authored a tangent still builds a valid frame;
///   * `AuxSlot2` (`{1, 1, 1, 1}`) -- opaque white, the identity a vertex-colour multiply needs;
///   * `AuxSlot1` / `AuxSlot3` (`{0, 0, 0, 0}`) -- zero. There is NO knowable neutral value for a
///     `TEXCOORD_1` or a baked semantic mask, and inventing one (say white) would state a false UV or a
///     false `Curvature == 1`. Zero is the honest "this mesh does not carry that channel" answer, and a
///     material that binds such a slot must tolerate it -- which is why the binding is the MATERIAL's
///     declaration and not a renderer default.
[[nodiscard]] constexpr FVec4 GetGpuDrivenAuxSlotDefault(std::uint32_t SlotIndex) noexcept
{
	switch (SlotIndex)
	{
	case 0u: return FVec4{ 1.0f, 0.0f, 0.0f, 1.0f };
	case 2u: return FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	default: break;
	}
	return FVec4{ 0.0f, 0.0f, 0.0f, 0.0f };
}

/// @brief The slots the CURRENT vertex interface can expose to a shader.
///
/// `Maho::GetVertexAttributeLocation` maps `EVertexAttributeType::Tangent` to `3` and `Color` to `5`, i.e.
/// exactly `AuxSlot0` and `AuxSlot2`. The two remaining locations (`4` and `6`) have no enumerator in
/// `<Render/VertexFactory.h>` yet -- `UV1` is a `Float2` and `BoneIndices` is a 4-byte skinning index, so
/// neither can carry a `Float4` slot without a lie in the data model. The pool therefore allocates ONLY the
/// slots it can really bind: a slot it could create a buffer for but never bind would be dead VRAM that
/// also makes "the mesh carries `AuxSlot1`" mean something it does not.
///
/// LIFTING THIS LIMIT is one additive change in `<Render/VertexFactory.h>` (`AuxSlot0..3 = 10..13` with
/// `GetVertexAttributeLocation` answering `3..6`); this constant, `FGPUDrivenVertexFactory`'s attribute
/// walk and the fragment stage's `location = 4/6` declarations are the three things that then grow.
inline constexpr std::uint32_t KGPUDrivenBindableAuxSlotMask = (1u << 0u) | (1u << 2u);

/// @brief `Mask` restricted to the slots the vertex interface can really bind.
[[nodiscard]] constexpr std::uint32_t GetGpuDrivenBindableAuxSlotMask(std::uint32_t Mask) noexcept
{
	return Mask & KGPUDrivenBindableAuxSlotMask;
}

/// @brief How many render-state buckets the visible set is partitioned into.
///
/// A bucket is a RENDER STATE, not a material. Gap #1 / 1.1 froze the meaning of the four windows to:
///   * `0` -- OPAQUE + MASKED (the `One / Zero` recipe, depth write ON; a masked surface `discard`s);
///   * `1` -- TRANSLUCENT (`SrcAlpha / OneMinusSrcAlpha`, depth write OFF);
///   * `2` -- ADDITIVE (`SrcAlpha / One`, depth write OFF);
///   * `3` -- PREMULTIPLIED alpha (`One / OneMinusSrcAlpha`, depth write OFF).
/// Buckets `2` and `3` used to be reserved ("TwoSided / Custom") and drawn with the opaque pipeline; the two
/// extra recipes cost ZERO shader changes because `K_BUCKETS` was always four.
///
/// The cull pass compacts each bucket into its own run of draw commands and its own counter, so the draw
/// stage issues ONE `DrawIndexedIndirectCount` per bucket instead of sorting the whole list on the GPU (an
/// O(N log N) sort for something a 4-way bucket partition does in O(N)).
inline constexpr std::uint32_t KGPUDrivenBucketCount = 4;

// ── The per-view counter block (`uCounts` in the cull / Phase-2 kernels) ─────────────────────────
//
// The FIRST words are frozen: `0..3` are the accepted-per-bucket counts (the draw stage reads them as the
// `DrawIndexedIndirectCount` arguments), and word 4 is the single shared DEFERRED queue counter. The tail
// words were APPENDED for NM-12 (silent bucket overflow) so no existing index moved:
//
//   [0 .. 3]  accepted per bucket          (read by `DrawIndexedIndirectCount`)
//   [4]       deferred queue entries       (one shared queue; `GetGpuDeferredCount`)
//   [5 .. 7]  reserved (were part of the original `K_BUCKETS * 2` block)
//   [8]       BucketOverflowCount          atomicAdd per command that did not fit its window
//   [9]       DeferredOverflowCount        atomicAdd per deferred entry that did not fit the queue
//   [10]      BackFaceCulledClusters       atomicAdd per cluster the normal cone rejected (NM-10, APPENDED)
inline constexpr std::uint32_t KGPUDrivenDeferredCountSlot = KGPUDrivenBucketCount; // == 4
inline constexpr std::uint32_t KGPUDrivenBucketOverflowSlot = KGPUDrivenBucketCount * 2u; // == 8
inline constexpr std::uint32_t KGPUDrivenDeferredOverflowSlot = KGPUDrivenBucketOverflowSlot + 1u; // == 9

/// @brief The cull's normal-cone rejection counter (NM-10): a `atomicAdd` per cluster the cone proved
///        back-facing. It lives in the SAME block as the other drained counters, so the CPU reads it with the
///        one non-blocking epoch-gated copy it already records and never needs a second readback.
inline constexpr std::uint32_t KGPUDrivenBackFaceCulledSlot = KGPUDrivenDeferredOverflowSlot + 1u; // == 10

/// @brief How many `uint32` words one view's counter block holds (the `uCounts` array extent).
inline constexpr std::uint32_t KGPUDrivenCountWordCount = KGPUDrivenBackFaceCulledSlot + 1u; // == 11

// The GLSL kernels spell these as the literal `#define K_BUCKETS 4` / `K_BUCKETS * 2u + 3u` (a shader
// cannot read a C++ constant), so a change to either side has to be mirrored by hand. Pinning the two
// numbers here is what turns a silent out-of-bounds `atomicAdd` into a compile error on the C++ side.
static_assert(KGPUDrivenBucketCount == 4u && KGPUDrivenDeferredOverflowSlot == 9u
		&& KGPUDrivenBackFaceCulledSlot == 10u && KGPUDrivenCountWordCount == 11u,
	"the cull kernels declare `uCounts[K_BUCKETS * 2u + 3u]` with K_BUCKETS == 4: keep them in sync");

/// @brief One instance the GPU scene renders this frame.
///
/// `BoundsCenter` / `BoundsRadius` are in WORLD space and are what the cull pass tests, so a caller must
/// publish a bound that really encloses the transformed mesh — a bound of radius 0 disables culling for
/// that instance (it is always drawn, which is the safe default).
struct FGPUDrivenInstanceDesc
{
	/// @brief Object-to-world transform (the shader multiplies positions by it).
	FMat4 Model = FMat4::Identity();

	/// @brief Linear RGBA multiplied into the fragment colour (alpha < 1 is returned as-is).
	FVec4 Tint{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief World-space centre of the culling bound.
	FVec3 BoundsCenter{};

	/// @brief World-space radius of the culling bound (`<= 0` means "always visible").
	float BoundsRadius = 0.0f;

	/// @brief Which registered mesh range this instance draws.
	std::uint32_t MeshId = KGPUDrivenInvalidMeshId;

	/// @brief Opaque per-instance payload the game may use to map a GPU draw back to its own object.
	std::uint32_t UserData = 0;

	/// @brief Which render-state bucket this instance belongs to (`0 .. KGPUDrivenBucketCount-1`).
	///
	/// Clamped by the plugin (an out-of-range value falls into the last bucket rather than being dropped),
	/// so a caller that never sets it lands in bucket 0 — one bucket, one draw, exactly the old behaviour.
	std::uint32_t Bucket = 0;

	/// @brief Which registered material shades this instance (`GetGPUDrivenMaterialRegistry()`).
	///
	/// `0` is the built-in default, so a caller that never sets it renders unchanged; an out-of-range id
	/// falls back to it instead of reading another material's record.
	std::uint32_t MaterialId = 0;

	/// @brief Plan B: publish this instance as ONE NanoMesh OBJECT instead of one cluster.
	///
	/// When `true`, `NanoHandle` names the registered asset and `MeshId` is ignored. The CPU scene keeps
	/// exactly ONE 112 B record for the object and the GPU expands its visible clusters. `false` (the
	/// default) is the historical behaviour, so an existing caller that never sets this field is byte-for-
	/// byte unchanged.
	bool bNanoObject = false;

	/// @brief The NanoMesh this object draws (valid only when `bNanoObject` is true).
	FGPUDrivenNanoMeshHandle NanoHandle{};
};

/// @brief How many views one frame may declare (main / shadow cascades / reflection probes).
///
/// EIGHT, not four: a frame that renders a real 4-cascade sun CSM publishes ONE depth-only caster view per
/// cascade AND the main colour view (5), plus room for a planar reflection / probe. Four was exactly enough
/// for "the main view + three cascade tiles", which is a shadow setup that silently loses its last cascade
/// because `SetViews` truncates at the cap instead of failing. Every array below is sized by this constant,
/// and a caller that publishes one view pays nothing for the extra capacity (the per-view buffers are
/// created lazily, per live view).
inline constexpr std::uint32_t KGPUDrivenMaxViews = 8;

/// @brief One view: the camera matrix, the frustum, the lighting and the targets it draws into.
///
/// A view is a (camera, target pair) tuple, so the SAME resident GPU scene can be culled and drawn for the
/// main camera, a shadow cascade and a planar reflection in one frame — each with its own visible list and
/// its own draw arguments, never sharing a count.
///
/// Plane convention (the same one `Frustum` tests use everywhere): `dot(Point, xyz) + w >= 0` is inside.
/// A plane array of all zeros culls nothing (every instance passes), which keeps a caller that only
/// wants the MDI path from having to author planes.
struct FGPUDrivenViewDesc
{
	/// @brief View * Projection of the camera this frame draws from.
	FMat4 ViewProj = FMat4::Identity();

	/// @brief Six inward planes: `{xyz = unit normal, w = d}`.
	FVec4 FrustumPlanes[KGPUDrivenFrustumPlaneCount]{};

	/// @brief Unit vector TOWARDS the light (the fragment shading term).
	FVec3 LightDir{ 0.35f, 0.86f, 0.36f };

	/// @brief Camera world position (used for the specular / fog term).
	FVec3 CameraPos{};

	/// @brief Persistent colour target this view draws into (must exist via `CreateOrResizeRenderTarget`).
	///
	/// IGNORED when `bDepthOnly` is true: a depth-only view owns no colour attachment at all.
	std::string_view ColorTargetName;

	/// @brief Persistent depth target this view draws into.
	std::string_view DepthTargetName;

	/// @brief `true` renders this view as a PURE POSITION depth pass (depth prepass / shadow map).
	///
	/// The view then binds exactly ONE vertex stream (`Position`, 8 B/vertex) through
	/// `EVertexFactoryPassType::PositionOnly`, uses a depth-only pipeline with no colour attachment and
	/// no fragment stage, and never touches `ColorTargetName`. It is the machine-checkable form of "the
	/// same `FMeshGeometry` can be drawn as `Default` by the opaque pass and as `PositionOnly` by a depth
	/// prepass without paying for the three streams it never reads".
	bool bDepthOnly = false;

	/// @brief Whether Phase 1 clears Color/Depth before drawing (`true` by default for standalone tests;
	///        set `false` when an upstream Setup pass such as `RenderKit.SceneClearPass` already cleared
	///        the targets with the project's backdrop colour).
	///
	/// `true` is the safe standalone default: a process that installs only `GPUDriven` gets a defined
	/// image instead of whatever the swapchain happened to contain. A game pipeline clears ONCE in its
	/// own `Setup` stage (the window backplate) and then asks every 3D view to `Load`, so the deep
	/// blue-grey backdrop survives the geometry pass -- which is what makes "the frame is the backdrop
	/// plus the scene" observable from a captured image.
	bool bClearTargets = true;

	/// @brief `true` enables the Nanite-style Visibility Buffer pipeline for this view.
	///
	///   Pass 1 (`GPUDriven.VisBuffer`): rasterizes visible clusters into an `R32G32_UInt` Visibility Buffer
	///     (`r = InstanceId + 1`, where `0` = sky/empty; `g = (MeshRangeId << 16) | (TriangleId & 0xFFFF)`)
	///     with hardware depth testing — ZERO material / texture / lighting work during rasterization. The
	///     pass does its own software vertex pull (four Set 0 storage buffers) and draws an IDENTITY index
	///     buffer, which is how it derives the triangle index without `gl_PrimitiveID` (that builtin declares
	///     the SPIR-V `Geometry` capability, which a Vulkan device without the `geometryShader` feature must
	///     reject — the engine's RHI does not enable it, and this plugin may not change the RHI).
	///   Pass 2 (`GPUDriven.VisResolve`): a full-screen GRAPHICS pass (`Draw(3, 1, 0, 0)`) that reads the
	///     visibility buffer with `texelFetch`, fetches the three indices and the three quantized vertices
	///     from the pool buffers, computes exact perspective-correct barycentrics plus the ANALYTICAL
	///     screen-space `dUV/dx, dUV/dy`, and shades each visible pixel ONCE (zero 2x2 quad overdraw!). It is
	///     a graphics pass — not a compute pass — because the colour target is not guaranteed to carry the
	///     `Storage` usage bit.
	///
	/// The mode is only honoured on a device that really executes indirect draws and exposes the bindless
	/// albedo table (HighEnd / Desktop), and only while the live material count fits the resolve's inline
	/// block (32); anywhere else the view falls back to the existing Forward path silently, so the same scene
	/// description renders on both tracks.
	///
	/// Note: `GPUDriven` still knows ZERO about `VirtualTexture` — the Visibility Buffer texture and the pool
	/// buffers are also exposed through `IGPUDrivenVisibilityAccess`, so ANY external shading pass can consume
	/// them directly without linking a single `GPUDriven` type.
	bool bUseVisibilityBuffer = false;

	// ── APPENDED ABI (every field defaults to the pre-existing behaviour) ───────────────────────────
	//
	// Everything below was added AFTER `bUseVisibilityBuffer`, so a consumer that aggregate-initialises this
	// struct keeps byte-identical behaviour: `false` / `0` / an invalid handle reproduce exactly what the
	// plugin did before these fields existed.

	/// @brief `true` emits PHYSICAL LINEAR HDR instead of the legacy `pow(1/2.2)`-encoded LDR colour.
	///
	/// The legacy path writes `pow(clamp(Linear, 0, 1), 1/2.2)` into the caller's target. That is correct
	/// for a demo that displays the target directly, and WRONG for a caller that composites the geometry
	/// into an HDR scene a tone mapper later gamma-encodes (the double gamma lifts a 0.05 shadow to 0.26,
	/// which is the "the whole image looks like it is behind a sheet of milk" symptom).
	///
	/// When this is `true` the fragment stage:
	///   - sRGB-DECODES a bindless albedo texture (`pow(Albedo, 2.2)`), because the material ABI authors
	///     its albedo gamma-encoded;
	///   - lights with a PHYSICAL HEMISPHERE sky model (a 0.10 ground / 0.14 sky ambient, i.e. 8-10x darker
	///     than the direct sun) instead of the flat `0.22 + 0.78 * NdotL` grey wash;
	///   - writes `max(Color, 0)` with NO `pow` and NO upper clamp, so a real HDR value survives.
	/// Default `false` keeps `RHIDemo` / `AgentHost` pixel-for-pixel unchanged.
	bool bLinearOutput = false;

	/// @brief `true` makes a depth-only view use a STANDARD `[0, 1]` depth range (`LessOrEqual`).
	///
	/// The engine is Reverse-Z (`Greater`, clear `0.0`). A classic orthographic CSM light matrix is NOT:
	/// it is `[0, 1]` with the NEAR plane at `0`, so it must compare with `LessOrEqual` and clear to
	/// `1.0`. Default `false` keeps the Reverse-Z contract of every existing depth pass.
	bool bStandardDepthCompare = false;

	/// @brief `true` bakes the CSM constant + slope depth bias into the depth-only pipeline.
	///
	/// A shadow caster is rasterised from the LIGHT, so its depth is compared against a receiver a texel
	/// away: without a bias the terrain shadows itself with acne. Default `false` (no bias) keeps the
	/// existing depth prepass bit-exact.
	bool bDepthBias = false;

	/// @brief OPTIONAL cascade shadow atlas (a `2 x 2` tile grid: 4 cascades in ONE texture).
	///
	/// Ignored unless `ShadowCascadeCount > 0`. The tiles are addressed as
	/// `uv = (tileXY + localUv) * 0.5`, matching `Atmosphere`'s `AtmosphereShadowAtlasUv`, so the same
	/// atlas can be sampled by the terrain, the water and the volumetric fog. The atlas is a STANDARD
	/// `[0, 1]` depth map (near `0`, far `1`) rendered with `bStandardDepthCompare` + `bDepthBias`.
	FRHITextureHandle ShadowAtlas{};

	/// @brief World -> light-clip matrix per cascade (`ShadowCascadeCount` entries are read).
	FMat4 ShadowViewProj[4]{};

	/// @brief `x` = the cascade's far view distance (metres); `yzw` reserved.
	///
	/// A receiver at view distance `d` picks the FIRST cascade with `d <= Splits[c].X`, exactly like
	/// `AtmosphereSelectCascade`, so the geometry pass and the fog agree about which cascade owns a pixel.
	FVec4 ShadowSplits[4]{};

	/// @brief How many cascades of `ShadowAtlas` / `ShadowViewProj` are live (`0` = no shadow sampling).
	std::uint32_t ShadowCascadeCount = 0u;

	/// @brief `0..1` multiplier on the shadow term (`1` = the atlas is fully trusted).
	float ShadowStrength = 1.0f;

	/// @brief How much the shadowed direct term is lifted so a shadow reads as "in shadow", not "black".
	float ShadowAmbient = 0.0f;

	/// @brief OPTIONAL sub-viewport of the target this view rasterises into.
	///
	/// All four are INCLUSIVE pixel edges INCLUSIVE-origin: `(ViewportX, ViewportY)` is the top-left. A
	/// `ViewportWidth == 0` or `ViewportHeight == 0` means "the whole target", which is what every
	/// pre-existing caller gets. This is what lets FOUR cascades render into the four `1024 x 1024`
	/// quadrants of one `2048 x 2048` 2x2 atlas WITHOUT clearing each other: the render area is still the
	/// whole texture (so `bClearTargets == false` preserves the other three tiles) while the rasteriser is
	/// scissored to this quadrant.
	std::uint32_t ViewportX = 0u;
	std::uint32_t ViewportY = 0u;
	std::uint32_t ViewportWidth = 0u;
	std::uint32_t ViewportHeight = 0u;

	// ── W3-4 / NM-18: the per-view LOD scale (APPENDED, default `1` == the pre-existing behaviour) ────
	//
	// The LOD cut used to derive its projection scale from `abs(ViewProj[1][1])` for EVERY view, which is
	// meaningless for an orthographic sun cascade: a CSM caster then cut its LOD by comparing two unrelated
	// numbers, and the shadow cascades either lost all their resolution or exploded in cost. UE solves this
	// with a per-view `LODScale` / `LODScaleHW` pair (`NaniteClusterCulling.usf:300-335`): the main view
	// publishes `1`, a cascade publishes its own (smaller) bias, and the cut stays continuous.

	/// @brief Per-view multiplier on the Cluster-LOD error budget (`1` = the main view's setting).
	///
	/// `LODScale > 1` selects FINER geometry in this view, `< 1` coarser. A CSM cascade usually publishes a
	/// value derived from `cascadeResolution / screenResolution`, so the shadow's geometric detail follows its
	/// own texel density instead of the camera's.
	float LodScale = 1.0f;

	/// @brief Per-view multiplier on the HW/SW raster split's `EdgeLength` threshold (NM-10; `1` = default).
	///
	/// Larger values push MORE clusters to the software rasteriser (its per-cluster cost is fixed, so it wins
	/// as soon as a cluster's triangles get small in THIS view's pixels).
	float LodScaleHW = 1.0f;

	/// @brief `true` when `ViewProj` is an ORTHOGRAPHIC projection (a CSM caster, a top-down capture).
	///
	/// The flag is published explicitly instead of being sniffed from `ViewProj[3][3]` because the RHI also
	/// accepts a projection with a `1` in that slot that is not a pure ortho matrix; with the flag the module
	/// can pick the ortho projection / LOD variants deterministically, and a wrong flag can only be the
	/// caller's own mistake rather than a silent mis-detection.
	bool bOrthographic = false;

	/// @brief The view's NEAR distance in metres (`0` = derive nothing; the cull then uses the far-safe path).
	///
	/// The exact sphere projection needs it to clip a sphere that crosses the near plane
	/// (`NaniteHZBCull.ush:598-638`). `0` is legal: the cull then keeps the conservative 8-corner path for a
	/// near-crossing bound instead of dividing by an unknown plane.
	float NearPlane = 0.0f;

	// ── Stage 3 / W3-4: the OPTIONAL Thin Normal+Roughness auxiliary target (APPENDED) ─────────────
	//
	// The unified 3A pipeline needs ONE cheap geometric auxiliary for its material shading (the deferred /
	// clustered-forward resolve wants a per-pixel normal + roughness, not a full G-buffer). A dedicated
	// `R16G16B16A16_SFloat` (8 B/px) or `R8G8B8A8_UNorm` (4 B/px, octahedral normal + roughness) target is
	// 4-8x cheaper than the classic 4-target G-buffer, and it is the ONLY extra attachment the visibility
	// resolve needs.
	//
	// Contract: an INVALID handle (the default) means "single RT" -- the resolve writes `ColorTargetName`
	// only, which is byte-identical to the pre-Wave-3 behaviour, so every existing test keeps its exact
	// resource count and its exact pixels. When a valid handle IS published, the resolve writes the same
	// colour as before AND the auxiliary, so a caller that adopts the target cannot perturb the image.
	FRHITextureHandle ThinNormalRoughnessTarget{};

	/// @brief The FORMAT of `ThinNormalRoughnessTarget` (APPENDED, default `R16G16B16A16_SFloat`).
	///
	/// The resolve has to compile a pipeline against the attachment's real format, and `IRHI` deliberately
	/// exposes no "what format is this handle" query (a handle is a value, not an object). The caller is
	/// therefore the source of truth: publish the format here whenever it is not the documented
	/// `R16G16B16A16_SFloat` (an `R8G8B8A8_UNorm` octahedral-normal + roughness target, for instance), or the
	/// pipeline and the attachment would disagree -- which is a validation error, not a picture.
	ERHIFormat ThinNormalRoughnessFormat = ERHIFormat::R16G16B16A16_SFloat;

	// ── Stage 3 / 3A HDR: the PHYSICAL scene environment (APPENDED) ─────────────────────────────────
	//
	// Everything below was appended AFTER `ThinNormalRoughnessFormat`, so a caller that aggregate-initialises
	// this struct keeps byte-identical behaviour. They are consumed ONLY by the `bLinearOutput == true`
	// fragment branch (the physical Cook-Torrance GGX path): the legacy `pow(1/2.2)`-encoded branch reads
	// none of them, which is why `RHIDemo` / `AgentHost` stay pixel-for-pixel unchanged even though the
	// fields exist on every view.
	//
	// Units are PHYSICAL, exactly like the engine's `Atmosphere` / `PostProcess` blocks:
	//   - a colour is LINEAR radiance (never sRGB), so it can be added to a GGX lobe without decoding;
	//   - `SunIntensity` is a multiplier on `SunColor` (1.0 == "the sun's own radiance"), so a caller may
	//     scale the whole daylight without re-authoring the colour;
	//   - a distance is METRES, a density is 1/metre.

	/// @brief Linear RGB of the directional (sun) light.
	FVec3 SunColor{ 1.0f, 0.96f, 0.88f };

	/// @brief Multiplier on `SunColor` (1.0 == the colour is used verbatim as the sun's radiance).
	float SunIntensity = 3.14f;

	/// @brief Linear RGB radiance of the sky hemisphere (the indirect upper hemisphere).
	FVec3 SkyColor{ 0.55f, 0.72f, 0.95f };

	/// @brief Multiplier on `SkyColor` (the IBL's upper-hemisphere weight).
	float SkyIntensity = 0.55f;

	/// @brief Linear RGB radiance bounced off the ground (the indirect lower hemisphere).
	FVec3 GroundBounceColor{ 0.22f, 0.20f, 0.18f };

	/// @brief Linear RGB of the exponential height fog's ambient inscattering.
	FVec3 FogColor{ 0.50f, 0.54f, 0.56f };

	/// @brief Sea-level fog density (1/metre). `0` (the default) disables the fog term entirely.
	float FogDensity = 0.0f;

	/// @brief Density e-folding rate (1/metre): density(y) = D0 * exp(-Falloff * (y - BaseHeight)).
	float FogHeightFalloff = 0.2f;

	/// @brief No fog inside this camera distance (metres) -- keeps the near field clear.
	float FogStartDistance = 20.0f;

	/// @brief World height (metres) where the density equals `FogDensity`.
	float FogBaseHeight = 0.0f;

	/// @brief `true` makes the physical branch sum this frame's LOCAL lights (`SetSceneLights`) on top of
	///        the sun + IBL terms.
	///
	/// The lights are read from the SAME resident `ClusteredLights` buffer the `GPUDriven.ClusteredLightCull`
	/// kernel bins (`GetClusteredLightBuffer()`), so the opaque geometry and every other consumer of that
	/// buffer shade from one record. Default `false`: a view that never published lights pays neither the
	/// descriptor nor the loop, which is what keeps every pre-existing frame identical.
	bool bEnableClusteredLights = false;

	/// @brief The NAME of the persistent target `ShadowAtlas` points at (APPENDED, default: none).
	///
	/// Publishing the name is what lets the shadowed view be a CITIZEN OF THE FRAME GRAPH instead of a
	/// raw-handle consumer: the plugin imports the SAME named target the cascade passes write into, so
	/// the RDG records the `DepthStencilAttachment -> ShaderRead` barrier and the read-after-write edge
	/// between "the cascades rasterised the atlas" and "the opaque pass samples it". Without it the
	/// sampler is bound to an image whose layout the graph believes is still an attachment (the exact
	/// `VUID-vkCmdDraw-None-09600` a validation-enabled device reports).
	///
	/// An EMPTY name keeps the pre-existing contract exactly: the raw handle is bound with no declared
	/// dependency, which is what a caller that owns its atlas OUTSIDE the renderer (a baked shadow map,
	/// an editor preview) has always wanted. Default `{}` therefore reproduces the old behaviour.
	std::string_view ShadowAtlasTargetName{};
};

/// @brief One in-place instance update: the slot to overwrite plus the new value.
///
/// The delta form of `SetInstances`. A world that moves a handful of objects per frame must not re-upload a
/// 100k-entry table: it publishes only the entries that actually changed, and the plugin scatters them into
/// the resident GPU scene. `Index` is the position in the table published by `SetInstances` (or by an
/// earlier update), so the caller owns that mapping.
struct FGPUDrivenInstanceUpdate
{
	/// @brief Target row in the GPU scene (`>= InstanceCount` is ignored, never clamped onto another row).
	std::uint32_t Index = 0;

	/// @brief The new value for that row.
	FGPUDrivenInstanceDesc Instance{};
};

/// @brief What the GPU actually did last frame (the observable that proves culling ran).
struct FGPUDrivenFrameStats
{	/// @brief Instances published by `SetInstances`.
	std::uint32_t Instances = 0;

	/// @brief Mesh ranges registered in the pool.
	std::uint32_t MeshRanges = 0;

	/// @brief Draw commands the cull pass wrote (== `Visible` when the count buffer was read back).
	std::uint32_t DrawCalls = 0;

	/// @brief Instances the cull pass kept (`0` until `GetGpuVisibleCount` read the counter back).
	std::uint32_t Visible = 0;

	/// @brief How many rows the GPU scene had scattered into it last frame (`0` when nothing changed).
	///
	/// The observable behind the "delta, not full re-upload" claim: a steady-state frame that only moves ten
	/// objects must report `10`, and a frame with no change must report `0` (and record no scatter pass).
	std::uint32_t Scattered = 0;

	// ── NM-12: the "geometry was dropped" observables (appended; `0` on every healthy frame) ────────

	/// @brief How many draw commands a per-bucket command window refused last frame because it was full.
	///
	/// This is the counter that turns "the picture is missing a chunk and nothing says why" into a number.
	/// The cull pass used to `return` on `Slot >= capacity` and silently drop the geometry; it now bumps
	/// `uCounts[BucketOverflowSlot]` first, and this frame-boundary drain reports it. A non-zero value means
	/// the effective bucket capacity (`GetBucketCapacity`) is below this frame's peak per-bucket demand, and
	/// the module raises it by `ceil(peak * 1.25)` for the next frame (unless `SetBucketCapacityOverride`
	/// has PINNED the capacity: then the caller owns the number and the overflow is reported as-is).
	std::uint32_t BucketOverflowCount = 0;

	/// @brief How many DEFERRED queue entries were refused last frame because the queue was full.
	///
	/// The same class of defect on the Phase-2 recovery queue: an instance the previous frame's pyramid
	/// occluded could not be re-tested, so it is not drawn this frame. Also non-zero only under capacity
	/// pressure.
	std::uint32_t DeferredOverflowCount = 0;

	/// @brief How many counter drains were REFUSED last frame because their epoch was not complete yet.
	///
	/// The delayed-counter channel never blocks: when the frame that filled a counter block has not been
	/// observed complete, the drain is skipped, this counter is bumped and the same block is retried next
	/// frame. A steadily non-zero value means the ring is deeper than the stats cadence.
	std::uint32_t DeferredDrains = 0;

	// ── B2b-1: the DYNAMIC mesh window (APPENDED after every pre-existing field) ────────────────────

	/// @brief How many pool windows were REWRITTEN (MONOTONE, never reset per frame).
	///
	/// The observable behind "a skinned mesh is a DYNAMIC mesh, not a re-registration": a frame that
	/// pushes one deformed vertex buffer reports `+1` while `MeshRanges` stays constant (no
	/// `RegisterMesh`, no pool growth).
	///
	/// TWO producers bump it, because both really rewrite a window and a consumer wants ONE answer to
	/// "did this mesh's geometry change this frame":
	///   - `UpdateMeshVertices` (the CPU reference path, kept for RHIDemo's V5-V7 windows and an external
	///     CPU dynamic mesh), and
	///   - `GPUDriven.PackSkinnedPool` (the SHIPPING character path): the pass bumps it once per packed
	///     window when its plan is built, i.e. on the frame thread, so the value is not a race with the
	///     worker that executes the dispatch.
	///
	/// A refused call -- unknown id, count mismatch, non-finite value -- increments NOTHING: it leaves the
	/// window and this counter untouched (see `UpdateMeshVertices` / `EnqueueSkinnedPoolPack`).
	///
	/// APPENDED at the END and `uint64` on purpose: it is the widest field in the struct, so inserting it
	/// anywhere earlier would introduce padding and shift every field after it, which would silently break
	/// an already-built consumer that reads this value BY LAYOUT (the `offsetof` pin right below proves the
	/// eight `uint32` offsets above did not move).
	std::uint64_t MeshVertexUpdates = 0;
};

// The frame stats cross the DLL boundary BY VALUE, and a consumer compiled against an older header maps
// its fields by offset. Appending `MeshVertexUpdates` must therefore be provably offset-preserving: the
// last two pre-existing fields stay at 24 / 28, and the appended counter lands at 32 (the struct was
// exactly 32 B of `uint32`s, so no padding was introduced in front of it either).
static_assert(offsetof(FGPUDrivenFrameStats, DeferredOverflowCount) == 24
		&& offsetof(FGPUDrivenFrameStats, DeferredDrains) == 28
		&& offsetof(FGPUDrivenFrameStats, MeshVertexUpdates) == 32
		&& sizeof(FGPUDrivenFrameStats) == 40,
	"FGPUDrivenFrameStats is a BY-VALUE ABI: `MeshVertexUpdates` is APPENDED, so every pre-existing field "
	"must keep its offset (24 / 28) and the struct grows to exactly 40 B");

/// @brief The TLAS hierarchy's counters: the observable that proves the acceleration structure is LIVE.
///
/// `bActive` is the single answer to "is the hierarchical path really running this frame?": it is true
/// only when the `SpatialAccel` plugin is installed, the caller left `SetHierarchicalCullingEnabled(true)`
/// and a TLAS was built AND uploaded to the device. Everything else in this struct is then a real counter
/// of the resident tree -- never a re-derivation.
///
/// `RefitCount` vs `RebuildCount` is the "delta, not a rebuild" contract in observable form: a frame that
/// only MOVES objects (`UpdateInstances`) bumps `RefitCount` and leaves the node array's topology (and
/// `NodeCount`) untouched, while a wholesale `SetInstances` bumps `RebuildCount`.
struct FGPUDrivenBvhStats
{
	/// @brief Internal nodes in the resident TLAS (`0` when the hierarchy is inactive).
	std::uint32_t NodeCount = 0;

	/// @brief Instances (primitives) the TLAS addresses.
	std::uint32_t PrimCount = 0;

	/// @brief How many in-place `RefitBvh` calls have run (monotone).
	std::uint32_t RefitCount = 0;

	/// @brief How many full `BuildDynamicLBVH` calls have run (monotone).
	std::uint32_t RebuildCount = 0;

	/// @brief `true` when this frame's cull is really gated by the hierarchy (see above).
	bool bActive = false;
};

/// @brief The virtual-geometry page pool's counters (the observable that proves streaming ran).
///
/// Every number is a direct counter of the resident pool, never a re-derivation: `ResidentPages` counts
/// the pages whose windows are live RIGHT NOW (the Root Page of every asset included, because it is never
/// evicted), and `StreamedInPages` / `EvictedPages` are monotone totals, so a test can assert that a page
/// really went in and later really went out.
struct FGPUDrivenStreamingStats
{
	/// @brief Pages whose geometry is in the physical pool right now (never more than `TotalPages`).
	std::uint32_t ResidentPages = 0;

	/// @brief Pages registered by every live `RegisterStreamingNanoMesh` asset.
	std::uint32_t TotalPages = 0;

	/// @brief Monotone total of pages that were streamed IN from their `VFS` byte range.
	std::uint64_t StreamedInPages = 0;

	/// @brief Monotone total of pages LRU-evicted out of the physical pool.
	std::uint64_t EvictedPages = 0;

	/// @brief Monotone total of GPU feedback requests the CPU consumed.
	std::uint64_t FeedbackRequestsTotal = 0;

	/// @brief Bytes the resident pages occupy in the physical pool.
	std::uint64_t PoolUsedBytes = 0;

	/// @brief The budget `SetGeometryPoolBudgetBytes` was set to.
	std::uint64_t PoolBudgetBytes = 0;

	// ── W0.3 / NM-06: the COMPRESSED (v3) page-payload observables (APPENDED) ─────────────────────
	//
	// These two are the machine-checkable form of "the v3 payload really is wired into the streaming
	// path, and it really is smaller": a v3 page is decoded by `DecodeNanoMeshPageV3` from its own
	// self-contained `"NMPG"` block, so the module can count the decodes it performed and the bytes it
	// did NOT read compared with what the same page costs in the legacy v2 form.

	/// @brief Monotone count of pages installed from a v3 (compressed, self-contained) payload.
	///
	/// A v2 page never increments this, which is what lets an acceptance run assert "the v3 path ran"
	/// instead of "the asset had a version field".
	std::uint64_t V3PagesDecoded = 0;

	/// @brief Monotone bytes saved by reading v3 page blocks instead of their legacy v2 payloads.
	///
	/// The baseline is `LegacyPageDiskBytes`: the page's bare index run PLUS the full uncompressed
	/// vertex streams (position / normal / UV0 floats) a v2 page needs to install the same geometry.
	std::uint64_t V3DiskBytesSaved = 0;
};

/// @brief The W3-4 observables: the node layer, the precise cull, the SW raster, the material bins and the
///        batched streaming install.
///
/// Every field is a counter the module really increments (never a re-derivation), so an acceptance run can
/// attribute a regression to a mechanism instead of a frame time. The SWITCHES are reported alongside their
/// counters on purpose: "the feature is on but it did nothing this frame" is a distinct, debuggable state from
/// "the feature is off".
struct FGPUDrivenWave3Stats
{
	// ── NM-02: the 4-wide node layer + persistent traversal ──────────────────────────────────
	bool          bHierarchyTraversal = false; ///< The caller's switch (`SetHierarchyTraversalEnabled`).
	bool          bHierarchyActive    = false; ///< The switch AND a resident node table AND a recorded pass.
	std::uint32_t HierarchyNodes      = 0;     ///< Nodes uploaded across every registered asset.
	std::uint32_t HierarchyAssets     = 0;     ///< Assets whose node table is resident.
	std::uint32_t HierarchyVisited    = 0;     ///< Nodes the last traversal touched (GpuToCpu counter).
	std::uint32_t HierarchyRejected   = 0;     ///< Subtree rejects the last traversal proved.
	std::uint32_t CullThreadsFlat     = 0;     ///< Threads a flat per-cluster cull would launch this frame.
	std::uint32_t CullThreadsHierarchy = 0;    ///< Threads the node traversal really launched this frame.

	// ── NM-13 / NM-10 / NM-18: the precise cull ─────────────────────────────────────────────
	bool          bPreciseProjection  = true;  ///< Exact sphere footprint + HZB mip (vs the 8-corner AABB).
	std::uint32_t PreciseCullViews    = 0;     ///< Views culled with the precise projector this frame.
	std::uint32_t BackFaceCulledClusters = 0;  ///< Clusters the normal cone rejected (GpuToCpu counter).
	std::uint32_t OrthographicViews   = 0;     ///< Views whose LOD ran in the ortho (CSM) variant.

	// ── NM-10 / NM-16: HW/SW split, VisBuffer64 and the depth target bridge ─────────────────
	bool          bSwRaster           = false; ///< The caller's switch (`SetSwRasterEnabled`).
	std::uint32_t SwClusterCount      = 0;     ///< Clusters the cull classified into the SW bucket.
	std::uint32_t HwClusterCount      = 0;     ///< Clusters the cull classified into the HW bucket.
	std::uint32_t SwRasterPixels      = 0;     ///< Pixels the SW rasteriser wrote (GpuToCpu counter).
	std::uint64_t VisBuffer64Bytes    = 0;     ///< Bytes of the resident `R32G32_UInt`-equivalent VisBuffer64.
	bool          bEmitDepthTargets   = false; ///< `GPUDriven.EmitDepthTargets` ran this frame.
	std::uint64_t EmittedDepthPixels  = 0;     ///< Pixels the bridge wrote into hardware depth.

	// ── NM-16b/c: material tile binning + 2x2 quad shading ──────────────────────────────────
	bool          bMaterialTileBinning = false; ///< The caller's switch.
	std::uint32_t MaterialBins        = 0;     ///< Bins that received at least one pixel this frame.
	std::uint32_t MaterialBinsDispatched = 0;  ///< Non-empty bins the resolve was recorded for.
	std::uint32_t MaterialCeiling      = 0;    ///< Live materials the resolve can shade (0 = the inline 32).
	bool          bLodDither           = false; ///< The optional NM-20 transition dither.

	// ── NM-04 / NM-05: batched, asynchronous streaming ──────────────────────────────────────
	std::uint32_t StreamRequestsMerged = 0;    ///< Raw feedback requests folded into page ranges.
	std::uint32_t StreamReadJobsQueued = 0;    ///< Async `ReadFileRange` jobs posted to the task system.
	std::uint32_t StreamReadJobsDone   = 0;    ///< ... and completed (a delta, not a total).
	std::uint32_t StreamInstallBatches = 0;    ///< Install batches applied (uninstall-first ordering).
	std::uint32_t StreamUninstalls     = 0;    ///< Pages uninstalled by those batches.
	std::uint32_t StreamInstalls       = 0;    ///< Pages installed by those batches.
	std::uint64_t StreamDirtyRangeBytes = 0;   ///< Range-table bytes re-uploaded (must be a DELTA).
	std::uint32_t StreamPageMapHits    = 0;    ///< O(1) `Cluster -> Page` lookups served from the map.

	// ── Wave 3 GPU PASS observables (APPENDED: every one of them reports a RECORDED pass) ────
	//
	// Every field below answers "did the pass really record this frame?" for ONE mechanism, and it is set by
	// the recording path itself -- never re-derived from a switch. That distinction is the Zero Silent
	// Failure contract: "the caller turned it on but the pass did not record" (no support, no resident table,
	// no target) is a DIFFERENT, debuggable state from "the caller left it off", and `bSwRaster` /
	// `bHierarchyTraversal` above still carry the raw switch value.
	std::uint32_t HierarchyDispatchThreads = 0; ///< Threads `GPUDriven.HierarchyCull` really dispatched.
	std::uint32_t FlatEquivalentThreads    = 0; ///< Threads the flat per-cluster cull would have dispatched.
	bool          bSwRasterActive          = false; ///< `GPUDriven.SwRaster` recorded this frame.
	std::uint32_t SwRasterizedClusters     = 0;    ///< SW-classified clusters (the drained cull counter).
	std::uint32_t HwRasterizedClusters     = 0;    ///< HW-classified clusters (the four drained buckets).
	bool          bMaterialClassifyActive   = false; ///< `GPUDriven.MaterialClassify` recorded this frame.
	std::uint32_t MaterialTileBinEntries    = 0;    ///< `(tile, bin)` entries the classify pass emitted.
	bool          bThinNormalRoughnessActive = false; ///< the auxiliary-resolve pass recorded this frame.
	bool          bClusteredLightsActive    = false; ///< `GPUDriven.ClusteredLightCull` recorded this frame.
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenWave3Stats>,
	"the Wave-3 stats cross the DLL boundary by value: they must stay a POD");

// ── UE 5.6 Nanite plan B: 1 Object = 1 Instance + a bounded layer-synchronous GPU BFS ─────────────
//
// The pre-plan-B path expanded ONE NanoMesh object into ONE INSTANCE PER CLUSTER on the CPU. A factory
// level with ~11k objects and ~130 clusters each therefore asked the GPU scene for >1.4M 112 B records
// per frame -- a complexity-class error (see `docs/ue_distill/NANITE_UE56_DISTILL.md` §2.4 / §6.4), not
// a "slow loop". This path publishes ONE 112 B instance per object (`bNanoObject`) and lets the GPU
// expand the visible clusters through a bounded 14-level BFS.
//
// The flag lives in the HIGH bits of the instance's material word (`Meta.w`), while the material id
// stays in the low 16 bits and the NanoMesh node-table slot rides ABOVE it. That keeps
// `FGPUDrivenInstanceGpu` at exactly 112 B (no new field, no `static_assert` change) and lets the three
// shaders that read the material mask it with `KInstanceMaterialMask`.
//
// ── THE 32-BIT ALLOCATION OF `Meta.w` (the ONE table every reader must obey) ────────────────────────
//
//   bits  0..15 (16 bits)  `MaterialId`                     `KInstanceMaterialMask      = 0xFFFFu`
//   bits 16..27 (12 bits)  `NanoSlot + 1`                   `KInstanceNanoSlotMask      = 0xFFFu`
//                           ^ ZERO is the "not a NanoObject" sentinel, so the slot itself is 1-based and
//                             the encodable range is 1..4095.
//   bit  28                `KInstanceFlagMaskedAlphaClip`   (1u << 28u)
//   bit  29                `KInstanceFlagWorldPositionOffset` (1u << 29u)
//   bit  30                `KInstanceFlagNanoObject`        (1u << 30u)
//   bit  31                reserved (no reader, no writer)
//
// WHY 12 BITS AND NOT 8 -- the bug this table ends: the slot used to be masked with `0xFFu` at BOTH the
// writer (`GPUDrivenModule.cpp` packs `(NanoSlot + 1) << 16`) and the readers (`GPUDrivenShaders.h` unpacks
// `>> 16 & 0xFFu`). A converted factory level registers 757+ distinct sub-meshes, so every slot from 255 up
// (well over two thirds of them) silently wrapped modulo 256 at the reader:
//   * slot 255 -> `(255 + 1) & 0xFF == 0` -> the `Slot == 0` guard DROPPED the object from the frame;
//   * slot >= 256 -> the object was expanded through SOMEONE ELSE's node table, i.e. it was drawn with a
//     completely unrelated mesh's clusters (the "buildings have the wrong shape" report).
// The same 8-bit window ALSO collided with `KInstanceFlagMaskedAlphaClip` / `...WorldPositionOffset`, which
// used to sit at bits 24 / 25 -- inside bits 16..25 the slot used to occupy. Both halves are fixed here:
// the slot owns 12 clean bits and the two raster flags moved to 28 / 29, above it and below the NanoObject
// bit. `KMaxHierarchyAssetSlots` (`GPUDrivenInternal.h`) is the CAPACITY half of the same contract.
inline constexpr std::uint32_t KInstanceFlagNanoObject = 1u << 30u;
inline constexpr std::uint32_t KInstanceNanoSlotShift  = 16u;
inline constexpr std::uint32_t KInstanceNanoSlotMask   = 0xFFFu;
inline constexpr std::uint32_t KInstanceMaterialMask   = 0xFFFFu;

/// @brief The largest `NanoSlot` the 12-bit window can carry (its 1-based encoding tops out at `0xFFFu`).
inline constexpr std::uint32_t KInstanceMaxNanoSlot = KInstanceNanoSlotMask - 1u;

/// @brief Packs a ZERO-BASED `NanoSlot` into the instance word (the ONLY writer of bits 16..27).
///
/// `Slot + 1` because `0` is the "this instance is not a NanoObject" sentinel: a slot-0 asset would
/// otherwise be indistinguishable from a whole-mesh instance. A slot past `KInstanceMaxNanoSlot` is
/// REJECTED (`0`) rather than silently masked, because a wrapped slot is an object drawn with a stranger's
/// geometry -- the failure mode this encoding exists to end.
[[nodiscard]] constexpr std::uint32_t PackInstanceNanoSlot(std::uint32_t Slot) noexcept
{
	if (Slot > KInstanceMaxNanoSlot)
	{
		return 0u;
	}
	return ((Slot + 1u) << KInstanceNanoSlotShift) & (KInstanceNanoSlotMask << KInstanceNanoSlotShift);
}

/// @brief Unpacks the ZERO-BASED `NanoSlot` of an instance word, or `KGPUDrivenInvalidMeshId` for none.
///
/// The exact inverse of `PackInstanceNanoSlot`, and the CPU twin of the two GLSL sites that read it
/// (`KNanoInstanceCullShader` / `KNanoNodeBfsShader`). `KGPUDrivenInvalidMeshId` (not `0`) is the "not a
/// NanoObject" answer so a caller cannot confuse "no slot" with "slot 0".
[[nodiscard]] constexpr std::uint32_t UnpackInstanceNanoSlot(std::uint32_t InstanceWord) noexcept
{
	const std::uint32_t Encoded = (InstanceWord >> KInstanceNanoSlotShift) & KInstanceNanoSlotMask;
	return (Encoded == 0u) ? KGPUDrivenInvalidMeshId : (Encoded - 1u);
}

static_assert(PackInstanceNanoSlot(0u) == (1u << 16u) && PackInstanceNanoSlot(254u) == (255u << 16u)
		&& PackInstanceNanoSlot(255u) == (256u << 16u) && PackInstanceNanoSlot(2047u) == (2048u << 16u)
		&& PackInstanceNanoSlot(4094u) == (4095u << 16u) && PackInstanceNanoSlot(4095u) == 0u
		&& PackInstanceNanoSlot(70000u) == 0u,
	"the NanoSlot codec must carry every slot of a 2048-entry hierarchy table WITHOUT wrapping: 255 and "
	"256 are the two values the old 8-bit window got wrong, and 4095 is the hard ceiling of 12 bits");

static_assert(UnpackInstanceNanoSlot(PackInstanceNanoSlot(0u)) == 0u
		&& UnpackInstanceNanoSlot(PackInstanceNanoSlot(255u)) == 255u
		&& UnpackInstanceNanoSlot(PackInstanceNanoSlot(256u)) == 256u
		&& UnpackInstanceNanoSlot(PackInstanceNanoSlot(1023u)) == 1023u
		&& UnpackInstanceNanoSlot(PackInstanceNanoSlot(2047u)) == 2047u
		&& UnpackInstanceNanoSlot(0u) == KGPUDrivenInvalidMeshId,
	"the NanoSlot codec must round-trip across the old 8-bit boundary and answer 'no slot' for a zero word");

/// @brief The plan-B observables (never blocks; filled by the recorded passes' drained counters).
struct FGPUDrivenNanoObjectStats
{
	/// @brief The caller's A/B switch (`SetNanoObjectQueueEnabled`; default `true`).
	bool bEnabled = true;

	/// @brief `true` when at least one pass of the last frame really recorded (never a switch value).
	bool bActive = false;

	/// @brief How many `bNanoObject` instances the last frame's scene published (1 per object).
	std::uint32_t NanoObjectCount = 0;

	/// @brief Peak candidate NODE queue occupancy across the 14 BFS levels (the overflow headroom).
	std::uint32_t CandidateNodesPeak = 0;

	/// @brief Peak candidate CLUSTER queue occupancy (must stay below the cluster capacity).
	std::uint32_t CandidateClustersPeak = 0;

	/// @brief Clusters the last `GPUDriven.NanoClusterCull` proved visible.
	std::uint32_t VisibleClustersCount = 0;

	/// @brief Node pushes the bounded queue refused (0 = the 14-level walk never overflowed).
	std::uint32_t NodeOverflowCount = 0;

	/// @brief Cluster pushes the bounded queue refused (0 = the cluster window was never saturated).
	std::uint32_t ClusterOverflowCount = 0;

	/// @brief BFS levels the traversal really dispatched this frame (<= 14).
	std::uint32_t BfsLevels = 0;

	/// @brief The largest node climb the traversal reached (the "is 14 enough" answer).
	std::uint32_t MaxLevelsReached = 0;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenNanoObjectStats>,
	"the NanoObject stats cross the DLL boundary by value: they must stay a POD");

// ── Wave 2B / W2B.4: PROGRAMMABLE RASTER — the MaskedAlphaClip + WorldPositionOffset ABI ─────────
//
// Why this block exists at all: the virtual-geometry pipeline pulled a QUANTIZED position out of the pool and
// projected it, which is exactly right for a static opaque surface and exactly wrong for two whole classes of
// shipped material:
//   * MASKED (foliage cards, grates, chain-link, decals) had to leave the visibility buffer for the forward
//     pass, because only that fragment stage tested the alpha -- so the geometry with the MOST triangles was
//     the geometry that could not use the virtual-geometry path;
//   * WORLD-POSITION-OFFSET (wind-blown grass / leaves / flags) rendered at its REST position, and its CULL
//     BOUND was the rest bound -- so the geometry was culled by a box that no longer enclosed it.
//
// These two enums / structs are the whole publication surface: ONE flag word (per material AND per instance,
// as a bit pair) plus one analytic wind parameter block. Nothing here is a branch the shading path must take
// when the flags are `Opaque` -- the default reproduces the shipped behaviour byte for byte.

/// @brief The PROGRAMMABLE RASTER bits of one material / instance (Wave 2B / W2B.4, closes M25).
///
/// `Opaque == 0` on purpose: a caller that never publishes the flags (every existing sample, every existing
/// test) keeps an all-zero word, i.e. the pre-Wave-2B raster path with no branch, no extra binding and no
/// shader variant.
enum class EGPUDrivenRasterFlagsType : std::uint32_t
{
	/// @brief No programmable raster: the shipped opaque path (the default).
	Opaque = 0u,

	/// @brief The material's alpha mask is tested PER PIXEL and a texel below the threshold is discarded
	///        BEFORE a visibility record is written (UE's `OpacityMaskClipValue`).
	MaskedAlphaClip = 1u << 0u,

	/// @brief The vertex carries an object-space wind displacement, which participates in the projection AND
	///        inflates the cull bound conservatively.
	WorldPositionOffset = 1u << 1u,
};

/// @brief Both bits set (the two are independent and a foliage card usually carries both).
inline constexpr std::uint32_t KGPUDrivenRasterFlagMask = 3u;

/// @brief The raw bit pattern of one flag value (the GLSL twin stores `uint` bits).
[[nodiscard]] constexpr std::uint32_t RasterFlagBits(EGPUDrivenRasterFlagsType Flags) noexcept
{
	return static_cast<std::uint32_t>(Flags) & KGPUDrivenRasterFlagMask;
}

/// @brief `true` when every bit of `Bit` is set in `Flags`.
[[nodiscard]] constexpr bool HasRasterFlag(EGPUDrivenRasterFlagsType Flags,
	EGPUDrivenRasterFlagsType Bit) noexcept
{
	const std::uint32_t Wanted = RasterFlagBits(Bit);
	return Wanted != 0u && (RasterFlagBits(Flags) & Wanted) == Wanted;
}

/// @brief The union of two flag values.
[[nodiscard]] constexpr EGPUDrivenRasterFlagsType CombineRasterFlags(EGPUDrivenRasterFlagsType Left,
	EGPUDrivenRasterFlagsType Right) noexcept
{
	return static_cast<EGPUDrivenRasterFlagsType>(RasterFlagBits(Left) | RasterFlagBits(Right));
}

// The instance record is FROZEN at 112 B (`FGPUDrivenInstanceGpu`), so the per-instance flags ride in the
// HIGH BITS of the existing material word (`Meta.w`) — the SAME trick `KInstanceFlagNanoObject` uses for its
// own bit. The material id keeps its low 16 bits, the plan-B node slot keeps bits 16..27 (TWELVE bits, see
// the allocation table above), the NanoObject flag keeps bit 30, and these two bits take 28 / 29.
//
// W2B.4b: they used to take 24 / 25, i.e. INSIDE the 12-bit NanoSlot window. A material that carried
// `MaskedAlphaClip` therefore also wrote `+0x01000000` into the slot field, which the reader saw as slot
// 255 -- and a slot-255 object was dropped outright. The relocation is what makes "a masked NanoMesh object"
// representable at all; the constants below are the only spelling any consumer may use, and the GLSL derives
// its own `K_INSTANCE_FLAG_*` defines from the same numbers.
inline constexpr std::uint32_t KInstanceFlagMaskedAlphaClip = 1u << 28u;

/// @brief `Meta.w` bit 29: this instance's material carries `WorldPositionOffset`.
inline constexpr std::uint32_t KInstanceFlagWorldPositionOffset = 1u << 29u;

/// @brief The two raster bits inside the instance's material word.
inline constexpr std::uint32_t KInstanceRasterFlagMask =
	KInstanceFlagMaskedAlphaClip | KInstanceFlagWorldPositionOffset;

/// @brief Packs `Flags` into the instance material word (the exact shift the kernels read).
[[nodiscard]] constexpr std::uint32_t PackRasterFlagsIntoInstanceWord(
	EGPUDrivenRasterFlagsType Flags) noexcept
{
	const std::uint32_t Bits = RasterFlagBits(Flags);
	return ((Bits & static_cast<std::uint32_t>(EGPUDrivenRasterFlagsType::MaskedAlphaClip))
			? KInstanceFlagMaskedAlphaClip
			: 0u)
		| ((Bits & static_cast<std::uint32_t>(EGPUDrivenRasterFlagsType::WorldPositionOffset))
			   ? KInstanceFlagWorldPositionOffset
			   : 0u);
}

/// @brief The inverse of `PackRasterFlagsIntoInstanceWord`.
[[nodiscard]] constexpr EGPUDrivenRasterFlagsType UnpackRasterFlagsFromInstanceWord(
	std::uint32_t InstanceWord) noexcept
{
	const std::uint32_t Bits = InstanceWord & KInstanceRasterFlagMask;
	return static_cast<EGPUDrivenRasterFlagsType>(
		((Bits & KInstanceFlagMaskedAlphaClip) ? static_cast<std::uint32_t>(
			 EGPUDrivenRasterFlagsType::MaskedAlphaClip)
											   : 0u)
		| ((Bits & KInstanceFlagWorldPositionOffset)
				? static_cast<std::uint32_t>(EGPUDrivenRasterFlagsType::WorldPositionOffset)
				: 0u));
}

static_assert(RasterFlagBits(EGPUDrivenRasterFlagsType::Opaque) == 0u
		&& RasterFlagBits(CombineRasterFlags(EGPUDrivenRasterFlagsType::MaskedAlphaClip,
			   EGPUDrivenRasterFlagsType::WorldPositionOffset))
			== KGPUDrivenRasterFlagMask
		&& UnpackRasterFlagsFromInstanceWord(PackRasterFlagsIntoInstanceWord(
			   CombineRasterFlags(EGPUDrivenRasterFlagsType::MaskedAlphaClip,
				   EGPUDrivenRasterFlagsType::WorldPositionOffset)))
			== CombineRasterFlags(EGPUDrivenRasterFlagsType::MaskedAlphaClip,
				EGPUDrivenRasterFlagsType::WorldPositionOffset),
	"the raster-flag codec must round-trip through the instance word: a lost bit is a material that silently "
	"renders opaque or dead-still");

/// @brief The analytic WIND model of a `WorldPositionOffset` material (48 B, three `vec4`s).
///
/// The field is evaluated in OBJECT space (`Phase = dot(P, Direction) * Frequency + Phase0 + Time * Speed`) and
/// has a CLOSED-FORM maximum (`1.5 * |Amplitude|`), which is what makes the cull-bound inflation provably
/// conservative rather than "a factor that looked big enough". The kernel and the CPU twin
/// (`EvaluateWpoDisplacement` in `<GPUDriven/ProgrammableRaster.h>`) evaluate the same expression, in the same
/// order, so they agree to float rounding.
struct FGPUDrivenWpoParams
{
	/// @brief `x` = amplitude (metres), `y` = frequency (radians/metre), `z` = speed (radians/second),
	///        `w` = phase (radians).
	FVec4 Wind{};

	/// @brief `xyz` = the (normalized at use) wind direction; `w` is unused and stays `0` for alignment.
	FVec4 WindDirection{ 1.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `x` = the bounds-padding scale (`1` = the analytic padding; `0` disables the inflation),
	///        `y` = the time in seconds the CPU twin should use, `z` / `w` reserved.
	FVec4 Tuning{ 1.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `true` when the field actually displaces anything (`|amplitude| > 0`).
	[[nodiscard]] constexpr bool IsUsable() const noexcept
	{
		return Wind.X != 0.0f;
	}
};

/// @brief The byte size the GLSL wind block must match (three `vec4`s) -- `sizeof` of the record above.
///
/// There is no second spelling of 48 any more: the record is the source, and the pin below keeps the FROZEN
/// ABI number (the kernels declare `vec4` x3, so a field added here has to be a deliberate, asserted change).
inline constexpr std::uint32_t KGPUDrivenWpoParamBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenWpoParams));
static_assert(KGPUDrivenWpoParamBytes == 48u,
	"the wind block is three `vec4`s: `Wind` + `WindDirection` + `Tuning`, 48 B");

/// @brief `det(mat3(Model))` -- the ONE number the mirror law is defined on.
///
/// `FMat4` is column-major, so the linear part is columns 0..2 (rows 0..2) and the determinant is the
/// scalar triple product of the three basis columns. Reproduced here (instead of calling a math helper the
/// GLSL cannot share) so the CPU and the vertex stage compute the SAME sign from the SAME three columns.
[[nodiscard]] inline float InstanceBasisDeterminant(const FMat4& Model) noexcept
{
	const FVec3 C0{ Model.At(0, 0), Model.At(0, 1), Model.At(0, 2) };
	const FVec3 C1{ Model.At(1, 0), Model.At(1, 1), Model.At(1, 2) };
	const FVec3 C2{ Model.At(2, 0), Model.At(2, 1), Model.At(2, 2) };
	return C0.Cross(C1).Dot(C2);
}

/// @brief The vertex stage's `vMirrorSign`: `-1` for an ODD number of negative scale axes, `+1` otherwise.
///
/// An instance authored as `(-1, 1, 1)` (629 of the converted factory's objects, e.g. `SM_ControlRoom*`)
/// mirrors the triangle winding, so the rasteriser's `gl_FrontFacing` is INVERTED for every triangle of that
/// object. This is the value `KVertexShaderBody` publishes as `vMirrorSign`
/// (`(Det < 0.0) ? -1.0 : 1.0`) and the exact input of `RealFrontFacing` below.
[[nodiscard]] inline float InstanceMirrorSign(const FMat4& Model) noexcept
{
	return (InstanceBasisDeterminant(Model) < 0.0f) ? -1.0f : 1.0f;
}

/// @brief The fragment stage's `bRealFrontFacing`: `gl_FrontFacing`, un-inverted for a mirrored instance.
///
/// The CPU twin of the one expression in `KFragmentShaderBodyPart1`:
/// `(vMirrorSign >= 0.0) ? gl_FrontFacing : !gl_FrontFacing`. A mirrored object's genuine front face
/// arrives as `!gl_FrontFacing`, so negating the test there is what stops the back-face normal flip from
/// inverting a CORRECT normal (which read as "the whole control room is black from outside").
[[nodiscard]] inline bool RealFrontFacing(bool bGlFrontFacing, float MirrorSign) noexcept
{
	return (MirrorSign >= 0.0f) ? bGlFrontFacing : !bGlFrontFacing;
}

static_assert(sizeof(FGPUDrivenWpoParams) == KGPUDrivenWpoParamBytes
		&& std::is_trivially_copyable_v<FGPUDrivenWpoParams>,
	"the wind block must stay 48 B / trivially copyable: it is uploaded verbatim and read by the kernels");

// ── Wave 2B / W2B.4: the closed-loop observables (programmable raster + cluster batch + four passes) ──

/// @brief Everything the three W2B.4 mechanisms really did last frame (never a re-derivation).
///
/// The SWITCHES and the ACTIVITY flags are reported side by side on purpose: "the caller turned it on but no
/// pass recorded" (no device support, no published material, no bound target) is a distinct, debuggable state
/// from "the caller left it off" -- the Zero Silent Failure rule every other channel of this plugin follows.
struct FGPUDrivenVgClosedLoopStats
{
	// ── M25: Programmable Raster (MaskedAlphaClip + WorldPositionOffset) ──────────────────────
	bool          bProgrammableRaster         = false; ///< The caller's switch.
	bool          bProgrammableRasterActive   = false; ///< A programmable-raster pass really recorded.
	std::uint32_t ProgrammableRasterClusters  = 0;     ///< Jobs the pass visited.
	std::uint32_t ProgrammableRasterTriangles = 0;     ///< Triangles inside those jobs.
	std::uint32_t WpoClusterCount             = 0;     ///< Jobs that carried the WPO bit.
	std::uint32_t WpoDisplacedVertices        = 0;     ///< Vertices the wind model displaced.
	std::uint32_t WpoExpandedBoundsClusters    = 0;    ///< Clusters whose conservative bound really grew.
	std::uint32_t MaskedClusterCount          = 0;     ///< Jobs that carried the masked bit.
	std::uint32_t MaskedDiscardedPixels       = 0;     ///< Pixels a masked material discarded.
	std::uint32_t RasterPixelCount            = 0;     ///< Pixels that received a visibility record.
	float         MaxWpoDisplacement          = 0.0f;  ///< The largest object-space displacement (metres).

	// ── M22 / M23: the cluster batch (one buffer, two growing ends) ──────────────────────────
	bool          bClusterBatch            = false; ///< The caller's switch.
	bool          bClusterBatchActive      = false; ///< A batch pass really recorded.
	std::uint32_t ClusterBatchCapacity     = 0;     ///< Slots the queue was published with.
	std::uint32_t SwBatchClusters          = 0;     ///< Clusters appended from the LOW address.
	std::uint32_t HwBatchClusters          = 0;     ///< Clusters appended from the HIGH address.
	std::uint32_t ClusterBatchOverflowCount = 0;    ///< Pushes the queue refused (its capacity was reached).
	std::uint32_t ClusterBatchTrimmedCount = 0;     ///< Clusters the collision trim removed (0 = healthy).
	bool          bClusterBatchCollision   = false; ///< The two ends met and the overlap was trimmed.
	std::uint32_t SwDepthPixels            = 0;     ///< Pixels the optional SW depth extraction wrote.

	// ── M24: the four-pass shading binning (COUNT -> RESERVE -> SCATTER -> VALIDATE) ──────────
	bool          bShadeBinning          = false; ///< The caller's switch.
	bool          bShadeBinningActive    = false; ///< All four passes really recorded.
	std::uint32_t ShadeBinCapacity       = 0;     ///< Bins the frame classified (up to 256).
	std::uint32_t ShadeBinActiveCount    = 0;     ///< Bins that received at least one pixel.
	std::uint32_t ShadeBinEmptyCount     = 0;     ///< `ShadeBinCapacity - ShadeBinActiveCount`.
	std::uint32_t ShadeBinTotalPixels    = 0;     ///< Pixels the COUNT pass binned (conservation base).
	std::uint32_t ShadeBinScatteredPixels = 0;    ///< Pixels the SCATTER pass really compacted.
	std::uint32_t ShadeBinFullTiles      = 0;     ///< Complete 2x2 quads (each shades once).
	std::uint32_t ShadeBinLooseElements  = 0;     ///< Active pixels of partial quads.
	std::uint32_t ShadeBinValidateFailures = 0;   ///< Bins whose reserve / scatter disagreed (must be 0).
	std::uint32_t ShadeBinEmptyDispatches = 0;    ///< Dispatches for empty bins (must be 0).
	std::uint32_t ShadeBinCompactDispatchX = 0;   ///< The compacted dispatch's `GroupCountX`.
	std::uint64_t ShadeBinPassesRecorded = 0;     ///< Monotone count of binning passes recorded (4 per frame).
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVgClosedLoopStats>,
	"the W2B.4 observables cross the DLL boundary by value: they must stay a POD");

// ── Wave 3 / W3.2: the MegaLights stochastic light sampler's observables ─────────────────────────────
//
// The counter block the compute kernel writes (`EMegaLightsCounterType`) in the order it drains it, so a
// regression can assert "the pass really evaluated `CandidateCount * Pixels` candidates" on the DEVICE
// instead of trusting the switch. `bActive` is set by the recording path, never by the switch: "asked for
// but no pass recorded" (no device, no pipeline) is a distinct, debuggable state from "left off".
struct FGPUDrivenMegaLightsStats
{
	/// @brief The caller's switch (`SetMegaLightsEnabled`).
	bool bEnabled = false;

	/// @brief A MegaLights pass really recorded this frame.
	bool bActive = false;

	/// @brief `K`: the candidates one pixel draws (the O(K) claim).
	std::uint32_t CandidateCount = 0;

	/// @brief Lights the sampler's proposal covered (the scene table's live count, up to 4096).
	std::uint32_t SceneLightCount = 0;

	/// @brief Pixels the last pass shaded.
	std::uint32_t ShadedPixels = 0;

	/// @brief Candidates evaluated (`== CandidateCount * ShadedPixels` when the pass ran to completion).
	std::uint32_t CandidatesEvaluated = 0;

	/// @brief Reservoirs that ended with a light selected.
	std::uint32_t ValidReservoirs = 0;

	/// @brief Pixels whose every candidate had zero weight (fully out of reach / occluded).
	std::uint32_t TargetMissPixels = 0;

	/// @brief Neighbour reservoirs the spatial-reuse phase merged.
	std::uint32_t SpatialMerges = 0;

	/// @brief The largest `SampleCount` any reservoir reached (`K` for phase 1).
	std::uint32_t MaxReservoirSamples = 0;

	/// @brief Monotone count of MegaLights compute passes recorded (1 or 2 per frame).
	std::uint64_t PassesRecorded = 0;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenMegaLightsStats>,
	"the MegaLights observables cross the DLL boundary by value: they must stay a POD");


/// @brief ONE deferred / depth-projected decal (W2B.4f): an oriented box plus its surface.
///
/// The record is deliberately TRANSFORM-based and not "a position and five angles": a UE decal is a
/// `DecalComponent` whose box is the component's own local frame scaled by its `DecalSize`, so the two
/// matrices below are exactly `GetWorldTransform().Inverse()` and `GetWorldTransform()` of that box. A
/// caller that only has a position / rotation / size composes them itself, which is one
/// `FMat4::MakeTRS` on each side.
///
/// AXIS CONVENTION (the one the shader implements, derived once here so no consumer re-derives it):
///   * a UE `DecalComponent` projects along its component-local `-X`, and its box is
///     `±DecalSize` in that same component-local frame -- so in the COMPONENT frame `X` is the projection
///     DEPTH and `(Y, Z)` is the projection PLANE;
///   * the converter maps a UE vector as `scaleToMaho(x, y, z) = (y, z, x)`, and it applies that SAME
///     permutation to `DecalSize` (`halfExtentMeters` is `(size.y, size.z, size.x) / 100`). After the
///     permutation the roles therefore land on the MAHO local frame as:
///         local `Z` = the projection DEPTH   (`LocalToWorld[2]`)
///         local `(X, Y)` = the projection PLANE
///     This is the statement Round 2 got wrong: it kept using the UE-local `X` role (`LocalToWorld[0]`),
///     which for a floor decal (`rotationEuler = {-1.571, 0, 0}`, i.e. local `Z` pointing at the floor)
///     is a HORIZONTAL axis. `|dot(GeoNormal, ProjAxis)|` was then `0` on every floor, `SideFade`
///     collapsed to `0`, and every oil stain / puddle / safety marking / floor line was `discard`-ed by
///     the rim test -- 1 704 decals of which only a handful of vertical ones survived;
///   * `WorldToLocal * WorldPos` answers a position in exactly that component-local frame, and the decal
///     UV is UE 5.6's own `Engine/Shaders/Private/DeferredDecal.usf:157-163` rule -- the decal vector is
///     swizzled `.zyx`, so `U` comes from UE-local `Z` and `V` from UE-local `Y`:
///         u = 0.5 + LocalUE.z / (2 * SizeUE.z)
///         v = 0.5 + LocalUE.y / (2 * SizeUE.y)
///     After the converter's permutation (`LocalUE.z == LocalMaho.y`, `LocalUE.y == LocalMaho.x`) that is
///     `u = 0.5 + y / (2 * Hy)` and `v = 0.5 + x / (2 * Hx)` in the MAHO frame -- U samples the local `Y`
///     axis and V the local `X` axis, with NO V flip. Round 4 fixed this: the previous revision read UE's
///     older `float2(0.5, -0.5) * yz` form, which rolled every wall decal 90 degrees and flipped it;
///   * `UvRect` (see below) is the OPTIONAL sprite-sheet sub-rect: `atlasUv = xy + uv * zw`.
/// `HalfExtentMeters` is `DecalSize` in that frame: `z` = the half DEPTH, `x` / `y` = the plane's halves.
struct FGPUDrivenDecalDesc
{
	/// @brief The decal box's world -> local matrix (its inverse transform: `Local = WorldToLocal * World`).
	FMat4 WorldToLocal = FMat4::Identity();

	/// @brief The decal box's local -> world matrix (the OBB the pass rasterises).
	FMat4 LocalToWorld = FMat4::Identity();

	/// @brief The box's half extents in MAHO LOCAL space (see the axis convention above), in metres.
	FVec3 HalfExtentMeters{ 0.5f, 0.5f, 0.5f };

	/// @brief The decal's RGBA albedo (its ALPHA is the opacity mask), sampled through Set 1 bindless.
	FRHITextureHandle AlbedoTexture{};

	/// @brief The optional decal normal map (reserved for the normal-mapped decal path).
	FRHITextureHandle NormalTexture{};

	/// @brief Linear RGBA tint multiplied into the sampled albedo (`1,1,1,1` = the texture unchanged).
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Surface roughness / metalness (carried for the decal's specular term).
	float Roughness = 0.5f;
	float Metallic  = 0.0f;

	/// @brief Blending order: the list is SORTED ascending and drawn in that order.
	std::int32_t SortOrder = 0;

	/// @brief `true` when `AlbedoTexture` is a hardware `R8G8B8A8_SRGB` image (the sampler already decoded it).
	bool bAlbedoSrgb = true;

	// ── W3-R3: the sprite-sheet cell + the strength multiplier (APPENDED, defaults == whole image / 1.0) ──
	//
	// A realistic decal set is ONE atlas image per family (`M_DecalMapMaster`, `M_DecalMap_DirtStains`,
	// `M_TrainDecals01`) and the artist picks the cell with UE's four flipbook scalars
	// (`Length` / `Height` / `SelectX` / `SelectY`, plus the optional `CellSizeX` / `CellSizeY` trim).
	// The converter reduces those to this ONE rectangle, so the fragment stage samples
	// `atlasUv = UvRect.xy + decalUv * UvRect.zw` and never re-derives a row / column from indices.
	//
	// THE DEFAULT IS THE WHOLE IMAGE (`0, 0, 1, 1`), which is why a decal whose material owns no atlas --
	// or a caller that predates this field -- renders byte-identically to the pre-SubUV build.
	//
	// A NEGATIVE `z` / `w` is legal and means "sample this axis mirrored": the box normalisation that keeps
	// the OBB winding (`CullMode::Front` draws the box's BACK faces) may have to flip a plane axis, and a
	// mirrored box samples a mirrored image unless the rectangle says so. `xy` then carries the far corner
	// of the cell, so `xy + uv * zw` is still a bijection onto the cell.
	FVec4 UvRect{ 0.0f, 0.0f, 1.0f, 1.0f };

	/// @brief The authored `OpacityLevel` strength multiplier (`1.0` = as authored).
	///
	/// UE's decal masters expose this as "how strong is this stain" and it MULTIPLIES the sampled coverage
	/// (`MI_Decal_DirtStains1 = 1.3`, `MI_Decal_FloorTraces1 = 2.0`). It is folded into the GPU record's
	/// alpha at pack time (`BaseColor.a * OpacityScale`), so the fragment stage still reads one number.
	float OpacityScale = 1.0f;

	/// @brief `true` when this decal is UE's `BLEND_Modulate` (multiplicative absorption, not compositing).
	///
	/// A `BLEND_Modulate` decal (`M_DecalMap_Puddles`) is a WET-LOOK patch: its authored `Color = 0.7`
	/// means "multiply the floor by 0.7", not "blend 70 % of a grey card over it". Drawing it with the
	/// ordinary `AlphaBlend` PSO LERPS the frame toward the source, i.e. it BRIGHTENS a dark floor and
	/// buries the yellow lane lines under a flat plate. The pass therefore splits the decal list into two
	/// groups (alpha-blended and modulating), sorts each by `SortOrder`, and draws each group with its own
	/// PSO (one instanced draw per group). The flag rides the GPU record's `Meta.y` as
	/// `KDecalFlagModulate`, so the fragment variant can select `mix(vec3(1), Albedo.rgb, Opacity)`.
	bool bModulate = false;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenDecalDesc>,
	"a decal crosses the DLL boundary by value: it must stay a POD (no string, no vtable, no owning handle)");

/// @brief The GPU record one decal occupies in the pass's storage buffer (208 B, `std430`).
///
/// `WorldToLocal` / `LocalToWorld` are the two matrices the kernel needs, `HalfExtentSort.xyz` is the local
/// box, `HalfExtentSort.w` carries the sort key (diagnostics only -- the DRAW order is the CPU-sorted list
/// order) and `Meta.x` is the bindless albedo slot (`KInvalidBindlessIndex` == untextured, i.e. a flat
/// `BaseColor` decal). `Meta.y` carries the flags so the fragment stage never has to guess a transfer
/// function from a bindless slot index: bit 0 (`KDecalFlagAlbedoSrgb`) = hardware-SRGB upload, bit 1
/// (`KDecalFlagModulate`) = UE `BLEND_Modulate` (drawn by the multiply PSO). `Meta.zw` stay reserved.
///
/// `UvRect` is the sprite-sheet cell (`xy` offset, `zw` scale; a negative `zw` mirrors that axis) and
/// `OpacityMisc.x` is the authored `OpacityLevel` strength multiplier. Both were APPENDED at the END of the
/// record so the two matrices, `.w` of the half extents and the meta words keep the offsets the kernel
/// already used.
struct FGPUDrivenDecalGpu
{
	FMat4       WorldToLocal{};
	FMat4       LocalToWorld{};
	FVec4       HalfExtentSort{ 0.5f, 0.5f, 0.5f, 0.0f };
	FVec4       BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };
	FVec4       UvRect{ 0.0f, 0.0f, 1.0f, 1.0f };
	std::uint32_t Meta[4] = { 0xFFFFFFFFu, 0u, 0u, 0u };
	/// @brief `x` = the `OpacityLevel` strength multiplier, `yzw` reserved (keeps `std430` alignment clean).
	FVec4       OpacityMisc{ 1.0f, 0.0f, 0.0f, 0.0f };
};

/// @brief The byte stride of one decal in the pass's storage buffer -- `sizeof` of the record above.
inline constexpr std::uint32_t KGPUDrivenDecalGpuBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenDecalGpu));

/// @brief `Meta.y` bit 0: this decal's albedo map is a hardware-SRGB image (skip the manual decode).
inline constexpr std::uint32_t KDecalFlagAlbedoSrgb = 1u << 0u;

/// @brief `Meta.y` bit 1: this decal is UE `BLEND_Modulate` (drawn with the multiply PSO / shader variant).
inline constexpr std::uint32_t KDecalFlagModulate = 2u;

static_assert(KGPUDrivenDecalGpuBytes == 208u,
	"the decal record must stay 208 B (two mat4 + five vec4 rows): it is a `std430` array element and the "
	"GLSL `struct DecalGpu` mirrors it field for field");
static_assert(std::is_trivially_copyable_v<FGPUDrivenDecalGpu>,
	"the decal record is one memcpy into the pass's storage buffer");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W3-R3: the REFLECTION-PROBE IBL channel (UE `ReflectionCapture`) and the VoxelSDF DFAO channel
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// THE PHYSICAL HOLE BOTH CHANNELS CLOSE. In PBR a `Metalness == 1` surface has
// `KDIndirect = (1 - F) * (1 - Metalness) == 0`: it receives NO diffuse ambient and is lit 100 % by
// `SpecularIbl`. An interior that the sun never reaches (`Shadow == 0`) therefore had
// `SkyRadiance == 0`, `GroundRadiance == 0` and `MirrorEnv == 0`, i.e. every chrome part, every stainless
// truck cab (`SK_Truck_Cockpit`'s ten metal slots), every pipe and every steel ladder rendered as a BLACK
// SILHOUETTE. That is not a look, it is a missing radiance source.
//
// The fix is the mechanism UE itself uses: a level declares `ReflectionCapture` probes, each probe carries
// a LOW-FREQUENCY directional radiance (a three-band upper / horizon / lower split of the light that really
// reaches its position), and the specular IBL blends the probes that cover the shaded point. The producer
// bakes the three bands from THIS SCENE's own published local lights + sky (never a hard-coded colour), so a
// lamp-lit machine hall lights its own chrome.
//
// The DFAO channel is the second half: an interior needs the SKY to be occluded where the roof blocks it and
// open where a door / skylight / aisle lets it through, which is exactly `Plugins/Rendering/VoxelSDF`'s clipmap
// sphere trace. The producer publishes the ring handles, the module binds them, and the fragment stage
// replaces its `SunShadow`-proxy sky term with the traced sky visibility.

/// @brief ONE reflection probe: a position + influence + the three-band radiance the producer baked.
///
/// This is the VALUE the producer computes, never a GPU handle: "how bright is the upper hemisphere at this
/// point of the level" is a property of the level's own lights, so the renderer receives the ANSWER and the
/// producer keeps ownership of how it was derived.
///
/// The three bands are LINEAR RADIANCE (`WorldSpace`, `HDR`, not display colours), and their split is the
/// reflection vector's `R.y` with the same `fract`-free blend the analytic hemisphere uses, so a probe can be
/// swapped for the analytic sky without a discontinuity in the shading.
struct FGPUDrivenReflectionProbeDesc
{
	/// @brief World position of the probe (the `ReflectionCapture` component's own origin), metres.
	FVec3 Position{ 0.0f, 0.0f, 0.0f };

	/// @brief Influence radius in metres (`<= 0` == unbounded, i.e. "the whole level").
	float InfluenceRadiusMeters = 0.0f;

	/// @brief Baked linear radiance of the UPPER hemisphere at the probe's position.
	FVec3 RadianceUp{ 0.0f, 0.0f, 0.0f };

	/// @brief The probe's `brightness` multiplier (`1.0` == as captured).
	float Brightness = 1.0f;

	/// @brief Baked linear radiance around the HORIZON (the band a vertical surface reflects).
	FVec3 RadianceHorizon{ 0.0f, 0.0f, 0.0f };

	/// @brief The box transition distance in metres (ignored for a sphere probe).
	float BoxTransitionDistanceMeters = 0.0f;

	/// @brief Baked linear radiance of the LOWER hemisphere at the probe's position.
	FVec3 RadianceDown{ 0.0f, 0.0f, 0.0f };

	/// @brief `0` = Sphere, `1` = Box (UE's `EReflectionCaptureType`; recorded, never branched on today).
	std::uint32_t CaptureType = 0u;

	/// @brief `false` withdraws this probe without removing it from the array (a hidden capture).
	bool bEnabled = true;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenReflectionProbeDesc>,
	"a probe crosses the DLL boundary by value: it must stay a POD");

/// @brief The engine-wide ceiling on published probes (`0` outside this range is dropped, and the excess is
///        reported by `GetReflectionProbeCount()` rather than silently changing the shading of a level).
inline constexpr std::uint32_t KGPUDrivenMaxReflectionProbes = 48u;

/// @brief ONE level of the `VoxelSDF` clipmap, reduced to what a FRAGMENT cone trace needs.
///
/// This is a PROJECTION of `Maho::FVoxelClipmapCascade`, not the struct itself: `GPUDriven` must not include
/// `<VoxelSDF/IVoxelSDF.h>` (a 200 KB header and, worse, a compile-time dependency from the geometry plugin
/// onto a plugin it does not link). `WrapAnchor` is `FVoxelClipmapCascade::GetWrapAnchor()` -- the anchor of
/// the last WHOLE-ring capture, never the per-frame centre, because addressing against a moving origin is
/// the VX-02 defect where the field slides with the camera.
struct FGPUDrivenVoxelSdfCascade
{
	/// @brief The ring's current centre in world metres (diagnostics / cascade selection only).
	FVec3 Origin{ 0.0f, 0.0f, 0.0f };

	/// @brief World size of one voxel of this ring.
	float VoxelSize = 0.0f;

	/// @brief The WRAP ANCHOR: `FullBakeOriginVoxels * VoxelSize`, i.e. `GetWrapAnchor()`.
	FVec3 WrapAnchor{ 0.0f, 0.0f, 0.0f };

	/// @brief The world half-extent this ring covers.
	float Radius = 0.0f;

	/// @brief Texels per axis of the ring (`FVoxelSdfConfig::ClipmapResolution`).
	std::uint32_t Resolution = 0u;

	/// @brief The clipmap's 3D texture handle (`IVoxelSDFService::GetClipmapTexture(Index)`), or empty.
	FRHITextureHandle ClipmapTexture{};

	/// @brief `true` when the ring has been initialised and its handle is sampleable.
	bool bValid = false;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVoxelSdfCascade>,
	"a cascade descriptor crosses the DLL boundary by value: it must stay a POD");

/// @brief The number of clipmap cascades the DFAO channel understands (`KVoxelSdfClipmapCascades`).
inline constexpr std::uint32_t KGPUDrivenVoxelSdfCascadeCount = 4u;

/// @brief Publishes (or withdraws) the `Plugins/Rendering/VoxelSDF` DFAO channel.
///
/// A descriptor whose `IsUsable()` is false WITHDRAWS the channel: the next frame's draw pass compiles /
/// selects the fragment variant WITHOUT the cone trace, exactly as if the producer had never run. Every
/// default is the pre-DFAO behaviour, so a host that ships no `VoxelSDF` renders byte-identically.
struct FGPUDrivenVoxelSdfAoDesc
{
	/// @brief The four clipmap cascades, FINEST FIRST (`ClipmapTexture` empty == that ring is unavailable).
	FGPUDrivenVoxelSdfCascade Cascades[KGPUDrivenVoxelSdfCascadeCount]{};

	/// @brief The largest world distance a cone may march (metres). `0` disables the trace.
	float MaxOcclusionDistanceMeters = 1.0f;

	/// @brief How much of the traced visibility to apply (`1` == full replacement of the `SunShadow` proxy).
	float OcclusionStrength = 1.0f;

	/// @brief The FLOOR of the sky's visibility once the trace has run (UE `SkyLightComponent::MinOcclusion`).
	///
	/// `0` (the default) is "no floor", i.e. exactly the pre-rework behaviour, so a host that never sets it
	/// keeps the image it always produced. A roofed interior always receives the sky's own multiple-bounce
	/// share, which no distance field can see; without a floor the cone trace answers "closed" for a
	/// mid-corridor pixel whose walls, floor slab and roof occluders all lie inside the trace range, and the
	/// aisle loses 20-37 % of its ambient. A producer publishes the interior transmittance it believes in
	/// (`MeshFeature` uses `0.42`) rather than the renderer inventing one.
	float MinSkyVisibility = 0.0f;

	/// @brief Number of cones per shaded point (`4 .. 9`; UE's `DistanceFieldAOShared.ush` table is 9).
	std::uint32_t ConeCount = 6u;

	/// @brief Steps per cone (`1 .. 10`; UE's `KVS_TX_CONE_STEPS`).
	std::uint32_t StepsPerCone = 6u;

	/// @brief The producer's own switch (the module's global A/B switch ANDs with it).
	bool bEnabled = true;

	/// @brief `true` when at least one cascade is sampleable AND the trace is worth running.
	[[nodiscard]] bool IsUsable() const noexcept
	{
		if (!bEnabled || !(MaxOcclusionDistanceMeters > 0.0f) || !(OcclusionStrength > 0.0f))
		{
			return false;
		}
		for (const FGPUDrivenVoxelSdfCascade& Cascade : Cascades)
		{
			if (Cascade.bValid && Cascade.ClipmapTexture.IsValid() && Cascade.Resolution > 0u
				&& Cascade.VoxelSize > 0.0f)
			{
				return true;
			}
		}
		return false;
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenVoxelSdfAoDesc>,
	"the DFAO descriptor crosses the DLL boundary by value: it must stay a POD");

/// @brief The observables of the two channels (`bReflectionProbeActive` / `bVoxelSdfAoActive` say whether the
///        fragment variant really shaded with them this frame, never "is the switch on").
struct FGPUDrivenIndirectRadianceStats
{
	/// @brief How many probes are published (after the capacity clamp).
	std::uint32_t ReflectionProbes = 0;
	/// @brief `true` when the last recorded draw really bound the probe table.
	bool bReflectionProbeActive = false;
	/// @brief How many clipmap cascades are sampleable.
	std::uint32_t VoxelSdfCascades = 0;
	/// @brief The sampled Set 0 slot the first cascade was bound to (`0xFFFFFFFF` == not bound).
	std::uint32_t VoxelSdfFirstSlot = 0xFFFFFFFFu;
	/// @brief `true` when the last recorded draw really compiled / selected `GD_VOXEL_SDF_AO`.
	bool bVoxelSdfAoActive = false;
	/// @brief Cones x steps the active variant runs (`0` when inactive).
	std::uint32_t Cones = 0;
	std::uint32_t Steps = 0;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenIndirectRadianceStats>,
	"the channel observables cross the DLL boundary by value: they must stay a POD");

// ── THE SHADER DEBUG VIEW ─────────────────────────────────────────────────────────────────────────
//
// The permanent, shipping-safe answer to "why does this pixel look like that?". It is the same idea as
// UE 5.6's `EViewModeIndex` / `BufferVisualization` (`SceneView.h:1818`, `BufferVisualizationData`), cut
// down to the channels THIS fragment stage really computes: the view mode is ONE typed ordinal that
// travels to the fragment stage in the environment block's last reserved lane
// (`GroundBounce.w`), and the stage writes the selected channel to `oColor` instead of the shaded
// radiance.
//
// THREE properties make it industrial rather than a debug hack:
//   * it is a VIEW mode, not a material or level property: nothing is compiled per mode, one uniform
//     selects it, and the whole feature costs one `if` in the shader (a coherent branch on a uniform,
//     which is a scalar register compare, not a per-pixel divergence);
//   * `None == 0` is the default and the shader's off-path is untouched -- the shaded radiance is computed
//     exactly as before and simply written, so an existing frame is byte-identical;
//   * every ordinal has a stable NAME (`GpuDrivenDebugViewTypeName`) so the same value can be typed on a
//     CLI (`--debug-view=shadow`), set through `r.GPUDriven.DebugView`, pinned through the service API,
//     and read back in a log.
//
// The ordinals are a GPU ABI (they ride a float lane of a std140 block), so they are never re-ordered.
enum class EGPUDrivenDebugViewType : std::uint32_t
{
	/// @brief Normal PBR shading (the default: `GroundBounce.w == 0` keeps the fragment stage untouched).
	None = 0,
	/// @brief `BaseLinear`: the final albedo (material x instance tint x vertex colour x texture).
	BaseColor = 1,
	/// @brief `N * 0.5 + 0.5`: the world-space shading normal (after the tangent-space perturbation).
	WorldNormal = 2,
	/// @brief `vec3(Roughness, Metalness, AmbientOcclusion)`, each in `[0, 1]` (UE's ORM view).
	RoughnessMetalnessAo = 3,
	/// @brief The DIRECT sun + glint terms only (no ambient, no IBL, no local lights).
	DirectLighting = 4,
	/// @brief The INDIRECT diffuse IBL + specular IBL + probe terms only (no sun, no local lights).
	IndirectLighting = 5,
	/// @brief `vec3(Shadow, SkyVisibility, 0)`: R = the sun's visibility, G = the sky's (`GDSkyVisibilityAt`).
	SunShadow = 6,
	/// @brief Only `EmissiveRadiance` (what the material emits, before any light).
	Emissive = 7,
	/// @brief The local-light heat map of THIS pixel: `vec3(LiveHits / 8, FroxelCount / 16, bFromGrid)`.
	LocalLightCount = 8,
};

/// @brief How many debug views the ABI defines (one past the highest ordinal: the clamp bound).
inline constexpr std::uint32_t KGPUDrivenDebugViewCount = 9u;

/// @brief The stable, lower-case name of a debug view (the CLI spelling / the log spelling).
[[nodiscard]] constexpr std::string_view GpuDrivenDebugViewTypeName(EGPUDrivenDebugViewType Type) noexcept
{
	switch (Type)
	{
	case EGPUDrivenDebugViewType::None:                 return "none";
	case EGPUDrivenDebugViewType::BaseColor:            return "albedo";
	case EGPUDrivenDebugViewType::WorldNormal:          return "normal";
	case EGPUDrivenDebugViewType::RoughnessMetalnessAo: return "orm";
	case EGPUDrivenDebugViewType::DirectLighting:       return "direct";
	case EGPUDrivenDebugViewType::IndirectLighting:     return "indirect";
	case EGPUDrivenDebugViewType::SunShadow:            return "shadow";
	case EGPUDrivenDebugViewType::Emissive:             return "emissive";
	case EGPUDrivenDebugViewType::LocalLightCount:      return "lights";
	}
	return "none";
}

/// @brief Parses a debug view name (the CLI / CVar spelling) into its ordinal.
///
/// Accepts the stable names above case-insensitively, and -- for a caller that already has the ordinal
/// (an ini file, a script, an external tool reading `KGPUDrivenDebugViewCount`) -- the decimal and `0x`
/// spellings too. `std::nullopt` means "not a debug view": the caller reports it instead of silently
/// rendering the default frame (Zero Silent Failure).
[[nodiscard]] inline std::optional<EGPUDrivenDebugViewType> ParseGpuDrivenDebugViewType(
	std::string_view Text) noexcept
{
	std::string Lower;
	Lower.reserve(Text.size());
	for (const char Character : Text)
	{
		Lower.push_back((Character >= 'A' && Character <= 'Z')
				? static_cast<char>(Character + ('a' - 'A'))
				: Character);
	}
	for (std::uint32_t Index = 0u; Index < KGPUDrivenDebugViewCount; ++Index)
	{
		const auto Type = static_cast<EGPUDrivenDebugViewType>(Index);
		if (Lower == GpuDrivenDebugViewTypeName(Type))
		{
			return Type;
		}
	}
	if (Lower == "basecolor")
	{
		return EGPUDrivenDebugViewType::BaseColor;
	}
	if (Lower == "worldnormal")
	{
		return EGPUDrivenDebugViewType::WorldNormal;
	}
	if (Lower == "roughnessmetalnessao")
	{
		return EGPUDrivenDebugViewType::RoughnessMetalnessAo;
	}
	// A decimal / hex ordinal, for the CVar and for an external tool.
	//
	// The accumulator is range-checked BEFORE every multiply-add. Without that check a wrapped value lands
	// back inside `[0, KGPUDrivenDebugViewCount)`: `"4294967296"` is `0` modulo 2^32, so it would parse as
	// `None` and a caller who asked for a diagnostic would silently get the PBR frame -- the exact failure
	// this flag exists to prevent. An ordinal the ABI cannot represent is REFUSED instead of wrapped.
	std::uint32_t Value = 0u;
	std::size_t   Consumed = 0u;
	int           Base = 10;
	std::size_t   Start = 0u;
	const auto    AccumulatesOverflow = [&Value](std::uint32_t Digit,
		std::uint32_t Radix) noexcept
	{
		// `Value * Radix + Digit > UINT32_MAX` <=> `Value > (UINT32_MAX - Digit) / Radix`.
		constexpr std::uint32_t Max = static_cast<std::uint32_t>(0xFFFFFFFFu);
		return Value > (Max - Digit) / Radix;
	};
	if (Lower.size() > 2u && Lower[0] == '0' && Lower[1] == 'x')
	{
		Base  = 16;
		Start = 2u;
	}
	for (std::size_t Index = Start; Index < Lower.size(); ++Index)
	{
		const char Character = Lower[Index];
		std::uint32_t Digit = 0u;
		if (Character >= '0' && Character <= '9')
		{
			Digit = static_cast<std::uint32_t>(Character - '0');
		}
		else if (Base == 16 && Character >= 'a' && Character <= 'f')
		{
			Digit = static_cast<std::uint32_t>(Character - 'a') + 10u;
		}
		else
		{
			return std::nullopt;
		}
		if (AccumulatesOverflow(Digit, static_cast<std::uint32_t>(Base)))
		{
			return std::nullopt;
		}
		Value = Value * static_cast<std::uint32_t>(Base) + Digit;
		++Consumed;
	}
	if (Consumed == 0u || Value >= KGPUDrivenDebugViewCount)
	{
		return std::nullopt;
	}
	return static_cast<EGPUDrivenDebugViewType>(Value);
}

/// @brief The GPU-driven geometry mechanism (implemented by the anonymous `GPUDriven.dll` plugin).
/// Threading contract: `Initialize` / `Shutdown` / `RegisterMesh` / `ClearMeshes` / `SetInstances` /
/// `SetView` / `SetRenderTargets` are FRAME-THREAD calls (they create GPU objects or publish state);
/// the pure queries are safe from any thread. `GetGpuVisibleCount` BLOCKS on a device readback, so it
/// belongs at a frame boundary (a test, a stats overlay), never inside a pass.
class IGPUDrivenService
{
public:
	virtual ~IGPUDrivenService() = default;

	/// @brief Creates the per-slot instance buffers and the range table, and registers the draw feature.
	///
	/// @param MaxInstances  Upper bound on instances per frame (clamped into `[1, KGPUDrivenMaxInstances]`).
	/// @param MaxMeshRanges Upper bound on registered meshes (clamped into `[1, KGPUDrivenMaxMeshRanges]`).
	/// @return `false` when `IRHI` / `IRenderService` are absent or not initialized. Nothing is left
	///         half-initialized: a failure releases everything this call created.
	/// @note The renderer must be up FIRST: the pipeline cache and the RDG belong to it, and the feature
	///       this registers is walked by the renderer's own per-stage loop.
	virtual bool Initialize(std::uint32_t MaxInstances = 65536,
		std::uint32_t MaxMeshRanges = 4096) = 0;

	/// @brief Releases every GPU object this plugin owns. Idempotent, safe after a failed `Initialize`.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief `true` when the device really executes indirect draws (`multiDrawIndirect` +
	///        `drawIndirectCount`), which is the case on every Vulkan 1.3 baseline device.
	[[nodiscard]] virtual bool IsIndirectSupported() const noexcept = 0;

	// ── The mega geometry pool ─────────────────────────────────────────────────────────────

	/// @brief Appends one mesh to the shared pool and returns its dense `MeshId`.
	///
	/// The vertex streams are concatenated and the index list is stored pool-relative, so the mesh draws
	/// with `FirstIndex = Range.FirstIndex`, `VertexOffset = Range.VertexBase` and `IndexCount` exactly
	/// as the descriptor declared. A degenerate descriptor (empty / mismatched streams) is rejected.
	/// @return `MeshId`, or `KGPUDrivenInvalidMeshId` when the range table is full or a stream is invalid.
	virtual std::uint32_t RegisterMesh(const FGPUDrivenMeshDesc& Desc) = 0;

	/// @brief Drops every registered range and rewinds the pool (the GPU buffers are kept for reuse).
	virtual void ClearMeshes() = 0;

	/// @brief Releases one mesh's pool window so a later `RegisterMesh` can reuse it.
	///
	/// The window goes back to the sub-allocator and is MERGED with its neighbours, so a load/unload cycle
	/// returns the pool to its initial fragmentation instead of growing. Instances still naming this
	/// `MeshId` become invisible (the range is dead), never drawn against a recycled window.
	/// @return `false` when `MeshId` is not a live range.
	virtual bool UnregisterMesh(std::uint32_t MeshId) = 0;

	/// @brief How many mesh ranges are registered right now.
	[[nodiscard]] virtual std::size_t GetMeshRangeCount() const noexcept = 0;

	/// @brief Total vertices currently resident in the pool (diagnostics / capacity assertions).
	[[nodiscard]] virtual std::size_t GetPoolVertexCount() const noexcept = 0;

	/// @brief Total bytes this pool has ever pushed to the GPU (the "append is a delta" observable).
	///
	/// Appending N meshes must add only their own bytes: a whole-pool re-upload would make this counter jump
	/// by hundreds of times that. It is the machine-checkable form of "the pool never re-uploads itself".
	[[nodiscard]] virtual std::uint64_t GetUploadedBytesTotal() const noexcept = 0;

	// ── Cluster-LOD geometry (`INanoMeshService` assets) ──────────────────────────────────

	/// @brief Registers a whole Cluster-LOD DAG: ONE shared pool window + one range PER cluster.
	///
	/// The vertex / index streams are quantized into a single contiguous pool window (one vertex buffer
	/// region + one index buffer region, never one per cluster), and every cluster becomes one
	/// `80 B FGPUDrivenMeshRangeGpu` with `Flags` bit 0 set, `Min.w = SelfError`,
	/// `Extent.w = ParentError` and the two local bounding spheres the LOD cut projects.
	///
	/// The returned ranges are CONTIGUOUS (`MeshId == FirstRangeId + ClusterIndex`), which is what lets
	/// `AppendNanoMeshInstances` expand the asset and a later `UnregisterNanoMesh` return the whole run.
	///
	/// @return A handle, or an invalid one (with the pool untouched) for an invalid asset, an out-of-range
	///         index or a range table that cannot hold `Clusters.size()` more entries.
	virtual FGPUDrivenNanoMeshHandle RegisterNanoMesh(const FNanoMeshAsset& Asset) = 0;

	/// @brief Returns the whole shared window and every cluster range of a `RegisterNanoMesh` handle.
	///
	/// The vertex / index windows go back to the sub-allocators (so a register/unregister cycle leaves the
	/// pool footprint flat) and every cluster range is marked dead, so an instance that still names one is
	/// skipped by the cull instead of being drawn against a recycled window. Idempotent: a stale handle
	/// answers `false` and changes nothing.
	virtual bool UnregisterNanoMesh(FGPUDrivenNanoMeshHandle Handle) = 0;

	/// @brief Expands one object's transform into ONE instance per cluster of `Handle`.
	///
	/// This is the convenience the Cluster-LOD path exists for: the caller publishes an object (a model
	/// matrix, a material, a bucket) and gets `ClusterCount` instance descriptors, each naming its own
	/// cluster range and carrying a WORLD-space cull bound derived from the cluster's local sphere
	/// (`center = Model * LocalBounds.xyz`, `radius = LocalBounds.w * ComputeMaxBasisLength(Model)`). The GPU
	/// then keeps only the clusters that form the current LOD cut, so one object costs one resident GPU scene
	/// and the visible triangle count follows the camera instead of the asset.
	///
	/// @param Template         The object: `Model` / `Tint` / `Bucket` / `MaterialId` / `UserData` are inherited.
	/// @param OutInstances     Appended to (never cleared), so several objects batch into one `SetInstances`.
	virtual void AppendNanoMeshInstances(FGPUDrivenNanoMeshHandle Handle,
		const FGPUDrivenInstanceDesc& Template,
		std::vector<FGPUDrivenInstanceDesc>& OutInstances) const = 0;

	/// @brief Publishes the normalized screen-space error budget of the Cluster-LOD cut.
	///
	/// A cluster is drawn when its OWN error projects at or below this value AND its PARENT's error projects
	/// above it, i.e. this is the screen-space error the coarser representation would introduce. Lower is
	/// denser geometry. Clamped into `[1e-5, 1.0]`; the default is `0.005`.
	virtual void SetLodErrorThreshold(float NormalizedScreenError) = 0;

	/// @brief The current Cluster-LOD screen-space error budget (see `SetLodErrorThreshold`).
	[[nodiscard]] virtual float GetLodErrorThreshold() const noexcept = 0;

	// ── Virtual-geometry streaming (fixed physical page pool + GPU feedback + LRU) ─────────

	/// @brief Sets the byte budget of the fixed physical page pool (default 64 MiB).
	///
	/// The pool is bounded on purpose: a scene with gigabytes of cooked geometry must render from a
	/// working set that fits, so a page that does not fit is either never streamed or evicted. A budget
	/// BELOW the resident Root Pages is allowed (the Root Page is never evicted): the pool then simply
	/// never grows a streaming page.
	virtual void SetGeometryPoolBudgetBytes(std::uint64_t MaxBytes) = 0;

	/// @brief Registers a PAGED NanoMesh: only Page 0 (the Root Page) is uploaded immediately.
	///
	/// Every other page starts `NotResident`: its clusters carry `KMeshRangeFlagNotResident`, are skipped by
	/// the GPU cull, and are requested through the GPU feedback buffer once an instance of the asset is on
	/// screen. Until a streaming page arrives, its PARENT cluster keeps being drawn (`SelfProj` is ignored
	/// for a cluster with unresident children), which is what makes the coarse level a hole-free fallback.
	///
	/// @param RootAndMeta The cooked asset (its `Pages` table is the streaming plan; the vertex / normal /
	///                    UV0 streams are kept as the CPU mirror a page upload quantizes from).
	/// @param VirtualPath The `VFS` path the page index bytes are read back from with
	///                    `ReadFileRange(Path, Page.FileOffset, Page.ByteSize, ...)`. An EMPTY path means
	///                    "in-memory only": pages still stream (from the CPU mirror) but do not touch VFS.
	/// @note W0.3: a page whose `FNanoMeshPageDesc::PayloadVersion >= 3` is read as its COMPRESSED
	///       `DiskBytes` block at `FileOffset` and decoded by `DecodeNanoMeshPageV3`
	///       (`<NanoMesh/NanoMeshPageDecode.h>`), i.e. its vertices come from the page itself, not from the
	///       asset's global streams. A `PayloadVersion == 2` page keeps the historical u32 index path byte
	///       for byte, so both versions coexist in one table. Each install is accounted at `GpuBytes` when
	///       the page declares it (`FGPUDrivenStreamingStats::V3PagesDecoded` / `V3DiskBytesSaved`).
	/// @return A handle whose `ClusterCount` is `asset.Clusters.size()`, or an invalid one when the asset is
	///         not paged / not valid / the range table cannot hold its clusters.
	virtual FGPUDrivenNanoMeshHandle RegisterStreamingNanoMesh(const FNanoMeshAsset& RootAndMeta,
		std::string_view VirtualPath) = 0;

	/// @brief The page pool's counters (never blocks, never touches the GPU).
	[[nodiscard]] virtual FGPUDrivenStreamingStats GetStreamingStats() const noexcept = 0;

	// ── The GPU scene ──────────────────────────────────────────────────────────────────────

	/// @brief Publishes this frame's instances (copied, so the caller keeps ownership of its array).
	///
	/// Instances whose `MeshId` is not a live range are skipped by the cull pass, never drawn with a stale
	/// range. A count above `MaxInstances` is truncated at the cap rather than rejected.
	virtual void SetInstances(std::span<const FGPUDrivenInstanceDesc> Instances) = 0;

	/// @brief How many instances are published (the count `SetInstances` truncated to the cap).
	[[nodiscard]] virtual std::size_t GetInstanceCount() const noexcept = 0;

	/// @brief Overwrites specific rows of the GPU scene, re-uploading ONLY those rows.
	///
	/// This is the steady-state path: a moving object publishes one update, the plugin writes one 128 B
	/// scatter record and lets a compute pass fold it into the resident scene. Batching many updates in one
	/// call is the intended usage (one dispatch for the whole batch), and an empty span is a no-op that
	/// records nothing at all.
	///
	/// @note The CPU mirror is updated too, so a later `GetLastFrameStats()` / re-publish sees the same data.
	///       An `Index` beyond the published count is SKIPPED (never folded onto row 0), which keeps a stale
	///       index from silently teleporting an unrelated object.
	virtual void UpdateInstances(std::span<const FGPUDrivenInstanceUpdate> Updates) = 0;

	// ── Hierarchical (TLAS) instance culling ───────────────────────────────────────────────

	/// @brief Enables / disables the TLAS hierarchy gate of the cull pass (default `true`).
	///
	/// When enabled AND the `SpatialAccel` plugin is installed, `SetInstances` builds a 64 B Morton LBVH
	/// over the instance bounds, `UpdateInstances` refits it IN PLACE, and a `GPUDriven.BvhCull` compute
	/// pass walks that tree on the device to produce a per-instance candidate mask. The existing cull then
	/// skips an instance whose mask bit is 0 before it pays for the range fetch, the Cluster-LOD
	/// projection or the HZB taps.
	///
	/// The mask is CONSERVATIVE by construction (a subtree is only rejected when its bounding box is
	/// outside a frustum plane, and an instance's sphere is inside that box), so the visible set -- and
	/// therefore every pixel of every frame -- is bit-for-bit what the flat cull produced. With the plugin
	/// ABSENT the whole path is skipped and the cull runs exactly as it always did: no error, no warning,
	/// no regression.
	virtual void SetHierarchicalCullingEnabled(bool bEnabled) = 0;

	/// @brief Whether the hierarchy gate is enabled (the switch's own value, never "is it active").
	[[nodiscard]] virtual bool IsHierarchicalCullingEnabled() const noexcept = 0;

	/// @brief The resident TLAS counters (`bActive` says whether the hierarchy really gated this frame).
	[[nodiscard]] virtual FGPUDrivenBvhStats GetLastFrameBvhStats() const noexcept = 0;

	/// @brief Publishes this frame's view (camera matrix + frustum planes + light).	///
	/// Single-view convenience: it overwrites view 0 and keeps any target names already set. A frame that
	/// needs several views (shadow cascades, reflections) calls `SetViews` instead.
	virtual void SetView(const FGPUDrivenViewDesc& View) = 0;

	/// @brief Publishes EVERY view this frame renders, replacing the previous set.
	///
	/// Each view owns its frustum, its camera and (optionally) its own target pair; the plugin culls the
	/// shared GPU scene once per view and issues one `DrawIndexedIndirectCount` per view. Views beyond
	/// `KGPUDrivenMaxViews` are ignored.
	/// @return How many views were accepted (the count `GetViewCount()` will report).
	virtual std::uint32_t SetViews(std::span<const FGPUDrivenViewDesc> Views) = 0;

	/// @brief How many views are published right now.
	[[nodiscard]] virtual std::uint32_t GetViewCount() const noexcept = 0;

	/// @brief Names the persistent render targets view 0 draws into.
	///
	/// Both must already exist through `IRenderService::CreateOrResizeRenderTarget`; the feature imports
	/// them per frame and resizes with them. Until both are named, no pass is recorded for that view.
	virtual void SetRenderTargets(std::string_view ColorTargetName,
		std::string_view DepthTargetName) = 0;

	// ── Observability ──────────────────────────────────────────────────────────────────────

	/// @brief Counters from the last built frame (never blocks).
	[[nodiscard]] virtual FGPUDrivenFrameStats GetLastFrameStats() const noexcept = 0;

	/// @brief Reads one view's GPU draw counter back and reports how many instances survived culling.
	///
	/// This is the verification hook: it proves the cull pass ran on the device (per view) and did not keep
	/// everything unconditionally. BLOCKING (one device readback), so call it at a frame boundary.
	/// @param ViewIndex Which published view to read (`>= GetViewCount()` answers `false`).
	/// @return `false` when the plugin is not initialized / indirect draws are unsupported.
	virtual bool GetGpuVisibleCount(std::uint32_t ViewIndex, std::uint32_t& OutVisible) = 0;

	/// @brief How many instances the previous-frame pyramid DEFERRED for this view (Phase-2 candidates).
	///
	/// A deferred instance is not culled yet: it is queued for a re-test against the pyramid built from the
	/// CURRENT frame. This accessor exists so a regression can prove the queue is populated -- without a
	/// populated queue the two-phase loop is untested.
	virtual bool GetGpuDeferredCount(std::uint32_t ViewIndex, std::uint32_t& OutDeferred) = 0;

	/// @brief Reads one view's PER-BUCKET counters back (the proof that bucketing really partitioned).
	///
	/// Same blocking contract as `GetGpuVisibleCount`. A caller that never sets `Bucket` sees every visible
	/// instance in `OutCounts[0]` and zeros elsewhere, which is exactly the single-bucket behaviour.
	virtual bool GetGpuBucketCounts(std::uint32_t ViewIndex,
		std::uint32_t (&OutCounts)[KGPUDrivenBucketCount]) = 0;

	// ── NM-12: per-bucket command-window capacity (the "geometry was dropped" knobs) ────────────────

	/// @brief Pins the per-bucket command-window capacity (`0` = automatic, which is the default).
	///
	/// `uCounts[bucket]` is `atomicAdd`-ed once per emitted draw, and the command windows are laid out at
	/// `Bucket * Capacity`. The DEFAULT capacity is the instance cap (`Initialize`'s `MaxInstances`), which
	/// can never overflow by construction — so this hook exists for two reasons:
	///   * a regression shrinks it (e.g. to 10% of the published instance count) to PROVE the overflow path
	///     is live: the frame's `FGPUDrivenFrameStats::BucketOverflowCount` must become non-zero, and the
	///     missing geometry is then attributed to that number instead of vanishing;
	///   * a caller that wants a bounded per-bucket window can pin one explicitly.
	///
	/// While an override is set the automatic growth policy is SUSPENDED — the caller owns the number, and
	/// growing it would both fight the caller and re-create every counter block once per frame. The overflow
	/// is still counted, reported and warned about; clearing the override (`0`) restores the automatic
	/// policy, which grows from whatever the last observed overflow asked for.
	///
	/// @param PerBucketCapacity Clamped into `[1, MaxInstances]`; `0` restores the automatic policy.
	virtual void SetBucketCapacityOverride(std::uint32_t PerBucketCapacity) = 0;

	/// @brief The per-bucket command-window capacity the NEXT frame publishes (`>= 1`).
	[[nodiscard]] virtual std::uint32_t GetBucketCapacity() const noexcept = 0;

	// ── W3-4: the Wave-3 mechanisms (every entry point is APPENDED, every switch defaults to off) ───
	//
	// The four switches below are the whole compatibility story: `bEnableSwRaster` /
	// `bEnableHierarchyTraversal` / `bEnableMaterialTileBinning` are `false` and `bEnablePreciseProjection`
	// is `true`, so a caller that never touches them gets the exact pre-Wave-3 frame EXCEPT that the HZB test
	// now uses the exact sphere footprint (which provably culls a superset and therefore changes no pixel).

	/// @brief Injects the host's flat `FTaskSystem` for the asynchronous page reads (NM-05).
	///
	/// Contract: NEVER a private thread pool. `PumpStreaming` posts one `FTaskSystem` job per page read and
	/// collects the finished ones on the NEXT frame, so the recording thread never blocks on disk and a
	/// steady-state frame performs no blocking read. `nullptr` (the default) keeps the reads INLINE in the
	/// pump, which is the documented safe fallback for a CLI / cook process with no task system.
	///
	/// @note The pointer must outlive the plugin (the host owns it). The plugin never dereferences it from a
	///       worker thread; it only calls `ParallelFor` / the job API on the calling thread.
	virtual void SetTaskSystem(FTaskSystem* TaskSystem) = 0;

	/// @brief Enables the compute SOFTWARE rasteriser and the VisBuffer64 resolve path (NM-10 / NM-16; default
	///        `false`).
	///
	/// When enabled on a device that reports 64-bit storage-buffer atomics (the W0-1 HighEnd probe,
	/// `Caps.bShaderBufferInt64Atomics`), the visible clusters the cull classified as "small enough" are
	/// rasterised by `GPUDriven.SwRaster` into ONE `atomicMax`-resolved `VisBuffer64`, and
	/// `GPUDriven.EmitDepthTargets` bridges that buffer back into the shared hardware `D32_SFloat` Reverse-Z
	/// depth + `R32G32_UInt` visibility target. Anything else (no support, no visibility-buffer view) leaves
	/// the hardware path exactly as it was.
	virtual void SetSwRasterEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsSwRasterEnabled() const noexcept = 0;

	/// @brief Enables the 4-wide NODE-LAYER cull (`GPUDriven.HierarchyCull`, NM-02; default `false`).
	///
	/// The flat cull evaluates one instance per cluster (`O(Instances x Clusters)`). With the switch on, a
	/// persistent traversal walks the asset's node table once per (asset, root) and publishes a per-CLUSTER
	/// candidate mask; the flat cull then reads that mask before it pays for the range fetch, the projection
	/// or the HZB taps. The mask is CONSERVATIVE (a subtree is only rejected when its sphere is provably
	/// outside a frustum plane or fully occluded), so the visible set -- and every pixel -- is identical.
	virtual void SetHierarchyTraversalEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsHierarchyTraversalEnabled() const noexcept = 0;

	/// @brief Enables `GPUDriven.MaterialClassify` + per-bin resolve (NM-16b/c; default `false`).
	///
	/// The classify pass walks the visibility buffer once, writes a per-pixel BIN id (`material x depth
	/// bucket`, log2 depth distribution) and counts each bin. The resolve is then recorded per non-empty bin,
	/// and a `2x2` quad that shares a bin evaluates its material ONCE -- which is what breaks the historical
	/// 32-material inline ceiling and drops the resolve's shading work.
	virtual void SetMaterialTileBinningEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsMaterialTileBinningEnabled() const noexcept = 0;

	/// @brief Enables the precise sphere projection / HZB mip / normal-cone back-face cull (default `true`).
	///
	/// Provided as a switch so a regression can A/B the exact footprint against the historical 8-corner AABB
	/// on the SAME scene; the two paths must agree on every pixel (the exact footprint can only reject a
	/// cluster that is fully occluded).
	virtual void SetPreciseProjectionEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsPreciseProjectionEnabled() const noexcept = 0;

	/// @brief Enables the GPU NORMAL-CONE back-face cull (NM-10; default `false`).
	///
	/// A cluster carries its builder-measured normal cone (`FNanoCluster::PackedNormalCone`, 4 B, octahedral
	/// axis + `cos(halfAngle)`). When the whole cone faces away from the eye, NO triangle of the cluster can be
	/// visible and the cull rejects it after 4 bytes instead of projecting it and paying five HZB taps.
	///
	/// DEFAULT OFF, and that is the compatibility story rather than a shortcut: the forward and visibility
	/// pipelines rasterise with `CullMode::None` (two-sided), so rejecting a back-facing cluster CHANGES the
	/// image for two-sided geometry -- a flat card seen from behind would disappear. The switch therefore
	/// belongs to a caller that knows its geometry is closed / single-sided, which is exactly the scene shape
	/// the mechanism is for. The rejections are counted in `FGPUDrivenWave3Stats::BackFaceCulledClusters`, so
	/// enabling it is measurable rather than a leap of faith.
	virtual void SetNormalConeCullEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsNormalConeCullEnabled() const noexcept = 0;

	/// @brief Enables the optional LOD-boundary dither (NM-20; default `false`).
	///
	/// A fine cluster whose projected error is within the dither band drops a Bayer-selected subset of its
	/// pixels, so a LOD switch fades instead of popping. A coarse cluster is never dithered.
	virtual void SetLodDitherEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsLodDitherEnabled() const noexcept = 0;

	/// @brief The Wave-3 mechanisms' counters (never blocks, never touches the GPU).
	[[nodiscard]] virtual FGPUDrivenWave3Stats GetWave3Stats() const noexcept = 0;

	// ── Stage 3: the unified CLUSTERED LIGHT GRID (the 3A mixed pipeline's shared light base) ─────
	//
	// APPENDED at the very end of the interface on purpose: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it, and every already-built plugin that holds an
	// `IGPUDrivenService*` would then dispatch into the wrong body.
	//
	// The four calls are the WHOLE contract a lighting consumer needs:
	//   * `SetSceneLights` publishes this frame's local lights (a value copy, so the caller keeps its array);
	//   * `GPUDriven.ClusteredLightCull` buckets them into the `16 x 9 x 24` froxel grid ONE frame after the
	//     publish (the kernel reads the resident light SSBO, never a per-frame upload);
	//   * `GetClusteredLightBuffer` / `GetClusteredLightGridBuffer` hand the two opaque GPU handles to the
	//     main opaque shading AND to `ForwardTranslucent`, so both shade from the SAME bytes -- the froxel
	//     lookup cannot disagree between the opaque and the translucent half of one pixel;
	//   * `GetClusteredLightStats` reports what the kernel really assigned (never a re-derivation).
	//
	// A consumer links NOTHING: `FClusteredLightGpu` / `FClusteredLightGridStats` are plain values in
	// `GPUDriven/ClusteredLightGrid.h`, and the two handles are `{Index, Generation}` values.

	/// @brief Publishes this frame's LOCAL lights (copied, so the caller keeps ownership of its array).
	///
	/// Contract: the array is uploaded into ONE resident SSBO at the next frame boundary and
	/// `GPUDriven.ClusteredLightCull` bins it into the froxel grid. An EMPTY span drops every light and skips
	/// the pass entirely (the grid is then declared empty, which a consumer reads as "no local lights").
	/// A light record whose `Meta[0]` is not a known `EClusteredLightType` is skipped by the kernel instead of
	/// being binned with an invented type.
	/// @note Frame thread. The upload is a `CpuToGpu` memcpy, never a blocking staging copy.
	virtual void SetSceneLights(std::span<const FClusteredLightGpu> Lights) = 0;

	/// @brief The resident light SSBO (`KInvalid`-shaped {} when no light was ever published).
	///
	/// Bound by a consumer at `set 0, binding 12` as `readonly buffer ClusteredLights { ClusteredLight u[]; }`,
	/// where `ClusteredLight` is the 64 B std430 mirror of `FClusteredLightGpu`.
	[[nodiscard]] virtual FRHIBufferHandle GetClusteredLightBuffer() const noexcept = 0;

	/// @brief The ONE froxel-grid SSBO: `FroxelCount` header pairs, then `FroxelCount` runs of indices.
	///
	/// Layout: `[0, ClusteredLightHeaderBytes())` is the `(ListOffset, ListCount)` table and the rest is
	/// `KClusteredLightMaxPerFroxel` `uint32` indices per froxel (`ClusteredLightGridBufferBytes()` total).
	[[nodiscard]] virtual FRHIBufferHandle GetClusteredLightGridBuffer() const noexcept = 0;

	/// @brief The grid's counters (`Lights` is the count the kernel really read).
	[[nodiscard]] virtual FClusteredLightGridStats GetClusteredLightStats() const noexcept = 0;

	// ── W0.2 / M10-G1: the SurfaceCache + L2 sky SH INDIRECT channel (APPENDED at the end) ─────────
	//
	// APPENDED for the same reason the clustered-light block above is: inserting a virtual anywhere else
	// would shift the vtable slot of every method declared after it, and every already-built plugin that
	// holds an `IGPUDrivenService*` would dispatch into the wrong body.
	//
	// The channel is ONE publication (`SetSurfaceCacheGi`) plus ONE global A/B switch: a producer that
	// owns the `SurfaceCache` service publishes the two SSBOs, the two atlases and the baked SH; the draw
	// pass then arms the `GD_SURFACE_CACHE_GI` shader variant, whose indirect DIFFUSE term becomes
	//     `cards radiance (normal^4 blended, depth-gated) + L2 sky SH irradiance`
	// INSTEAD of the three-colour hemisphere constant. With the switch off -- or with no producer -- the
	// fragment stage is byte-for-byte the pre-W0.2 shader, which is the compatibility contract.

	/// @brief Publishes (or withdraws) the SurfaceCache GI channel.
	///
	/// A descriptor whose `IsUsable()` is false WITHDRAWS the channel: the next frame's draw pass compiles /
	/// selects the plain fragment variant, exactly as if the producer had never run.
	/// @note Frame thread (it only copies values; the SH is uploaded to a small resident uniform buffer).
	virtual void SetSurfaceCacheGi(const FGPUDrivenSurfaceCacheGiDesc& Desc) = 0;

	/// @brief The GLOBAL A/B switch of the GI channel (default `false`; the caller decides).
	///
	/// This is the switch a regression flips to compare "SurfaceCache GI" against the shipped hemisphere
	/// ambient on the SAME frame. It ANDs with the producer's own `FGPUDrivenSurfaceCacheGiDesc::bEnabled`,
	/// so neither side can force the channel on alone.
	virtual void SetSurfaceCacheGiEnabled(bool bEnabled) = 0;

	/// @brief The global switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsSurfaceCacheGiEnabled() const noexcept = 0;

	/// @brief `true` when the `GD_SURFACE_CACHE_GI` fragment variant really recorded the last frame.
	///
	/// The distinction from `IsSurfaceCacheGiEnabled` is the point: switch on + no cards + no handle is a
	/// REPORTED state (`GetSurfaceCacheGiStats().bActive == false`), never a silent fallback.
	[[nodiscard]] virtual bool IsSurfaceCacheGiActive() const noexcept = 0;

	/// @brief The GI channel's observables (switch, activity, counts, compiled variants, SH energy, probes).
	[[nodiscard]] virtual FGPUDrivenSurfaceCacheGiStats GetSurfaceCacheGiStats() const noexcept = 0;

	// ── UE 5.6 Nanite plan B: 1 Object = 1 Instance + bounded GPU BFS (APPENDED at the end) ───────
	//
	// APPENDED for the same reason as every block above: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it. The switch defaults to ON because the path is a pure
	// win for a caller that publishes `bNanoObject` instances, and is a no-op for one that does not.

	/// @brief The A/B switch of the plan-B object queue (default `true`).
	///
	/// With it OFF, a caller that publishes `bNanoObject` instances must fall back to its own expansion
	/// (the historical `AppendNanoMeshInstances` path); the GPU scene then degrades those instances to
	/// their first cluster range rather than inventing geometry.
	virtual void SetNanoObjectQueueEnabled(bool bEnabled) = 0;
	[[nodiscard]] virtual bool IsNanoObjectQueueEnabled() const noexcept = 0;

	/// @brief The plan-B observables of the last frame (never blocks, never touches the GPU).
	[[nodiscard]] virtual FGPUDrivenNanoObjectStats GetNanoObjectQueueStats() const noexcept = 0;

	// ── Wave 2A / S1..S7: the virtual-shadow-map channel (APPENDED at the end) ──────────────────
	//
	// APPENDED for the same reason as every block above: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it, and every already-built plugin that holds an
	// `IGPUDrivenService*` would then dispatch into the wrong body. The five calls below are the WHOLE
	// contract the `VirtualShadowMap` producer needs, and a process that never installs that plugin keeps
	// the shipped four-cascade CSM PCF because `IsVirtualShadowMapEnabled()` then reads `false`.
	//
	// What the channel changes when it is armed (`GD_VIRTUAL_SHADOW_MAP`):
	//   * the DIRECTIONAL sun term samples the 17-level clipmap through `VsmEvaluateSoftShadow` (the SMRT
	//     cone: the pow2 step, the depth-history slope extrapolation and the 1.05 relative tolerance)
	//     instead of the 9-tap Poisson disc over a 4-cascade atlas -- contact hardening for free, and no
	//     400 m cascade truncation;
	//   * the LOCAL point / spot loop multiplies each `CastShadow` light by its own virtual shadow factor,
	//     which is what finally makes a lamp stop lighting the far side of a wall;
	//   * every other byte of the fragment stage is the SAME source: the variant is additive.

	/// @brief Publishes (or withdraws) the virtual-shadow-map channel.
	///
	/// A descriptor whose `IsUsable()` is false WITHDRAWS the channel: the next frame's draw pass compiles /
	/// selects the plain (or CSM) fragment variant, exactly as if the producer had never run.
	/// @note Frame thread. It copies plain values only; the projection table is uploaded into a small
	///       resident uniform buffer for this ring slot.
	virtual void SetVirtualShadowMap(const FGPUDrivenVirtualShadowMapDesc& Desc) = 0;

	/// @brief The GLOBAL A/B switch of the VSM channel (default `false`; the caller decides).
	///
	/// This is the switch a regression flips to compare "virtual shadow maps" against the shipped CSM on the
	/// SAME scene. It ANDs with the producer's own `FGPUDrivenVirtualShadowMapDesc::bEnabled`, so neither side
	/// can force the channel on alone.
	virtual void SetVirtualShadowMapEnabled(bool bEnabled) = 0;

	/// @brief The global switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsVirtualShadowMapEnabled() const noexcept = 0;

	/// @brief `true` when the `GD_VIRTUAL_SHADOW_MAP` fragment variant really recorded the last frame.
	///
	/// The distinction from `IsVirtualShadowMapEnabled` is the point: switch on + no projection table + no
	/// pool handle is a REPORTED state (`GetVirtualShadowMapStats().bActive == false`), never a silent
	/// fallback.
	[[nodiscard]] virtual bool IsVirtualShadowMapActive() const noexcept = 0;

	/// @brief The VSM channel's observables (switch, activity, projection counts, compiled variants).
	[[nodiscard]] virtual FGPUDrivenVirtualShadowMapStats GetVirtualShadowMapStats() const noexcept = 0;

	// ── Wave 2B / W2B.4: the virtual-geometry CLOSED LOOP (APPENDED at the very end) ────────────────
	//
	// APPENDED for the same reason as every block above: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it, and every already-built plugin that holds an
	// `IGPUDrivenService*` would then dispatch into the wrong body. The three switches default to OFF, so a
	// caller that never touches them keeps the exact pre-Wave-2B frame -- no extra pipeline, no extra binding,
	// not one different pixel.
	//
	// What the three mechanisms are, in one line each (see `<GPUDriven/ProgrammableRaster.h>`,
	// `<GPUDriven/ClusterBatch.h>` and `<GPUDriven/ShadeBinning.h>` for the CPU twins the acceptance suite
	// diffs the kernels against):
	//   * PROGRAMMABLE RASTER -- the material's `EGPUDrivenRasterFlagsType` bits are honoured during
	//     rasterisation: a `MaskedAlphaClip` pixel is discarded before a visibility record is written (so a
	//     masked material stops being forced into the forward pass) and a `WorldPositionOffset` vertex is
	//     displaced by its wind field, with the CLUSTER'S CULL BOUND inflated by the field's analytic maximum
	//     (so the displaced geometry can never be culled by a box that no longer encloses it);
	//   * CLUSTER BATCH -- the visible clusters are appended into ONE buffer from TWO ends (SW micro-triangle
	//     clusters from the low address, HW clusters from the high address), with the UE collision trim when
	//     the two ends meet, so a far-field frame and a close-up frame share one allocation;
	//   * FOUR-PASS SHADING BINNING -- COUNT -> RESERVE -> SCATTER -> VALIDATE over up to 256 active bins, with
	//     an atomic reserve prefix sum, a COMPACT pixel list and a validated indirect dispatch whose
	//     `GroupCountX` is exactly the number of NON-EMPTY bins (zero empty dispatches, M24).

	/// @brief Enables the PROGRAMMABLE RASTER path (MaskedAlphaClip + WorldPositionOffset; default `false`).
	///
	/// With it OFF, a material's raster flags are published (the record round-trips) but the rasteriser keeps
	/// the shipped behaviour: no displacement and no per-pixel clip. With it ON, the flags are honoured ONLY for
	/// a device that really executes the visibility / software-raster path (64-bit storage atomics for the
	/// `VisBuffer64` record); anywhere else `GetVgClosedLoopStats().bProgrammableRasterActive` stays `false`
	/// instead of silently drawing the rest position as if the wind were dead.
	virtual void SetProgrammableRasterEnabled(bool bEnabled) = 0;

	/// @brief The programmable-raster switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsProgrammableRasterEnabled() const noexcept = 0;

	/// @brief Enables the bidirectional CLUSTER BATCH queue (default `false`).
	///
	/// The switch is the A/B handle for "one buffer, two ends" versus "two fixed windows": a regression flips it
	/// on the SAME scene and asserts that the two ends partition the visible set and that no slot is written
	/// twice.
	virtual void SetClusterBatchEnabled(bool bEnabled) = 0;

	/// @brief The cluster-batch switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsClusterBatchEnabled() const noexcept = 0;

	/// @brief Enables the FOUR-PASS shading binning (default `false`).
	///
	/// With it OFF the classify pass keeps its single-pass, modulo-folded binning (`MaterialId % 32`) that the
	/// Wave-3 resolve was built on -- byte-identical to the shipped frame. With it ON the four passes run over
	/// up to 256 bins, the resolve consumes the COMPACT element list, and an empty bin costs no dispatch at all.
	virtual void SetShadeBinningPassesEnabled(bool bEnabled) = 0;

	/// @brief The four-pass binning switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsShadeBinningPassesEnabled() const noexcept = 0;

	/// @brief The three mechanisms' observables (switches, activity, counters; never blocks).
	[[nodiscard]] virtual FGPUDrivenVgClosedLoopStats GetVgClosedLoopStats() const noexcept = 0;

	// ── Wave 3 / W3.2: the MegaLights STOCHASTIC LIGHT SAMPLER (APPENDED at the very end) ───────────────
	//
	// Appended for the same reason as every block above: a virtual inserted anywhere else would shift the
	// vtable slot of every method declared after it and every already-built plugin holding an
	// `IGPUDrivenService*` would dispatch into the wrong body. The switch defaults to OFF, so a caller that
	// never touches it keeps the exact pre-Wave-3 frame: the clustered-light path still shades every light it
	// reaches, and not one byte of the sampler's pipeline is created.
	//
	// What the mechanism is, in one line: `K` candidate lights per pixel instead of every light in reach, a
	// ReSTIR reservoir per pixel that reconstructs an UNBIASED estimate of the full sum
	// (`W = (1 / p_hat) * (w_sum / M)`), and a spatial-reuse merge that divides the variance by the number of
	// reservoirs merged. `MegaLights.h` holds the CPU kernels and the proof of unbiasedness; the acceptance
	// suite grades the sample mean against the exhaustive `O(N)` sum on both the CPU and a real device.

	/// @brief Publishes the sampler's tuning (candidate count / spatial samples / seed / frame).
	///
	/// Takes effect on the next recorded pass. The values are clamped by `FMegaLightsConfig`'s own accessors,
	/// so an out-of-range count cannot turn the dispatch into an unbounded loop.
	virtual void SetMegaLightsConfig(const FMegaLightsConfig& Config) = 0;

	/// @brief The sampler's current tuning.
	[[nodiscard]] virtual FMegaLightsConfig GetMegaLightsConfig() const noexcept = 0;

	/// @brief Enables the stochastic light sampler (default `false`).
	///
	/// With it OFF the plugin publishes lights exactly as before and records no sampler pass. With it ON the
	/// probe surface can drive `GPUDriven.MegaLightsSample` / `.Reuse`; the frame-graph integration belongs to
	/// the renderer's own stage order, exactly like the W2B.4 mechanisms.
	virtual void SetMegaLightsEnabled(bool bEnabled) = 0;

	/// @brief The sampler switch's own value (never "is it active").
	[[nodiscard]] virtual bool IsMegaLightsEnabled() const noexcept = 0;

	/// @brief The sampler's observables (switch, activity, the drained counter block; never blocks).
	[[nodiscard]] virtual FGPUDrivenMegaLightsStats GetMegaLightsStats() const noexcept = 0;

	// ── W2B.4f: the DEFERRED / DEPTH-PROJECTED DECAL pass (APPENDED at the very end) ──────────────────
	//
	// Appended for the same reason as every block above: a virtual inserted anywhere else would shift the
	// vtable slot of every method declared after it and an already-built consumer holding an
	// `IGPUDrivenService*` would dispatch into the wrong body. A caller that never publishes a decal keeps
	// the exact pre-Wave-2B frame: no pass is recorded, no pipeline is created and not one pixel changes.
	//
	// WHAT IT IS: the mechanism UE calls a `DecalComponent`. Every decal is an oriented BOX in world space;
	// the pass rasterises that box's back faces with no depth test and no depth write, and the fragment
	// stage reconstructs each covered pixel's world position from the frame's own Reverse-Z depth, maps it
	// into the box's local `[-HalfExtent, +HalfExtent]` space, and -- for the pixels inside the box --
	// samples the decal's RGBA albedo through the SAME Set 1 bindless table the materials use and blends it
	// into the HDR scene colour. That is why a decal conforms to ANY surface (a ramp, a crate, a pipe)
	// instead of floating in front of it: it is projected onto the depth buffer, not drawn as a quad.
	virtual void SetDecals(std::span<const FGPUDrivenDecalDesc> Decals) = 0;

	/// @brief How many decals are armed right now (the count `SetDecals` published, after sorting).
	[[nodiscard]] virtual std::uint32_t GetDecalCount() const noexcept = 0;

	// ── W3-R3: the REFLECTION-PROBE IBL channel + the VoxelSDF DFAO channel (APPENDED at the very end) ──
	//
	// APPENDED for the reason every block above was: a virtual inserted anywhere else would shift the vtable
	// slot of every method declared after it, and every already-built consumer holding an
	// `IGPUDrivenService*` would dispatch into the wrong body. Every default is the pre-Round-3 behaviour:
	// no probe published == the analytic sky / ground gradient exactly as before, no DFAO published == the
	// `SunShadow` sky proxy exactly as before, and not one pixel changes.

	/// @brief Publishes the level's reflection probes (copied, so the caller keeps ownership of its array).
	///
	/// The array is uploaded with the NEXT frame's environment block; the fragment stage then blends the
	/// probes covering each shaded point by a smooth radial weight and uses their three-band radiance as the
	/// `SpecularIbl` source. An EMPTY span withdraws the channel (the analytic gradient comes back).
	/// @note Frame thread. At most `KGPUDrivenMaxReflectionProbes` entries are kept; a probe whose
	///       `bEnabled` is false is skipped without shifting the others.
	virtual void SetReflectionProbes(std::span<const FGPUDrivenReflectionProbeDesc> Probes) = 0;

	/// @brief Publishes (or withdraws) the `Plugins/Rendering/VoxelSDF` DFAO channel.
	///
	/// A descriptor whose `IsUsable()` is false WITHDRAWS the channel: the next frame's draw pass compiles /
	/// selects the fragment variant without the cone trace, exactly as if the producer had never run.
	virtual void SetVoxelSdfAo(const FGPUDrivenVoxelSdfAoDesc& Desc) = 0;

	/// @brief The two channels' observables (never blocks, never touches the GPU).
	[[nodiscard]] virtual FGPUDrivenIndirectRadianceStats GetIndirectRadianceStats() const noexcept = 0;

	// ── THE SHADER DEBUG VIEW (APPENDED at the very end) ────────────────────────────────────────────
	//
	// Appended for the reason every block above was: a virtual inserted anywhere else would shift the
	// vtable slot of every method declared after it and an already-built consumer holding an
	// `IGPUDrivenService*` would dispatch into the wrong body. The default (`None`) is the pre-existing
	// frame: the environment block's `GroundBounce.w` stays `0`, the fragment stage's debug branch is not
	// taken, and not one pixel changes.
	//
	// The view travels to the GPU as ONE ordinal in `FGPUDrivenEnvironmentBlock::GroundBounce.w` -- the
	// reserved `w` lane of a `vec4` that has shipped since the block existed, so the switch costs ZERO
	// bytes of uniform buffer and CANNOT shift any other field's std140 offset. The fragment stage reads
	// it BEFORE it writes `oColor` and substitutes the selected channel for the shaded radiance.

	/// @brief Selects the debug view this process renders (`None` restores the PBR frame).
	///
	/// An explicit call PINS the view: a later `r.GPUDriven.DebugView` change no longer overrides it, which
	/// is the precedence an acceptance run needs (`--debug-view=shadow` must stay shadow for 25 frames).
	/// The value is clamped into `[None, KGPUDrivenDebugViewCount)`; an out-of-range ordinal selects `None`
	/// rather than wrapping onto a different diagnostic.
	virtual void SetDebugView(EGPUDrivenDebugViewType View) = 0;

	/// @brief The debug view in force: the explicit `SetDebugView` value, else the live
	///        `r.GPUDriven.DebugView` CVar (`0` when that CVar was never registered).
	[[nodiscard]] virtual EGPUDrivenDebugViewType GetDebugView() const noexcept = 0;

	// ── B2b-1: the DYNAMIC mesh window (APPENDED at the very end) ─────────────────────────────────
	//
	// Appended for the reason every block above was: a virtual inserted anywhere else would shift the vtable
	// slot of every method declared after it, and every already-built consumer holding an
	// `IGPUDrivenService*` would dispatch into the wrong body.
	//
	// WHY THIS IS THE FINAL-FORM CONTRACT FOR A SKINNED MESH (and not a CPU-skinning shortcut):
	// the pool is a per-mesh quantized WINDOW (positions UNORM16 inside that range's own `Min/Extent`,
	// normals octahedral SNORM16), and the draw stage is completely blind to WHERE a vertex came from. So
	// "a skinned mesh" in the renderer's terms is exactly "a mesh whose vertex window is rewritten every
	// frame". The PRODUCER can be replaced -- CPU linear-blend skinning today (UE's `bUseCPUSkinning`), a
	// compute pass writing the same pool window later -- without the renderer, the cull or the draw
	// contract changing by one byte. That is the layering this call exists to make possible; it is not a
	// temporary path that a GPU producer would have to tear out.

	/// @brief Rewrites an ALREADY REGISTERED mesh's vertex window in place (a DYNAMIC mesh).
	///
	/// The window keeps the `(Min, Extent)` it was registered with, so the 16-bit quantization volume is
	/// FROZEN at registration: a caller whose deformation can leave that box must register with a box that
	/// covers it (a character registers with its skeleton-reach box, not its bind-pose AABB). Positions /
	/// normals are re-quantized with the SAME codec the registration used, then only that window is
	/// re-uploaded -- never the whole pool.
	///
	/// The index window, the UV stream and every other mesh range are untouched, so a dynamic mesh costs
	/// one vertex-window upload per frame and NOTHING else: no `RegisterMesh`, no pool growth, no range
	/// table re-upload.
	///
	/// @param MeshId    An id `RegisterMesh` answered (`KGPUDrivenInvalidMeshId` / a released id / a
	///                  NanoMesh cluster range -- which owns no window of its own -- are all refused).
	/// @param Positions The full object-space position stream: EXACTLY as many entries as the
	///                  `Positions` span `RegisterMesh` was given for this id (a shorter or longer span is
	///                  a count mismatch and is refused rather than partially applied).
	/// @param Normals   The unit normal stream, the same count.
	///
	/// @return false for an unknown id, a count mismatch, or a non-finite value; the range is untouched
	///         then -- validation runs over the WHOLE input before a single byte is written, so a refused
	///         call can never leave a half-updated window on screen.
	/// @note Frame boundary: it performs one (possibly blocking) window upload, exactly like `RegisterMesh`.
	virtual bool UpdateMeshVertices(std::uint32_t MeshId, std::span<const FVec3> Positions,
		std::span<const FVec3> Normals) = 0;

	// ── B2b / W4: the ZERO-BLOCKING GPU SKINNING write channel (APPENDED at the very end) ────────
	//
	// WHY IT EXISTS. `UpdateMeshVertices` above is the CPU producer: it quantizes on the CPU and then
	// stages the window through `IRHI::UploadBuffer`, which for a `GpuOnly` buffer is a
	// `CopyThroughStaging` round trip that WAITS on a fence. That is a legal frame-boundary cost for a
	// hand-authored dynamic mesh (RHIDemo's V5-V7 windows) and an illegal one for a character, whose pose
	// changes every frame -- a per-frame fence wait is exactly what R16 forbids.
	//
	// SO THE PRODUCER MOVED TO THE GPU. A GPU skinner (`Render/GpuSkinning.h`) writes its own 64 B
	// `FGpuSkinnedVertex` cache, and this call hands that buffer to the plugin, which quantizes it into the
	// mesh's frozen window with ONE compute dispatch (`GPUDriven.PackSkinnedPool`) inside the frame graph.
	// No staging buffer, no upload, no fence: the CALL ITSELF IS A QUEUE PUSH.
	//
	// WHERE IT RUNS. The plugin records the pack pass immediately after its `Prepare` stage hooks and
	// BEFORE any view's `Cull` / `DepthPrepass` / `Draw`, and chains that pass in front of the cull -- so
	// "packed before drawn" is structural, not a caller responsibility. The producer's own compute pass
	// must therefore have been recorded FIRST (it is, by construction: a `Prepare` hook), and the RDG
	// derives that edge from this call's buffer being claimed as a writer by the skinning pass and a
	// reader by the pack pass.
	//
	// WHY THE HANDLE IS AN ARGUMENT rather than the plugin querying a skinner: this header stays free of
	// any `Render` type (it names `IRHI` handles only), so the caller -- which already owns its
	// `FGpuSkinningContext` -- states which buffer to read. The plugin never learns what a bone is.

	/// @brief Queues ONE mesh's GPU-skinned vertices to be quantized into its pool window this frame.
	///
	/// The quantizer is the SAME one `RegisterMesh` uses (UNORM16 position inside the range's FROZEN
	/// `Min/Extent`, octahedral SNORM16 normal), and this window's tangent / visibility streams are
	/// refreshed in the same dispatch when the pool carries them. The window's `Min` / `Extent` are read
	/// from the RANGE, never re-derived, so a deforming mesh keeps a stable decode frame.
	///
	/// @param MeshId              An id `RegisterMesh` answered. A released id, `KGPUDrivenInvalidMeshId`
	///                            and a NanoMesh cluster range (which owns no window of its own) are all
	///                            refused.
	/// @param SkinnedVertexBuffer The producer's GPU-resident `FGpuSkinnedVertex` array (64 B stride:
	///                            `CurrPosition / PrevPosition / CurrNormal / CurrTangent`). It must have
	///                            been created `Storage` and must outlive this frame.
	/// @param VertexCount         How many vertices to pack. It must EQUAL the count this mesh was
	///                            registered with (a shorter or longer stream is a mismatch, not a partial
	///                            pack).
	///
	/// @return `false` when the call was refused -- the frame's queue and the window are untouched then.
	///         A `true` return means "recorded for this frame's pack pass", not "already on the GPU": the
	///         upload happens inside the frame graph, which is the whole point.
	/// @note Frame-thread, frame-boundary call. It performs NO upload, NO readback and NO synchronisation.
	virtual bool EnqueueSkinnedPoolPack(std::uint32_t MeshId, FRHIBufferHandle SkinnedVertexBuffer,
		std::uint32_t VertexCount) = 0;
};

/// @brief Anonymous cross-DLL lookup of the GPU-driven service (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenService* GetGPUDriven() noexcept
{
	return GetService<IGPUDrivenService>();
}

static_assert(std::is_trivially_copyable_v<FGPUDrivenInstanceDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenViewDesc>
		&& std::is_trivially_copyable_v<FGPUDrivenFrameStats>
		&& std::is_trivially_copyable_v<FGPUDrivenBvhStats>
		&& std::is_trivially_copyable_v<FGPUDrivenStreamingStats>,
	"Every value that crosses the DLL boundary must stay trivially copyable");

static_assert(!std::is_polymorphic_v<FGPUDrivenInstanceDesc>
		&& !std::is_polymorphic_v<FGPUDrivenViewDesc>,
	"The instance / view values must stay vtable-free: a consumer memcpys them into its own batch");

static_assert(std::extent_v<decltype(FGPUDrivenViewDesc::FrustumPlanes)> == KGPUDrivenFrustumPlaneCount,
	"the frustum plane array is the contract the cull shader indexes");

} // namespace Maho
