#version 450
// PBR BRDF core, a direct port of the UE 5.6 shader corpus.
//
// Every function keeps the UE formula and constants; the line references point
// at the read-only corpus (relative to Engine/Shaders/Private unless noted).
// Branch-level guards that the UE code does not need because its inputs are
// already sanitized (or that protect a degenerate dot product) are noted at
// the function. All GPU distances stay camera relative and all colours are
// linear until the GBuffer packer encodes sRGB.
//
// Sources:
//   ShadingCommon.ush:137-189            F0 / diffuse / micro occlusion / roughness safety
//   BRDF.ush:24-60,177-180,284-288       BxDFContext, Lambert, D_GGX
//   BRDF.ush:346-389                     Vis_SmithJointApprox, F_Schlick
//   BRDF.ush:583-604                     EnvBRDFApproxLazarov / EnvBRDFApprox
//   BRDF.ush:706-741                     SimpleClearCoatTransmittance
//   ShadingEnergyConservationTemplate.ush:46-143  W / E / preservation
//   ShadingModels.ush:218-341            DefaultLitBxDF
//   ShadingModels.ush:353-397            ClearCoat refraction context
//   ShadingModels.ush:399-614            ClearCoatBxDF
//   ShadingModels.ush:821-833            TwoSidedFoliageBxDF
//   DeferredShadingCommon.ush:1217-1224  AOMultiBounce
//   ReflectionEnvironmentShared.ush:125-134  off-specular peak, specular occlusion

const float PBR_PI = 3.14159265358979323846;

// HLSL saturate twin. Kept module-prefixed so a consumer that also ports a
// local saturate does not collide with this library.
float pbrSaturate(float X) { return clamp(X, 0.0, 1.0); }
vec2 pbrSaturate(vec2 X) { return clamp(X, vec2(0.0), vec2(1.0)); }
vec3 pbrSaturate(vec3 X) { return clamp(X, vec3(0.0), vec3(1.0)); }
vec4 pbrSaturate(vec4 X) { return clamp(X, vec4(0.0), vec4(1.0)); }

// ShadingCommon.ush:1079-1090,1121-1128,1145-1150
float pbrPow4(float X)
{
	const float XX = X * X;
	return XX * XX;
}

float pbrPow5(float X)
{
	const float XX = X * X;
	return XX * XX * X;
}

// Roughness^4 with the 1e-6 floor the CPU oracle (Material/IMaterial.h:346-352)
// and the distillation (section 5.1) require. a2 is never roughness squared.
float pbrGGXAlpha2(float Roughness)
{
	return max(pbrPow4(Roughness), 1e-6);
}

// ShadingCommon.ush:171-174. UE argument order: ComputeF0(Specular, BaseColor, Metallic).
vec3 pbrComputeF0(float Specular, vec3 BaseColor, float Metallic)
{
	const float DielectricF0 = 0.08 * Specular;
	return mix(vec3(DielectricF0), BaseColor, clamp(Metallic, 0.0, 1.0));
}

vec3 pbrComputeF0(vec3 BaseColor, float Metallic, float Specular)
{
	return pbrComputeF0(Specular, BaseColor, Metallic);
}

// ShadingCommon.ush:181-184.
vec3 pbrComputeDiffuseColor(vec3 BaseColor, float Metallic)
{
	return BaseColor - BaseColor * clamp(Metallic, 0.0, 1.0);
}

// ShadingCommon.ush:160-169. Anything below 2% F0 is micro occlusion, not a
// Fresnel term; this also makes Specular=0 switch the grazing reflection off.
float pbrF0MicroOcclusion(float F0)
{
	return pbrSaturate(50.0 * F0);
}

vec3 pbrF0MicroOcclusion(vec3 F0)
{
	return pbrSaturate(50.0 * F0);
}

float pbrF0RGBToMicroOcclusion(vec3 F0)
{
	return pbrF0MicroOcclusion(max(F0.r, max(F0.g, F0.b)));
}

// BRDF.ush:177-180.
vec3 pbrDiffuseLambert(vec3 DiffuseColor)
{
	return DiffuseColor * (1.0 / PBR_PI);
}

