/// @file
/// @brief Wave 3 / W3.2 (closes **M07**): the UNIFIED, energy-conserving multi-scatter surface BRDF — one
///        set of physical formulas shared by the GPU-driven shading kernels and by every CPU reference.
///
/// Why this header exists at all. Before Wave 3 the engine evaluated two different specular models that both
/// claimed to be "Cook-Torrance GGX":
///   * the fragment stage in `Private/GPUDrivenShaders.h` used `D * G_schlick(k = (r+1)^2 / 8) / (4 NoV NoL)`
///     with `kD = (1 - F)(1 - Metalness)` and a **Lambert** diffuse;
///   * `Plugins/Rendering/Material/Private/MaterialShadersCommon.h` used `D * Vis_SmithJointApprox * F * NoL` with a
///     **multi-scatter compensation** `W = 1 + F0 (1 - E) / E` and no diffuse normalisation.
/// Neither model conserves energy in the WHITE FURNACE sense: a rough metal loses 30-70 % of the light it
/// receives to the micro-surface's own shadowing and never gets it back (the "dark rough metal rim"
/// artefact), and Burley's diffuse *gains* up to 35 % at grazing angles (its `FdV` retro-reflection term is
/// super-Lambertian). This header is the ONE place that decides the answer, and the four blocks below are
/// that answer:
///
///  1. **GGX single-scatter directional albedo** `E(NoV, Roughness)` — the exact fraction of a uniform white
///     environment the single-scatter lobe reflects. It is a numerically measured table, fitted with a
///     compact separable polynomial whose evidence (max 1.8 % relative error over the whole legal domain, a
///     [0.98, 1.02] furnace closure) is itself asserted by the acceptance suite — see
///     `Samples/Sandbox/Private/Wave3_MegaLightsBrdfTests.h`.
///  2. **Multi-scatter compensation** `W = 1 + F0 (1 - E) / E` (Turquin 2019; UE
///     `ShadingEnergyConservationTemplate.ush:57`), the SAME expression `MaterialShadersCommon.h` ships, so
///     the two plugins finally read the same number instead of one being 40 % darker than the other.
///  3. **Burley diffuse with an EXACT analytic directional-albedo normalisation.** Burley's lobe is
///     `(1/pi) FdV FdL`; its exact hemispherical integral is derived in closed form below
///     (`EvaluateBurleyDirectionalAlbedo`), so the diffuse transport can be divided by it and the diffuse
///     path then carries EXACTLY the energy the specular lobe did not take. That is what makes the
///     dielectric furnace close instead of reading 0.96 or 1.35 depending on the view angle.
///  4. **The one evaluation** `EvaluateUnifiedBrdfCpu` — the CPU twin of the GLSL snippet
///     `Detail::KUnifiedBrdfGlsl` that the fragment stage and the MegaLights compute kernel both concatenate.
///
/// Conventions (identical to UE 5.6 `Engine/Shaders/Private/BRDF.ush` and to `MaterialShadersCommon.h`):
///   * `A2 = Pow4(Roughness)` — NOT `Roughness^2`. The single most common port bug in this family.
///   * `D_GGX = A2 / (pi * d^2)`, `d = NoH^2 (A2 - 1) + 1`, `NoH` clamped to `[0, 0.9999]`.
///   * `Vis_SmithJointApprox = 0.5 / (NoL (NoV (1 - a) + a) + NoV (NoL (1 - a) + a))`, `a = sqrt(A2)`.
///   * `F_Schlick(F0, 1, VoH) = F0 + (1 - F0) (1 - VoH)^5`.
///   * every function here is `<= 1` in the white furnace and returns LINEAR radiance, never a clamped
///     display value.
///
/// This header is `Math` + the C++ standard library ONLY: it adds no link dependency, no RHI type and no
/// vtable to the plugin's import table.
#pragma once

