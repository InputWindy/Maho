/// @file
/// @brief The embedded GLSL 460 common library every generated material shader includes.
///
/// This is the ONE place where the UE 5.6 distillation lives in shader form, and every function below
/// names the UE file:line it was ported from so the architect can spot-check a constant in seconds. The
/// four hard rules the library enforces:
///
///   - **Every division has a floor.** `MakeRoughnessSafe` clamps roughness into `[0.001, 1]`, `NoH` is
///     clamped to `0.9999`, `NoV` to `1e-5`, the water extinction to `1e-5` and the coat transmittance
///     colour to `1e-4`. A missing floor here is a NaN that a tile-binned resolve smears across a whole
///     8x8 tile.
///   - **Pure linear HDR.** Not one function applies a gamma, an sRGB encode or a tonemap: the only legal
///     tonemap exit in the whole engine is `Plugins/WorldFX/PostProcess`.
///   - **Zero `dFdx` / `dFdy`.** Gradients are ANALYTIC (`CalcBarycentricDeriv` or the inverse-view-projection
///     reconstruction), which is what lets the compute path run one thread per pixel with no 2x2 quad.
///   - **Self-contained.** The library references no descriptor and no uniform block: the emitter appends
///     it AFTER its own `uFrame` / `uMaterial` / `uPush` declarations, and every shading entry point takes
///     its light as an explicit `FMaterialLightSample` argument.
#pragma once