// BRDF.ush:284-288 D_GGX(a2, NoH). a2 == Roughness^4. The 0.9999 NoH ceiling
// and the a2 floor are the CPU oracle's protections (Material/IMaterial.h:346-352);
// they keep the d = 0 case finite without altering any normal angle.
float pbrD_GGX(float a2, float NoH)
{
	const float SafeA2 = max(a2, 1e-6);
	const float SafeNoH = clamp(NoH, 0.0, 0.9999);
	const float D = (SafeNoH * SafeA2 - SafeNoH) * SafeNoH + 1.0;
	return SafeA2 / (PBR_PI * D * D);
}

// BRDF.ush:346-352. The caller always provides a guarded NoV (see
// pbrDefaultLitBxDF); the denominator floor keeps a degenerate tangent frame
// from producing a NaN instead of zero light.
float pbrVis_SmithJointApprox(float a2, float NoV, float NoL)
{
	const float A = sqrt(max(a2, 0.0));
	const float VisSmithV = NoL * (NoV * (1.0 - A) + A);
	const float VisSmithL = NoV * (NoL * (1.0 - A) + A);
	return 0.5 / max(VisSmithV + VisSmithL, 1e-8);
}

// BRDF.ush:376-383. Fc weighting is deliberately not a plain Schlick: the
// pbrSaturate(50 * F0.g) term encodes F0 below 2% as micro-occlusion.
vec3 pbrF_Schlick(vec3 SpecularColor, float VoH)
{
	const float Fc = pbrPow5(1.0 - pbrSaturate(VoH));
	return pbrSaturate(50.0 * SpecularColor.g) * Fc + (1.0 - Fc) * SpecularColor;
}

// BRDF.ush:583-604 (Lazarov 2013).
vec2 pbrEnvBRDFApproxLazarov(float Roughness, float NoV)
{
	const vec4 C0 = vec4(-1.0, -0.0275, -0.572, 0.022);
	const vec4 C1 = vec4(1.0, 0.0425, 1.04, -0.04);
	const vec4 R = Roughness * C0 + C1;
	const float A004 = min(R.x * R.x, exp2(-9.28 * NoV)) * R.x + R.y;
	return vec2(-1.04, 1.04) * A004 + R.zw;
}

// BRDF.ush:592-604.
vec3 pbrEnvBRDFApprox(vec3 SpecularColor, float Roughness, float NoV)
{
	const vec2 AB = pbrEnvBRDFApproxLazarov(Roughness, NoV);
	const float F90 = pbrSaturate(50.0 * SpecularColor.g);
	return SpecularColor * AB.x + F90 * AB.y;
}

// ---------------------------------------------------------------------------
// Energy compensation (ShadingEnergyConservationTemplate.ush:38-143).
// ---------------------------------------------------------------------------
struct PbrGGXEnergyTerms
{
	vec3 W;             // multiple-scatter weight the lobe is scaled by
	vec3 E;             // directional albedo of the lobe
	float Preservation; // 1 - Luminance(E); 1 when conservation is disabled
};

// Matches Material/IMaterial.h:288-340 (EnvBRDFApprox + W + white furnace).
// When conservation is disabled UE returns W=1 and preservation 1
// (ShadingEnergyConservationTemplate.ush:66-89,126-137).
PbrGGXEnergyTerms pbrGGXSpecEnergyTerms(float Roughness, float NoV, vec3 SpecularColor, bool EnergyConservation)
{
	PbrGGXEnergyTerms Out;
	if (!EnergyConservation)
	{
		Out.W = vec3(1.0);
		Out.E = SpecularColor;
		Out.Preservation = 1.0;
		return Out;
	}
	const float SafeRoughness = clamp(Roughness, 0.001, 1.0);
	const float SafeNoV = pbrSaturate(abs(NoV));
	const vec2 E = pbrEnvBRDFApproxLazarov(SafeRoughness, SafeNoV);
	const vec3 F90 = vec3(pbrF0RGBToMicroOcclusion(SpecularColor));
	// (1 - E.x) / E.x floor: Material/IMaterial.h:322-326 and distillation 5.15.
	Out.W = vec3(1.0) + SpecularColor * ((1.0 - E.x) / max(E.x, 1e-6));
	Out.E = Out.W * (E.x * SpecularColor + E.y * (F90 - SpecularColor));
	Out.Preservation = clamp(1.0 - dot(Out.E, vec3(0.2126, 0.7152, 0.0722)), 0.0, 1.0);
	return Out;
}

PbrGGXEnergyTerms pbrGGXSpecEnergyTerms(float Roughness, float NoV, vec3 SpecularColor)
{
	return pbrGGXSpecEnergyTerms(Roughness, NoV, SpecularColor, true);
}