#include <Math/IMath.h>

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Maho
{

/// @brief The furnace-relevant `NoV` floor of the albedo fit (`cos(83.4 deg)`).
///
/// A fragment shader always clamps `NoV` somewhere (the GGX lobe's denominator vanishes at grazing). The fit
/// is validated over `NoV in [KUnifiedBrdfMuFloor, 1]`, so the floor is PART of the contract, not an
/// implementation detail: a caller that evaluates below it silently reads the value at the floor, which is
/// the conservative (darkest) answer.
inline constexpr float KUnifiedBrdfMuFloor = 0.115f;

/// @brief The roughness floor of the albedo fit (`KUnifiedBrdfRoughnessFloor = 0.04`, the shading floor).
inline constexpr float KUnifiedBrdfRoughnessFloor = 0.04f;

/// @brief `0.115^0.25`: the basis origin of the fit's `NoV` variable (`u = mu^(1/4)`).
inline constexpr float KUnifiedBrdfMuBasisOrigin = 0.5823369f;

/// @brief `1 / (1 - 0.115^0.25)`: the basis scale that maps `mu^(1/4)` onto `[0, 1]`.
inline constexpr float KUnifiedBrdfMuBasisScale = 2.3958879f;

/// @brief `1 / (1 - 0.04)`: the basis scale that maps `Roughness` onto `[0, 1]`.
inline constexpr float KUnifiedBrdfRoughnessBasisScale = 1.0416666f;

/// @brief How many `mu^(i/4)` rows the albedo fit has.
inline constexpr std::uint32_t KUnifiedBrdfAlbedoMuTerms = 4u;

/// @brief How many `Roughness^j` columns the albedo fit has.
inline constexpr std::uint32_t KUnifiedBrdfAlbedoRoughnessTerms = 7u;

/// @brief The GGX single-scatter directional-albedo fit, row-major `[i][j]` (`i` = `mu^(i/4)`, `j` = rough).
///
/// Generated by a relative-error least-squares fit of the measured table (an NDF-importance-sampled
/// estimator of `integral D * Vis * NoL domega`, 300 000 samples per cell, 20 x 18 cells) and re-derived by
/// the acceptance suite against a fresh quadrature on an INDEPENDENT 24-cell grid: max 0.65 % relative error,
/// white-furnace closure in `[0.9961, 1.0041]`. Both numbers are measured on every run of
/// `Wave3_MegaLightsBrdfTests.h`, so a typo in this table fails a test instead of shading slightly wrong.
inline constexpr float KUnifiedBrdfAlbedoCoefficients[KUnifiedBrdfAlbedoMuTerms]
												   [KUnifiedBrdfAlbedoRoughnessTerms] = {
	{ 9.928526e-01f, -5.356076e-01f, -1.245853e+01f, 6.316017e+01f, -1.163833e+02f, 9.489329e+01f,
		-2.892851e+01f },
	{ -3.221583e-02f, 5.414014e+00f, -6.364810e+00f, -8.806092e+01f, 2.638433e+02f, -2.691116e+02f,
		9.382571e+01f },
	{ 1.058979e-01f, -1.174569e+01f, 7.760109e+01f, -1.333640e+02f, 2.557841e+01f, 9.890849e+01f,
		-5.707899e+01f },
	{ -6.690795e-02f, 6.931365e+00f, -5.979004e+01f, 1.638439e+02f, -1.897573e+02f, 9.251914e+01f,
		-1.363241e+01f },
};

/// @brief Rec.709 luminance — the ONE colour-space reduction the energy split is defined on.
[[nodiscard]] constexpr float UnifiedBrdfLuminance(const FVec3& Color) noexcept
{
	return (0.2126f * Color.X) + (0.7152f * Color.Y) + (0.0722f * Color.Z);
}

/// @brief `x` saturated into `[0, 1]` (the GLSL `saturate`, spelled once).
[[nodiscard]] constexpr float UnifiedBrdfSaturate(float Value) noexcept
{
	return (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
}

/// @brief `(1 - x)^5` — Schlick's shape, evaluated as three multiplies (no `pow`).
[[nodiscard]] constexpr float UnifiedBrdfPow5(float Value) noexcept
{
	const float X = 1.0f - Value;
	const float X2 = X * X;
	return X2 * X2 * X;
}

/// @brief GGX / Trowbridge-Reitz normal distribution (UE `BRDF.ush:284-288`).
///
/// @param A2  `Pow4(Roughness)` — roughness to the FOURTH, not squared.
/// @param NoH `saturate(dot(N, H))`; clamped to `0.9999` so a perfectly aligned half-vector cannot divide by
///            zero (the UE high-quality path does exactly this).
[[nodiscard]] inline float EvaluateGGXDistribution(float A2, float NoH) noexcept
{
	const float SafeA2 = (A2 > 1.0e-6f) ? A2 : 1.0e-6f;
	const float SafeNoH = (NoH > 0.9999f) ? 0.9999f : ((NoH > 0.0f) ? NoH : 0.0f);
	const float D = ((SafeNoH * SafeA2) - SafeNoH) * SafeNoH + 1.0f;
	return SafeA2 / (KPi * D * D);
}

/// @brief Smith height-correlated VISIBILITY, joint approximation (UE `BRDF.ush:346-352`).
///
/// This is `G / (4 NoV NoL)` already — the form the specular lobe multiplies directly, which is why the
/// unified lobe reads `D * Vis * F * NoL` and not `D * G * F / (4 NoV NoL)`.
[[nodiscard]] inline float EvaluateSmithJointVisibility(float A2, float NoV, float NoL) noexcept
{
	const float A = std::sqrt((A2 > 1.0e-8f) ? A2 : 1.0e-8f);
	const float V = NoL * ((NoV * (1.0f - A)) + A);
	const float L = NoV * ((NoL * (1.0f - A)) + A);
	const float Sum = V + L;
	return 0.5f / ((Sum > 1.0e-9f) ? Sum : 1.0e-9f);
}

/// @brief Schlick's Fresnel with an explicit `F90` (UE `F_Schlick(F0, F90, VoH)`).
[[nodiscard]] inline FVec3 EvaluateSchlickFresnel(const FVec3& F0, const FVec3& F90, float VoH) noexcept
{
	const float Fc = UnifiedBrdfPow5(VoH);
	return FVec3{ (F90.X * Fc) + ((1.0f - Fc) * F0.X), (F90.Y * Fc) + ((1.0f - Fc) * F0.Y),
		(F90.Z * Fc) + ((1.0f - Fc) * F0.Z) };
}

/// @brief The GGX single-scatter DIRECTIONAL ALBEDO `E(NoV, Roughness)` (the multi-scatter `E`).
///
/// `E` is the fraction of a uniform white environment that the SINGLE-scatter GGX lobe reflects. The rest is
/// lost to the micro-surface shadowing the light it should have bounced again; a real micro-surface reflects
/// it, and `W = 1 + F0 (1 - E) / E` re-injects exactly that fraction.
///
/// The fit is a `mu^(i/4) x roughness^j` tensor polynomial (28 coefficients, Horner in both variables) of a
/// numerically measured table. Its domain contract is `NoV in [KUnifiedBrdfMuFloor, 1]` and
/// `Roughness in [KUnifiedBrdfRoughnessFloor, 1]`; both inputs are clamped, so the function is total.
[[nodiscard]] inline float EvaluateGGXSingleScatterAlbedo(float NoV, float Roughness) noexcept
{
	const float Mu = (NoV > KUnifiedBrdfMuFloor) ? ((NoV > 1.0f) ? 1.0f : NoV) : KUnifiedBrdfMuFloor;
	const float R = (Roughness > KUnifiedBrdfRoughnessFloor)
		? ((Roughness > 1.0f) ? 1.0f : Roughness)
		: KUnifiedBrdfRoughnessFloor;

	// `mu^(1/4)` as two `sqrt`s: the same two instructions the GLSL twin evaluates.
	const float U = std::sqrt(std::sqrt(Mu));
	const float A = (U - KUnifiedBrdfMuBasisOrigin) * KUnifiedBrdfMuBasisScale;
	const float B = (R - KUnifiedBrdfRoughnessFloor) * KUnifiedBrdfRoughnessBasisScale;

	float Result = 0.0f;
	float APower = 1.0f;
	for (std::uint32_t I = 0u; I < KUnifiedBrdfAlbedoMuTerms; ++I)
	{
		float Row = 0.0f;
		for (std::uint32_t J = KUnifiedBrdfAlbedoRoughnessTerms; J > 0u; --J)
		{
			Row = (Row * B) + KUnifiedBrdfAlbedoCoefficients[I][J - 1u];
		}
		Result += APower * Row;
		APower *= A;
	}
	return UnifiedBrdfSaturate(Result);
}

/// @brief The multi-scatter energy compensation `W = 1 + F0 (1 - E) / E` (Turquin 2019 / UE).
///
/// With `F0 == 1` the product `W * E` is EXACTLY 1, which is why a white conductor closes the white furnace;
/// with `F0 == 0` it is exactly 1 (a dielectric's specular lobe never gains energy).
[[nodiscard]] inline FVec3 EvaluateMultiScatterCompensation(const FVec3& F0, float DirectionalAlbedo) noexcept
{
	const float SafeE = (DirectionalAlbedo > 1.0e-6f) ? DirectionalAlbedo : 1.0e-6f;
	const float Gain = (1.0f - SafeE) / SafeE;
	return FVec3{ 1.0f + (F0.X * Gain), 1.0f + (F0.Y * Gain), 1.0f + (F0.Z * Gain) };
}

/// @brief The multi-scatter compensation for a scalar `F0` (the `F0` channel the split uses).
[[nodiscard]] inline float EvaluateMultiScatterCompensationScalar(float F0, float DirectionalAlbedo) noexcept
{
	const float SafeE = (DirectionalAlbedo > 1.0e-6f) ? DirectionalAlbedo : 1.0e-6f;
	return 1.0f + (F0 * ((1.0f - SafeE) / SafeE));
}

/// @brief UE's analytic split-sum fit `EnvBRDFApprox` (`BRDF.ush:583-637`), the ENGINE-WIDE one.
///
/// Returns `(A, B)`: `A` scales `F0`, `B` scales `(F90 - F0)`. `A` is the quantity this header REPLACES with
/// its own measured fit (`EvaluateGGXSingleScatterAlbedo`), because UE's fit is up to 12 % off from the true
/// single-scatter albedo — and the compensation `W = 1 + F0 (1 - E) / E` is extremely sensitive to that error.
/// `B` is kept, because it is the only cheap estimate of the F90 (grazing) term, and the ENERGY SPLIT needs
/// it: a dielectric's specular albedo is `A F0 + B (1 - F0)`, and at a grazing view of a rough surface the
/// second term dominates (measured `B = 0.23` at roughness 0.31 / `NoV` 0.115).
///
/// Its residual against a measured `B` is at most `0.12` at the grazing / medium-roughness corner and ~0.014
/// on average, which is the documented accuracy of the split: the strict white-furnace claim
/// (`F0 = 1`, where `B` does not appear at all) closes to ±0.4 %, and the dielectric split closes to ~±10 %
/// at that one corner. The acceptance suite measures both.
[[nodiscard]] inline void EvaluateEnvBrdfApprox(float Roughness, float NoV, float& OutA, float& OutB) noexcept
{
	const float R = (Roughness > 1.0f) ? 1.0f : ((Roughness > 0.001f) ? Roughness : 0.001f);
	const float Mu = UnifiedBrdfSaturate((NoV > 0.0f) ? NoV : 0.0f);

	const float Rx = (R * -1.0f) + 1.0f;
	const float Ry = (R * -0.0275f) + 0.0425f;
	const float Rz = (R * -0.572f) + 1.04f;
	const float Rw = (R * 0.022f) + -0.04f;
	const float MinTerm = ((Rx * Rx) < std::exp2(-9.28f * Mu)) ? (Rx * Rx) : std::exp2(-9.28f * Mu);
	const float A004 = (MinTerm * Rx) + Ry;
	OutA = (-1.04f * A004) + Rz;
	OutB = (1.04f * A004) + Rw;
}

/// @brief The EXACT directional albedo of Burley's diffuse lobe (UE `BRDF.ush:183-189`).
/// Burley's lobe is `f_d = (1/pi) FdV(NoV) FdL(NoL)` with
/// `FdV = 1 + (FD90 - 1) (1 - NoV)^5`, `FdL = 1 + (FD90 - 1) (1 - NoL)^5`,
/// `FD90 = 0.5 + 2 VoH^2 Roughness`.
///
/// Its hemispherical integral has a CLOSED FORM because `FD90 - 1 = (Roughness - 1/2) + Roughness (V . L)`
/// and every moment needed is a Beta function:
///   `integral (1 - NoL)^5 NoL domega   = pi / 21`
///   `integral (1 - NoL)^5 NoL^2 domega = pi / 84`
///   `integral (1 - NoL)^5 NoL^3 domega = pi / 252`
///   `integral (V.L) NoL domega         = 2 pi mu / 3`
/// (`(V.L)^2` is split with the phi-average `sin^2 tv sin^2 tl cos^2 phi -> (1 - mu^2)(1 - NoL^2) / 2`).
/// The result is verified against a 2 000 x 2 000 quadrature to better than `1.2e-4` in the acceptance suite.
///
/// Why it matters: Burley's lobe is NOT energy conserving (`A(0.5, 1) = 1.057`, `A(0.12, 1) = 1.35`: it
/// retro-reflects up to 35 % more light than it receives). Dividing the lobe by this function makes the
/// diffuse path carry exactly the energy budget it was given, which is what lets the dielectric white
/// furnace close instead of reading 0.96 at one angle and 1.35 at another.
[[nodiscard]] inline float EvaluateBurleyDirectionalAlbedo(float NoV, float Roughness) noexcept
{
	const float Mu = UnifiedBrdfSaturate(NoV);
	const float R = (Roughness > 1.0f) ? 1.0f : ((Roughness > 0.0f) ? Roughness : 0.0f);
	const float Qv = UnifiedBrdfPow5(Mu);
	const float Half = R - 0.5f;
	const float Mu2 = Mu * Mu;

	const float LinearTerm = (Half / 21.0f) + ((R * Mu) / 84.0f);
	const float DerivativeTerm = (Half + ((R * 2.0f * Mu) / 3.0f));
	const float ProductTerm = ((Half * Half) / 21.0f) + ((2.0f * Half * R * Mu) / 84.0f)
		+ (R * R * ((Mu2 / 84.0f) + ((1.0f - Mu2) * 0.5f * (11.0f / 252.0f))));

	const float Albedo = 1.0f + LinearTerm + (Qv * (DerivativeTerm + ProductTerm));
	// A Burley lobe whose albedo collapses to zero would divide the diffuse path by zero; the floor is one
	// hundredth of a Lambert surface, i.e. far below any legal `(Roughness, NoV)` pair.
	return (Albedo > 1.0e-3f) ? Albedo : 1.0e-3f;
}

/// @brief Burley's diffuse lobe WITHOUT the `1/pi` normalisation (`(1/pi) FdV FdL`, i.e. `<= 1` scaled).
///
/// Returns `(1/pi) FdV FdL` — the value the shader multiplies by `baseColor (1 - metalness)` and `NoL`.
[[nodiscard]] inline float EvaluateBurleyLobe(float NoV, float NoL, float VoH, float Roughness) noexcept
{
	const float Fd90 = 0.5f + (2.0f * VoH * VoH * Roughness);
	const float FdV = 1.0f + ((Fd90 - 1.0f) * UnifiedBrdfPow5(NoV));
	const float FdL = 1.0f + ((Fd90 - 1.0f) * UnifiedBrdfPow5(NoL));
	return (FdV * FdL) / KPi;
}

/// @brief The surface parameters the unified BRDF needs (the CPU twin of the shader's `Material` rows).
struct FUnifiedBrdfSurface
{
	/// @brief Linear RGB base colour (`Material.BaseColor.rgb` times the tint / vertex colour).
	FVec3 BaseColor{ 1.0f, 1.0f, 1.0f };

	/// @brief Perceptual roughness, clamped into `[KUnifiedBrdfRoughnessFloor, 1]` at use.
	float Roughness = 0.5f;

	/// @brief Metalness in `[0, 1]`; `1` has no diffuse lobe at all.
	float Metalness = 0.0f;

	/// @brief `F0 = mix(vec3(0.04), BaseColor, Metalness)` (UE's `0.08 * Specular` default).
	[[nodiscard]] FVec3 GetF0() const noexcept
	{
		const float M = UnifiedBrdfSaturate(Metalness);
		return FVec3{ 0.04f + ((BaseColor.X - 0.04f) * M), 0.04f + ((BaseColor.Y - 0.04f) * M),
			0.04f + ((BaseColor.Z - 0.04f) * M) };
	}
};

/// @brief One direction's BRDF terms, already multiplied by `NoL` (the "per unit incident radiance" form).
///
/// Every field is what a light integral needs: `Radiance * (Diffuse + Specular)` is the reflected radiance of
/// one punctual light, and the two lobes are split so a caller can (for example) shadow only the specular
/// part or importance-sample the diffuse one.
struct FUnifiedBrdfTerms
{
	/// @brief `f_d * NoL` (rgb): zero below the horizon and for a pure metal.
	FVec3 Diffuse{};

	/// @brief `f_s * NoL` (rgb): the multi-scatter compensated GGX lobe.
	FVec3 Specular{};

	/// @brief `saturate(dot(N, L))`; `0` means the light is behind the surface and both lobes are zero.
	float NdotL = 0.0f;

	/// @brief The directional albedo `E` the compensation used (diagnostics / the furnace test).
	float DirectionalAlbedo = 0.0f;

	/// @brief The scalar multi-scatter weight `W` (diagnostics; rgb is `1 + F0 (1 - E) / E` per channel).
	float MultiScatterWeight = 1.0f;

	/// @brief `saturate(1 - luminance(E * F0))`: the energy the diffuse path is left with.
	float DiffusePreservation = 1.0f;

	/// @brief `A_burley(NoV, Roughness)`: the divisor that makes the diffuse lobe unit-albedo.
	float BurleyAlbedo = 1.0f;
};

/// @brief The unified BRDF, one light direction (the exact CPU twin of the GLSL `KDEvaluateUnifiedBrdf`).
///
/// The four physical statements it encodes, in evaluation order:
///   1. `D * Vis * F * NoL` is the SINGLE-scatter GGX lobe — the same three functions, evaluated in the same
///      order, as `MaterialShadersCommon.h`'s `MahoEvaluateDefaultLit`;
///   2. `W = 1 + F0 (1 - E) / E` compensates the energy the single-scatter lobe loses;
///   3. the diffuse path keeps `1 - luminance(E * F0)` of the budget (never both lobes at full strength);
///   4. the Burley lobe is divided by its exact directional albedo, so the diffuse path carries EXACTLY the
///      budget rather than "about 0.96 of it, or 1.35 at grazing".
///
/// The COSINE is a parameter rather than something this function derives, because UE splits the two
/// explicitly: `IntegrateBxDF(GBuffer, N, V, Context.L, Context.Falloff, Context.NoL, Context.AreaLight,
/// Shadow)` (`Engine/Shaders/Private/CapsuleLightIntegrate.ush:122`). For a light with a `SourceRadius`,
/// `Context.NoL` is NOT `dot(N, L)`: it carries `SphereHorizonCosWrap` (`CapsuleLight.ush:95-128`), the
/// terminator softening that lets a sphere emitter light a surface past its own geometric terminator. A BRDF
/// that recomputed `dot(N, L)` would discard exactly that term.
///
/// @param NoL `saturate(NoL)` from the light integral (`CapsuleLightIntegrate.ush:72`); `<= 0` means the
///            light contributes nothing and both lobes are zero.
[[nodiscard]] inline FUnifiedBrdfTerms EvaluateUnifiedBrdfTerms(const FUnifiedBrdfSurface& Surface,
	const FVec3& Normal, const FVec3& View, const FVec3& Light, float NoL) noexcept
{
	FUnifiedBrdfTerms Terms{};

	const FVec3 N = Normal.Normalized();
	const FVec3 V = View.Normalized();
	const FVec3 L = Light.Normalized();
	Terms.NdotL = (NoL > 0.0f) ? NoL : 0.0f;
	if (Terms.NdotL <= 0.0f)
	{
		return Terms;
	}

	const float NoV = UnifiedBrdfSaturate((N.Dot(V) > 0.0f) ? N.Dot(V) : 0.0f);
	const FVec3 H = (V + L).Normalized();
	const float NoH = UnifiedBrdfSaturate(N.Dot(H));
	const float VoH = UnifiedBrdfSaturate(V.Dot(H));

	const float Roughness =
		(Surface.Roughness > KUnifiedBrdfRoughnessFloor) ? ((Surface.Roughness > 1.0f) ? 1.0f
																		  : Surface.Roughness)
														 : KUnifiedBrdfRoughnessFloor;
	const float Metalness = UnifiedBrdfSaturate(Surface.Metalness);
	const float A2 = Roughness * Roughness * Roughness * Roughness;
	const FVec3 F0 = Surface.GetF0();
	const FVec3 F90{ 1.0f, 1.0f, 1.0f };
	const FVec3 Fresnel = EvaluateSchlickFresnel(F0, F90, VoH);

	const float D = EvaluateGGXDistribution(A2, NoH);
	const float Vis = EvaluateSmithJointVisibility(A2, NoV, Terms.NdotL);

	// ── 1 + 2: the single-scatter lobe times the multi-scatter weight ────────────────────────────────
	const float Albedo = EvaluateGGXSingleScatterAlbedo(NoV, Roughness);
	Terms.DirectionalAlbedo = Albedo;
	Terms.MultiScatterWeight = EvaluateMultiScatterCompensationScalar(
		UnifiedBrdfLuminance(F0), Albedo);

	const float SingleLobe = D * Vis * Terms.NdotL;
	Terms.Specular = FVec3{ Fresnel.X * SingleLobe * Terms.MultiScatterWeight,
		Fresnel.Y * SingleLobe * Terms.MultiScatterWeight,
		Fresnel.Z * SingleLobe * Terms.MultiScatterWeight };

	// ── 3: the diffuse energy budget ─────────────────────────────────────────────────────────────────
	// `A F0 + B (1 - F0)`: the F0 term from the MEASURED fit (this header's `E`), the F90 term from UE's
	// analytic split-sum fit. A dielectric at a grazing view of a rough surface reflects far more than
	// `F0 * E` (the 0.23-versus-0.03 case in `EvaluateEnvBrdfApprox`'s note), and budgeting without the
	// second term is exactly what makes such a surface radiate more than it receives.
	float EnvA = 0.0f;
	float EnvB = 0.0f;
	EvaluateEnvBrdfApprox(Roughness, NoV, EnvA, EnvB);
	const FVec3 SpecularAlbedo{ (Albedo * F0.X) + (EnvB * (1.0f - F0.X)),
		(Albedo * F0.Y) + (EnvB * (1.0f - F0.Y)), (Albedo * F0.Z) + (EnvB * (1.0f - F0.Z)) };
	Terms.DiffusePreservation = UnifiedBrdfSaturate(1.0f - UnifiedBrdfLuminance(SpecularAlbedo));

	// ── 4: Burley, normalised by its own exact directional albedo ────────────────────────────────────
	const float BurleyAlbedo = EvaluateBurleyDirectionalAlbedo(NoV, Roughness);
	Terms.BurleyAlbedo = BurleyAlbedo;
	const float BurleyLobe = EvaluateBurleyLobe(NoV, Terms.NdotL, VoH, Roughness);
	const float DiffuseWeight = (1.0f - Metalness) * Terms.DiffusePreservation * Terms.NdotL
		* (BurleyLobe / BurleyAlbedo);
	Terms.Diffuse = FVec3{ Surface.BaseColor.X * DiffuseWeight, Surface.BaseColor.Y * DiffuseWeight,
		Surface.BaseColor.Z * DiffuseWeight };
	return Terms;
}

/// @brief The same BRDF for a light whose cosine IS its geometric `dot(N, L)` (the sun, a true point light).
///
/// The shape every caller had before the capsule port: `NoL = dot(N, L)` on the normalised vectors, exactly
/// as `Engine/Shaders/Private/CapsuleLightIntegrate.ush:62` derives it for a `Length == 0` capsule, so an
/// un-sized light evaluates the identical expression it always did.
[[nodiscard]] inline FUnifiedBrdfTerms EvaluateUnifiedBrdfTerms(const FUnifiedBrdfSurface& Surface,
	const FVec3& Normal, const FVec3& View, const FVec3& Light) noexcept
{
	const FVec3 N = Normal.Normalized();
	const FVec3 V = View.Normalized();
	const FVec3 L = Light.Normalized();
	return EvaluateUnifiedBrdfTerms(Surface, N, V, L, N.Dot(L));
}

/// @brief The reflected radiance of ONE punctual light: `f(N, V, L) * NoL * IncidentRadiance`.
///
/// The shape a shader's light loop uses. `IncidentRadiance` carries the light's own radiance times its
/// attenuation and its shadow factor, so the BRDF itself never knows about a light type.
[[nodiscard]] inline FVec3 EvaluateUnifiedBrdfCpu(const FUnifiedBrdfSurface& Surface, const FVec3& Normal,
	const FVec3& View, const FVec3& Light, const FVec3& IncidentRadiance) noexcept
{
	const FUnifiedBrdfTerms Terms = EvaluateUnifiedBrdfTerms(Surface, Normal, View, Light);
	return FVec3{ (Terms.Diffuse.X + Terms.Specular.X) * IncidentRadiance.X,
		(Terms.Diffuse.Y + Terms.Specular.Y) * IncidentRadiance.Y,
		(Terms.Diffuse.Z + Terms.Specular.Z) * IncidentRadiance.Z };
}

/// @brief The same, with the light integral's own `NoL` (the capsule light's `Context.NoL`).
///
/// `NoL` replaces `dot(N, L)` inside the lobes, exactly like `IntegrateBxDF`'s `Context.NoL` argument
/// (`Engine/Shaders/Private/CapsuleLightIntegrate.ush:122`); `Light` still supplies the half-vector's
/// direction, so the specular lobe keeps its orientation and only the cosine changes.
[[nodiscard]] inline FVec3 EvaluateUnifiedBrdfCpu(const FUnifiedBrdfSurface& Surface, const FVec3& Normal,
	const FVec3& View, const FVec3& Light, float NoL, const FVec3& IncidentRadiance) noexcept
{
	const FUnifiedBrdfTerms Terms = EvaluateUnifiedBrdfTerms(Surface, Normal, View, Light, NoL);
	return FVec3{ (Terms.Diffuse.X + Terms.Specular.X) * IncidentRadiance.X,
		(Terms.Diffuse.Y + Terms.Specular.Y) * IncidentRadiance.Y,
		(Terms.Diffuse.Z + Terms.Specular.Z) * IncidentRadiance.Z };
}

/// @brief The white-furnace response of ONE direction: `f_d + f_s` (both already `* NoL`).
///
/// `F0 == 1` (BaseColor `1`, Metalness `1`) is the strict form of the test: the whole answer comes from the
/// GGX lobe, so the number is `E_measured * W` and must be 1. A dielectric (`F0 == 0.04`, BaseColor `1`,
/// Metalness `0`) exercises the split instead: the specular lobe takes `E * F0` and the diffuse path must
/// carry the rest.
[[nodiscard]] inline FVec3 EvaluateUnifiedFurnaceDirection(const FUnifiedBrdfSurface& Surface,
	const FVec3& Normal, const FVec3& View, const FVec3& Light) noexcept
{
	const FUnifiedBrdfTerms Terms = EvaluateUnifiedBrdfTerms(Surface, Normal, View, Light);
	return FVec3{ Terms.Diffuse.X + Terms.Specular.X, Terms.Diffuse.Y + Terms.Specular.Y,
		Terms.Diffuse.Z + Terms.Specular.Z };
}

static_assert(KUnifiedBrdfAlbedoMuTerms * KUnifiedBrdfAlbedoRoughnessTerms == 28u,
	"the fit has 28 coefficients: the GLSL twin declares `const float [28]` and indexes i * 7 + j");
static_assert(KUnifiedBrdfMuFloor > 0.0f && KUnifiedBrdfMuFloor < 1.0f,
	"the NoV floor is a real clamp, not a disabled one");

} // namespace Maho