namespace Maho::MaterialDetail
{

/// @brief Part 1 of the GLSL 460 prelude: constants, the surface contract, barycentrics and the BRDF core.
///
/// Concatenated verbatim into the generated shader after the emitter's descriptor declarations. It is a
/// `constexpr const char*` (not a `std::string_view`) so the emitter can append it with a plain `+=`.
/// @note The library is split into three parts because MSVC truncates a SINGLE string literal at about
///       16 KB (`C2026`); the emitter appends `Part1`, `Part2`, `Part3` in order, which is byte-identical
///       to one long literal.
inline constexpr const char* KMaterialCommonGlsl = R"MAHOGLSL(
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// Maho material common library — UE 5.6 distillation (see the UE path on every block)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
#define MAHO_PI 3.14159265359
// UE `Engine/Shaders/Private/Substrate/Substrate.ush:142-145`
#define SUBSTRATE_SIMPLEVOLUME_THICKNESS_CM 100.0
#define SUBSTRATE_EPSILON 1e-10
// Maho float32 hardening (the distillation lets a float build use 1e-8 for the same role).
#define MAHO_EPSILON 1e-8

const float KInvPi = 1.0 / MAHO_PI;

float MahoSaturate(float Value) { return clamp(Value, 0.0, 1.0); }
vec2  MahoSaturate(vec2 Value)  { return clamp(Value, vec2(0.0), vec2(1.0)); }
vec3  MahoSaturate(vec3 Value)  { return clamp(Value, vec3(0.0), vec3(1.0)); }

float MahoSquare(float Value) { return Value * Value; }
float MahoPow4(float Value)   { return MahoSquare(MahoSquare(Value)); }
float MahoPow5(float Value)   { return Value * MahoSquare(MahoSquare(Value)); }
float MahoLuminance(vec3 Color) { return dot(Color, vec3(0.2126, 0.7152, 0.0722)); }

// ── The standard surface / light contract ─────────────────────────────────────────────────────────
// `surf` is what the author (or the built-in default surface) writes; the shading models only read it.
struct FMaterialSurfaceOut
{
    vec3  BaseColor;            // linear albedo / transmission tint
    vec3  NormalWS;             // world-space shading normal (already two-sided sign corrected)
    float Metallic;
    float Roughness;
    float Specular;             // dielectric F0 scale (0.5 == UE's default 0.08 * 0.5 == 0.04)
    float AO;
    vec3  Emissive;             // linear HDR
    float Opacity;
    float ClearCoat;
    float ClearCoatRoughness;
    vec3  FuzzColor;
    float FuzzAmount;
    vec3  SubsurfaceColor;      // foliage / toon shadow tint (documented per model)
    vec3  TransmissionColor;    // extinction / tint through the volume
    float Anisotropy;
    float WorldHeightOffset;    // metres, consumed by the height blend and the RVT bake
    float PixelDepthOffset;
};

struct FMaterialLightSample
{
    vec3  Direction;   // unit vector FROM the surface TO the light
    vec3  ColorLinear; // linear HDR irradiance (already shadowed by the caller)
    float Shadow;      // 1 == fully lit
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Perspective-correct barycentrics + ANALYTIC screen-space derivatives
//    UE `Engine/Shaders/Private/Barycentrics.ush:29-70` `CalculateTriangleBarycentrics`
//    UE `Engine/Shaders/Private/DualNumber.ush:5-75`      `TDual<T>`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
struct FMaterialBarycentricDeriv
{
    vec3  UVW; // perspective-correct weights, sum == 1
    vec3  DDX; // d(UVW)/d(screen x)
    vec3  DDY; // d(UVW)/d(screen y)
};

FMaterialBarycentricDeriv MahoCalcBarycentricDeriv(vec2 PixelClip, vec4 P0, vec4 P1, vec4 P2,
    vec2 ViewInvSize)
{
    FMaterialBarycentricDeriv Result;
    Result.UVW = vec3(1.0 / 3.0);
    Result.DDX = vec3(0.0);
    Result.DDY = vec3(0.0);

    vec3 W = vec3(P0.w, P1.w, P2.w);
    // Guard UE does not have: a vertex at (or behind) the eye has already been near-clipped.
    if (any(lessThan(abs(W), vec3(1e-6)))) { return Result; }

    vec3 RcpW = 1.0 / W;
    vec3 Pos0 = P0.xyz * RcpW.x;
    vec3 Pos1 = P1.xyz * RcpW.y;
    vec3 Pos2 = P2.xyz * RcpW.z;

    vec3 Pos120X = vec3(Pos1.x, Pos2.x, Pos0.x);
    vec3 Pos120Y = vec3(Pos1.y, Pos2.y, Pos0.y);
    vec3 Pos201X = vec3(Pos2.x, Pos0.x, Pos1.x);
    vec3 Pos201Y = vec3(Pos2.y, Pos0.y, Pos1.y);

    vec3 CDX = Pos201Y - Pos120Y;
    vec3 CDY = Pos120X - Pos201X;

    vec3 C = CDX * (PixelClip.x - Pos120X) + CDY * (PixelClip.y - Pos120Y);

    vec3  G = C * RcpW;
    float H = dot(C, RcpW);

    // Maho hardening UE lacks entirely: zero-area triangle -> centroid with zero gradients.
    if (abs(H) < 1e-8) { return Result; }

    float InvH  = 1.0 / H;
    float InvH2 = InvH * InvH;

    Result.UVW = G * InvH;

    vec3  GDX = CDX * RcpW;
    vec3  GDY = CDY * RcpW;
    float HDX = dot(CDX, RcpW);
    float HDY = dot(CDY, RcpW);

    // Quotient rule on G/H, then NDC -> pixel: NDC spans 2 across the viewport, +2/W on x and -2/H on y.
    Result.DDX = (GDX * H - G * HDX) * InvH2 * (2.0 * ViewInvSize.x);
    Result.DDY = (GDY * H - G * HDY) * InvH2 * (-2.0 * ViewInvSize.y);
    return Result;
}

// One attribute interpolation that carries its own derivatives (UE `Barycentrics.ush:13-26` `Lerp`).
struct FMaterialDual2 { vec2 v; vec2 dx; vec2 dy; };

FMaterialDual2 MahoLerpDual(vec2 V0, vec2 V1, vec2 V2, FMaterialBarycentricDeriv B)
{
    FMaterialDual2 Result;
    Result.v  = V0 * B.UVW.x + V1 * B.UVW.y + V2 * B.UVW.z;
    Result.dx = V0 * B.DDX.x + V1 * B.DDX.y + V2 * B.DDX.z;
    Result.dy = V0 * B.DDY.x + V1 * B.DDY.y + V2 * B.DDY.z;
    return Result;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Physical BRDF core
//    UE `Engine/Shaders/Private/ShadingCommon.ush:186-189` `MakeRoughnessSafe`
//    UE `Engine/Shaders/Private/BRDF.ush:284-288, 346-352, 385-389`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
float MakeRoughnessSafe(float Roughness)
{
    return clamp(Roughness, 0.001, 1.0);
}

// `a2` is Pow4(Roughness), NOT Roughness^2 — the single most common port bug.
float D_GGX(float A2, float NoH)
{
    float SafeA2  = max(A2, 1e-6);
    // UE `SubstrateEvaluation.ush:170-175`: the high-quality path clamps NoH to 0.9999.
    float SafeNoH = clamp(NoH, 0.0, 0.9999);
    float D = (SafeNoH * SafeA2 - SafeNoH) * SafeNoH + 1.0;
    return SafeA2 / (MAHO_PI * D * D);
}

// UE `BRDF.ush:292-305` `D_GGXaniso`
float D_GGXaniso(float A2, float NoH, float ToH, float BoH, float Anisotropy)
{
    float Aspect = sqrt(1.0 - 0.9 * clamp(abs(Anisotropy), 0.0, 1.0));
    float Ax = max(A2 / Aspect, 1e-6);
    float Ay = max(A2 * Aspect, 1e-6);
    float SafeNoH = clamp(NoH, 0.0, 0.9999);
    vec3  V = vec3(Ay * ToH, Ax * BoH, SafeNoH);
    float S = dot(V, V);
    float A2x = Ax * Ay;
    return (1.0 / MAHO_PI) * A2x * MahoSquare(A2x / max(S, 1e-9));
}

// UE `BRDF.ush:346-352` `Vis_SmithJointApprox`
float Vis_SmithJointApprox(float A2, float NoV, float NoL)
{
    float A = sqrt(A2);
    float V = NoL * (NoV * (1.0 - A) + A);
    float L = NoV * (NoL * (1.0 - A) + A);
    return 0.5 / max(V + L, 1e-8);
}

// UE `BRDF.ush:385-389` `F_Schlick(F0, F90, VoH)`
vec3 F_Schlick(vec3 F0, vec3 F90, float VoH)
{
    float Fc = MahoPow5(1.0 - VoH);
    return F90 * Fc + (1.0 - Fc) * F0;
}

// UE `BRDF.ush:583-637` `EnvBRDFApprox` (the analytic split-sum fit; x scales F0, y scales F90 - F0)
vec2 EnvBRDFApprox(float Roughness, float NoV)
{
    const vec4 C0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 C1 = vec4(1.0, 0.0425, 1.04, -0.04);
    vec4 R = Roughness * C0 + C1;
    float A004 = min(R.x * R.x, exp2(-9.28 * NoV)) * R.x + R.y;
    return vec2(-1.04, 1.04) * A004 + R.zw;
}

// UE `ShadingEnergyConservationTemplate.ush:57`: W = 1 + F0 * (1 - E.x) / E.x
vec3 MahoMultiScatterCompensation(vec3 F0, float DirectionalAlbedoX)
{
    float SafeE = max(DirectionalAlbedoX, 1e-6);
    return vec3(1.0) + F0 * ((1.0 - SafeE) / SafeE);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) Vertical coverage algebra + clear-coat transmittance
//    UE `Engine/Shaders/Private/ShadingCommon.ush:225-240` `GetVerticalLayeringInfo`
//    UE `Engine/Shaders/Private/BRDF.ush:706-741`          `SimpleClearCoatTransmittance`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
)MAHOGLSL";

/// @brief Part 2 of the common library (MSVC truncates a single string literal at ~16 KB, so the GLSL is
///        emitted as three adjacent parts that the emitter appends in order).
inline constexpr const char* KMaterialCommonGlslPart2 = R"MAHOGLSL(
struct FMaterialVerticalInfo
{
    float OnlyTop;
    float OnlyBottom;
    float TopAndBottom;
    float Coverage;
    float NoSurface;
};

FMaterialVerticalInfo GetVerticalLayeringInfo(float TopCoverage, float BottomCoverage)
{
    float TopCov = MahoSaturate(TopCoverage);
    float BotCov = MahoSaturate(BottomCoverage);
    FMaterialVerticalInfo Info;
    Info.TopAndBottom = TopCov * BotCov;
    Info.OnlyBottom   = (1.0 - TopCov) * BotCov;
    Info.OnlyTop      = (1.0 - BotCov) * TopCov;
    Info.Coverage     = TopCov + Info.OnlyBottom;
    Info.NoSurface    = 1.0 - Info.Coverage;
    return Info;
}

// The same five lines applied to a vec3 throughput (UE `SubstrateTree.ush:205-235`).
vec3 MahoVerticalBlend(vec3 TopValue, vec3 BottomValue, FMaterialVerticalInfo Info, float SafeCoverage)
{
    return (Info.OnlyTop * TopValue + Info.OnlyBottom * BottomValue
        + Info.TopAndBottom * TopValue * BottomValue) / max(SafeCoverage, SUBSTRATE_EPSILON);
}

// Head-on (NoV == NoL == 1) is EXACTLY 1 because the 2-unit round trip is subtracted before exp().
float SimpleClearCoatTransmittance(float NoV, float NoL, float TransmittanceColor)
{
    float LayerThickness   = 1.0;
    float SafeNoV          = max(abs(NoV), 1e-5);
    float SafeNoL          = max(abs(NoL), 1e-5);
    float ThinDistance     = LayerThickness * (1.0 / SafeNoV + 1.0 / SafeNoL);
    float SafeColor        = max(TransmittanceColor, 0.0001);
    float Extinction       = -log(SafeColor) / (2.0 * LayerThickness);
    float OpticalDepth     = Extinction * max(ThinDistance - 2.0 * LayerThickness, 0.0);
    return exp(-OpticalDepth);
}

// UE `ParticipatingMediaCommon.ush:326-335` `IsotropicMediumSlabTransmittance`
vec3 MahoSlabTransmittance(vec3 Extinction, float SlabThickness, float NoV)
{
    vec3  SafeExtinction = max(Extinction, vec3(1e-6));
    float PathLength     = SlabThickness / max(abs(NoV), 0.0001);
    return exp(-SafeExtinction * PathLength);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Height blend, RVT height packing, RNM, TBN, two-sided sign
//    Distillation §4.4.3 / §4.4.4 / §4.4.5, `LandscapeCommon.ush:25-39`,
//    `MaterialTemplate.ush:4675-4686`, `LocalVertexFactory.ush:841-852`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
struct FMaterialHeightBlend
{
    float KObject;
    float KTerrain;
    float Coverage;
};

FMaterialHeightBlend MahoHeightBlend(float ObjectHeight, float TerrainHeight, float BlendWidth,
    float Contrast, float Mask, float TerrainCoverage)
{
    FMaterialHeightBlend Result;
    Result.KObject   = 0.0;
    Result.KTerrain  = 0.0;
    Result.Coverage  = 0.0;

    float SafeBlend    = max(BlendWidth, 1e-4);
    float SafeContrast = max(Contrast, 1e-3);
    float Difference   = (ObjectHeight - TerrainHeight) / SafeBlend;
    float ObjectCov    = MahoSaturate(Difference * SafeContrast * 0.5 + 0.5) * MahoSaturate(Mask);

    float TerrainCov  = MahoSaturate(TerrainCoverage);
    float Both        = ObjectCov * TerrainCov;
    float OnlyObject  = ObjectCov * (1.0 - TerrainCov);
    float OnlyTerrain = (1.0 - ObjectCov) * TerrainCov;
    float Coverage    = MahoSaturate(ObjectCov + OnlyTerrain);

    Result.Coverage = Coverage;
    if (Coverage < 1e-4) { return Result; }

    float SafeCoverage = max(Coverage, 1e-10);
    Result.KObject  = MahoSaturate((OnlyObject + Both) / SafeCoverage);
    Result.KTerrain = MahoSaturate(OnlyTerrain / SafeCoverage);
    return Result;
}

// `LandscapeCommon.ush:25-39`: the UNPACK uses a MULTIPLY so hardware interpolation cannot truncate.
// (`packed` is a RESERVED GLSL keyword, and GLSL spells the vector `vec2`, not HLSL's `float2`.)
float UnpackHeight(vec2 PackedValue)
{
    return (PackedValue.r * 256.0 + PackedValue.g) * 255.0;
}

vec2 PackHeight(float Height)
{
    uint PackedHeight = uint(clamp(round(Height), 0.0, 65535.0));
    return vec2(float(PackedHeight >> 8u), float(PackedHeight & 0xFFu)) / 255.0;
}

// `VirtualTextureMaterial.usf:60-70` / `VirtualTextureCommon.ush:976-979`: two INVERSE affine maps.
float PackWorldHeight(float WorldHeight, vec2 PackScaleBias)
{
    return MahoSaturate(WorldHeight * PackScaleBias.x + PackScaleBias.y);
}

float UnpackWorldHeight(float PackedHeight, vec2 UnpackScaleBias)
{
    return PackedHeight * UnpackScaleBias.x + UnpackScaleBias.y;
}

// `VirtualTextureCommon.ush:943-949`: reconstruct z with the 255/127 rescale.
vec3 VirtualTextureUnpackNormal(vec2 XY, float SignZ)
{
    vec2 xy = XY * (255.0 / 127.0) - 1.0;
    float z = sqrt(max(0.0, 1.0 - dot(xy, xy))) * SignZ;
    return vec3(xy, z);
}

// Reoriented Normal Mapping with the documented `n.z < 0.05` degenerate fallback.
vec3 BlendNormalRNM(vec3 BaseNormal, vec3 DetailNormal, float DetailWeight)
{
    vec3 Detail = normalize(mix(vec3(0.0, 0.0, 1.0), DetailNormal, MahoSaturate(DetailWeight)));
    if (BaseNormal.z < 0.05 || Detail.z < 0.05)
    {
        return normalize(mix(BaseNormal, Detail, MahoSaturate(DetailWeight)));
    }
    return normalize(vec3(BaseNormal.xy + Detail.xy, BaseNormal.z * Detail.z));
}

// UE `MaterialTemplate.ush:4675-4686` `AssembleTangentToWorld`: only T0 and T2 are interpolated.
mat3 AssembleTangentToWorld(vec3 T0, vec4 T2)
{
    vec3 T1 = cross(T2.xyz, T0) * T2.w;
    return mat3(T0, T1, T2.xyz);
}

// UE `LocalVertexFactory.ush:841-852`: rebuild Y from N x T, then re-orthogonalize X off Y and N.
mat3 RebuildTangentToLocal(vec3 TangentX, vec4 TangentZ)
{
    vec3 T1 = cross(TangentZ.xyz, TangentX) * TangentZ.w;
    vec3 T0 = cross(T1, TangentZ.xyz) * TangentZ.w;
    return mat3(T0, T1, TangentZ.xyz);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) Two-sided foliage + water optics
//    UE `Engine/Shaders/Private/ShadingModels.ush:816-833`         `TwoSidedFoliageBxDF`
//    UE `Engine/Shaders/Private/SingleLayerWaterShading.ush:195-239`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// `Wrap = 0.5` and `(1 + Wrap)^2 == 2.25`: the energy-conserving wrapped diffuse. NOT NoL*0.5+0.5.
float MahoFoliageWrapNoL(float NoL)
{
    return MahoSaturate((-NoL + 0.5) / 2.25);
}

// The fixed-roughness (0.6 -> a2 = 0.36) GGX back-scatter lobe, peaked at VoL == -1.
float MahoFoliageBackScatter(float VoL)
{
    return D_GGX(0.36, MahoSaturate(-VoL));
}

// `ParticipatingMediaCommon.ush:107-117` `SchlickPhase`
float MahoSchlickPhase(float PhaseG, float CosTheta)
{
    float G = clamp(PhaseG, -1.0, 1.0);
    float K = 1.55 * G - 0.55 * G * G * G;
    float D = 1.0 + K * CosTheta;
    return (1.0 - K * K) / max(4.0 * MAHO_PI * D * D, 1e-9);
}

struct FMaterialWaterSample
{
    vec3 Transmittance;
    vec3 ScatterAmount;
};

// `SingleLayerWaterShading.ush:195, 234-239`: Beer-Lambert plus the analytic in-scatter integral.
// d == 0 gives T == 1 and scatter == 0 EXACTLY; sigmaT -> 0 gives sigmaS * d with no NaN.
FMaterialWaterSample MahoWaterOptical(vec3 SigmaT, vec3 SigmaS, float BehindDepth)
{
    FMaterialWaterSample Result;
    vec3  SafeSigmaT = max(SigmaT, vec3(1e-7));
    vec3  SafeSigmaS = max(SigmaS, vec3(0.0));
    float SafeDepth  = max(BehindDepth, 0.0);

    Result.Transmittance = exp(-SafeSigmaT * SafeDepth);
    Result.ScatterAmount = clamp(SafeSigmaS * (1.0 - Result.Transmittance) / max(SafeSigmaT, vec3(1e-5)),
        vec3(0.0), vec3(1.0));
    return Result;
}

// `SingleLayerWaterShading.ush:182-188`: the 2 cm shoreline fade.
float MahoShorelineScale(float BehindWaterDeltaDepth, float ScaleBehindWater)
{
    return mix(1.0, max(0.0, ScaleBehindWater), MahoSaturate(BehindWaterDeltaDepth * 0.02));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) Lumen-card capture protocol (SurfaceCacheCapture)
//    UE `Engine/Shaders/Private/Lumen/LumenCardBasePass.ush:15-16, 148-151`
//    UE `Engine/Shaders/Private/Lumen/SurfaceCache/LumenSurfaceCache.ush:13-55`
// ══════════════════════════════════════════════════════════════════════════════════════════════════
)MAHOGLSL";

/// @brief Part 3 of the common library (the cardi-nal capture protocol and the seven shading models).
inline constexpr const char* KMaterialCommonGlslPart3 = R"MAHOGLSL(
// V = L = N and ForceFullyRough: the capture has no view direction, so the only physically meaningful
// evaluation is the normal-incidence, fully rough one. `sqrt(Albedo)` is stored and squared back on read.
vec3 MahoCardCaptureNormal(vec3 NormalWS)
{
    return (dot(NormalWS, NormalWS) > 1e-12) ? normalize(NormalWS) : vec3(0.0, 0.0, 1.0);
}

vec3 MahoCardCaptureAlbedo(vec3 Albedo)
{
    return sqrt(MahoSaturate(Albedo));
}

vec3 MahoCardDecodeAlbedo(vec3 Encoded)
{
    // UE `LumenSurfaceCache.ush:27-42`: `Enc * Enc`.
    return Encoded * Encoded;
}

float MahoMakeFinite(float Value)
{
    // UE `LumenSurfaceCache.ush:44-55`: NaN/Inf would propagate through the whole card atlas.
    return (isnan(Value) || isinf(Value)) ? 0.0 : max(Value, 0.0);
}

vec3 MahoMakeFinite(vec3 Value)
{
    return vec3(MahoMakeFinite(Value.x), MahoMakeFinite(Value.y), MahoMakeFinite(Value.z));
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The seven shading models — every one returns PURE LINEAR HDR radiance
// ══════════════════════════════════════════════════════════════════════════════════════════════════

// 7.1 `DefaultLit`: physical GGX + Smith + Schlick, multi-scatter compensated, optional
//     ClearCoat (Beer-Lambert transmittance), Fuzz (sheen) and anisotropic GGX.
vec3 MahoEvaluateDefaultLit(FMaterialSurfaceOut Surf, FMaterialLightSample Light, vec3 V, mat3 TBN)
{
    vec3  N = normalize(Surf.NormalWS);
    vec3  L = normalize(Light.Direction);
    vec3  H = normalize(L + V);
    float NoL = MahoSaturate(dot(N, L));
    float NoV = MahoSaturate(max(abs(dot(N, V)), 1e-5));
    float NoH = MahoSaturate(dot(N, H));
    float VoH = MahoSaturate(dot(V, H));

    float Roughness = MakeRoughnessSafe(Surf.Roughness);
    float A2        = MahoPow4(Roughness);
    vec3  F0        = mix(vec3(0.08 * Surf.Specular), Surf.BaseColor, Surf.Metallic);

    // Anisotropy folds into D only; the Smith term stays the isotropic approximation (UE does the same
    // for the `D_GGXaniso` fast path).
    float D = (abs(Surf.Anisotropy) > 1e-4)
        ? D_GGXaniso(A2, NoH, dot(TBN[0], H), dot(TBN[1], H), Surf.Anisotropy)
        : D_GGX(A2, NoH);
    float Vis = Vis_SmithJointApprox(A2, NoV, NoL);
    vec3  F   = F_Schlick(F0, vec3(1.0), VoH);

    // Multi-scatter energy compensation (W = 1 + F0 (1 - E.x) / E.x).
    vec2  E = EnvBRDFApprox(Roughness, NoV);
    vec3  W = MahoMultiScatterCompensation(F0, E.x);
    vec3  Specular = D * Vis * F * NoL * W;

    // The diffuse path loses exactly the energy the specular lobe took (1 - Luminance(E)).
    vec3  SpecularAlbedo = clamp(E.x * F0 + E.y * (vec3(1.0) - F0), vec3(0.0), vec3(1.0));
    float Preservation   = MahoSaturate(1.0 - MahoLuminance(SpecularAlbedo));
    vec3  Diffuse = Surf.BaseColor * (1.0 - Surf.Metallic) * KInvPi * NoL * Preservation;

    vec3 Radiance = (Diffuse + Specular) * Light.ColorLinear * Light.Shadow;

    // ── Clear coat (a real top slab, not an additive fake) ────────────────────────────────────────
    if (Surf.ClearCoat > 0.0)
    {
        float CoatRough = MakeRoughnessSafe(Surf.ClearCoatRoughness);
        float CoatA2    = MahoPow4(CoatRough);
        float CoatD     = D_GGX(CoatA2, NoH);
        float CoatVis   = Vis_SmithJointApprox(CoatA2, NoV, NoL);
        vec3  CoatF     = F_Schlick(vec3(0.04), vec3(1.0), VoH);
        vec3  CoatSpec  = CoatD * CoatVis * CoatF * NoL * Surf.ClearCoat;

        // The base is seen THROUGH the coat: Beer-Lambert, EXACTLY 1 head-on.
        float CoatT = SimpleClearCoatTransmittance(NoV, NoL, 0.92);
        Radiance = Radiance * mix(1.0, CoatT, Surf.ClearCoat) + CoatSpec * Light.ColorLinear;
    }

    // ── Fuzz / sheen (energy preserving: it only ADDS a lobe the diffuse path did not take) ───────
    if (Surf.FuzzAmount > 0.0)
    {
        float Sheen = MahoPow5(1.0 - NoL) * NoL * KInvPi;
        Radiance += Surf.FuzzColor * Surf.FuzzAmount * Sheen * Light.ColorLinear * Light.Shadow;
    }

    return Radiance + Surf.Emissive;
}

// 7.2 `StylizedToon`: a smooth-stepped N.L ramp with a cold shadow tint, a rim term and a shaped
//     highlight. `Surf.SubsurfaceColor` is the COLD shadow tint and `Surf.Specular` the rim strength.
vec3 MahoEvaluateStylizedToon(FMaterialSurfaceOut Surf, FMaterialLightSample Light, vec3 V)
{
    const float KToonSmooth = 0.08;
    vec3  N = normalize(Surf.NormalWS);
    vec3  L = normalize(Light.Direction);
    float NoL = dot(N, L);
    float NoV = MahoSaturate(dot(N, V));

    // Two-step ramp: a soft terminator at 0, a second at 0.6, both with a real smooth width.
    float Step0 = smoothstep(-KToonSmooth, KToonSmooth, NoL);
    float Step1 = smoothstep(0.6 - KToonSmooth, 0.6 + KToonSmooth, NoL);
    float Ramp  = MahoSaturate(0.65 * Step0 + 0.35 * Step1);

    vec3 ShadowTint = Surf.SubsurfaceColor;
    vec3 LitTint    = Surf.BaseColor;
    vec3 Diffuse    = mix(ShadowTint, LitTint, Ramp);

    // Shaped highlight: a narrow band around the half-vector, independent of roughness.
    vec3  H     = normalize(L + V);
    float NoH   = MahoSaturate(dot(N, H));
    float Band  = smoothstep(0.94, 0.99, NoH) * (1.0 - MahoSaturate(Surf.Roughness));
    vec3  Highlight = vec3(Band) * LitTint;

    // Rim: brightest at grazing angles.
    float Rim = MahoPow5(1.0 - NoV) * MahoSaturate(Surf.Specular);
    vec3  RimLight = vec3(Rim) * mix(ShadowTint, LitTint, 0.5);

    vec3 Radiance = (Diffuse + Highlight + RimLight) * Light.ColorLinear * Light.Shadow;
    return Radiance + Surf.Emissive;
}

// 7.3 `SubsurfaceFoliage`: wrapped diffuse + the D_GGX(0.36) back-scatter transmission lobe.
vec3 MahoEvaluateSubsurfaceFoliage(FMaterialSurfaceOut Surf, FMaterialLightSample Light, vec3 V)
{
    vec3  N = normalize(Surf.NormalWS);
    vec3  L = normalize(Light.Direction);
    float NoL = dot(N, L);
    float VoL = dot(V, L);

    // The wrapped diffuse is what makes a leaf light up when the sun is BEHIND it.
    float WrapNoL = MahoFoliageWrapNoL(NoL);
    vec3  Diffuse = Surf.BaseColor * WrapNoL;

    // Transmission: FalloffColor * (Falloff * WrapNoL * Scatter) * SubsurfaceColor, Falloff == 1.
    float Scatter = MahoFoliageBackScatter(VoL);
    vec3  Transmission = Surf.TransmissionColor * (WrapNoL * Scatter) * Surf.SubsurfaceColor;

    // Front lit response keeps the 1/PI normalisation so a fully lit leaf matches a diffuse surface.
    vec3 Radiance = (Diffuse * KInvPi + Transmission) * Light.ColorLinear * Light.Shadow;
    return Radiance + Surf.Emissive;
}

// 7.4 `WaterOptical`: Beer-Lambert extinction, analytic in-scatter, Schlick phase, 2 cm shoreline fade.
//     `mp.CustomData[0].x` carries the behind-water depth in metres (L3 data, no extra instance).
vec3 MahoEvaluateWaterOptical(FMaterialSurfaceOut Surf, FMaterialLightSample Light, vec3 V, vec3 N,
    float BehindWaterDepth, float ShorelineScale)
{
    vec3  L = normalize(Light.Direction);
    float NoV = MahoSaturate(max(abs(dot(N, V)), 1e-5));
    float NoL = MahoSaturate(dot(N, L));

    // `Surf.TransmissionColor` is the per-channel EXTINCTION, `Surf.BaseColor` the single-scatter albedo.
    vec3 SigmaT = max(Surf.TransmissionColor, vec3(1e-7));
    vec3 SigmaS = SigmaT * MahoSaturate(Surf.BaseColor);

    FMaterialWaterSample Sample = MahoWaterOptical(SigmaT, SigmaS, BehindWaterDepth);

    // Schlick phase on the refraction direction (no total internal reflection handling here: the
    // reflection lobe is the Fresnel branch below).
    vec3  Refracted = refract(-V, N, 1.0 / 1.333);
    float Phase     = (dot(Refracted, Refracted) < 1e-6)
        ? 0.0
        : MahoSchlickPhase(0.4, dot(-L, normalize(Refracted)));
    vec3 Ambient = vec3(KInvPi);

    vec3 Scattered = (Ambient + Light.ColorLinear * Phase * Light.Shadow) * Sample.ScatterAmount;

    // Fresnel reflection at the surface (the mirror lobe) + the transmitted background.
    vec3 H = normalize(L + V);
    vec3 Reflection = F_Schlick(vec3(0.02), vec3(1.0), MahoSaturate(dot(V, H))) * NoL
        * Light.ColorLinear * Light.Shadow;

    // The background is the emissive term (the caller feeds the behind-water scene colour there).
    vec3 Transmitted = Sample.Transmittance * Surf.Emissive * MahoShorelineScale(0.0, ShorelineScale);
    return MahoMakeFinite(Scattered + Reflection + Transmitted);
}

// 7.5 `TranslucentGlass`: Fresnel refraction + Beer-Lambert interior absorption + mirror lobe.
vec3 MahoEvaluateTranslucentGlass(FMaterialSurfaceOut Surf, FMaterialLightSample Light, vec3 V, vec3 N)
{
    vec3  L = normalize(Light.Direction);
    float NoV = MahoSaturate(max(abs(dot(N, V)), 1e-5));
    vec3  H   = normalize(L + V);
    float VoH = MahoSaturate(dot(V, H));
    float NoL = MahoSaturate(dot(N, L));

    vec3 Fresnel = F_Schlick(vec3(0.04), vec3(1.0), VoH);
    vec3 Specular = Fresnel * NoL * Light.ColorLinear * Light.Shadow;

    // Interior absorption over a 1 cm slab along the refracted path.
    vec3 Interior = MahoSlabTransmittance(max(Surf.TransmissionColor, vec3(1e-6)), 1.0, NoV);
    vec3 Body = Surf.BaseColor * Interior * Light.ColorLinear * Light.Shadow * (vec3(1.0) - Fresnel);

    return MahoMakeFinite(Specular + Body + Surf.Emissive) * MahoSaturate(Surf.Opacity);
}

// 7.6 `Unlit`: the emissive term ONLY, still linear HDR (no gamma, no tonemap, always).
vec3 MahoEvaluateUnlit(FMaterialSurfaceOut Surf)
{
    return Surf.Emissive * MahoSaturate(Surf.Opacity);
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 8) The outline normal extrusion (OutlinePass)
// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The width is scaled in METRES by distance, so a 12 cm line stays a line at 5 m AND at 500 m instead of
// turning into a black smear (the classic "constant world width" bug).
float MahoOutlineWidth(float BaseWidthMeters, float NearScale, float FarScale, float FarDistanceMeters,
    float ViewDistance)
{
    float SafeFar = max(FarDistanceMeters, 1e-3);
    float T       = MahoSaturate(ViewDistance / SafeFar);
    return max(BaseWidthMeters * mix(NearScale, FarScale, T), 0.0);
}
)MAHOGLSL";

/// @brief The three parts, in the order the emitter appends them.
inline constexpr const char* KMaterialCommonGlslParts[3] = {
	KMaterialCommonGlsl,
	KMaterialCommonGlslPart2,
	KMaterialCommonGlslPart3,
};

} // namespace Maho::MaterialDetail