// ---------------------------------------------------------------------------
// BxDFContext (BRDF.ush:24-60). VoL is clamped and the half-vector length is
// floored, so V == -L cannot produce 0 * inf (distillation section 5.3).
// ---------------------------------------------------------------------------
struct PbrBxDFContext
{
	float NoV;
	float NoL;
	float VoL;
	float NoH;
	float VoH;
};

PbrBxDFContext pbrBxDFContext(vec3 N, vec3 V, vec3 L)
{
	PbrBxDFContext C;
	C.NoL = dot(N, L);
	C.NoV = dot(N, V);
	C.VoL = clamp(dot(V, L), -1.0, 1.0);
	const float InvLenH = inversesqrt(max(2.0 + 2.0 * C.VoL, 1e-6));
	C.NoH = pbrSaturate((C.NoL + C.NoV) * InvLenH);
	C.VoH = pbrSaturate(InvLenH + InvLenH * C.VoL);
	return C;
}

// ---------------------------------------------------------------------------
// Clear coat helpers (BRDF.ush:353-397,706-741; ShadingModels.ush:353-397)
// ---------------------------------------------------------------------------
float pbrRefractBlendClearCoatApprox(float VoH)
{
	return (0.63 - 0.22 * VoH) * VoH - 0.745;
}

PbrBxDFContext pbrRefractClearCoatContext(PbrBxDFContext Context)
{
	PbrBxDFContext Refracted;
	Refracted.NoV = Context.NoV;
	Refracted.NoL = Context.NoL;
	Refracted.VoL = Context.VoL;
	Refracted.NoH = Context.NoH;
	Refracted.VoH = Context.VoH;
	const float Eta = 1.0 / 1.5;
	const float Blend = pbrRefractBlendClearCoatApprox(Context.VoH);
	const float Projection = Blend * Context.NoH;
	// Due to CalcThinTransmission and Vis_SmithJointApprox the values must not
	// reach zero (ShadingModels.ush:369-383).
	Refracted.NoV = clamp(Eta * Context.NoV - Projection, 0.001, 1.0);
	Refracted.NoL = clamp(Eta * Context.NoL - Projection, 0.001, 1.0);
	Refracted.VoH = pbrSaturate(Eta * Context.VoH - Blend);
	Refracted.VoL = 2.0 * Refracted.VoH * Refracted.VoH - 1.0;
	Refracted.NoH = Context.NoH;
	return Refracted;
}

// BRDF.ush:706-741. Only metals transmit (`ClearCoatCoverage = Metallic`).
vec3 pbrSimpleClearCoatTransmittance(float NoL, float NoV, float Metallic, vec3 BaseColor)
{
	vec3 Transmittance = vec3(1.0);
	const float Coverage = clamp(Metallic, 0.0, 1.0);
	if (Coverage > 0.0)
	{
		const float LayerThickness = 1.0;
		const float SafeNoV = max(NoV, 1e-5);
		const float SafeNoL = max(NoL, 1e-5);
		const float ThinDistance = LayerThickness * (1.0 / SafeNoV + 1.0 / SafeNoL);
		const vec3 TransmittanceColor = pbrDiffuseLambert(BaseColor);
		const vec3 Extinction = -log(max(TransmittanceColor, vec3(0.0001))) / (2.0 * LayerThickness);
		const vec3 OpticalDepth = Extinction * max(ThinDistance - 2.0 * LayerThickness, 0.0);
		Transmittance = exp(-OpticalDepth);
		Transmittance = mix(vec3(1.0), Transmittance, Coverage);
	}
	return Transmittance;
}

// ---------------------------------------------------------------------------
// Direct lighting BxDFs. Outputs are the BRDF times the cosine; the caller
// multiplies by the light's radiance/falloff and the shadow term exactly once
// (UE ShadingModels.ush and DeferredLightingCommon.ush:326-468).
// ---------------------------------------------------------------------------
struct PbrLighting
{
	vec3 Diffuse;
	vec3 Specular;
	vec3 Transmission;
};

