/// @file
/// @brief The PUBLIC material service contract (`IMaterialService`), the reverse-registered
///        `IMaterialFallbackCompiler` callback, and the pure-CPU reference math the whole distillation is
///        graded against.
///
/// Three design rules make this header unusual, and all three are load-bearing:
///
/// 1. **Every method works with NO GPU.** `Initialize()` only binds the optional `IRHI` /
///    `IVirtualFileSystem` it happens to find; a cook process, a CLI tool, the Sandbox or an MCP
///    `material.compile_check` call runs the entire CPU half (cooked-asset loading, frozen layout, content
///    hashing, IR codecs, DDC keys, math reference) with `IsGpuReady() == false`.
///
/// 2. **The UE 5.6 distillation is available as CALLABLE C++, not only as GLSL.** The `EvaluateMaterial*`
///    free functions below are the exact formulas the emitter bakes into `MaterialShadersCommon.h`, so a
///    unit test can assert a white-furnace energy, an analytic-vs-finite-difference derivative, a
///    Beer-Lambert limit or a RNM fallback without a device and without a shader. A shader that drifts from
///    its own CPU oracle would be caught by the RHIDemo pixel grade; a CPU function that drifts is caught by
///    the Sandbox in milliseconds.
///
/// 3. **No dependency on the compiler, and none on `Render` (M3 / F6.3).** The GLSL emitter, the static
///    analyzer, the template engine and the CPU-math oracle moved to the `MaterialCompiler` (`TYPE
///    Compiler`) plugin; this Runtime header declares only the tiny `IMaterialFallbackCompiler` callback
///    that plugin reverse-registers at ITS `Startup()`. A shipped build installs no compiler at all, so the
///    pointer is `nullptr` and every source-material entry point answers with a readable refusal -- never a
///    crash, and never a hidden compile. `Render` is gone from this header entirely: a stage is a
///    `Shader/ShaderPlatform.h` enum and a pipeline is `IRHI`'s own call.
#pragma once

#include <Material/MaterialCookedFormat.h>
#include <Material/MaterialIR.h>
#include <Material/MaterialParamLayout.h>
#include <Material/MaterialShaderABI.h>
#include <Material/MaterialTypes.h>

#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Shader/IShaderProgramLibrary.h>
#include <Shader/ShaderPlatform.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 0) The shared vertex-input contract (a consumer that draws a material mesh MUST match this exactly)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Bytes per vertex of every material-compatible mesh: 3+3+2+4+4 floats.
inline constexpr std::uint32_t KMaterialVertexStride = 64u;

// ── The generated half of the push-constant range (`maho_generate_ubo_layout`) ────────────────────
//
// `Private/Shaders/Blocks/MaterialPushConstants.block` is the range's ONLY declaration.
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns it into `MaterialPushConstants.generated.h` in the BUILD tree, holding -- from ONE std430
// pass -- the per-field `Offset_` / `Span_` constants, `KMaterialPushBlockBytes` (the
// `VkPushConstantRange::size` to declare) and `KMaterialPushBlockGlsl` (the GLSL declaration itself).
//
// The SAME generated text reaches every consumer: the run-time emitter appends it to each generated
// material shader, and the fallback vertex stage splices it at its `//@MAHO_UBO_BLOCK@` marker. This
// block has NO C++ mirror STRUCT -- the draw path assembles the same bytes as `mat4` + four `uint32`
// -- so the plugins that DO build a struct (Foliage / Terrain / Water) assert their own
// `sizeof(...) == KMaterialPushConstantBytes` next to their pipeline.
//
// The generated header carries no `#include` of its own (it is expanded INSIDE the namespace below),
// which is why `<cstdint>` above must precede it.
namespace MaterialPushLayout
{
#include "MaterialPushConstants.generated.h"
} // namespace MaterialPushLayout

/// @brief Bytes of the per-draw push-constant block (`mat4 Model` + four `uint32`).
///
/// GENERATED, never hand-computed: `Private/Shaders/Blocks/MaterialPushConstants.block` is the single
/// source of the range's member list, order and size, so this constant IS the generated
/// `KMaterialPushBlockBytes` -- `Desc.PushConstantBytes` for every material pipeline and the number of
/// bytes the draw path pushes. The number exists ONCE (in the `.block`); the build-time SPIR-V gate
/// (`cmake/MahoUboVerify.cmake`) re-derives it from the GLSL a compiler lays out, so a member added
/// there moves this constant, the emitter's declaration and the fallback stage together.
inline constexpr std::uint32_t KMaterialPushConstantBytes = MaterialPushLayout::KMaterialPushBlockBytes;

static_assert(KMaterialPushConstantBytes % 16u == 0u,
	"the push range is one `mat4` + four `uint32`, i.e. a whole number of 16 B rows: a member appended "
	"to the .block without this ABI's review leaves a partially filled row, and a consumer that "
	"assembles the payload by hand would push fewer bytes than the shader declares");

/// @brief One vertex attribute of the material contract, in the EXACT order the emitter declares them.
struct FMaterialVertexAttributeDesc
{
	std::uint32_t    Location = 0;
	ERHIVertexFormat Format   = ERHIVertexFormat::Float3;
	std::uint32_t    Offset   = 0;
};