// ShadingModels.ush:247-341. NoV is pbrSaturate(abs(NoV) + 1e-5) exactly as
// :300, NoL is the saturated N.L the UE caller passes at
// DeferredLightingCommon.ush:377.
PbrLighting pbrDefaultLitBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness, bool EnergyConservation)
{
	PbrLighting Out;
	Out.Diffuse = vec3(0.0);
	Out.Specular = vec3(0.0);
	Out.Transmission = vec3(0.0);
	const float NoL = pbrSaturate(dot(N, L));
	if (NoL <= 0.0) return Out;

	PbrBxDFContext Context = pbrBxDFContext(N, V, L);
	Context.NoV = pbrSaturate(abs(Context.NoV) + 1e-5);

	const vec3 DiffuseColor = pbrComputeDiffuseColor(BaseColor, Metallic);
	const vec3 SpecularColor = pbrComputeF0(Specular, BaseColor, Metallic);
	const float A2 = pbrGGXAlpha2(Roughness);
	const float D = pbrD_GGX(A2, Context.NoH);
	const float Vis = pbrVis_SmithJointApprox(A2, Context.NoV, NoL);
	const vec3 F = pbrF_Schlick(SpecularColor, Context.VoH);
	const PbrGGXEnergyTerms Energy = pbrGGXSpecEnergyTerms(Roughness, Context.NoV, SpecularColor, EnergyConservation);

	Out.Diffuse = pbrDiffuseLambert(DiffuseColor) * Energy.Preservation * NoL;
	Out.Specular = (D * Vis) * F * Energy.W * NoL;
	return Out;
}

PbrLighting pbrDefaultLitBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness)
{
	return pbrDefaultLitBxDF(N, V, L, BaseColor, Metallic, Specular, Roughness, true);
}

// ShadingModels.ush:821-833. Transmission is evaluated even when N.L <= 0:
// the wrapped diffuse uses -N.L and the fixed GGX a2 = 0.36 peaks when the
// light is behind the leaf. SubsurfaceOpacity is the material opacity level.
PbrLighting pbrTwoSidedFoliageBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness, vec3 SubsurfaceColor, float SubsurfaceOpacity, bool EnergyConservation)
{
	PbrLighting Out = pbrDefaultLitBxDF(N, V, L, BaseColor, Metallic, Specular, Roughness, EnergyConservation);
	const float Wrap = 0.5;
	const float WrapNoL = pbrSaturate((-dot(N, L) + Wrap) / ((1.0 + Wrap) * (1.0 + Wrap)));
	const float Scatter = pbrD_GGX(0.36, pbrSaturate(-dot(V, L)));
	Out.Transmission = (WrapNoL * Scatter) * SubsurfaceColor * clamp(SubsurfaceOpacity, 0.0, 1.0);
	return Out;
}

PbrLighting pbrTwoSidedFoliageBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness, vec3 SubsurfaceColor, float SubsurfaceOpacity)
{
	return pbrTwoSidedFoliageBxDF(N, V, L, BaseColor, Metallic, Specular, Roughness,
		SubsurfaceColor, SubsurfaceOpacity, true);
}