/// @brief The five attributes (position / normal / uv0 / tangent / colour) of a material mesh.
inline constexpr FMaterialVertexAttributeDesc KMaterialVertexAttributes[5] = {
	{ 0u, ERHIVertexFormat::Float3, 0u },
	{ 1u, ERHIVertexFormat::Float3, 12u },
	{ 2u, ERHIVertexFormat::Float2, 24u },
	{ 3u, ERHIVertexFormat::Float4, 32u },
	{ 4u, ERHIVertexFormat::Float4, 48u },
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Pure-CPU reference math — the UE 5.6 distillation, callable from a unit test
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief `PI` at float precision (GLSL 460 has no `M_PI`).
inline constexpr float KMaterialPi = 3.14159265358979323846f;

/// @brief `clamp(x, 0, 1)`.
[[nodiscard]] inline float MaterialSaturate(float Value) noexcept
{
	return (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
}

/// @brief Perspective-correct barycentrics + their ANALYTIC screen-space derivatives.
///
/// Direct port of UE `Engine/Shaders/Private/Barycentrics.ush:29-70` `CalculateTriangleBarycentrics`,
/// including the two hardened guards UE does NOT have:
///   - `abs(w_i) < 1e-6`  -> the triangle is already behind the eye (near-plane clipped);
///   - `abs(H)   < 1e-8`  -> the triangle has (numerically) zero area.
/// Both fall back to the centroid with ZERO gradients, so a degenerate triangle shades a flat colour
/// instead of producing a NaN that a VisBuffer resolve would smear across the tile.
struct FMaterialBarycentricDeriv
{
	FVec3 UVW{ 1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f }; ///< the three barycentric weights (sum == 1)
	FVec3 DDX{}; ///< `d(UVW)/d(screen x)`
	FVec3 DDY{}; ///< `d(UVW)/d(screen y)`
};

/// @brief `CalcBarycentricDeriv(pixelClip, p0, p1, p2, viewInvSize)` — the UE formula verbatim.
///
/// The derivative is the QUOTIENT RULE on `UVW = G/H`, scaled by `2/W` on x and `-2/H` on y (NDC spans 2
/// units across `ViewSize` pixels, and screen y points down while NDC y points up). No pixel quad, no
/// `dFdx`: this is what makes the tile-binned compute shading path 100% overdraw-free.
/// @param PixelClip   The pixel's position in NDC (`[-1, 1]`, y up).
/// @param P0,P1,P2    The three clip-space vertices (`float4`).
/// @param ViewInvSize `1 / viewport size` in pixels.
[[nodiscard]] inline FMaterialBarycentricDeriv CalcMaterialBarycentricDeriv(const FVec2& PixelClip,
	const FVec4& P0, const FVec4& P1, const FVec4& P2, const FVec2& ViewInvSize) noexcept
{
	FMaterialBarycentricDeriv Result;

	const float W[3] = { P0.W, P1.W, P2.W };
	if (std::fabs(W[0]) < 1e-6f || std::fabs(W[1]) < 1e-6f || std::fabs(W[2]) < 1e-6f)
	{
		return Result; // centroid, zero gradients
	}

	const float RcpW[3] = { 1.0f / W[0], 1.0f / W[1], 1.0f / W[2] };

	const float PosX[3] = { P0.X * RcpW[0], P1.X * RcpW[1], P2.X * RcpW[2] };
	const float PosY[3] = { P0.Y * RcpW[0], P1.Y * RcpW[1], P2.Y * RcpW[2] };

	// `Pos120` is (1, 2, 0) and `Pos201` is (2, 0, 1): the two edge-function gradients.
	const float Pos120X[3] = { PosX[1], PosX[2], PosX[0] };
	const float Pos120Y[3] = { PosY[1], PosY[2], PosY[0] };
	const float Pos201X[3] = { PosX[2], PosX[0], PosX[1] };
	const float Pos201Y[3] = { PosY[2], PosY[0], PosY[1] };

	float CDX[3] = {};
	float CDY[3] = {};
	for (int Index = 0; Index < 3; ++Index)
	{
		CDX[Index] = Pos201Y[Index] - Pos120Y[Index];
		CDY[Index] = Pos120X[Index] - Pos201X[Index];
	}

	// The edge functions are LINEAR in the pixel coordinate, so their analytic derivative IS C_dx / C_dy.
	float C[3] = {};
	for (int Index = 0; Index < 3; ++Index)
	{
		C[Index] = CDX[Index] * (PixelClip.X - Pos120X[Index])
			+ CDY[Index] * (PixelClip.Y - Pos120Y[Index]);
	}

	float G[3] = {};
	float H = 0.0f;
	for (int Index = 0; Index < 3; ++Index)
	{
		G[Index] = C[Index] * RcpW[Index];
		H += C[Index] * RcpW[Index];
	}

	// The guard UE is missing: a zero-area (or numerically degenerate) triangle divides by zero here.
	if (std::fabs(H) < 1e-8f)
	{
		return Result; // centroid, zero gradients
	}

	const float InvH  = 1.0f / H;
	const float InvH2 = InvH * InvH;

	// `H_dx` / `H_dy` are `dot(C_dx, RcpW)` / `dot(C_dy, RcpW)` — loop invariant, so they are hoisted.
	const float HDX = (CDX[0] * RcpW[0]) + (CDX[1] * RcpW[1]) + (CDX[2] * RcpW[2]);
	const float HDY = (CDY[0] * RcpW[0]) + (CDY[1] * RcpW[1]) + (CDY[2] * RcpW[2]);

	float UvwOut[3] = {};
	float DdxOut[3] = {};
	float DdyOut[3] = {};
	for (int Index = 0; Index < 3; ++Index)
	{
		UvwOut[Index] = G[Index] * InvH;

		const float GDX = CDX[Index] * RcpW[Index];
		const float GDY = CDY[Index] * RcpW[Index];

		// `d(G/H) = (G'H - GH') / H^2`, then the NDC -> pixel scale: `2/W` on x and `-2/H` on y.
		DdxOut[Index] = (GDX * H - G[Index] * HDX) * InvH2 * (2.0f * ViewInvSize.X);
		DdyOut[Index] = (GDY * H - G[Index] * HDY) * InvH2 * (-2.0f * ViewInvSize.Y);
	}

	Result.UVW = FVec3{ UvwOut[0], UvwOut[1], UvwOut[2] };
	Result.DDX = FVec3{ DdxOut[0], DdxOut[1], DdxOut[2] };
	Result.DDY = FVec3{ DdyOut[0], DdyOut[1], DdyOut[2] };
	return Result;
}

/// @brief Uncured vertical coverage algebra (UE `Engine/Shaders/Private/ShadingCommon.ush:225-240`).
///
/// The five-line "two uncorrelated layers" model: `Coverage = TopCov + OnlyBottom`, so a surface is
/// covered by the top layer, by the bottom layer alone, or by both — and the three cases sum to
/// `Coverage <= 1` for every legal input. Every quantity stays in `[0, 1]`, which is exactly why it can be
/// reused for terrain height, cloth stacks and clear coat without a single clamp on the consumer side.
struct FMaterialVerticalLayeringInfo
{
	float OnlyTop      = 0.0f; ///< `(1 - BotCov) * TopCov`
	float OnlyBottom   = 0.0f; ///< `(1 - TopCov) * BotCov`
	float TopAndBottom = 0.0f; ///< `TopCov * BotCov`
	float Coverage     = 0.0f; ///< `TopCov + OnlyBottom`
	float NoSurface    = 1.0f; ///< `1 - Coverage`
};

/// @brief `GetVerticalLayeringInfo(topCov, botCov)` with both inputs saturated first.
[[nodiscard]] inline FMaterialVerticalLayeringInfo GetMaterialVerticalLayeringInfo(float TopCoverage,
	float BottomCoverage) noexcept
{
	FMaterialVerticalLayeringInfo Info;
	const float TopCov = MaterialSaturate(TopCoverage);
	const float BotCov = MaterialSaturate(BottomCoverage);

	Info.TopAndBottom = TopCov * BotCov;
	Info.OnlyBottom   = (1.0f - TopCov) * BotCov;
	Info.OnlyTop      = (1.0f - BotCov) * TopCov;
	Info.Coverage     = TopCov + Info.OnlyBottom;
	Info.NoSurface    = 1.0f - Info.Coverage;
	return Info;
}

/// @brief Clear-coat / water-film transmittance (UE `Engine/Shaders/Private/BRDF.ush:706-741`).
///
/// `ThinDistance = 1/NoV + 1/NoL` (in and out), `Extinction = -log(max(T, 1e-4)) / 2`, and the optical
/// depth subtracts the 2-unit round trip so that a HEAD-ON view (`NoV == NoL == 1`) is EXACTLY `T == 1`.
/// The `max(transmittanceColor, 0.0001)` floor is what keeps a fully absorbing coat finite instead of
/// `log(0) = -inf`.
/// @return The transmittance in `[0, 1]` (lerped from 1 by `Coverage`, so `Coverage == 0` is a no-op).
[[nodiscard]] inline float EvaluateMaterialClearCoatTransmittance(float NoV, float NoL,
	float TransmittanceColor, float Coverage) noexcept
{
	const float SafeNoV = (std::fabs(NoV) < 1e-5f) ? 1e-5f : std::fabs(NoV);
	const float SafeNoL = (std::fabs(NoL) < 1e-5f) ? 1e-5f : std::fabs(NoL);

	const float LayerThickness = 1.0f;
	const float ThinDistance   = LayerThickness * ((1.0f / SafeNoV) + (1.0f / SafeNoL));
	const float SafeColor      = (TransmittanceColor < 0.0001f) ? 0.0001f : TransmittanceColor;
	const float Extinction     = -std::log(SafeColor) / (2.0f * LayerThickness);
	const float OpticalDepth   = Extinction * ((ThinDistance - 2.0f * LayerThickness) > 0.0f
		? (ThinDistance - 2.0f * LayerThickness)
		: 0.0f);
	const float Transmittance  = std::exp(-OpticalDepth);
	return MaterialSaturate(1.0f + MaterialSaturate(Coverage) * (Transmittance - 1.0f));
}

/// @brief UE's analytic GGX directional-albedo fit `EnvBRDFApprox` (`BRDF.ush:583-637`).
///
/// Returns `(E.x, E.y)` — the split-sum terms a specular lookup would otherwise need a 2D LUT for. `E.x`
/// scales `F0` and `E.y` scales `(F90 - F0)`, which is what makes the multi-scatter compensation below a
/// two-instruction fix instead of a table fetch.
/// @return `X` = the `F0` coefficient, `Y` = the `F90` coefficient.
[[nodiscard]] inline FVec2 EvaluateMaterialEnvBrdfApprox(float Roughness, float NoV) noexcept
{
	const float SafeRough = (Roughness < 0.001f) ? 0.001f : ((Roughness > 1.0f) ? 1.0f : Roughness);
	const float SafeNoV   = MaterialSaturate(std::fabs(NoV));

	// UE `EnvBRDFApprox` constants, verbatim.
	const float C0X = -1.0f;
	const float C0Y = -0.0275f;
	const float C0Z = -0.572f;
	const float C0W = 0.022f;
	const float C1X = 1.0f;
	const float C1Y = 0.0425f;
	const float C1Z = 1.04f;
	const float C1W = -0.04f;

	const float RX = SafeRough * C0X + C1X;
	const float RY = SafeRough * C0Y + C1Y;
	const float RZ = SafeRough * C0Z + C1Z;
	const float RW = SafeRough * C0W + C1W;

	const float MinTerm = (RX * RX < std::exp2(-9.28f * SafeNoV)) ? (RX * RX) : std::exp2(-9.28f * SafeNoV);
	const float A004 = MinTerm * RX + RY;

	FVec2 Result;
	Result.X = -1.04f * A004 + RZ;
	Result.Y = 1.04f * A004 + RW;
	return Result;
}

/// @brief The multi-scattering energy compensation `W` (UE `ShadingEnergyConservationTemplate.ush:57`).
///
/// `W = 1 + F0 * (1 - E.x) / E.x`: the single-scatter GGX lobe loses energy to the micro-surface's
/// shadowing, and this factor re-injects exactly that missing fraction. With `F0 == 1` the product
/// `W * E.x` is EXACTLY 1, which is why the white furnace closes.
[[nodiscard]] inline float EvaluateMaterialMultiScatterCompensation(float F0, float DirectionalAlbedoX) noexcept
{
	const float SafeE = (DirectionalAlbedoX < 1e-6f) ? 1e-6f : DirectionalAlbedoX;
	return 1.0f + F0 * ((1.0f - SafeE) / SafeE);
}

/// @brief The WHITE FURNACE energy of one specular lobe (`F0` / `F90` / roughness / `NoV`).
///
/// This is the `ComputeGGXSpecEnergyTerms` + `ComputeEnergyConservation` chain in one scalar: take the
/// split-sum albedo, apply it, then multiply by `W`. A physically sane BRDF returns `<= 1`, and a
/// silver/white conductor returns essentially 1.
[[nodiscard]] inline float EvaluateMaterialWhiteFurnaceEnergy(float F0, float F90, float Roughness,
	float NoV) noexcept
{
	const FVec2 Energy = EvaluateMaterialEnvBrdfApprox(Roughness, NoV);
	const float SingleScatter = Energy.X * F0 + Energy.Y * (F90 - F0);
	const float W             = EvaluateMaterialMultiScatterCompensation(F0, Energy.X);
	return MaterialSaturate(W * SingleScatter > 0.0f ? W * SingleScatter : 0.0f);
}

/// @brief GGX's normal distribution `D_GGX(a2, NoH)` (UE `BRDF.ush:284-288`).
///
/// `a2` is `roughness^4` (NOT roughness squared — that is the single most common port bug), and `NoH` is
/// clamped to `[0, 0.9999]` so a perfectly aligned half-vector cannot divide by zero.
[[nodiscard]] inline float EvaluateMaterialDggx(float A2, float NoH) noexcept
{
	const float SafeA2  = (A2 < 1e-6f) ? 1e-6f : A2;
	const float SafeNoH = (NoH < 0.0f) ? 0.0f : ((NoH > 0.9999f) ? 0.9999f : NoH);
	const float D = (SafeNoH * SafeA2 - SafeNoH) * SafeNoH + 1.0f;
	return SafeA2 / (KMaterialPi * D * D);
}

/// @brief `D_GGX(0.36, saturate(-VoL))` — the fixed-roughness back-scatter lobe of a leaf.
///
/// UE `Engine/Shaders/Private/ShadingModels.ush:816-833` `TwoSidedFoliageBxDF`: the transmission lobe is a
/// GGX lobe at roughness 0.6 (`a2 = 0.6^2 = 0.36`) evaluated at the NEGATED view/light cosine, so it peaks
/// when the sun is directly BEHIND the leaf.
[[nodiscard]] inline float EvaluateMaterialFoliageBackScatter(float VoL) noexcept
{
	return EvaluateMaterialDggx(0.36f, MaterialSaturate(-VoL));
}

/// @brief `WrapNoL = saturate((-NoL + 0.5) / 2.25)` — the energy-conserving wrapped diffuse.
///
/// `0.5` is the wrap and `2.25 == (1 + 0.5)^2` is the normalisation Steve McAuley's derivation needs; it is
/// deliberately NOT `saturate(NoL * 0.5 + 0.5)`, which is not energy conserving and is the classic
/// "leaf glows in the dark" bug.
[[nodiscard]] inline float EvaluateMaterialFoliageWrapNoL(float NoL) noexcept
{
	return MaterialSaturate((-NoL + 0.5f) / 2.25f);
}

/// @brief Schlick phase (`ParticipatingMediaCommon.ush:107-117`) for water / volume in-scatter.
[[nodiscard]] inline float EvaluateMaterialSchlickPhase(float PhaseG, float CosTheta) noexcept
{
	const float G = (PhaseG < -1.0f) ? -1.0f : ((PhaseG > 1.0f) ? 1.0f : PhaseG);
	const float K = 1.55f * G - 0.55f * G * G * G;
	const float D = 1.0f + K * CosTheta;
	const float Denominator = 4.0f * KMaterialPi * D * D;
	return (1.0f - K * K) / ((Denominator > 1e-9f) ? Denominator : 1e-9f);
}

/// @brief One water-optics sample: transmittance through the water column + the analytic in-scatter.
struct FMaterialWaterSample
{
	float Transmittance  = 1.0f; ///< `exp(-sigmaT * d)`
	float ScatterAmount  = 0.0f; ///< `saturate(sigmaS * (1 - T) / max(sigmaT, 1e-5))`
};

/// @brief Beer-Lambert extinction + analytic single scattering
///        (UE `Engine/Shaders/Private/SingleLayerWaterShading.ush:195, 234-239`).
///
/// Two floors are load-bearing and BOTH are UE's constants:
///   - `max(sigmaT, 1e-5)` on the divisor (a perfectly clear column must not divide by zero);
///   - the clutter-free limit: `d == 0` gives `T == 1` and `scatter == 0` EXACTLY, and `sigmaT -> 0` gives
///     `(1 - T) -> sigmaT * d`, so `scatter -> sigmaS * d` with no NaN anywhere.
[[nodiscard]] inline FMaterialWaterSample EvaluateMaterialWaterOptical(float SigmaT, float SigmaS,
	float Distance) noexcept
{
	FMaterialWaterSample Sample;
	const float SafeSigmaT = (SigmaT < 0.0f) ? 0.0f : SigmaT;
	const float SafeSigmaS = (SigmaS < 0.0f) ? 0.0f : SigmaS;
	const float SafeDistance = (Distance < 0.0f) ? 0.0f : Distance;

	Sample.Transmittance = std::exp(-SafeSigmaT * SafeDistance);
	const float Denominator = (SafeSigmaT > 1e-5f) ? SafeSigmaT : 1e-5f;
	Sample.ScatterAmount = MaterialSaturate(SafeSigmaS * (1.0f - Sample.Transmittance) / Denominator);
	return Sample;
}

/// @brief The height-blend weights of two overlapping surfaces (distillation §4.4.3, `[推导]` template).
struct FMaterialHeightBlendInfo
{
	float KObject   = 0.0f; ///< the object's share of the visible coverage
	float KTerrain  = 0.0f; ///< the terrain's share
	float Coverage  = 0.0f; ///< total coverage (`< 1e-4` means "nothing is here, early-out")
};

/// @brief Height-difference blend with contrast, normalised by the coverage algebra.
///
/// `d = (hObj - hTerr) / max(hBlend, 1e-4)` — the `1e-4` metre floor (0.1 mm) is the difference between a
/// crisp boundary and a division by zero. The two weights come from
/// `GetMaterialVerticalLayeringInfo`'s decomposition EXACTLY as §4.4.3 specifies: `Both` belongs to the
/// object (it is on top), so `kObj = (OnlyObj + Both) / Coverage` and `kTerr = OnlyTerr / Coverage`.
[[nodiscard]] inline FMaterialHeightBlendInfo EvaluateMaterialHeightBlend(float ObjectHeight,
	float TerrainHeight, float BlendWidth, float Contrast, float Mask, float TerrainCoverage) noexcept
{
	FMaterialHeightBlendInfo Info;
	const float SafeBlend    = (BlendWidth > 1e-4f) ? BlendWidth : 1e-4f;
	const float SafeContrast = (Contrast > 1e-3f) ? Contrast : 1e-3f;

	const float Difference = (ObjectHeight - TerrainHeight) / SafeBlend;
	float       ObjectCoverage = MaterialSaturate(Difference * SafeContrast * 0.5f + 0.5f);
	ObjectCoverage = MaterialSaturate(ObjectCoverage * MaterialSaturate(Mask));

	const float TerrainCov  = MaterialSaturate(TerrainCoverage);
	const float Both        = ObjectCoverage * TerrainCov;
	const float OnlyObject  = ObjectCoverage * (1.0f - TerrainCov);
	const float OnlyTerrain = (1.0f - ObjectCoverage) * TerrainCov;
	const float Coverage    = MaterialSaturate(ObjectCoverage + OnlyTerrain);

	Info.Coverage = Coverage;
	if (Coverage < 1e-4f)
	{
		Info.KObject  = 0.0f;
		Info.KTerrain = 0.0f;
		return Info;
	}

	const float Denominator = (Coverage > 1e-10f) ? Coverage : 1e-10f;
	Info.KObject  = MaterialSaturate((OnlyObject + Both) / Denominator);
	Info.KTerrain = MaterialSaturate(OnlyTerrain / Denominator);
	return Info;
}

/// @brief Reoriented Normal Mapping with the `n.z < 0.05` degenerate fallback (distillation §4.4.5).
///
/// `RNM = normalize(vec3(n1.xy + n2.xy, n1.z * n2.z))` is only meaningful while BOTH normals point
/// "outward" in their shared tangent space; on a near-vertical surface one of the two `z` values collapses
/// towards zero and the product drives the result into the horizon. The documented fallback is a plain
/// normalized lerp, and it is what keeps a cliff face from flickering black.
[[nodiscard]] inline FVec3 EvaluateMaterialRnmNormal(const FVec3& BaseNormal, const FVec3& DetailNormal,
	float DetailWeight) noexcept
{
	const float Weight = MaterialSaturate(DetailWeight);
	FVec3 Detail;
	Detail.X = DetailNormal.X * Weight;
	Detail.Y = DetailNormal.Y * Weight;
	Detail.Z = (1.0f - Weight) + DetailNormal.Z * Weight;

	const float DetailLength = std::sqrt(Detail.X * Detail.X + Detail.Y * Detail.Y + Detail.Z * Detail.Z);
	if (DetailLength > 1e-6f)
	{
		Detail.X /= DetailLength;
		Detail.Y /= DetailLength;
		Detail.Z /= DetailLength;
	}
	else
	{
		Detail = FVec3{ 0.0f, 0.0f, 1.0f };
	}

	if (BaseNormal.Z < 0.05f || Detail.Z < 0.05f)
	{
		FVec3 Mixed;
		Mixed.X = BaseNormal.X + (Detail.X - BaseNormal.X) * Weight;
		Mixed.Y = BaseNormal.Y + (Detail.Y - BaseNormal.Y) * Weight;
		Mixed.Z = BaseNormal.Z + (Detail.Z - BaseNormal.Z) * Weight;
		const float Length = std::sqrt(Mixed.X * Mixed.X + Mixed.Y * Mixed.Y + Mixed.Z * Mixed.Z);
		if (Length > 1e-6f)
		{
			Mixed.X /= Length;
			Mixed.Y /= Length;
			Mixed.Z /= Length;
		}
		else
		{
			Mixed = FVec3{ 0.0f, 0.0f, 1.0f };
		}
		return Mixed;
	}

	FVec3 Result;
	Result.X = BaseNormal.X + Detail.X;
	Result.Y = BaseNormal.Y + Detail.Y;
	Result.Z = BaseNormal.Z * Detail.Z;
	const float Length = std::sqrt(Result.X * Result.X + Result.Y * Result.Y + Result.Z * Result.Z);
	if (Length > 1e-6f)
	{
		Result.X /= Length;
		Result.Y /= Length;
		Result.Z /= Length;
		return Result;
	}
	return FVec3{ 0.0f, 0.0f, 1.0f };
}

/// @brief The two-row TBN assembly (UE `Engine/Shaders/Private/MaterialTemplate.ush:4675-4686`).
///
/// Only `T0` (tangent) and the `float4` normal-with-handedness are interpolated — the bitangent is
/// rebuilt with one cross product, which saves a whole interpolator and matches xNormal's baked-normal
/// convention exactly (any other reconstruction distorts a baked normal map).
/// @param T0 The interpolated tangent.
/// @param T2 The interpolated `float4` normal (`xyz` = normal, `w` = handedness * determinant sign).
[[nodiscard]] inline FVec3 AssembleMaterialBitangent(const FVec3& T0, const FVec4& T2) noexcept
{
	FVec3 Result;
	Result.X = T2.Y * T0.Z - T2.Z * T0.Y;
	Result.Y = T2.Z * T0.X - T2.X * T0.Z;
	Result.Z = T2.X * T0.Y - T2.Y * T0.X;
	Result.X *= T2.W;
	Result.Y *= T2.W;
	Result.Z *= T2.W;
	return Result;
}

/// @brief `MakeRoughnessSafe` (UE `ShadingCommon.ush:186-189`): `clamp(R, 0.001, 1)`.
[[nodiscard]] inline float MakeMaterialRoughnessSafe(float Roughness) noexcept
{
	return (Roughness < 0.001f) ? 0.001f : ((Roughness > 1.0f) ? 1.0f : Roughness);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The reverse-registered compiler callback (implemented by `MaterialCompiler`, `TYPE Compiler`)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
//
// `docs/MAHO_RENDERING_FOUNDATION_F3_F7_UNIFIED_CONTRACT.md` §1.2: a `TYPE Runtime` target may never
// name a `TYPE Compiler` target or its `*.Interfaces` (the configure-time gate fails the build), so the
// dependency runs ONE way:
//
//     MaterialCompiler  ──include──►  Material/IMaterial.h
//     Material          ── include ──►  (nothing from the compiler; not even a name)
//
// `MaterialCompilerModule::Startup()` calls `GetMaterialService()->RegisterFallbackCompiler(this)` and
// its `Shutdown()` unregisters. A DEV / EDITOR process therefore authors materials from source `.mmat`
// exactly as before; a SHIPPED process (no compiler DLL on disk) has `HasFallbackCompiler() == false` and
// loads only cooked `.mcmat` records, which need no emitter, no analyzer and no `shaderc`.

/// @brief The generated AND compiled product of ONE permutation -- what the runtime job table stores.
///
/// The GLSL sources are only meaningful to a caller that asked for them (`EmitGlsl`, i.e.
/// `CompileCheck`'s diagnostic path); the keys and the SPIR-V words are what a pipeline is built from.
struct FMaterialCompiledPass
{
	EVertexFactoryType VertexFactoryType = EVertexFactoryType::LocalMesh;
	EMaterialPassType  PassType          = EMaterialPassType::MaterialShading;
	bool               bBindless         = false;

	/// @brief The emitted stages (`bPresent` semantics: empty == this pass has no such stage).
	std::string VertexSource;
	std::string FragmentSource;
	std::string ComputeSource;

	/// @brief The content keys the compiler filed each stage under (invalid for a stage this pass omits).
	FProgramKey VertexKey{};
	FProgramKey FragmentKey{};
	FProgramKey ComputeKey{};

	/// @brief The bytecode (`MaterialShading` fills only `ComputeSpirv`; every raster pass the other two).
	std::vector<std::uint32_t> VertexSpirv;
	std::vector<std::uint32_t> FragmentSpirv;
	std::vector<std::uint32_t> ComputeSpirv;

	/// @brief The Set 0 binding counts this permutation's pipeline declares (`ResolveMaterialSet0BindingCounts`).
	FMaterialSet0BindingCounts Bindings{};

	/// @brief The mapped compiler diagnostic (`Section` + `Line`, never a generated-GLSL line number).
	FMaterialCompileDiagnostic Diagnostic{};
};

/// @brief What `Material` (`TYPE Runtime`) may ask the optional compiler for -- and NOTHING else.
///
/// Deliberately tiny and third-party free: no `shaderc` type, no `FShaderProgramDesc`, no analyzer type.
/// That is what lets it live in a Runtime header that a Compiler plugin implements rather than the other
/// way round. An implementation must be thread-safe (a pump may run from any frame thread).
///
/// REMOVAL/ABSENCE CONTRACT: every method returns `false` with `OutDiag` filled when the plugin is not
/// installed -- but an implementation only ever EXISTS when the plugin is, so a Runtime caller must check
/// `HasFallbackCompiler()` first and answer the "no compiler" case itself.
class IMaterialFallbackCompiler
{
public:
	virtual ~IMaterialFallbackCompiler() = default;

	/// @brief Analyzes a Master Material, freezes its parameter layout and computes its content hash.
	/// @param Layers The RESOLVED layer assets, in `Master.Layers` order (a null entry contributes none).
	/// @return `false` (with `OutDiag`) when the sandbox rejects a code block or the schema cannot fit.
	[[nodiscard]] virtual bool AnalyzeAndBuildLayout(const FMaterialAsset& Master,
		std::span<const FMaterialLayerAsset* const> Layers, FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout, FMaterialHash128& OutContentHash,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief Emits the GLSL of ONE permutation WITHOUT compiling it (`CompileCheck`'s diagnostic path).
	///
	/// This is the split that lets an Agent lint 500 materials a second: emission is a pure text transform,
	/// while compilation costs a `shaderc` invocation (and a disk blob).
	///
	/// The frozen `Analysis` + `Layout` are the emitter's COMPLETE input: a layer's parameters are already
	/// flattened into the layout with their `"<Layer>.<Param>"` names, so no `FMaterialLayerAsset` travels
	/// here (a parameter the emitter cannot see cannot silently change a shader).
	[[nodiscard]] virtual bool EmitGlsl(const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless, std::string_view DebugName,
		FMaterialCompiledPass& OutPass, FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief Emits AND compiles ONE permutation, returning the keys and the SPIR-V words.
	///
	/// Goes through the unified `ShaderDDC` (`IShaderProgramCompiler::CompileGlsl`), so a dev-path compile
	/// and an offline cook share one cache, one content key and one failure mode.
	[[nodiscard]] virtual bool EmitAndCompilePass(const FMaterialAsset& Master,
		const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout,
		EVertexFactoryType VFType, EMaterialPassType PassType, bool bBindless,
		EShaderPlatformType Platform, std::string_view DebugName, FMaterialCompiledPass& OutPass,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief Re-runs the baked-in CPU math assertions (white furnace, barycentric, layering, coat, ...).
	/// @return `true` when every assertion passed; `OutFailures` is how many did not.
	[[nodiscard]] virtual bool RunCpuMathSelfTest(std::string& OutReport,
		std::uint32_t& OutFailures) = 0;

	/// @brief Maps a RAW GLSL compiler log back to the author block and line it came from.
	/// @return `true` when a diagnostic line was attributed to one of the three author blocks.
	[[nodiscard]] virtual bool MapCompilerDiagnostic(std::string_view RawCompilerLog,
		std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag) = 0;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The service
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The material service implemented by the anonymous `Material.dll` plugin.
///
/// Lifecycle order a host must respect:
///   1. `InstallBatch({..., "Material", "ShaderProgram"})` (the module registers the service and — when
///      `RHI` is present — creates the GPU rings);
///   2. `Initialize(Config)` (binds the optional `IRHI` / `IVirtualFileSystem`);
///   3. `RegisterCookedMaterialBytes(...)` for every cooked `.mcmat` (ship path, zero compiler), and/or
///      `RegisterMaterial` / `RegisterLayer` for source `.mmat` (dev path, needs `MaterialCompiler.dll`
///      to have reverse-registered itself);
///   4. `CreateInstance`;
///   5. per frame: `PumpAsyncCompilations(Slot)` then `FlushDirtyParameters(Slot)` then the draws through
///      `GetOrFallbackGraphicsPipeline`;
///   6. `Shutdown()` then `UninstallAll`.
class IMaterialService
{
public:
	virtual ~IMaterialService() = default;

	// ── 1) Lifetime & the OPTIONAL GPU binding ─────────────────────────────────────────────────
	/// @brief Binds whatever is installed. ALWAYS succeeds: a missing RHI / VFS only makes
	///        `IsGpuReady()` false and the ShaderDDC fall back to memory.
	[[nodiscard]] virtual bool Initialize(const FMaterialServiceConfig& Config = {}) = 0;
	virtual void Shutdown() = 0;
	[[nodiscard]] virtual bool IsGpuReady() const noexcept = 0;

	// ── 2) Assets ──────────────────────────────────────────────────────────────────────────────
	[[nodiscard]] virtual FMaterialLayerHandle RegisterLayer(const FMaterialLayerAsset& Layer) = 0;
	virtual bool UpdateLayer(FMaterialLayerHandle Handle, const FMaterialLayerAsset& Layer) = 0;
	virtual bool UnregisterLayer(FMaterialLayerHandle Handle) = 0;

	/// @brief Registers a Master Material: analyzes it, freezes its layout, hashes it and enqueues the
	///        permutations its `UsageFlags` / pass rules allow.
	/// @param OutDiag Optional structured outcome (a sandbox rejection reports `Section` + `Line`).
	/// @note DEV PATH. Delegates the analysis to the reverse-registered `IMaterialFallbackCompiler`; with
	///       no compiler installed (a SHIPPING process) it REFUSES with a readable diagnostic and returns
	///       an invalid handle -- a shipped build loads `.mcmat` records, it never parses a `.mmat`.
	virtual FMaterialHandle RegisterMaterial(const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;
	virtual bool UpdateMaterial(FMaterialHandle Handle, const FMaterialAsset& Master,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;
	virtual bool UnregisterMaterial(FMaterialHandle Handle) = 0;

	/// @brief Retrieves a registered Master's asset (a stale handle returns `false`).
	[[nodiscard]] virtual bool GetMaterial(FMaterialHandle Handle, FMaterialAsset& OutMaster) const = 0;

	// ── 3) Instances (values only: 0 recompiles) ───────────────────────────────────────────────
	virtual FMaterialInstanceHandle CreateInstance(const FMaterialInstanceAsset& InstanceDesc) = 0;
	virtual bool UpdateInstance(FMaterialInstanceHandle Handle,
		const FMaterialInstanceAsset& InstanceDesc) = 0;
	virtual bool SetInstanceScalar(FMaterialInstanceHandle Handle, std::string_view Name, float Value) = 0;
	virtual bool SetInstanceVector(FMaterialInstanceHandle Handle, std::string_view Name,
		const FVec4& Value) = 0;
	virtual bool SetInstanceInt(FMaterialInstanceHandle Handle, std::string_view Name,
		std::int32_t Value) = 0;
	virtual bool SetInstanceBool(FMaterialInstanceHandle Handle, std::string_view Name, bool Value) = 0;
	virtual bool SetInstanceTexture(FMaterialInstanceHandle Handle, std::string_view Name,
		FMaterialTextureRef Ref) = 0;
	/// @brief L3 custom data (`vec4[0..3]`): per-RENDER-instance variation with no extra material instance.
	virtual bool SetInstanceCustomData(FMaterialInstanceHandle Handle, const FVec4& CustomData0,
		const FVec4& CustomData1, const FVec4& CustomData2, const FVec4& CustomData3) = 0;
	virtual bool DestroyInstance(FMaterialInstanceHandle Handle) = 0;

	/// @brief The Master a live instance belongs to (`false` for a stale handle).
	[[nodiscard]] virtual bool GetInstanceParent(FMaterialInstanceHandle Handle,
		FMaterialHandle& OutParent) const = 0;

	// ── 4) Analysis / diagnostics (the whole CPU half: no device needed) ──────────────────────
	/// @brief Runs the sandbox + usage analysis and freezes the parameter layout.
	/// @return `false` when the sandbox rejects a code block, the schema is unusable, OR this process has
	///         no `IMaterialFallbackCompiler` (the analyzer is a compiler-side pass since M3).
	virtual bool AnalyzeMaterial(const FMaterialAsset& Master, FMaterialStaticAnalysisResult& OutAnalysis,
		FMaterialParamLayout& OutLayout, FMaterialCompileDiagnostic& OutDiag) const = 0;

	/// @brief The full compile check for ONE permutation, optionally returning the generated GLSL.
	///
	/// With `OutGeneratedGlsl == nullptr` this is a pure CPU analysis (no SPIR-V). With it non-null the
	/// method still only GENERATES; a caller that wants real bytecode goes through the pipeline path. This
	/// split is what lets an Agent lint 500 materials a second. Requires `MaterialCompiler.dll` (the emitter
	/// lives there since M3) and refuses with a diagnostic when it is absent.
	virtual bool CompileCheck(const FMaterialAsset& Master, EVertexFactoryType VFType,
		EMaterialPassType PassType, FMaterialCompileDiagnostic& OutDiag,
		std::string* OutGeneratedGlsl = nullptr) const = 0;

	/// @brief Maps a RAW GLSL compiler log back to the author block and line it came from.
	///
	/// The emitter brackets every author block with `#line 10001` (`SurfaceCode`), `#line 20001`
	/// (`VertexOffsetCode`) and `#line 30001` (`CustomLightingCode`), so a compiler that prints
	/// `"<name>.frag:10004: error: ..."` is really pointing at the FOURTH line of `SurfaceCode`. This is the
	/// public half of that round trip: a consumer that compiled through
	/// `IShaderProgramCompiler::CompileGlsl` (a cook, a tool, the Sandbox, `MahoRHIDemo`) gets the same
	/// `(Section, Line, Column, Message)` a registered material's own compile produces — never a raw
	/// generated-GLSL line number.
	/// @param RawCompilerLog Exactly what the compiler returned in its `OutDiagnostic`.
	/// @param ShaderName     The `<DebugName><stage suffix>` the compiler printed (`"M_X.frag"`, `"M_X.vert"`).
	/// @param OutDiag        Receives `bSuccess == false` + the mapped fields + the untouched raw log.
	/// @return `true` when a diagnostic line was attributed to one of the three author blocks; `false` when
	///         the failure is template-level (`Section == "Template"`, `Line == 0`) or when this process has
	///         no `IMaterialFallbackCompiler` (the mapper moved with the emitter in M3).
	[[nodiscard]] virtual bool MapCompilerDiagnostic(std::string_view RawCompilerLog,
		std::string_view ShaderName, FMaterialCompileDiagnostic& OutDiag) const = 0;

	/// @brief The frozen parameter layout of a registered Master (`false` for a stale handle).
	[[nodiscard]] virtual bool GetMaterialParamLayout(FMaterialHandle Handle,
		FMaterialParamLayout& OutLayout) const = 0;

	/// @brief The one-bit analysis product of a registered Master.
	[[nodiscard]] virtual bool GetMaterialAnalysis(FMaterialHandle Handle,
		FMaterialStaticAnalysisResult& OutAnalysis) const = 0;

	/// @brief The canonical 128-bit content hash of a Master Material (declaration-order independent).
	/// @note Needs `MaterialCompiler.dll` (the IR hasher is a compiler-side pass since M3); an invalid
	///       (`{0,0}`) hash is returned when it is absent, which can never equal a real content hash.
	[[nodiscard]] virtual FMaterialHash128 ComputeMaterialContentHash(const FMaterialAsset& Master) const = 0;

	/// @brief The complete expected permutation set of a Master Material (one hash, O(1) completeness test).
	/// @note Needs `MaterialCompiler.dll` for the analysis; an EMPTY layout is returned when it is absent.
	[[nodiscard]] virtual FMaterialShaderLayout ComputeShaderLayout(const FMaterialAsset& Master) const = 0;

	// ── 5) Runtime ─────────────────────────────────────────────────────────────────────────────
	/// @brief Starts / advances the pending SPIR-V jobs for this frame slot (bounded by the config).
	virtual void PumpAsyncCompilations(std::size_t FrameSlot) = 0;
	/// @brief Uploads only the DIRTY parameter ranges of this frame slot (never a whole-buffer map).
	virtual void FlushDirtyParameters(std::size_t FrameSlot) = 0;

	/// @brief The pipeline for one instance / VF / pass, or the built-in checkerboard FALLBACK.
	///
	/// While a material is compiling it returns the grey checkerboard proxy PSO (so a level never shows an
	/// untextured hole); while a HOT RELOAD is compiling it keeps returning the previous GOOD pipeline until
	/// the new one is swapped in at a frame boundary (`FramesInFlight + 1` frames of grace).
	[[nodiscard]] virtual FRHIPipelineHandle GetOrFallbackGraphicsPipeline(FMaterialInstanceHandle Instance,
		EVertexFactoryType VFType, EMaterialPassType PassType,
		const FMaterialPipelineTargetDesc& TargetDesc) = 0;

	/// @brief The tile-binned compute shading pipeline of a material (or the fallback compute PSO).
	[[nodiscard]] virtual FRHIComputePipelineHandle GetOrFallbackShadingComputePipeline(
		FMaterialInstanceHandle Instance, EVertexFactoryType VFType) = 0;

	/// @brief The unified `MaterialParamSSBO` of this frame slot (`{}` when there is no GPU).
	[[nodiscard]] virtual FRHIBufferHandle GetMaterialParamSSBO(std::size_t FrameSlot) const noexcept = 0;

	/// @brief The region map of the unified `MaterialParamSSBO`, ready to copy into UBO 0's `Globals`.
	///
	/// A consumer that builds `FMaterialFrameConstants` MUST assign this to `Globals`: the four byte
	/// offsets (`HeaderOffsetBytes` / `ParamDataOffsetBytes` / `TextureRefOffsetBytes` /
	/// `CustomDataOffsetBytes`) are exactly what the block's `uvec4 Globals0` exists for. Leaving them at
	/// zero makes the GPU-side region map disagree with the CPU writer about where each region starts.
	[[nodiscard]] virtual FMaterialGlobalConstants GetGlobalConstants() const noexcept = 0;

	/// @brief The 14-bit shading-bin id of an instance (the VisBuffer tile-binning route).
	[[nodiscard]] virtual std::uint32_t GetShadingBinId(FMaterialInstanceHandle Instance) const noexcept = 0;

	/// @brief The HEADER INDEX of an instance inside the unified `MaterialParamSSBO`.
	///
	/// This is the `InstanceId` a consumer MUST put into the material push-constant block
	/// (`KMaterialPushConstantBytes`) before its `DrawIndexed`: every generated shader resolves its
	/// parameter block, its texture table and its L3 custom data through
	/// `uMaterial.Header[InstanceId * KMaterialSsboHeaderWordsPerInstance]`, so passing another instance's
	/// index (or zero for everything) silently shades with the wrong values — the exact bug this accessor
	/// exists to prevent.
	/// @return The index, or `0xFFFFFFFF` for a stale handle (a shader then reads block 0, never out of range).
	[[nodiscard]] virtual std::uint32_t GetInstanceIndex(FMaterialInstanceHandle Instance) const noexcept = 0;

	/// @brief The Set 0 binding counts a consumer must declare/bind for one permutation.
	/// @param OutUniformBindings `0..KMaxUniformBindings` (always 1: the shared frame constant block)
	/// @param OutSampledBindings `0..KMaxSampledTextureBindings` (4 on Desktop, 0 on HighEnd bindless)
	/// @param OutStorageBindings `0..KMaxStorageBufferBindings` (always 1: `MaterialParamSSBO`)
	virtual void GetSet0BindingCounts(FMaterialInstanceHandle Instance, EVertexFactoryType VFType,
		EMaterialPassType PassType, std::uint32_t& OutUniformBindings,
		std::uint32_t& OutSampledBindings, std::uint32_t& OutStorageBindings) const = 0;

	[[nodiscard]] virtual FMaterialServiceStats GetStats() const noexcept = 0;

	// ── 6) Reserved default textures (never a null descriptor) ─────────────────────────────────
	[[nodiscard]] virtual FRHITextureHandle GetDefaultWhiteTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetDefaultBlackTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetDefaultNormalTexture() const noexcept = 0;
	[[nodiscard]] virtual FRHITextureHandle GetDefaultOrmTexture() const noexcept = 0;

	/// @brief The packed reference of a reserved default (`0..3`), ready to write into a texture slot.
	[[nodiscard]] virtual FMaterialTextureRef GetDefaultTextureRef(
		EMaterialTextureSourceType SourceType) const noexcept = 0;

	// ── 7) Codes & DDC counters ────────────────────────────────────────────────────────────────
	virtual bool SerializeMaterialAsset(const FMaterialAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializeMaterialAsset(FMaterialAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const = 0;
	virtual bool SerializeLayerAsset(const FMaterialLayerAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializeLayerAsset(FMaterialLayerAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const = 0;
	virtual bool SerializeInstanceAsset(const FMaterialInstanceAsset& Asset, EMaterialCodecFormat Format,
		std::vector<std::byte>& OutBytes) const = 0;
	virtual bool DeserializeInstanceAsset(FMaterialInstanceAsset& OutAsset, EMaterialCodecFormat Format,
		std::span<const std::byte> Bytes) const = 0;

	[[nodiscard]] virtual std::uint64_t GetDdcHitCount() const noexcept = 0;
	[[nodiscard]] virtual std::uint64_t GetDdcMissCount() const noexcept = 0;

	/// @brief Drops the IN-MEMORY DDC layer only (the `/Saved/MaterialDDC` blobs stay on disk).
	///
	/// This is the diagnostic hook a "second process starts instantly" regression needs: clear the memory
	/// layer, re-register the same Master, pump, and a `DdcHits` increase that can only be the DISK layer is
	/// the proof (`DdcMisses` must stay flat across that same pump, and the memory map is empty again).
	/// @return How many entries were dropped (0 when the memory layer was already empty).
	virtual std::size_t ClearDdcMemoryCache() = 0;

	// ── 8) Self-test hook ──────────────────────────────────────────────────────────────────────
	/// @brief Re-runs the baked-in CPU math assertions (white furnace, barycentric vs finite difference,
	///        vertical layering, clear coat limits, foliage wrap, water limits, height blend, RNM).
	///
	/// This is the SAME battery the Sandbox grades, exposed as a service call so `MahoAgentHost` can assert
	/// a hot-reloaded plugin still honours the distillation without a separate test binary.
	/// @param OutReport One line per assertion (`PASS` / `FAIL` + the measured value).
	/// @param OutFailures How many assertions failed.
	/// @return `true` when every assertion passed. Requires `MaterialCompiler.dll` (the battery moved with
	///         the emitter); with no compiler installed it returns `false` and says so in `OutReport` --
	///         the header-only `EvaluateMaterial*` functions above stay available either way.
	virtual bool RunCpuMathReferenceSelfTest(std::string& OutReport,
		std::uint32_t& OutFailures) const = 0;

	// ── 9) Cooked assets + the reverse-registered compiler (M3 / F6.3) ────────────────────────
	//
	// The SHIP path. A `.mcmat` record (`Material/MaterialCookedFormat.h`) carries the frozen layout, the
	// analysis product and -- per platform -- the standard 128-bit `FProgramKey` of every permutation's
	// stages. Registering one therefore needs NOTHING but this service and an `IShaderProgramLibrary` with
	// the matching `ShaderLibrary.bin` loaded: no emitter, no analyzer, no `shaderc`, no compiler DLL.

	/// @brief Registers a cooked material and validates it against the loaded shader library.
	///
	/// Refuses (invalid handle + `OutDiag`) when the record is malformed, when the CURRENT device platform
	/// has no section in it, or when any non-empty `FProgramKey` is missing from the loaded library: a
	/// material that is out of sync with `ShaderLibrary.bin` must fail at LOAD time, never paint a hole on
	/// the first frame.
	virtual FMaterialHandle RegisterCookedMaterial(const FMaterialCooked& Cooked,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief Decodes a `.mcmat` image and registers it (see `RegisterCookedMaterial`).
	/// @param McmatBytes The complete container (`MHMC` v1; header + payload).
	virtual FMaterialHandle RegisterCookedMaterialBytes(std::span<const std::byte> McmatBytes,
		FMaterialCompileDiagnostic* OutDiag = nullptr) = 0;

	/// @brief The content hash of a registered material (source OR cooked); `false` for a stale handle.
	///
	/// The dev-side `.mmat` / `.mcmat` hot-reload match compares this against the source's canonical hash,
	/// and a cook asserts a re-bake of an unchanged material produces the same one.
	[[nodiscard]] virtual bool GetMaterialContentHash(FMaterialHandle Handle,
		FMaterialHash128& OutContentHash) const = 0;

	/// @brief Whether this process has a compiler that can turn a source `.mmat` into shaders.
	///
	/// `false` in every shipped process (no `MaterialCompiler.dll` installed), which is the state the load
	/// path is designed around -- NOT an error.
	[[nodiscard]] virtual bool HasFallbackCompiler() const noexcept = 0;

	/// @brief Reverse-registration from `MaterialCompilerModule::Startup()` (`false` for a null/second one).
	virtual bool RegisterFallbackCompiler(IMaterialFallbackCompiler* Compiler) = 0;

	/// @brief Withdrawal from `MaterialCompilerModule::Shutdown()` (`false` when it is not the registered one).
	virtual bool UnregisterFallbackCompiler(IMaterialFallbackCompiler* Compiler) = 0;
};

/// @brief Anonymous cross-DLL lookup of the material service (`nullptr` when `Material` is not installed).
[[nodiscard]] inline IMaterialService* GetMaterialService() noexcept
{
	return GetService<IMaterialService>();
}

} // namespace Maho