// ShadingModels.ush:399-614. ClearCoat is the coat coverage, ClearCoatRoughness
// its roughness floor 0.02 and F0 the fixed IOR 1.5 value 0.04. The top lobe
// gets the multi-scatter weight; the bottom lobe's specular is not weighted in
// UE 5.6 and that parity is preserved here.
PbrLighting pbrClearCoatBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness, float ClearCoat, float ClearCoatRoughness, bool EnergyConservation)
{
	PbrLighting Out;
	Out.Diffuse = vec3(0.0);
	Out.Specular = vec3(0.0);
	Out.Transmission = vec3(0.0);
	const float NoL = pbrSaturate(dot(N, L));
	if (NoL <= 0.0) return Out;

	const float Coat = clamp(ClearCoat, 0.0, 1.0);
	const float CoatRoughness = max(ClearCoatRoughness, 0.02);
	const vec3 DiffuseColor = pbrComputeDiffuseColor(BaseColor, Metallic);
	const vec3 SpecularColor = pbrComputeF0(Specular, BaseColor, Metallic);

	PbrBxDFContext Context = pbrBxDFContext(N, V, L);
	Context.NoV = pbrSaturate(abs(Context.NoV) + 1e-5);

	const float F0 = 0.04;
	const float Fc = pbrPow5(1.0 - Context.VoH);
	const float F = Fc + (1.0 - Fc) * F0;
	const PbrGGXEnergyTerms EnergyCoat = pbrGGXSpecEnergyTerms(CoatRoughness, Context.NoV, vec3(F0), EnergyConservation);

	const float CoatA2 = pbrGGXAlpha2(CoatRoughness);
	const float CoatD = pbrD_GGX(CoatA2, Context.NoH);
	const float CoatVis = pbrVis_SmithJointApprox(CoatA2, Context.NoV, NoL);
	Out.Specular = Coat * NoL * (CoatD * CoatVis * F) * EnergyCoat.W;

	float FresnelCoeff = EnergyConservation ? EnergyCoat.Preservation : (1.0 - F);
	FresnelCoeff *= FresnelCoeff;

	const PbrBxDFContext Bottom = pbrRefractClearCoatContext(Context);
	const PbrGGXEnergyTerms EnergyBottom = pbrGGXSpecEnergyTerms(Roughness, Bottom.NoV, SpecularColor, EnergyConservation);
	const vec3 Transmission = pbrSimpleClearCoatTransmittance(Bottom.NoL, Bottom.NoV, Metallic, BaseColor);

	const vec3 DefaultDiffuse = NoL * pbrDiffuseLambert(DiffuseColor) * EnergyBottom.Preservation;
	const vec3 RefractedDiffuse = FresnelCoeff * Transmission * DefaultDiffuse;
	Out.Diffuse = mix(DefaultDiffuse, RefractedDiffuse, Coat);

	const float BottomA2 = pbrGGXAlpha2(Roughness);
	const float D2 = pbrD_GGX(BottomA2, Bottom.NoH);
	// UE deliberately uses the outer NoL for the bottom Smith term (:607) so
	// ClearCoat=0 has better parity with DefaultLit.
	const float Vis2 = pbrVis_SmithJointApprox(BottomA2, Bottom.NoV, NoL);
	const vec3 FBottom = pbrF_Schlick(SpecularColor, Bottom.VoH);
	const vec3 FDefault = pbrF_Schlick(SpecularColor, Context.VoH);
	const vec3 CommonSpecular = vec3(NoL * D2 * Vis2);
	Out.Specular += CommonSpecular * mix(FDefault, FresnelCoeff * Transmission * FBottom, Coat);
	return Out;
}

PbrLighting pbrClearCoatBxDF(vec3 N, vec3 V, vec3 L, vec3 BaseColor, float Metallic,
	float Specular, float Roughness, float ClearCoat, float ClearCoatRoughness)
{
	return pbrClearCoatBxDF(N, V, L, BaseColor, Metallic, Specular, Roughness, ClearCoat, ClearCoatRoughness, true);
}

// ---------------------------------------------------------------------------
// AO and reflection helpers.
// ---------------------------------------------------------------------------

// DeferredShadingCommon.ush:1217-1224 [Jimenez et al. 2016].
vec3 pbrAOMultiBounce(vec3 BaseColor, float AO)
{
	const vec3 A = 2.0404 * BaseColor - 0.3324;
	const vec3 B = -4.7951 * BaseColor + 0.6417;
	const vec3 C = 2.7552 * BaseColor + 0.6903;
	const float SafeAO = clamp(AO, 0.0, 1.0);
	return max(vec3(SafeAO), ((SafeAO * A + B) * SafeAO + C) * SafeAO);
}

// ReflectionEnvironmentShared.ush:131-134. RoughnessSq is Roughness^2.
float pbrGetSpecularOcclusion(float NoV, float RoughnessSq, float AO)
{
	const float Base = max(NoV + AO, 0.0);
	const float Exponent = max(RoughnessSq, 0.0);
	const float Power = Exponent > 0.0 ? pow(Base, Exponent) : 1.0;
	return pbrSaturate(Power - 1.0 + AO);
}

// ReflectionEnvironmentShared.ush:125-129.
vec3 pbrGetOffSpecularPeakReflectionDir(vec3 Normal, vec3 ReflectionVector, float Roughness)
{
	const float A = clamp(Roughness, 0.0, 1.0) * clamp(Roughness, 0.0, 1.0);
	return mix(Normal, ReflectionVector, (1.0 - A) * (sqrt(max(1.0 - A, 0.0)) + A));
}

// ---------------------------------------------------------------------------
// Explicit finite / non-negative colour cleanup. GLSL min/max is not a
// portable NaN filter (distillation 5.16), so the checks are explicit.
// ---------------------------------------------------------------------------
float pbrSanitizeScalar(float Value)
{
	if (isnan(Value) || isinf(Value)) return 0.0;
	return max(Value, 0.0);
}

vec3 pbrSanitizeColor(vec3 Color)
{
	return vec3(pbrSanitizeScalar(Color.r), pbrSanitizeScalar(Color.g), pbrSanitizeScalar(Color.b));
}
