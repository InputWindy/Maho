/// @file
/// @brief Every GLSL source of the Jimao render pipeline, as string literals.
///
/// Why literals: `JimaoRender.dll` links NO shader compiler. It hands these strings to
/// `IRenderService::CompileGlslStageToSpirv` (the renderer's shaderc), so this target's PE import table
/// can never gain a compiler DLL. Every stage is assembled as `<version> + prelude(s) + body` by
/// `FJimaoRenderModule`, so a binding block is written exactly once and a shader only includes the
/// blocks whose Set 0 bindings its pipeline actually declares (a sampler declared for a binding the
/// pipeline layout does not own would be a pipeline-creation validation error).
///
/// Porting notes (the Jimao reference is one HTML file; the numbers are its line ranges):
///   - Sky:     4206-4294 (`n2`/`fbm3`/`fbm5`, `skyToSun`, `horizonColor`, the cloud deck, sun disk).
///   - PCSS:    4296-4349 (16-tap Vogel disk, receiver-plane bias, blocker search, penumbra in metres).
///   - Post:    4360-4743 (ACES + AgX matrices, Karis bloom, SSAO, volumetric beams, FXAA).
///   - Wet PBR: 5318-5453 (albedo / roughness wet ramps, side streaks, beads).
///   - Ground:  5475-5653 (bicubic mask, 6 m slab joints, chipped markings, `gRipple` drops).
///   - Sea:     5662-5728 (sum-of-sines swell table, shoreline foam SDF, cat's-paw gusts).
///   - VFX:     5826-6060 (soft particles, parallax holosight, cross-star muzzle flash).
#pragma once

namespace Maho::JimaoRender
{

// ==============================================================================================
// Shared preludes
// ==============================================================================================

/// @brief `#version 450` - every stage starts with exactly this line.
inline constexpr const char* KGlslVersion = "#version 450\n";

/// @brief Set 0 `binding = 0`: the frame block. Field order/type MUST match `FSceneUniform`.
inline constexpr const char* KSceneBlockGlsl = R"GLSL(
layout(set = 0, binding = 0) uniform SceneBlock
{
    mat4 ViewProj;
    mat4 View;
    mat4 ShadowMatrix;
    vec4 CameraPos;
    vec4 CameraForward;
    vec4 CameraRight;
    vec4 CameraUp;
    vec4 SunDir;
    vec4 SunColor;
    vec4 Weather;
    vec4 ScreenParams;
    vec4 ShadowParams;
    vec4 PostParams;
    vec4 MuzzlePos;
    vec4 MiscParams;
    vec4 GroundParams;
    vec4 MarkParams;
    vec4 InteriorMin[4];
    vec4 InteriorMax[4];
} uScene;
)GLSL";

/// @brief `binding = 12`: the per-slot skinning-matrix palette (one `mat4` per bone slot).
inline constexpr const char* KSkinBlockGlsl = R"GLSL(
layout(set = 0, binding = 12) readonly buffer SkinBlock
{
    mat4 SkinMatrices[];
} uSkinBlock;
)GLSL";

/// @brief `binding = 13`: the material table (std430, 64 B stride -`FMaterialGpu`).
inline constexpr const char* KMaterialBlockGlsl = R"GLSL(
struct JimaoMaterial
{
    vec4 BaseColor;
    vec4 Emissive;
    vec4 Params0;
    vec4 Params1;
};
layout(set = 0, binding = 13) readonly buffer MaterialBlock
{
    JimaoMaterial Materials[];
} uMaterialBlock;
)GLSL";

/// @brief `binding = 14`: the particle table (std430, 64 B stride -`FParticleGpu`).
inline constexpr const char* KParticleBlockGlsl = R"GLSL(
struct JimaoParticle
{
    vec4 PosSize;
    vec4 AxisRoll;
    vec4 ColorHdr;
    vec4 Params;
};
layout(set = 0, binding = 14) readonly buffer ParticleBlock
{
    JimaoParticle Particles[];
} uParticleBlock;
)GLSL";

/// @brief `binding = 15`: the expanded HUD instances (std430, 80 B stride -`FHudInstanceGpu`).
inline constexpr const char* KHudBlockGlsl = R"GLSL(
struct JimaoHud
{
    vec4 Rect;
    vec4 Color;
    vec4 Params0;
    vec4 Params1;
    vec4 Params2;
};
layout(set = 0, binding = 15) readonly buffer HudBlock
{
    JimaoHud Huds[];
} uHudBlock;
)GLSL";

/// @brief The scene-draw push block (`FScenePushConstants`, 96 B).
inline constexpr const char* KScenePushGlsl = R"GLSL(
layout(push_constant) uniform ScenePushBlock
{
    mat4 Model;
    vec4 Tint;
    uvec4 ObjectParams;
} uPush;
)GLSL";

/// @brief The batch-draw push block (`FBatchPushConstants`, 16 B).
inline constexpr const char* KBatchPushGlsl = R"GLSL(
layout(push_constant) uniform BatchPushBlock
{
    uvec4 BatchParams;
} uPush;
)GLSL";

/// @brief The post-processing push block (`FPostPushConstants`, 32 B).
inline constexpr const char* KPostPushGlsl = R"GLSL(
layout(push_constant) uniform PostPushBlock
{
    vec4 PostParams0;
    vec4 PostParams1;
} uPush;
)GLSL";

/// @brief Pure maths helpers (no sampler, no UBO): hashes, value noise, luma, saturate.
inline constexpr const char* KCommonGlsl = R"GLSL(
const float JI_PI = 3.14159265359;
const float JI_TAU = 6.28318530718;
float jiIgn(vec2 p)
{
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}
float jiHash11(float p)
{
    p = fract(p * 0.1031);
    p *= p + 33.33;
    p *= p + p;
    return fract(p);
}
float jiHash12(vec2 p)
{
    vec3 p3 = fract(vec3(p.xyx) * 0.1031);
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.x + p3.y) * p3.z);
}
vec3 jiHash33(vec3 p3)
{
    p3 = fract(p3 * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yxz + 33.33);
    return fract((p3.xxy + p3.yxx) * p3.zyx);
}
float jiLuma(vec3 c)
{
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}
float jiSaturate(float x)
{
    return clamp(x, 0.0, 1.0);
}
vec3 jiSaturate3(vec3 c)
{
    return clamp(c, vec3(0.0), vec3(1.0));
}
float jiValueNoise(vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    float a = jiHash12(i);
    float b = jiHash12(i + vec2(1.0, 0.0));
    float c = jiHash12(i + vec2(0.0, 1.0));
    float d = jiHash12(i + vec2(1.0, 1.0));
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}
float jiFbm2(vec2 p)
{
    float a = 0.5;
    float s = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        s += a * jiValueNoise(p);
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + 17.3;
        a *= 0.5;
    }
    return s / 0.9375;
}
// ---------------------------------------------------------------------------------------------
// Interior volumes: the harbour's sheds, the relay-core room and the ship holds. Inside one, the sky
// ambient is compressed and the volumetric dust is thickened (see `jiInteriorAmount`).
// ---------------------------------------------------------------------------------------------
float jiInteriorAmount(vec3 world)
{
    int count = int(uScene.MiscParams.x + 0.5);
    float best = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        if (i >= count)
        {
            break;
        }
        vec3 lo = uScene.InteriorMin[i].xyz;
        vec3 hi = uScene.InteriorMax[i].xyz;
        vec3 inside = step(lo, world) * step(world, hi);
        best = max(best, inside.x * inside.y * inside.z);
    }
    return best;
}
)GLSL";

/// @brief Equirectangular mapping shared by the sky bake and every texture-space consumer.
inline constexpr const char* KEquirectGlsl = R"GLSL(
vec2 jiDirToEquirect(vec3 d)
{
    return vec2(atan(d.z, d.x) / JI_TAU + 0.5, acos(clamp(d.y, -1.0, 1.0)) / JI_PI);
}
vec3 jiEquirectToDir(vec2 uv)
{
    float phi = (uv.x - 0.5) * JI_TAU;
    float theta = uv.y * JI_PI;
    float st = sin(theta);
    return vec3(st * cos(phi), cos(theta), st * sin(phi));
}
)GLSL";

/// @brief Jimao 4206-4294: the dawn cloud-deck sky, as a pure function of the sun palette.
///
/// The noise texture is a PARAMETER so a pipeline that owns a different binding 4 (the scene pass's
/// albedo map, for instance) can still use the same sky maths by passing its own sampler.
inline constexpr const char* KSkyGlsl = R"GLSL(
struct FJimaoSkyPalette
{
    vec3 SunDir;
    vec3 SunColor;
    vec3 Horizon;
    vec3 HorizonAway;
};

float jiSkyN2(sampler2D noiseTex, vec2 p)
{
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return texture(noiseTex, (i + f + 0.5) / 256.0).r;
}
float jiSkyFbm5(sampler2D noiseTex, vec2 p)
{
    float a = 0.5;
    float s = 0.0;
    for (int i = 0; i < 5; ++i)
    {
        s += a * jiSkyN2(noiseTex, p);
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + 17.3;
        a *= 0.5;
    }
    return s / 0.96875;
}
float jiSkyFbm3(sampler2D noiseTex, vec2 p)
{
    float a = 0.5;
    float s = 0.0;
    for (int i = 0; i < 3; ++i)
    {
        s += a * jiSkyN2(noiseTex, p);
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + 17.3;
        a *= 0.5;
    }
    return s / 0.875;
}
float jiSkyToSun(FJimaoSkyPalette pal, vec3 d)
{
    return clamp(dot(normalize(d.xz + vec2(1e-5)), normalize(pal.SunDir.xz)) * 0.5 + 0.5, 0.0, 1.0);
}
vec3 jiHorizonColor(FJimaoSkyPalette pal, vec3 d)
{
    float ts = jiSkyToSun(pal, d);
    vec3 c = mix(pal.HorizonAway, pal.HorizonAway * 1.25 + vec3(0.05, 0.03, 0.02),
        smoothstep(0.2, 0.75, ts));
    c = mix(c, pal.Horizon * vec3(1.9, 1.55, 1.2), pow(ts, 6.0));
    c = mix(c, vec3(1.0, 0.60, 0.24) * 3.4, pow(ts, 34.0));
    return c;
}
// `env == 0` draws the sun disk (the visible sky); `env == 1` is the IBL bake: no disk, fireflies
// clamped, so a mirror-like puddle reflects a usable radiance instead of a 110.0 spike.
vec3 jiSkyRadiance(sampler2D noiseTex, FJimaoSkyPalette pal, vec3 d, float timeSeconds, float flash,
    float env)
{
    float h = max(d.y, 0.0);
    float mu = dot(d, pal.SunDir);
    float s = max(mu, 0.0);
    float ts = jiSkyToSun(pal, d);

    vec3 hc = jiHorizonColor(pal, d);
    vec3 midC = mix(vec3(0.15, 0.24, 0.36), vec3(0.72, 0.50, 0.34), pow(ts, 3.0));
    vec3 clearC = mix(hc, midC, smoothstep(0.0, 0.17, h));
    clearC = mix(clearC, vec3(0.085, 0.145, 0.24), smoothstep(0.10, 0.5, h));
    clearC += pal.SunColor * vec3(1.0, 0.86, 0.68)
        * (pow(s, 8.0) * 0.14 + pow(s, 64.0) * 0.55 + pow(s, 600.0) * 2.2 + pow(s, 6000.0) * 14.0);

    vec2 cuv = d.xz / (h + 0.10) * vec2(0.62, 0.95);
    vec2 wind = vec2(-0.012, 0.004) * timeSeconds;
    vec2 q = cuv + wind;
    float warp = jiSkyFbm3(noiseTex, q * 0.45 + 7.1);
    vec2 qq = q + (warp - 0.5) * 1.3;
    float dens = jiSkyFbm5(noiseTex, qq);
    float ridg = 1.0 - abs(2.0 * jiSkyFbm3(noiseTex, qq * 3.1 + 5.0) - 1.0);
    dens = dens * 0.86 + (ridg - 0.6) * 0.16 * smoothstep(0.03, 0.25, h);
    float big = jiSkyN2(noiseTex, q * 0.19 + 3.7);
    float body = dens * 0.74 + big * 0.36;
    float cov = smoothstep(0.31, 0.50, body);
    float edge = mix(0.030, 0.285, pow(ts, 1.7));
    float rag = (jiSkyN2(noiseTex, q * 0.9 + 11.0) - 0.5) * 0.16 + (dens - 0.5) * 0.10;
    float deck = smoothstep(edge - 0.035, edge + 0.11, h + rag * (0.35 + ts));
    cov *= deck;
    float hole = smoothstep(0.972, 0.9985, mu + (dens - 0.5) * 0.012);
    cov *= 1.0 - 0.93 * hole;
    float scud = smoothstep(0.55, 0.85, jiSkyFbm3(noiseTex, q * vec2(0.55, 1.9) + 31.0)) * (1.0 - deck)
        * smoothstep(0.02, 0.10, h) * 0.55 * (1.0 - 0.8 * hole);

    vec2 sd = normalize(pal.SunDir.xz);
    float densS = jiSkyFbm5(noiseTex, qq + sd * 0.22);
    float relief = clamp((dens - densS) * 4.5 + 0.5, 0.0, 1.0);
    float thick = smoothstep(0.40, 0.72, body);
    vec3 cool = mix(vec3(0.155, 0.195, 0.255), vec3(0.030, 0.042, 0.064), thick);
    cool *= 0.55 + 0.9 * relief * relief;
    cool += vec3(0.07, 0.10, 0.15) * pow(1.0 - thick, 3.0);
    float nearSun = pow(ts, 5.0) * exp(-max(h - edge, 0.0) * 4.5) * 0.9 + pow(s, 7.0) * 0.9;
    vec3 warm = (pal.Horizon * vec3(1.30, 0.66, 0.40)) * nearSun
        * (0.05 + 2.2 * relief * relief * relief) * 1.15;
    float rim = cov * (1.0 - cov) * 4.0;
    warm += pal.SunColor * rim * pow(ts, 4.0) * (0.5 + 1.6 * pow(s, 6.0)) * (1.0 - 0.85 * hole);
    vec3 cloudC = cool + warm;

    float fl = flash * pow(max(dot(d, normalize(vec3(-0.5, 0.5, -0.7))), 0.0), 5.0);
    cloudC += vec3(0.55, 0.68, 1.0) * fl * (0.4 + 2.2 * dens * dens);
    cloudC = mix(cloudC, hc * 0.55 + cloudC * 0.45, exp(-h * 11.0));

    vec3 col = mix(clearC, cloudC, cov * 0.985);
    vec3 scudC = mix(vec3(0.10, 0.11, 0.14), pal.Horizon * 1.5, pow(ts, 3.0))
        + pal.SunColor * pow(s, 24.0) * 2.0;
    col = mix(col, scudC, scud);

    float veil = (1.0 - cov * 0.92) * (1.0 - scud * 0.7);
    float disk = smoothstep(0.999905, 0.999955, mu);
    col += vec3(1.0, 0.80, 0.52) * disk * 110.0 * veil * (1.0 - env);

    if (d.y < 0.0)
    {
        float t = clamp(-d.y * 5.0, 0.0, 1.0);
        vec3 low = mix(pal.HorizonAway * 0.42, vec3(0.060, 0.064, 0.070), env);
        low += pal.Horizon * 0.55 * pow(ts, 6.0) * exp(d.y * 7.0);
        col = mix(hc + pal.SunColor * pow(s, 48.0) * 1.5, low, smoothstep(0.0, 1.0, t));
    }
    col = mix(col, min(col, vec3(6.0)), env);
    return max(col, vec3(0.0));
}
)GLSL";

/// @brief PCSS soft shadows: 16-tap Vogel disk, receiver-plane bias, blocker search (4296-4349).
inline constexpr const char* KPcssGlsl = R"GLSL(
vec2 jiVogel(int i, int n, float phi)
{
    float r = sqrt((float(i) + 0.5) / float(n));
    float th = float(i) * 2.39996323 + phi;
    return r * vec2(cos(th), sin(th));
}
// `frustumMetres` is the shadow map's world extent (x, y) and `depthMetres` its depth range, so the
// penumbra is a PHYSICAL size instead of a texel count -- the whole point of PCSS.
float jiPcssShadow(sampler2D shadowMap, vec4 shadowCoord, float bias, float radiusMetres,
    vec2 frustumMetres, float depthMetres)
{
    vec3 sc = shadowCoord.xyz / shadowCoord.w;
    vec3 dx = dFdx(sc);
    vec3 dy = dFdy(sc);
    bool inFrustum = sc.x >= 0.0 && sc.x <= 1.0 && sc.y >= 0.0 && sc.y <= 1.0;
    if (!(inFrustum && sc.z <= 1.0))
    {
        return 1.0;
    }
    float det = dx.x * dy.y - dx.y * dy.x;
    vec2 dz = vec2(0.0);
    if (abs(det) > 1e-12)
    {
        dz = vec2(dy.y * dx.z - dx.y * dy.z, dx.x * dy.z - dy.x * dx.z) / det;
    }
    vec2 texel = 1.0 / vec2(textureSize(shadowMap, 0));
    float maxSlope = 0.0030 / max(texel.x, texel.y);
    dz = clamp(dz, vec2(-maxSlope), vec2(maxSlope));
    float zr = sc.z + bias - (abs(dz.x) * texel.x + abs(dz.y) * texel.y) * 0.35;
    float phi = jiIgn(gl_FragCoord.xy) * JI_TAU;

    const int KSearchTaps = 8;
    const int KFilterTaps = 16;
    vec2 searchR = (0.55 * radiusMetres) / frustumMetres;
    float blk = 0.0;
    float nb = 0.0;
    for (int i = 0; i < KSearchTaps; ++i)
    {
        vec2 o = jiVogel(i, KSearchTaps, phi) * searchR;
        float d = texture(shadowMap, sc.xy + o).r;
        float z = zr + dot(o, dz);
        if (d < z)
        {
            blk += d;
            nb += 1.0;
        }
    }
    if (nb < 0.5)
    {
        return 1.0;
    }
    float avg = blk / nb;
    float distM = max(zr - avg, 0.0) * depthMetres;
    float penM = clamp(distM * 0.022 * radiusMetres, 0.012 * radiusMetres, 0.60 * radiusMetres);
    vec2 filtR = max(vec2(penM) / frustumMetres, texel * 1.25);
    float lit = 0.0;
    for (int i = 0; i < KFilterTaps; ++i)
    {
        vec2 o = jiVogel(i, KFilterTaps, phi + 1.7) * filtR;
        float d = texture(shadowMap, sc.xy + o).r;
        lit += step(zr + dot(o, dz), d);
    }
    lit /= float(KFilterTaps);
    vec2 e = min(sc.xy, 1.0 - sc.xy);
    lit = mix(1.0, lit, smoothstep(0.0, 0.02, min(e.x, e.y)));
    return lit;
}
)GLSL";

/// @brief ACES + AgX filmic tone mapping, exactly the matrices the reference uses (4615-4689).
inline constexpr const char* KToneMapGlsl = R"GLSL(
vec3 jiRrtOdtFit(vec3 v)
{
    vec3 a = v * (v + 0.0245786) - 0.000090537;
    vec3 b = v * (0.983729 * v + 0.4329510) + 0.238081;
    return a / b;
}
vec3 jiAcesTone(vec3 color, float exposure)
{
    const mat3 AcesInput = mat3(
        vec3(0.59719, 0.07600, 0.02840),
        vec3(0.35458, 0.90834, 0.13383),
        vec3(0.04823, 0.01566, 0.83777));
    const mat3 AcesOutput = mat3(
        vec3(1.60475, -0.10208, -0.00327),
        vec3(-0.53108, 1.10813, -0.07276),
        vec3(-0.07367, -0.00605, 1.07602));
    color *= exposure / 0.6;
    color = AcesInput * color;
    color = jiRrtOdtFit(color);
    color = AcesOutput * color;
    return jiSaturate3(color);
}
vec3 jiAgxContrast(vec3 x)
{
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x
        - 0.00232;
}
vec3 jiAgxTone(vec3 color, float exposure)
{
    const mat3 SrgbToRec2020 = mat3(
        vec3(0.6274, 0.0691, 0.0164),
        vec3(0.3293, 0.9195, 0.0880),
        vec3(0.0433, 0.0113, 0.8956));
    const mat3 Rec2020ToSrgb = mat3(
        vec3(1.6605, -0.1246, -0.0182),
        vec3(-0.5876, 1.1329, -0.1006),
        vec3(-0.0728, -0.0083, 1.1187));
    const mat3 AgxInset = mat3(
        vec3(0.856627153315983, 0.137318972929847, 0.11189821299995),
        vec3(0.0951212405381588, 0.761241990602591, 0.0767994186031903),
        vec3(0.0482516061458583, 0.101439036467562, 0.811302368396859));
    const mat3 AgxOutset = mat3(
        vec3(1.1271005818144368, -0.1413297634984383, -0.14132976349843826),
        vec3(-0.11060664309660323, 1.1578233702216272, -0.11060664309660294),
        vec3(-0.016493938717834573, -0.016493938717834257, 1.2519364065950405));
    const float AgxMinEv = -12.47393;
    const float AgxMaxEv = 4.026069;
    color *= exposure;
    color = SrgbToRec2020 * color;
    color = AgxInset * color;
    color = max(color, vec3(1e-10));
    color = log2(color);
    color = (color - AgxMinEv) / (AgxMaxEv - AgxMinEv);
    color = jiSaturate3(color);
    color = jiAgxContrast(color);
    color = AgxOutset * color;
    color = pow(max(vec3(0.0), color), vec3(2.2));
    color = Rec2020ToSrgb * color;
    return jiSaturate3(color);
}
)GLSL";

/// @brief The engine's PBR response (GGX + Smith + Schlick) and the sky-probe IBL taps.
inline constexpr const char* KPbrGlsl = R"GLSL(
vec3 jiFresnelSchlick(float cosTheta, vec3 f0)
{
    return f0 + (vec3(1.0) - f0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}
float jiDistributionGgx(float ndoth, float roughness)
{
    float a = roughness * roughness;
    float a2 = a * a;
    float d = ndoth * ndoth * (a2 - 1.0) + 1.0;
    return a2 / max(JI_PI * d * d, 1e-6);
}
float jiGeometrySmith(float ndotv, float ndotl, float roughness)
{
    float a = roughness * 0.5 + 0.5;
    float k = a * a * 0.5;
    float gv = ndotv / (ndotv * (1.0 - k) + k);
    float gl = ndotl / (ndotl * (1.0 - k) + k);
    return gv * gl;
}
vec3 jiDirectLight(vec3 n, vec3 v, vec3 l, vec3 albedo, float roughness, float metalness,
    vec3 radiance, out vec3 outDiffuse)
{
    vec3 h = normalize(v + l);
    float ndotl = max(dot(n, l), 0.0);
    float ndotv = max(dot(n, v), 1e-4);
    float ndoth = max(dot(n, h), 0.0);
    float vdoth = max(dot(v, h), 0.0);
    vec3 f0 = mix(vec3(0.04), albedo, metalness);
    vec3 f = jiFresnelSchlick(vdoth, f0);
    float d = jiDistributionGgx(ndoth, roughness);
    float g = jiGeometrySmith(ndotv, ndotl, roughness);
    vec3 spec = (d * g * f) / max(4.0 * ndotv * ndotl, 1e-4);
    vec3 kd = (vec3(1.0) - f) * (1.0 - metalness);
    outDiffuse = kd * albedo * ndotl * radiance;
    return spec * ndotl * radiance;
}
vec3 jiDiffuseIbl(sampler2D env, vec3 n, float roughness)
{
    vec2 base = jiDirToEquirect(n);
    float blur = 0.02 + roughness * 0.10;
    vec3 acc = texture(env, base).rgb;
    acc += texture(env, base + vec2(blur, 0.0)).rgb;
    acc += texture(env, base + vec2(0.0, blur)).rgb;
    acc += texture(env, base + vec2(-blur, -blur * 0.5)).rgb;
    return acc * 0.25;
}
vec3 jiSpecularIbl(sampler2D env, vec3 n, vec3 v, float roughness, vec3 f0)
{
    vec3 r = reflect(-v, n);
    vec2 base = jiDirToEquirect(r);
    float blur = 0.008 + roughness * roughness * 0.22;
    vec3 acc = texture(env, base).rgb * 2.0;
    acc += texture(env, base + vec2(blur, blur * 0.35)).rgb;
    acc += texture(env, base + vec2(-blur * 0.7, blur)).rgb;
    acc += texture(env, base + vec2(blur * 0.4, -blur)).rgb;
    acc *= 0.2;
    vec3 f = min(jiFresnelSchlick(max(dot(n, v), 0.0), f0), vec3(0.22));
    // Energy loss: only a smooth surface keeps its mirror lobe. Without this a roughness-0.7 surface
    // still mirrors the sky probe 1:1, which is what makes wet asphalt read as open water.
    float energy = mix(1.0, 0.08, roughness);
    return acc * f * energy;
}
)GLSL";

/// @brief The wet-surface model (5318-5453): darkening, roughness collapse, runoff, beads.
inline constexpr const char* KWetGlsl = R"GLSL(
struct FWetSurface
{
    vec3 Albedo;
    float Roughness;
    vec3 Normal;
};
FWetSurface jiWetSurface(vec3 albedo, float roughness, vec3 n, vec3 world, float wet,
    float sideWet, float bead, float timeSeconds)
{
    FWetSurface result;
    float up = clamp(n.y, 0.0, 1.0);
    result.Albedo = albedo * mix(0.55, 1.0, 1.0 - wet * mix(0.55, 0.28, up));

    float streak = jiValueNoise(vec2(world.x * 3.1 + world.z * 2.3, world.y * 0.85 - timeSeconds * 0.35));
    streak = smoothstep(0.45, 0.85, streak);
    float side = (1.0 - up) * wet * sideWet * streak;

    float wetRough = mix(roughness, 0.08, clamp(wet * up * 1.35 + side, 0.0, 1.0));
    float beadN = jiValueNoise(world.xz * 26.0 + world.y * 9.0) - 0.5;
    float beadM = jiValueNoise(world.zx * 41.0 - world.y * 13.0) - 0.5;
    vec3 tangentBasis = normalize(cross(n, vec3(0.0, 0.0, 1.0)) + vec3(1e-4, 0.0, 0.0));
    vec3 bitangentBasis = cross(n, tangentBasis);
    result.Normal = normalize(n + tangentBasis * (beadN * bead * wet * up * 0.35)
        + bitangentBasis * (beadM * bead * wet * up * 0.35));
    result.Roughness = clamp(wetRough - side * 0.05, 0.03, 1.0);
    return result;
}
)GLSL";

/// @brief Volumetric helpers: a single shadow-map visibility tap, in SHADOW space (the SSAO pass).
inline constexpr const char* KVolumeGlsl = R"GLSL(
float jiSunVisibility(sampler2D shadowMap, vec3 world)
{
    vec4 sc = uScene.ShadowMatrix * vec4(world, 1.0);
    if (sc.w <= 1e-5)
    {
        return 1.0;
    }
    vec3 p = sc.xyz / sc.w;
    if (p.x < 0.0 || p.x > 1.0 || p.y < 0.0 || p.y > 1.0 || p.z > 1.0)
    {
        return 1.0;
    }
    float d = texture(shadowMap, p.xy).r;
    return (p.z - 0.0018 <= d) ? 1.0 : 0.0;
}
)GLSL";

// ==============================================================================================
// 1) The scene vertex stage (shadow / opaque / ground / sea / viewmodel / holo / muzzle)
// ==============================================================================================

inline constexpr const char* KSceneVertex = R"GLSL(
layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUV;
layout(location = 3) in vec4 InTangent;
layout(location = 5) in vec4 InColor;
layout(location = 6) in uvec4 InBoneIndices;
layout(location = 7) in vec4 InBoneWeights;

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUV;
layout(location = 3) out vec4 vTangent;
layout(location = 4) out vec4 vColor;
layout(location = 5) out vec3 vToCamera;
layout(location = 6) out float vViewDepth;

void main()
{
    vec3 localPos = InPosition;
    vec3 localNormal = InNormal;
    vec3 localTangent = InTangent.xyz;

    if ((uPush.ObjectParams.z & 1u) != 0u)
    {
        uint base = uPush.ObjectParams.y;
        mat4 skin = mat4(0.0);
        for (int i = 0; i < 4; ++i)
        {
            float w = InBoneWeights[i];
            if (w <= 0.0)
            {
                continue;
            }
            uint idx = min(InBoneIndices[i], 1023u);
            skin += uSkinBlock.SkinMatrices[base + idx] * w;
        }
        localPos = (skin * vec4(localPos, 1.0)).xyz;
        localNormal = mat3(skin) * localNormal;
        localTangent = mat3(skin) * localTangent;
    }

    vec4 world = uPush.Model * vec4(localPos, 1.0);
    mat3 normalMatrix = mat3(uPush.Model);
    vWorldPos = world.xyz;
    vNormal = normalize(normalMatrix * localNormal);
    vTangent = vec4(normalize(normalMatrix * localTangent), InTangent.w);
    vUV = InUV;
    vColor = vec4(InColor.rgb * uPush.Tint.rgb, InColor.a * uPush.Tint.a);
    vToCamera = uScene.CameraPos.xyz - world.xyz;
    vViewDepth = -(uScene.View * world).z;
    gl_Position = uScene.ViewProj * world;
}
)GLSL";

// ==============================================================================================
// 2) The scene fragment stage: PCSS + sky IBL + wet PBR + weathering + emission + interior haze
// ==============================================================================================

// THE SKY LIGHT SWITCH.
//
// Every surface used to receive a blue-grey ambient term from the baked dawn probe (plus a constant
// fill of the same hue), on top of the sun. That is what made the picture read as if a blue skylight
// had been laid over the frame.  .0 turns the skylight OFF: surfaces are lit by the sun, their own
// albedo and the small neutral bounce only, which is the look the headless captures have.
//
// It is a single place to change it back: 0.0 = off, 1.0 = the original full strength, in between
// scales the whole ambient contribution linearly.
inline constexpr float KJimaoSkyLightScale = 0.0f;

/// @brief How much of the SKY the wet surfaces are allowed to mirror (1.0 = a full mirror).
///
/// The diffuse skylight being off does not stop a puddle from reflecting the sky, and on a wet apron
/// that reflection covers a large part of the frame -- which is exactly where the cyan cast came from.
inline constexpr float KJimaoSkySpecularScale = 0.35f;

inline constexpr const char* KSceneFragment = R"GLSL(
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vTangent;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec3 vToCamera;
layout(location = 6) in float vViewDepth;

layout(set = 0, binding = 4) uniform sampler2D uAlbedo;
layout(set = 0, binding = 5) uniform sampler2D uOrm;
layout(set = 0, binding = 6) uniform sampler2D uNormalMap;
layout(set = 0, binding = 7) uniform sampler2D uShadowMap;
layout(set = 0, binding = 8) uniform sampler2D uEnvMap;

layout(location = 0) out vec4 OutColor;

#define JI_SKY_LIGHT 0.0
#define JI_SKY_SPECULAR 0.35

void main()
{
    JimaoMaterial mat = uMaterialBlock.Materials[uPush.ObjectParams.x];
    uint flags = uint(mat.Params1.w + 0.5);
    bool bUntextured = (flags & 8u) != 0u;
    bool bSign = (flags & 16u) != 0u;
    bool bViewModel = (uPush.ObjectParams.z & 2u) != 0u;

    // TWO-SIDED SHADING: the opaque pass draws both faces (the harbour has interiors -- the transit
    // shed, container cover, the ship hold -- and culling them away makes a room vanish from inside).
    // A back-facing fragment therefore flips its shading normal, so an inner wall is lit as a wall
    // instead of as a black hole.
    vec3 surfaceNormal = gl_FrontFacing ? normalize(vNormal) : -normalize(vNormal);
    vec2 uvUv = vUV * vec2(mat.Params0.w, mat.Params1.x);
    vec3 albedo;
    float alpha;
    float ao;
    float roughness;
    float metalness;
    vec3 shadingNormal;

    if (bUntextured)
    {
        albedo = mat.BaseColor.rgb;
        alpha = mat.BaseColor.a;
        ao = 1.0;
        roughness = clamp(mat.Params0.x, 0.04, 1.0);
        metalness = clamp(mat.Params0.y, 0.0, 1.0);
        shadingNormal = surfaceNormal;
    }
    else if ((flags & 1u) != 0u)
    {
        // Triplanar: blend the three world planes by |n|^4, so a modular kit tiles seamlessly.
        vec3 an = abs(surfaceNormal);
        an = an * an;
        an = an * an;
        an /= max(an.x + an.y + an.z, 1e-4);
        vec4 albX = texture(uAlbedo, vWorldPos.zy * mat.Params0.w);
        vec4 albY = texture(uAlbedo, vWorldPos.xz * mat.Params0.w);
        vec4 albZ = texture(uAlbedo, vWorldPos.xy * mat.Params0.w);
        vec4 ormX = texture(uOrm, vWorldPos.zy * mat.Params0.w);
        vec4 ormY = texture(uOrm, vWorldPos.xz * mat.Params0.w);
        vec4 ormZ = texture(uOrm, vWorldPos.xy * mat.Params0.w);
        vec4 nrmX = texture(uNormalMap, vWorldPos.zy * mat.Params0.w);
        vec4 nrmY = texture(uNormalMap, vWorldPos.xz * mat.Params0.w);
        vec4 nrmZ = texture(uNormalMap, vWorldPos.xy * mat.Params0.w);
        vec4 albS = albX * an.x + albY * an.y + albZ * an.z;
        vec4 ormS = ormX * an.x + ormY * an.y + ormZ * an.z;
        vec4 nrmS = nrmX * an.x + nrmY * an.y + nrmZ * an.z;
        // PCGMaterial's albedo is sRGB-GAMMA-ENCODED in RGB and LINEAR in alpha.
        albedo = pow(max(albS.rgb, vec3(0.0)), vec3(2.2)) * mat.BaseColor.rgb;
        alpha = albS.a * mat.BaseColor.a;
        ao = ormS.r;
        roughness = clamp(ormS.g * mat.Params0.x, 0.04, 1.0);
        metalness = clamp(ormS.b * mat.Params0.y, 0.0, 0.45);
        vec3 nGeo = surfaceNormal;
        vec3 tangentNormal = nrmS.rgb * 2.0 - 1.0;
        tangentNormal.xy *= mat.Params0.z;
        vec3 tRef = abs(nGeo.y) > 0.9 ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 1.0, 0.0);
        vec3 tAxis = normalize(cross(tRef, nGeo));
        vec3 bAxis = cross(nGeo, tAxis);
        shadingNormal = normalize(mat3(tAxis, bAxis, nGeo) * normalize(tangentNormal));
    }
    else
    {
        vec4 albS = texture(uAlbedo, uvUv);
        vec4 ormS = texture(uOrm, uvUv);
        albedo = pow(max(albS.rgb, vec3(0.0)), vec3(2.2)) * mat.BaseColor.rgb;
        alpha = albS.a * mat.BaseColor.a;
        ao = ormS.r;
        roughness = clamp(ormS.g * mat.Params0.x, 0.04, 1.0);
        metalness = clamp(ormS.b * mat.Params0.y, 0.0, 0.45);
        vec3 nGeo = surfaceNormal;
        vec3 tangentNormal = texture(uNormalMap, uvUv).rgb * 2.0 - 1.0;
        tangentNormal.xy *= mat.Params0.z;
        vec3 tAxis = normalize(vTangent.xyz - nGeo * dot(nGeo, vTangent.xyz));
        vec3 bAxis = cross(nGeo, tAxis) * (vTangent.w < 0.0 ? -1.0 : 1.0);
        shadingNormal = normalize(mat3(tAxis, bAxis, nGeo) * normalize(tangentNormal));
    }

    // ---- vertex-colour weathering (PCGGeom bakes edge wear / height AO into the colour stream) ----
    albedo *= mix(vec3(1.0), vColor.rgb, 0.85);
    ao *= mix(0.72, 1.0, vColor.a);

    // ---- Jimao wetness: rain darkening, roughness collapse, runoff streaks, beads ----
    float wetAmount = uScene.Weather.z;
    FWetSurface wet = jiWetSurface(albedo, roughness, shadingNormal, vWorldPos, wetAmount,
        mat.Params1.y, mat.Params1.z, uScene.Weather.x);
    albedo = wet.Albedo;
    roughness = wet.Roughness;
    shadingNormal = wet.Normal;

    vec3 n = shadingNormal;
    vec3 toCamera = normalize(vToCamera);
    vec3 toSun = normalize(uScene.SunDir.xyz);
    vec3 sunRadiance = uScene.SunColor.rgb * (1.0 + 1.6 * uScene.SunColor.w);

    // ---- PCSS sun shadow (the frustum is a fixed 90 m plaza at 2048 texels, so the penumbra is real)
    float shadow = 1.0;
    if (uScene.ShadowParams.w > 0.0)
    {
        float radius = mix(0.06, 0.42, clamp(0.35 + 0.65 * (1.0 - dot(n, toSun)), 0.0, 1.0));
        shadow = jiPcssShadow(uShadowMap, uScene.ShadowMatrix * vec4(vWorldPos, 1.0), 0.0009, radius,
            vec2(90.0, 90.0), uScene.ShadowParams.y);
        shadow = mix(1.0, shadow, uScene.ShadowParams.w);
    }

    // ---- sky IBL: the baked dawn probe lights everything the sun does not reach ----
    float interior = jiInteriorAmount(vWorldPos);
    float envScale = mix(1.0, 0.22, interior);
    vec3 f0 = mix(vec3(0.04), albedo, metalness);
    vec3 diffuseIbl = jiDiffuseIbl(uEnvMap, n, roughness) * albedo * (1.0 - metalness) * ao * envScale
        * vec3(0.82, 0.80, 0.76) * JI_SKY_LIGHT; // JI_SKY_LIGHT == 0 disables the skylight
    vec3 specularIbl = jiSpecularIbl(uEnvMap, n, toCamera, roughness, f0) * ao * envScale
        * mix(1.0, 0.25, bSign);

    vec3 diffuseDirect = vec3(0.0);
    vec3 specularDirect = jiDirectLight(n, toCamera, toSun, albedo, roughness, metalness,
        sunRadiance * shadow, diffuseDirect);

    // ---- the harbour's fill: a NEUTRAL floor, not a second sky ----
    //
    // This used to be a slate-blue constant (0.028/0.030/0.036 -> 0.075/0.082/0.100) added to every
    // surface on top of the baked sky IBL, unshadowed. Two ambient terms stacked turned the whole
    // frame into a blue wash -- dark props glowed blue in shadow, because the additive fill ignored
    // the sun term entirely. The IBL already carries the sky's colour, so what is left here is a
    // small, nearly achromatic bounce that only keeps pure black from appearing.
    vec3 fillLight = mix(vec3(0.022, 0.021, 0.020), vec3(0.048, 0.046, 0.043), 0.5 + 0.5 * n.y)
        * ao * envScale * 0.55 * JI_SKY_LIGHT;

    vec3 color = diffuseIbl + specularIbl + diffuseDirect + specularDirect + albedo * fillLight;

    // ---- first-person weapon: oil-slick micro detail, rain droplets, edge scratches ----
    if (bViewModel)
    {
        float scratches = jiValueNoise(vec2(vUV.x * 220.0, vUV.y * 9.0));
        float droplet = jiValueNoise(vWorldPos.xz * 90.0 + vWorldPos.y * 45.0);
        float dropMask = smoothstep(0.78, 0.94, droplet) * wetAmount;
        color *= 1.0 + (scratches - 0.5) * 0.22;
        color += vec3(0.55, 0.62, 0.72) * dropMask
            * pow(max(dot(n, toCamera), 0.0), 4.0) * 0.9;
        roughness = clamp(roughness - dropMask * 0.05, 0.03, 1.0);
    }

    // ---- emission (beacon / relay core / energy eye / sign glow) ----
    color += mat.Emissive.rgb * mat.Emissive.a;

    // ---- interior dust + distance haze ----
    float distCam = max(vViewDepth, 1e-3);
    vec3 hazeColor = mix(vec3(0.062, 0.064, 0.070), uScene.SunColor.rgb * 0.20, 0.40);
    float haze = 1.0 - exp(-max(distCam - 12.0, 0.0) * 0.0022);
    color = mix(color, hazeColor, haze * mix(0.55, 0.16, interior));
    if (interior > 0.5)
    {
        color += vec3(0.020, 0.018, 0.014) * (0.5 + 0.5 * sin(uScene.Weather.x * 0.7 + vWorldPos.y));
    }

    // ---- rain streaks ON the surface (an upward-facing film catches the falling light) ----
    float rainSheen = pow(max(1.0 - abs(dot(n, toCamera)), 0.0), 3.0) * wetAmount * 0.10;
    color += uScene.SunColor.rgb * rainSheen;

    OutColor = vec4(max(color, vec3(0.0)), alpha);
}
)GLSL";

// ==============================================================================================
// 3) The procedural dawn sky (full-screen triangle, depth-tested against the world)
// ==============================================================================================

inline constexpr const char* KFullscreenVertex = R"GLSL(
layout(location = 0) out vec2 vUV;
void main()
{
    // One oversized triangle covers the whole target with no vertex buffer at all.
    vec2 uv = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    vUV = uv;
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
}
)GLSL";

inline constexpr const char* KSkyFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uNoise;
layout(location = 0) out vec4 OutColor;

void main()
{
    vec2 ndc = vUV * 2.0 - 1.0;
    float tanHalf = uScene.CameraForward.w;
    float aspect = uScene.CameraRight.w;
    vec3 dir = normalize(uScene.CameraForward.xyz + uScene.CameraRight.xyz * (ndc.x * tanHalf * aspect)
        + uScene.CameraUp.xyz * (-ndc.y * tanHalf));

    FJimaoSkyPalette pal;
    pal.SunDir = normalize(uScene.SunDir.xyz);
    pal.SunColor = uScene.SunColor.rgb;
    pal.Horizon = mix(vec3(0.34, 0.40, 0.50), uScene.SunColor.rgb * 1.15, 0.70);
    pal.HorizonAway = vec3(0.09, 0.12, 0.18);
    vec3 col = jiSkyRadiance(uNoise, pal, dir, uScene.Weather.x, uScene.SunColor.w, 0.0);
    OutColor = vec4(col * 0.62, 1.0);
}
)GLSL";

// ==============================================================================================
// 4) The wet harbour apron (5475-5653)
// ==============================================================================================

inline constexpr const char* KGroundFragment = R"GLSL(
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vTangent;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec3 vToCamera;
layout(location = 6) in float vViewDepth;

layout(set = 0, binding = 4) uniform sampler2D uMask;
layout(set = 0, binding = 5) uniform sampler2D uMarks;
layout(set = 0, binding = 6) uniform sampler2D uDetail;
layout(set = 0, binding = 7) uniform sampler2D uDetailN;
layout(set = 0, binding = 8) uniform sampler2D uShadowMap;
layout(set = 0, binding = 9) uniform sampler2D uEnvMap;

#define JI_SKY_LIGHT 0.0
#define JI_SKY_SPECULAR 0.35
layout(location = 0) out vec4 OutColor;

// 16-tap B-spline bicubic: the puddle mask is a 512 px map over 80 m, so bilinear would band badly.
vec4 jiBicubic(sampler2D tex, vec2 uv, vec2 res)
{
    vec2 p = uv * res - 0.5;
    vec2 base = floor(p);
    vec2 f = p - base;
    vec2 f2 = f * f;
    vec2 f3 = f2 * f;
    vec4 wx = vec4((1.0 - 3.0 * f.x + 3.0 * f2.x - f3.x),
        (4.0 - 6.0 * f2.x + 3.0 * f3.x),
        (1.0 + 3.0 * f.x + 3.0 * f2.x - 3.0 * f3.x),
        f3.x) / 6.0;
    vec4 wy = vec4((1.0 - 3.0 * f.y + 3.0 * f2.y - f3.y),
        (4.0 - 6.0 * f2.y + 3.0 * f3.y),
        (1.0 + 3.0 * f.y + 3.0 * f2.y - 3.0 * f3.y),
        f3.y) / 6.0;
    vec4 acc = vec4(0.0);
    for (int y = 0; y < 4; ++y)
    {
        for (int x = 0; x < 4; ++x)
        {
            vec2 texel = base + vec2(float(x - 1), float(y - 1)) + 0.5;
            acc += texture(tex, texel / res) * (wx[x] * wy[y]);
        }
    }
    return acc;
}
// One sparse layer of rain rings (5475-5653): every cell re-rolls a drop each cycle, and the thin
// crest fades as it expands. Returns an xz slope contribution.
vec2 jiRipple(vec2 p, float t, float cell, float seed)
{
    vec2 q = p / cell + seed * 17.3;
    vec2 id = floor(q);
    vec2 f = fract(q);
    vec3 h0 = jiHash33(vec3(id, seed));
    float tt = t * (0.5 + 0.55 * h0.x) + h0.y * 9.0;
    float cyc = floor(tt);
    float life = fract(tt);
    vec3 h = jiHash33(vec3(id, seed + cyc * 7.31));
    vec3 hc = jiHash33(vec3(id.yx, cyc * 3.71 + seed * 5.0));
    float on = step(h.z, 0.16 + 0.5 * uScene.Weather.y);
    float rmax = mix(0.1, 0.36, h.x * h.x);
    vec2 c = mix(vec2(rmax + 0.05), vec2(0.95 - rmax), hc.xy);
    vec2 dv = (f - c) * cell;
    float d = length(dv);
    float r = life * rmax * cell;
    float w = 0.005 + 0.02 * life;
    float x = (d - r) / w;
    float ring = x * exp(-x * x) * 2.3;
    float amp = 1.0 - life;
    amp = amp * amp * on * mix(0.3, 1.0, h.y) * smoothstep(0.0, 0.06, life);
    return (dv / max(d, 1e-4)) * ring * amp;
}

void main()
{
    vec2 gxz = vWorldPos.xz;
    float gDist = max(vViewDepth, 1e-3);

    // ---- unique large-scale masks: puddle height, dampness, oil, wear ----
    vec2 muv = (gxz - uScene.GroundParams.xy) * uScene.GroundParams.z;
    float mIn = smoothstep(0.0, 0.05, min(min(muv.x, 1.0 - muv.x), min(muv.y, 1.0 - muv.y)));
    vec4 mk = mix(vec4(0.66, 0.5, 0.0, 0.5), jiBicubic(uMask, muv, vec2(512.0)), mIn);

    // ---- tiling detail ----
    vec4 d1 = texture(uDetail, gxz * 0.21);
    vec4 d2 = texture(uDetail, gxz * 1.37 + 0.37);
    vec4 n1 = texture(uDetailN, gxz * 1.37 + 0.37);
    vec4 n0 = texture(uDetailN, gxz * 0.21);
    float grain = d2.r;

    // ---- 6 m slab expansion joints, sealed with tar ----
    vec2 sj = gxz / 6.0;
    vec2 sf = (0.5 - abs(fract(sj) - 0.5)) * 6.0;
    float jd = min(sf.x, sf.y) + (d1.a - 0.5) * 0.035;
    // Clamp the screen-space derivative: at a grazing angle `fwidth` explodes and an unclamped
    // smoothstep would smear the tar joint into a several-metre-wide black band.
    float jaa = min(fwidth(jd), 0.035) + 1e-5;
    float tarW = 0.022 + 0.03 * d1.g;
    float tar = (1.0 - smoothstep(tarW - jaa, tarW + jaa, jd)) * clamp(tarW / jaa, 0.0, 0.55);
    float groove = (1.0 - smoothstep(0.004, 0.012 + jaa, jd)) * clamp(0.02 / jaa, 0.0, 0.5);
    vec2 sid = floor(sj);
    float sh = fract(sin(dot(sid, vec2(127.1, 311.7))) * 43758.5453);
    float sh2 = fract(sh * 7.31 + 0.13);

    // ---- cracks, some sealed ----
    float crArea = smoothstep(0.6, 0.76, mk.a * 0.7 + sh * 0.45);
    float cfw = min(fwidth(d1.b) * 1.5, 0.06) + 0.004;
    float crack = smoothstep(0.955 - cfw, 0.975, d1.b) * crArea;

    // ---- base albedo: worn asphalt in the yard, concrete slabs on the quay ----
    float conc = smoothstep(15.6, 16.6, gxz.x + (d1.g - 0.5) * 0.6);
    vec3 alb = mix(vec3(0.155, 0.152, 0.150), vec3(0.26, 0.252, 0.238), conc);
    alb *= (0.65 + 0.7 * sh2) * (0.6 + 0.8 * d1.g) * (0.42 + 1.15 * grain);
    alb += vec3(0.11, 0.105, 0.095) * smoothstep(0.58, 0.78, d2.a) * (1.0 - conc * 0.6);
    float polish = smoothstep(0.38, 0.72, mk.a);
    alb *= mix(1.0, 0.78, polish);
    alb = mix(alb, vec3(0.018, 0.018, 0.02), max(tar * 0.94, crack * 0.9));
    alb *= 1.0 - 0.62 * mk.b;

    // ---- painted markings (worn, chipped) + tyre rubber ----
    vec2 kuv = (gxz - uScene.MarkParams.xy) * uScene.MarkParams.zw;
    float kIn = step(0.0, kuv.x) * step(kuv.x, 1.0) * step(0.0, kuv.y) * step(kuv.y, 1.0);
    vec3 mp = texture(uMarks, kuv).rgb * kIn;
    float kpx = max(fwidth(kuv.x), fwidth(kuv.y)) * 1024.0;
    if (kpx < 1.0)
    {
        mp = mix(jiBicubic(uMarks, kuv, vec2(1024.0)).rgb * kIn, mp, smoothstep(0.5, 1.0, kpx));
    }
    float chipN = jiValueNoise(gxz * 17.0) < 0.35 ? 0.0 : 1.0;
    float paintY = smoothstep(0.35, 0.55, mp.r * chipN);
    float paintW = smoothstep(0.35, 0.55, mp.g * chipN);
    float rubber = smoothstep(0.25, 0.6, mp.b);
    float paint = max(paintY, paintW);
    alb = mix(alb, vec3(0.72, 0.52, 0.06) * (0.7 + 0.3 * grain), paintY * 0.95);
    alb = mix(alb, vec3(0.78, 0.78, 0.74) * (0.7 + 0.3 * grain), paintW * 0.95);
    alb = mix(alb, alb * 0.35, rubber * 0.8);

    // ---- water: puddle / soaking band / damp halo, all smooth ramps ----
    // `mk.g` is the generator's explicit wetness in [0..1] and `mk.r` its ground height, so the two
    // are used for what they mean: the wet film comes from G, and only a STRONGLY raised texel (the
    // top of the height range) becomes standing water. Relying on the raw height alone made the whole
    // apron a mirror the moment the mask's absolute scale differed from the assumed one.
    float maskWet = clamp(mk.g, 0.0, 1.0);
    float wetPatch = smoothstep(0.32, 0.70, jiFbm2(gxz * 0.055 + 3.1));
    float standing = smoothstep(0.60, 0.86, mk.r) * mix(0.30, 1.0, wetPatch);
    float puddle = standing * uScene.Weather.z;
    float deep = smoothstep(0.55, 0.95, standing);
    float damp = clamp(maskWet * uScene.Weather.z, 0.0, 1.0);
    float soak = clamp(damp * wetPatch * 1.4, 0.0, 1.0) * (1.0 - puddle);
    float film = clamp(soak * 0.8 + groove * 0.35, 0.0, 1.0) * (1.0 - paint * 0.4);

    alb *= mix(0.95, mix(0.74, 0.58, 1.0 - paint), damp);
    alb *= mix(1.0, 0.62, soak);
    alb = mix(alb, alb * mix(0.85, 0.42, deep) + vec3(0.004, 0.006, 0.0065) * deep, puddle);

    // ---- roughness: dry 0.74 -> damp 0.46 -> soaked 0.22 -> water 0.09 ----
    float rough = mix(0.74, 0.46, damp) + (grain - 0.5) * 0.20 + (d1.g - 0.5) * 0.14
        + conc * 0.03 - paint * 0.05;
    rough -= polish * 0.07 + mk.b * 0.16 + tar * 0.10;
    rough = mix(rough, 0.24 + (grain - 0.5) * 0.12, soak * 0.9);
    rough = mix(rough, 0.15, film * 0.8);
    rough += smoothstep(10.0, 80.0, gDist) * 0.05;
    rough = mix(clamp(rough, 0.12, 1.0), 0.09, puddle);

    // ---- normal: aggregate grain + lumps + the rain ripple field ----
    vec2 nxz = (n1.rg - 0.5) * mix(1.1, 0.45, max(film, soak * 0.6)) + (n0.ba - 0.5) * 0.20;
    nxz *= 1.0 - puddle * 0.85;
    float wsum = puddle + film * 0.2;
    vec2 wv = texture(uDetailN, gxz * 0.13 + uScene.Weather.x * vec2(0.031, 0.017)).ba - 0.5;
    vec2 wv2 = texture(uDetailN, gxz.yx * 0.31 - uScene.Weather.x * vec2(0.043, 0.027)).ba - 0.5;
    if (wsum > 0.004)
    {
        float rf = 1.0 - smoothstep(10.0, 34.0, gDist);
        vec2 rip = vec2(0.0);
        if (rf > 0.0)
        {
            vec2 gp2 = vec2(0.8 * gxz.x - 0.6 * gxz.y, 0.6 * gxz.x + 0.8 * gxz.y);
            vec2 r2 = jiRipple(gp2, uScene.Weather.x * 0.87, 1.31, 2.0);
            rip = jiRipple(gxz, uScene.Weather.x, 0.83, 1.0)
                + vec2(0.8 * r2.x + 0.6 * r2.y, -0.6 * r2.x + 0.8 * r2.y) * 0.9
                + jiRipple(gxz.yx, uScene.Weather.x * 1.13, 0.57, 3.0).yx * 0.6;
            rip *= rf * (0.3 + 0.7 * uScene.Weather.y) * 0.16 * smoothstep(0.0, 0.08, standing);
        }
        nxz += (rip + (wv * 0.02 + wv2 * 0.012) * (0.4 + 0.6 * deep)) * wsum;
    }

    vec3 n = normalize(vec3(nxz.x, 1.0, nxz.y));
    vec3 toCamera = normalize(uScene.CameraPos.xyz - vWorldPos);
    vec3 toSun = normalize(uScene.SunDir.xyz);

    // ---- PCSS shadow + PBR + sky reflection (a puddle is a real mirror of the dawn) ----
    float shadow = jiPcssShadow(uShadowMap, uScene.ShadowMatrix * vec4(vWorldPos, 1.0), 0.0012, 0.18,
        vec2(90.0, 90.0), uScene.ShadowParams.y);
    shadow = mix(1.0, shadow, uScene.ShadowParams.w);

    float metalness = 0.0;
    vec3 f0 = vec3(0.04 * (1.0 - puddle) + 0.02 * puddle);
    vec3 diffuseDirect = vec3(0.0);
    vec3 specularDirect = jiDirectLight(n, toCamera, toSun, alb, rough, metalness,
        uScene.SunColor.rgb * shadow, diffuseDirect);
    vec3 diffuseIbl = jiDiffuseIbl(uEnvMap, n, rough) * alb * mix(0.22, 0.42, puddle) * JI_SKY_LIGHT;
    // The wet apron is a near-mirror, so it was mirroring a CYAN sky across the whole yard -- that is
    // the "blue skylight" the player sees, and it is a specular term, not the diffuse ambient that
    // JI_SKY_LIGHT already switched off. Keep the highlights, cut the mirror and warm what remains.
    vec3 specularIbl = jiSpecularIbl(uEnvMap, n, toCamera, rough, f0) * JI_SKY_SPECULAR
        * vec3(1.0, 0.97, 0.92);
    // Grazing-angle sheen: a wet apron is almost white at the horizon.
    float grazing = pow(1.0 - max(dot(n, toCamera), 0.0), 5.0);
    specularIbl *= mix(0.75, 1.5, puddle);
    vec3 color = diffuseIbl + specularIbl + diffuseDirect + specularDirect;
    color += uScene.SunColor.rgb * grazing * (0.03 + 0.22 * puddle) * shadow;

    // ---- distance haze, matching the scene pass ----
    float haze = 1.0 - exp(-max(gDist - 12.0, 0.0) * 0.0022);
    color = mix(color, vec3(0.062, 0.064, 0.070), haze * 0.45);

    OutColor = vec4(max(color, vec3(0.0)), 1.0);
}
)GLSL";

// ==============================================================================================
// 5) The Gerstner-ish sea (5662-5728): sum-of-sines swell, shoreline foam, cat's-paw gusts
// ==============================================================================================

inline constexpr const char* KSeaVertex = R"GLSL(
layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUV;
layout(location = 3) in vec4 InTangent;
layout(location = 5) in vec4 InColor;
layout(location = 6) in uvec4 InBoneIndices;
layout(location = 7) in vec4 InBoneWeights;

layout(location = 0) out vec3 vWorldPos;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUV;
layout(location = 3) out vec4 vTangent;
layout(location = 4) out vec4 vColor;
layout(location = 5) out vec3 vToCamera;
layout(location = 6) out float vViewDepth;

// The reference's four primary swell trains: (dirX, dirZ, wavelength m, amplitude m).
const vec4 KSeaWaves[4] = vec4[4](
    vec4(-0.92, 0.39, 9.5, 0.060),
    vec4(-0.75, -0.66, 5.7, 0.040),
    vec4(-0.99, 0.12, 3.3, 0.026),
    vec4(-0.50, 0.87, 2.0, 0.016));

void main()
{
    vec4 world = uPush.Model * vec4(InPosition, 1.0);
    vec3 disp = vec3(0.0);
    for (int i = 0; i < 4; ++i)
    {
        vec4 w = KSeaWaves[i];
        float k = JI_TAU / w.z;
        float speed = sqrt(9.81 * k);
        float ph = k * dot(w.xy, world.xz) - speed * uScene.Weather.x;
        disp.y += w.w * sin(ph);
        disp.xz += w.xy * (w.w * 0.6 * cos(ph));
    }
    // Swell amplitude fades toward the quay wall so the water never clips through the apron.
    float shoreFade = smoothstep(28.0, 46.0, world.x);
    world.xyz += disp * shoreFade;

    vWorldPos = world.xyz;
    vNormal = normalize(InNormal);
    vUV = InUV;
    vTangent = InTangent;
    vColor = InColor * uPush.Tint;
    vToCamera = uScene.CameraPos.xyz - world.xyz;
    vViewDepth = -(uScene.View * world).z;
    gl_Position = uScene.ViewProj * world;
}
)GLSL";

inline constexpr const char* KSeaFragment = R"GLSL(
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vTangent;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec3 vToCamera;
layout(location = 6) in float vViewDepth;

layout(set = 0, binding = 4) uniform sampler2D uDetail;
layout(set = 0, binding = 5) uniform sampler2D uDetailN;
layout(set = 0, binding = 6) uniform sampler2D uEnvMap;

#define JI_SKY_LIGHT 0.0
#define JI_SKY_SPECULAR 0.35
layout(location = 0) out vec4 OutColor;

void main()
{
    vec2 sxz = vWorldPos.xz;
    float sd = max(vViewDepth, 1e-3);
    float t = uScene.Weather.x;

    // ---- analytic swell slope from the same four trains the vertex stage displaces ----
    const vec4 KSeaWaves[4] = vec4[4](
        vec4(-0.92, 0.39, 9.5, 0.060),
        vec4(-0.75, -0.66, 5.7, 0.040),
        vec4(-0.99, 0.12, 3.3, 0.026),
        vec4(-0.50, 0.87, 2.0, 0.016));
    vec2 slopeA = vec2(0.0);
    for (int i = 0; i < 4; ++i)
    {
        vec4 w = KSeaWaves[i];
        float k = JI_TAU / w.z;
        float speed = sqrt(9.81 * k);
        slopeA += w.xy * (w.w * k * cos(k * dot(w.xy, sxz) - speed * t));
    }
    float nearB = 1.0 - smoothstep(25.0, 110.0, sd);
    vec2 t1 = texture(uDetailN, sxz * 0.113 + t * vec2(-0.021, 0.009)).ba - 0.5;
    vec2 t2 = texture(uDetailN, sxz * 0.031 + t * vec2(-0.007, -0.004)).ba - 0.5;
    vec2 t3 = texture(uDetailN, sxz.yx * 0.39 + t * vec2(0.031, -0.027)).ba - 0.5;
    vec2 nxz = slopeA + t1 * 0.2 + t2 * 0.24 + t3 * 0.1 * nearB;

    // ---- foam / scum along the quay wall (x = 30) and around the moored hull ----
    float dq = sxz.x - 30.0;
    vec2 hq = abs(sxz - vec2(41.0, -34.5)) - vec2(4.0, 21.5);
    float dh = length(max(hq, 0.0)) + min(max(hq.x, hq.y), 0.0) - 4.0;
    float de = min(dq, dh);
    vec4 fn = texture(uDetail, sxz * 0.41 + t * vec2(-0.012, 0.007));
    vec4 fn2 = texture(uDetail, sxz * 0.093 + t * vec2(0.004, 0.003));
    float band = 1.0 - smoothstep(0.0, 0.2 + fn2.g * fn2.g * 2.2, de);
    float foam = clamp(band * smoothstep(0.5, 0.68, fn.a * 0.55 + fn.r * 0.25 + fn2.g * 0.3
        + band * 0.2), 0.0, 1.0) * step(-0.3, de);
    float scum = (1.0 - smoothstep(0.0, 5.0, de)) * smoothstep(0.4, 0.7, fn2.g);

    vec3 alb = vec3(0.0045, 0.013, 0.017);
    alb = mix(alb, vec3(0.03, 0.04, 0.034), scum * 0.6);
    alb = mix(alb, vec3(0.3, 0.32, 0.3), foam * 0.7);

    // ---- wind structure: broad cat's-paw patches between calmer slicks ----
    vec4 fn3 = texture(uDetail, sxz * 0.0123 + t * vec2(0.0016, 0.0011));
    float gust = smoothstep(0.38, 0.62, fn2.g * 0.45 + fn3.g * 0.75 - 0.1);
    float swell = sin(dot(sxz, vec2(-0.118, 0.05)) - t * 0.55 + fn3.a * 5.0) * 0.5 + 0.5;
    nxz = nxz * mix(0.4, 1.35, gust) + vec2(-0.92, 0.39) * (swell - 0.5) * 0.07;
    float spark = mix(0.55, 1.0, swell) * mix(1.0, 0.6, gust);

    vec3 n = normalize(vec3(nxz.x, 1.0, nxz.y));
    vec3 toCamera = normalize(-vToCamera);
    float rough = mix(mix(0.10, 0.32, smoothstep(12.0, 380.0, sd)), 0.55, foam);

    vec3 toSun = normalize(uScene.SunDir.xyz);
    vec3 f0 = vec3(0.02);
    vec3 diffuseDirect = vec3(0.0);
    vec3 specularDirect = jiDirectLight(n, toCamera, toSun, alb, rough, 0.0,
        uScene.SunColor.rgb, diffuseDirect);
    vec3 diffuseIbl = jiDiffuseIbl(uEnvMap, n, rough) * alb * JI_SKY_LIGHT;
    vec3 specularIbl = jiSpecularIbl(uEnvMap, n, toCamera, rough, f0) * spark * JI_SKY_SPECULAR
        * vec3(1.0, 0.97, 0.92);
    vec3 color = diffuseIbl + specularIbl + diffuseDirect + specularDirect;
    // Sun glitter on the swell crests (the reference's "----" highlight).
    float glitter = pow(max(dot(reflect(-toCamera, n), toSun), 0.0), 220.0) * spark;
    color += uScene.SunColor.rgb * glitter * 12.0;

    float haze = 1.0 - exp(-max(sd - 20.0, 0.0) * 0.0016);
    color = mix(color, vec3(0.055, 0.070, 0.095), haze * 0.6);
    OutColor = vec4(max(color, vec3(0.0)), 1.0);
}
)GLSL";

// ==============================================================================================
// 6) Weather VFX: rain streaks, splashes, soft particles, tracers, decals (5826-6060)
// ==============================================================================================

inline constexpr const char* KVfxVertex = R"GLSL(
layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vColor;
layout(location = 2) out vec3 vWorldPos;
layout(location = 3) out float vViewDepth;
layout(location = 4) out float vType;

// Three generation modes share one pipeline pair:
//   mode 0 : a `JimaoParticle` record from the Set 0 SSBO (billboard / beam / decal)
//   mode 1 : a 4096-instance procedural RAIN streak, culled inside the frame's interior volumes
//   mode 2 : a 512-instance procedural ground SPLASH ring that expands and fades
void main()
{
    vec2 corner = vec2(((gl_VertexIndex & 1) != 0) ? 1.0 : -1.0,
        ((gl_VertexIndex & 2) != 0) ? 1.0 : -1.0);
    uint mode = uPush.BatchParams.z;

    vec3 world = vec3(0.0);
    vec3 rgb = vec3(1.0);
    float alpha = 1.0;
    float type = 0.0;

    if (mode == 1u)
    {
        // ---- rain: a hash-scattered column around the camera, falling with gravity + wind ----
        uint i = uint(gl_InstanceIndex);
        vec3 h = jiHash33(vec3(float(i) * 0.731, 3.17, 11.0));
        float speed = 11.0 + 6.0 * h.x;
        vec3 centre = vec3(uScene.CameraPos.x + (h.x - 0.5) * 46.0, 0.0,
            uScene.CameraPos.z + (h.z - 0.5) * 46.0);
        centre.y = 17.0 - mod(float(i) * 0.37 + uScene.Weather.x * speed, 17.0);
        // Interior volumes shed no rain: the streak collapses out of the clip volume instead of
        // being shaded behind a roof.
        if (jiInteriorAmount(centre) > 0.5)
        {
            gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
            vUV = vec2(0.0);
            vColor = vec4(0.0);
            vWorldPos = centre;
            vViewDepth = 0.0;
            vType = 4.0;
            return;
        }
        vec3 streakDir = normalize(vec3(-0.26, -1.0, 0.12));
        vec3 side = normalize(cross(streakDir, normalize(uScene.CameraForward.xyz))
            + vec3(1e-4, 0.0, 0.0));
        float len = 0.55 + 0.60 * h.y;
        world = centre + streakDir * (corner.y * len) + side * (corner.x * 0.022);
        rgb = mix(vec3(0.62, 0.72, 0.86), vec3(0.92, 0.94, 1.0), h.y);
        alpha = (0.18 + 0.34 * uScene.Weather.y) * (0.55 + 0.45 * h.z);
        type = 4.0;
    }
    else if (mode == 2u)
    {
        // ---- splash: an expanding ring on the apron around the camera ----
        uint i = uint(gl_InstanceIndex);
        vec3 h = jiHash33(vec3(float(i) * 0.517, 7.7, 2.3));
        vec2 offset = vec2((h.y - 0.5) * 34.0, (h.z - 0.5) * 34.0);
        vec3 centre = vec3(uScene.CameraPos.x + offset.x, 0.015, uScene.CameraPos.z + offset.y);
        float phase = fract(uScene.Weather.x * (0.9 + 0.6 * h.x) + h.y * 7.0);
        float size = 0.10 + 0.34 * phase;
        world = centre + vec3(corner.x, 0.0, corner.y) * size;
        rgb = vec3(0.70, 0.78, 0.90);
        alpha = (1.0 - phase) * (1.0 - phase) * (0.16 + 0.34 * uScene.Weather.y);
        type = 5.0;
    }
    else
    {
        uint index = uint(gl_InstanceIndex);
        JimaoParticle p = uParticleBlock.Particles[index];
        vec3 centre = p.PosSize.xyz;
        float size = p.PosSize.w;
        vec3 axis = normalize(p.AxisRoll.xyz + vec3(0.0, 1e-4, 0.0));
        float roll = p.AxisRoll.w;
        type = p.Params.y;
        float beamLen = max(p.Params.w, 0.01);
        rgb = p.ColorHdr.rgb;
        alpha = p.ColorHdr.a;

        vec3 right;
        vec3 up;
        if (type > 2.5 && type < 3.5)
        {
            // Tracer beam: a camera-facing ribbon stretched along the velocity axis.
            right = normalize(cross(axis, normalize(uScene.CameraForward.xyz)) + vec3(1e-4, 0.0, 0.0));
            up = axis;
        }
        else if (type > 3.5)
        {
            // Decal: lay the quad on the surface plane using the supplied normal.
            right = normalize(cross(axis, vec3(0.0, 1.0, 0.0)) + vec3(1e-4, 0.0, 0.0));
            up = normalize(cross(right, axis));
        }
        else
        {
            // Billboard, rolled about the view axis.
            right = uScene.CameraRight.xyz;
            up = uScene.CameraUp.xyz;
            float c = cos(roll);
            float s = sin(roll);
            vec3 r2 = right * c + up * s;
            up = up * c - right * s;
            right = r2;
        }
        float stretch = (type > 2.5 && type < 3.5) ? beamLen : 1.0;
        world = centre + right * (corner.x * size) + up * (corner.y * size * stretch);
    }

    vUV = corner * 0.5 + 0.5;
    vColor = vec4(rgb, alpha);
    vWorldPos = world;
    vType = type;
    vViewDepth = -(uScene.View * vec4(world, 1.0)).z;
    gl_Position = uScene.ViewProj * vec4(world, 1.0);
}
)GLSL";

inline constexpr const char* KVfxFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vColor;
layout(location = 2) in vec3 vWorldPos;
layout(location = 3) in float vViewDepth;
layout(location = 4) in float vType;

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;

layout(location = 0) out vec4 OutColor;

float jiLinearDepth(float ndcDepth)
{
    float nearZ = uScene.CameraUp.w;
    float farZ = uScene.SunDir.w;
    float a = nearZ / (farZ - nearZ);
    float b = farZ * nearZ / (farZ - nearZ);
    return b / max(ndcDepth + a, 1.0e-6);
}

void main()
{
    vec2 uv = vUV;
    vec2 d = uv * 2.0 - 1.0;
    float r = length(d);
    float shape = 1.0;
    vec3 rgb = vColor.rgb;
    float alpha = vColor.a;

    if (vType < 1.5)
    {
        // Smoke / fire: a soft radial puff with a breathing, noisy edge.
        shape = smoothstep(1.0, 0.05, r);
        shape *= 0.55 + 0.45 * jiValueNoise(uv * 5.0 + uScene.Weather.x * 0.3);
    }
    else if (vType < 2.5)
    {
        // Additive spark: a tight core plus a four-point star.
        float core = smoothstep(1.0, 0.0, r * 2.2);
        float star = smoothstep(0.06, 0.0, min(abs(d.x), abs(d.y))) * smoothstep(1.0, 0.0, r);
        shape = core + star * 0.8;
    }
    else if (vType < 3.5)
    {
        // Tracer: a hot core that fades along the beam and across its width.
        float across = 1.0 - abs(uv.x * 2.0 - 1.0);
        float along = smoothstep(0.0, 0.35, uv.y) * smoothstep(1.0, 0.55, uv.y);
        shape = pow(across, 3.0) * along;
    }
    else if (vType < 4.5)
    {
        // Rain streak: a thin, soft-edged line with a brighter head.
        float across = 1.0 - abs(uv.x * 2.0 - 1.0);
        shape = pow(across, 2.2) * smoothstep(0.0, 0.22, uv.y) * smoothstep(1.0, 0.55, uv.y);
    }
    else if (vType < 5.5)
    {
        // Splash ring: an expanding annulus on the apron.
        float rr = length(uv * 2.0 - 1.0);
        shape = smoothstep(0.35, 0.0, abs(rr - 0.72)) * smoothstep(1.0, 0.9, rr);
    }
    else
    {
        // Decal: an impact crater disc with a ragged rim, dark and opaque.
        float rim = smoothstep(1.0, 0.62, r);
        shape = rim * (0.65 + 0.35 * jiValueNoise(uv * 9.0));
        rgb *= 0.35;
        alpha = max(alpha, 0.85) * shape;
        OutColor = vec4(rgb, alpha);
        return;
    }

    // ---- soft particle: fade against the opaque depth so smoke never cuts a hard silhouette ----
    vec2 screenUV = gl_FragCoord.xy * uScene.ScreenParams.zw;
    float sceneZ = jiLinearDepth(texture(uSceneDepth, screenUV).r);
    float soft = clamp((sceneZ - vViewDepth) / max(0.35, vColor.a * 1.5), 0.0, 1.0);
    alpha *= soft;

    OutColor = vec4(rgb * shape * alpha, shape * alpha);
}
)GLSL";

// ==============================================================================================
// 7) Parallax holosight + cross-star muzzle flash (5940-6016)
// ==============================================================================================

inline constexpr const char* KHolosightFragment = R"GLSL(
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vTangent;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec3 vToCamera;
layout(location = 6) in float vViewDepth;

layout(set = 0, binding = 4) uniform sampler2D uNoise;
layout(location = 0) out vec4 OutColor;

void main()
{
    vec3 worldNormal = normalize(vNormal);
    vec3 toCamera = normalize(vToCamera);
    float ndv = max(dot(worldNormal, toCamera), 0.0);

    // Dual-colour coating: a green reflective pass and a red transmitted pass, split by Fresnel.
    float fresnel = pow(1.0 - ndv, 3.0);
    vec3 coating = mix(vec3(0.05, 0.35, 0.22), vec3(0.45, 0.10, 0.02), fresnel);

    // True-infinity parallax: express the view ray in the lens' OWN frame (the interpolated normal /
    // tangent are the housing's world axes), then shift the reticle by the in-plane component. Because
    // the reticle is collimated it stays locked to the target the weapon points at while the housing
    // moves -- exactly the reference's 5940-5985 behaviour, with no extra matrix.
    vec3 nAxis = normalize(vNormal);
    vec3 tAxis = normalize(vTangent.xyz - nAxis * dot(nAxis, vTangent.xyz));
    vec3 bAxis = cross(nAxis, tAxis) * (vTangent.w < 0.0 ? -1.0 : 1.0);
    vec3 localToCamera = vec3(dot(toCamera, tAxis), dot(toCamera, bAxis), dot(toCamera, nAxis));
    vec2 parallax = localToCamera.xy / max(abs(localToCamera.z), 0.15) * 0.06;

    vec2 uv = vUV * 2.0 - 1.0 - parallax;
    float r = length(uv);
    float dotCore = smoothstep(0.045, 0.012, r);
    float ring = smoothstep(0.012, 0.0, abs(r - 0.30)) * 0.85;
    float ticks = 0.0;
    for (int i = 0; i < 4; ++i)
    {
        float a = float(i) * 1.5707963;
        vec2 dir = vec2(cos(a), sin(a));
        float seg = abs(dot(uv, dir));
        float perp = abs(dot(uv, vec2(-dir.y, dir.x)));
        ticks += smoothstep(0.006, 0.0, perp) * smoothstep(0.46, 0.30, seg) * step(0.24, seg);
    }
    ticks = clamp(ticks, 0.0, 1.0);
    float vignette = smoothstep(0.92, 0.62, r);
    float emission = (dotCore * 6.5 + ring * 1.6 + ticks * 1.1) * vignette;

    // A collimated reticle stays readable at any range: the coating only eases off very slightly.
    float rangeFade = clamp(1.0 - vViewDepth * 0.02, 0.65, 1.0);
    vec3 color = coating * vignette * 0.55 * rangeFade + vec3(1.0, 0.16, 0.10) * emission;
    float alpha = clamp(vignette * 0.55 + emission, 0.0, 1.0);
    // The glass is tinted, never a flat cut-out: premultiplied so the reticle blooms additively.
    OutColor = vec4(color * alpha, alpha);
}
)GLSL";

inline constexpr const char* KMuzzleFlashFragment = R"GLSL(
layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUV;
layout(location = 3) in vec4 vTangent;
layout(location = 4) in vec4 vColor;
layout(location = 5) in vec3 vToCamera;
layout(location = 6) in float vViewDepth;

layout(set = 0, binding = 4) uniform sampler2D uNoise;
layout(location = 0) out vec4 OutColor;

void main()
{
    vec2 d = vUV * 2.0 - 1.0;
    float r = length(d);
    float seed = uScene.MuzzlePos.w;
    float spin = seed * 6.2831853;
    float c = cos(spin);
    float s = sin(spin);
    vec2 dr = vec2(d.x * c - d.y * s, d.x * s + d.y * c);

    // Cross star: two crossed blades with a hot, ragged core (the reference's 5985-6016 flash).
    float bladeA = smoothstep(0.09, 0.0, abs(dr.y)) * smoothstep(1.0, 0.0, abs(dr.x));
    float bladeB = smoothstep(0.09, 0.0, abs(dr.x)) * smoothstep(1.0, 0.0, abs(dr.y));
    float bladeC = smoothstep(0.055, 0.0, abs(dr.x * 0.7071 + dr.y * 0.7071))
        * smoothstep(0.8, 0.0, abs(dr.x * 0.7071 - dr.y * 0.7071));
    float core = smoothstep(0.34, 0.0, r);
    float flicker = 0.75 + 0.25 * jiValueNoise(vec2(seed * 41.0, seed * 17.0));
    float intensity = (core * 1.6 + bladeA * 1.1 + bladeB * 1.1 + bladeC * 0.7) * flicker;

    vec3 color = mix(vec3(1.0, 0.55, 0.16), vec3(1.0, 0.92, 0.70), clamp(core, 0.0, 1.0));
    // The flash card lives in weapon space: fade it with the view depth so a distant shot dims.
    float rangeFade = clamp(1.0 - vViewDepth * 0.06, 0.25, 1.0);
    color *= intensity * (1.2 + 6.0 * uScene.Weather.w) * rangeFade;
    OutColor = vec4(color, intensity);
}
)GLSL";


// ==============================================================================================
// The SHADOW vertex stage
// ==============================================================================================
//
// The depth-only sun pass needs its OWN projection: it renders into the light's orthographic
// frustum while everything else renders into the camera. Sharing `KSceneVertex` meant the "shadow
// map" was really a depth image of the CAMERA, so every light-space lookup compared against
// nonsense and no surface was ever shadowed.
inline constexpr const char* KShadowVertex = R"GLSL(
layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUV;
layout(location = 3) in vec4 InTangent;
layout(location = 5) in vec4 InColor;
layout(location = 6) in uvec4 InBoneIndices;
layout(location = 7) in vec4 InBoneWeights;

void main()
{
    vec3 localPos = InPosition;
    if ((uPush.ObjectParams.z & 1u) != 0u)
    {
        uint base = uPush.ObjectParams.y;
        mat4 skin = mat4(0.0);
        for (int i = 0; i < 4; ++i)
        {
            float w = InBoneWeights[i];
            if (w <= 0.0)
            {
                continue;
            }
            uint idx = min(InBoneIndices[i], 1023u);
            skin += uSkinBlock.SkinMatrices[base + idx] * w;
        }
        localPos = (skin * vec4(localPos, 1.0)).xyz;
    }
    vec4 world = uPush.Model * vec4(localPos, 1.0);
    // The vertex layout is SHARED with the other scene pipelines, so every attribute must stay live:
    // one the compiler optimises away makes the pipeline's vertex input state reference an
    // unconsumed location, which the validation layer reports. Scaling by a tiny epsilon keeps the
    // depth unchanged while forcing the loads.
    vec3 keepAlive = (InNormal + vec3(InUV, InTangent.x) + InColor.rgb) * 1e-30;
    gl_Position = uScene.ShadowMatrix * world + vec4(keepAlive, 0.0);
}
)GLSL";

// ==============================================================================================
// 8) The 2D vector HUD
// ==============================================================================================

inline constexpr const char* KHudVertex = R"GLSL(
layout(location = 0) out vec2 vUV;
layout(location = 1) out vec2 vPixel;
layout(location = 2) out vec4 vColor;
layout(location = 3) flat out vec4 vParams0;
layout(location = 4) flat out vec4 vParams1;
layout(location = 5) flat out vec4 vParams2;

void main()
{
    uint index = uint(gl_InstanceIndex);
    JimaoHud h = uHudBlock.Huds[index];
    // SIX VERTICES, TWO REAL TRIANGLES.
    //
    // The draw is `Draw(6, instances)` -- a triangle LIST -- but the corner used to come from
    // `gl_VertexIndex & 1 / & 2`, which only describes four corners: vertices 4 and 5 wrapped back
    // to (0,0) and (1,0), so the second triangle did not tile the rectangle. Every HUD quad
    // (panels, bars, glyphs) was drawn as two overlapping halves with corners missing, which is what
    // sliced the results panel along its diagonals. A triangle list needs an explicit table.
    const vec2 kQuadCorners[6] = vec2[6](
        vec2(0.0, 0.0), vec2(1.0, 0.0), vec2(0.0, 1.0),
        vec2(0.0, 1.0), vec2(1.0, 0.0), vec2(1.0, 1.0));
    vec2 uv01 = kQuadCorners[gl_VertexIndex % 6];
    float type = h.Params1.x;
    vec2 pixel;
    if (type > 0.5 && type < 1.5)
    {
        // Line: Rect = (centreX, centreY, halfLength, halfWidth), Params1.yz = unit direction.
        vec2 dir = normalize(h.Params1.yz + vec2(1e-4, 0.0));
        vec2 perp = vec2(-dir.y, dir.x);
        pixel = h.Rect.xy + dir * ((uv01.x * 2.0 - 1.0) * h.Rect.z)
            + perp * ((uv01.y * 2.0 - 1.0) * h.Rect.w);
    }
    else if (type > 1.5 && type < 2.5)
    {
        // RingArc: Rect = (centreX, centreY, radius, thickness); the quad is the ring's bbox.
        float extent = h.Rect.z + h.Rect.w;
        pixel = h.Rect.xy + (uv01 * 2.0 - 1.0) * extent;
    }
    else
    {
        // FilledRect / Text: Rect = (x, y, width, height) in pixels.
        pixel = h.Rect.xy + uv01 * h.Rect.zw;
    }

    vUV = uv01;
    vPixel = pixel;
    vColor = h.Color;
    vParams0 = h.Params0;
    vParams1 = h.Params1;
    vParams2 = h.Params2;
    // Pixel space (origin top-left, y down) -> Vulkan NDC (y down).
    vec2 ndc = vec2(pixel.x / uScene.ScreenParams.x * 2.0 - 1.0,
        pixel.y / uScene.ScreenParams.y * 2.0 - 1.0);
    gl_Position = vec4(ndc, 0.0, 1.0);
}
)GLSL";

inline constexpr const char* KHudFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(location = 1) in vec2 vPixel;
layout(location = 2) in vec4 vColor;
layout(location = 3) flat in vec4 vParams0;
layout(location = 4) flat in vec4 vParams1;
layout(location = 5) flat in vec4 vParams2;

layout(set = 0, binding = 4) uniform sampler2D uFontAtlas;
layout(location = 0) out vec4 OutColor;

void main()
{
    float type = vParams1.x;
    float coverage = 1.0;
    vec4 tint = vColor;
    if (type > 0.5 && type < 1.5)
    {
        if (vParams2.z > 0.0)
        {
            // PIXEL-ACCURATE stroke (the vector font's segments): the quad is the ribbon plus a
            // one-pixel margin, so the coverage can be derived from the real perpendicular distance
            // in pixels. The old smoothstep on the parametric UV spent most of the ribbon on the
            // ramp, which is why thin strokes looked dashed instead of solid.
            vec2 dir = normalize(vParams1.yz + vec2(1e-4, 0.0));
            vec2 perp = vec2(-dir.y, dir.x);
            float dist = abs(dot(vPixel - vParams2.xy, perp));
            coverage = clamp(vParams2.z + 0.5 - dist, 0.0, 1.0);
        }
        else
        {
            // A stroked line: the quad is already the ribbon, so only the edge needs anti-aliasing.
            coverage = 1.0 - smoothstep(0.55, 1.0, abs(vUV.y * 2.0 - 1.0));
        }
    }
    else if (type > 1.5 && type < 2.5)
    {
        // RingArc: Params1.yz = centre in pixels, Params2.x = radius, Params0.x = thickness.
        vec2 d = vPixel - vParams1.yz;
        float r = length(d);
        float ang = atan(d.y, d.x);
        float thickness = max(vParams0.x, 0.75);
        float ring = 1.0 - smoothstep(thickness * 0.5, thickness * 0.5 + 1.25, abs(r - vParams2.x));
        float a0 = vParams0.y;
        float span = vParams0.z - a0;
        if (span > 0.0)
        {
            float rel = mod(ang - a0, JI_TAU);
            rel = rel > span ? span + 1.0 : rel;
            coverage = ring * step(rel, span);
        }
        else
        {
            coverage = ring;
        }
    }
    else if (type > 2.5)
    {
        // Text: the 5x7 glyph atlas cell this instance addresses.
        //
        // `texelFetch` on an explicitly computed integer texel, never a filtered `texture()` lookup:
        // the glyph box is 11x15 texels drawn into an 11x15 pixel quad, and any fractional sampling
        // coordinate at the box edge blends the bottom bar of an `E` away with the empty margin --
        // which turns whole lines of HUD text into "the wrong letters".
        ivec2 base = ivec2(floor(vParams2.xy * 128.0 + 0.5));
        ivec2 span = ivec2(floor(vParams2.zw * 128.0 + 0.5));
        ivec2 local = ivec2(clamp(vUV, vec2(0.0), vec2(0.9999)) * vec2(span));
        local = clamp(local, ivec2(0), max(span - ivec2(1), ivec2(0)));
        coverage = texelFetch(uFontAtlas, base + local, 0).a;
        if (coverage < 0.02)
        {
            discard;
        }
    }
    OutColor = vec4(tint.rgb, tint.a * coverage);
}
)GLSL";

// ==============================================================================================
// 9) Post-processing: half-res SSAO + ray-marched sun shafts (4360-4743)
// ==============================================================================================

inline constexpr const char* KSsaoVolumeFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uDepth;
layout(set = 0, binding = 5) uniform sampler2D uNoise;
layout(set = 0, binding = 6) uniform sampler2D uShadowMap;
layout(location = 0) out vec4 OutColor;

vec3 jiViewPosition(vec2 uv, float rawDepth)
{
    float nearZ = uScene.CameraUp.w;
    float farZ = uScene.SunDir.w;
    float a = nearZ / (farZ - nearZ);
    float b = farZ * nearZ / (farZ - nearZ);
    float viewZ = -b / max(rawDepth + a, 1.0e-6);
    vec2 ndc = uv * 2.0 - 1.0;
    float tanHalf = uScene.CameraForward.w;
    float aspect = uScene.CameraRight.w;
    return vec3(ndc.x * (-viewZ) * tanHalf * aspect, -ndc.y * (-viewZ) * tanHalf, viewZ);
}
vec3 jiWorldFromView(vec3 viewPos)
{
    mat3 basis = mat3(uScene.CameraRight.xyz, uScene.CameraUp.xyz, -uScene.CameraForward.xyz);
    return uScene.CameraPos.xyz + basis * viewPos;
}

void main()
{
    float rawDepth = texture(uDepth, vUV).r;
    vec3 viewPos = jiViewPosition(vUV, rawDepth);
    vec3 worldPos = jiWorldFromView(viewPos);
    vec3 normalVS = normalize(cross(dFdx(viewPos), dFdy(viewPos)));
    if (dot(normalVS, -viewPos) < 0.0)
    {
        normalVS = -normalVS;
    }

    // ---- hemisphere SSAO: 12 taps on a golden-angle spiral, radius-scaled by depth ----
    float radius = 0.9;
    float ao = 0.0;
    float rot = jiIgn(gl_FragCoord.xy * 1.7) * JI_TAU;
    for (int i = 0; i < 12; ++i)
    {
        float fi = float(i);
        float ang = fi * 2.39996323 + rot;
        float rad = sqrt((fi + 0.5) / 12.0);
        vec3 dirVS = vec3(cos(ang) * rad, sin(ang) * rad, sqrt(max(1.0 - rad * rad, 0.0)));
        if (dot(dirVS, normalVS) < 0.0)
        {
            dirVS = -dirVS;
        }
        vec3 sampleVS = viewPos + dirVS * radius;
        vec4 clip = uScene.ViewProj * vec4(jiWorldFromView(sampleVS), 1.0);
        vec2 suv = clip.xy / max(clip.w, 1e-4) * 0.5 + 0.5;
        float sceneZ = jiViewPosition(suv, texture(uDepth, suv).r).z;
        // The sample is occluded when real geometry sits IN FRONT of it (a greater view-space z).
        float occluder = step(sampleVS.z + 0.02, sceneZ);
        float depthFade = 1.0 - clamp(abs(sceneZ - sampleVS.z) / (radius * 3.0), 0.0, 1.0);
        ao += occluder * depthFade;
    }
    ao = 1.0 - ao / 12.0;
    ao = pow(clamp(ao, 0.0, 1.0), 1.6);

    // ---- ray-marched sun shafts (16 steps, blue-noise jittered), interior boxes thicken the dust ----
    vec3 toCamera = normalize(uScene.CameraPos.xyz - worldPos);
    vec3 sunColor = uScene.SunColor.rgb;
    vec3 inscatter = vec3(0.0);
    float maxDist = min(length(viewPos), 70.0);
    float jitter = jiHash12(gl_FragCoord.xy + uScene.Weather.x);
    const int KSteps = 16;
    float stepLen = maxDist / float(KSteps);
    vec3 marchDir = normalize(worldPos - uScene.CameraPos.xyz);
    for (int i = 0; i < KSteps; ++i)
    {
        float t = (float(i) + jitter) * stepLen;
        vec3 p = uScene.CameraPos.xyz + marchDir * t;
        float heightFog = exp(-max(p.y, 0.0) * 0.16);
        float dust = mix(1.0, 6.0, jiInteriorAmount(p));
        float density = heightFog * dust * (0.35 + 0.65 * uScene.Weather.y);
        float visibility = jiSunVisibility(uShadowMap, p);
        // Henyey-Greenstein-ish forward lobe: the shafts are brightest looking toward the sun.
        float forward = pow(max(dot(marchDir, -normalize(uScene.SunDir.xyz)), 0.0), 3.0);
        inscatter += sunColor * visibility * density * stepLen * (0.04 + 0.55 * forward);
    }
    inscatter *= 0.012;

    OutColor = vec4(ao, inscatter.r, inscatter.g, inscatter.b);
}
)GLSL";

inline constexpr const char* KBloomDownFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uSource;
layout(location = 0) out vec4 OutColor;

vec3 jiPrefilter(vec3 c, float threshold)
{
    float l = jiLuma(c);
    float knee = max(threshold * 0.5, 1e-4);
    float soft = clamp(l - threshold + knee, 0.0, 2.0 * knee);
    soft = soft * soft / (4.0 * knee);
    float contribution = max(soft, l - threshold) / max(l, 1e-4);
    return c * contribution;
}

void main()
{
    // 13-tap Karis-weighted downsample (the COD filter): no fireflies, no flicker.
    vec2 texel = uPush.PostParams0.zw;
    vec2 uv = vUV;
    vec3 a = texture(uSource, uv + texel * vec2(-1.0, -1.0)).rgb;
    vec3 b = texture(uSource, uv + texel * vec2(0.0, -1.0)).rgb;
    vec3 c = texture(uSource, uv + texel * vec2(1.0, -1.0)).rgb;
    vec3 d = texture(uSource, uv + texel * vec2(-1.0, 0.0)).rgb;
    vec3 e = texture(uSource, uv).rgb;
    vec3 f = texture(uSource, uv + texel * vec2(1.0, 0.0)).rgb;
    vec3 g = texture(uSource, uv + texel * vec2(-1.0, 1.0)).rgb;
    vec3 h = texture(uSource, uv + texel * vec2(0.0, 1.0)).rgb;
    vec3 i = texture(uSource, uv + texel * vec2(1.0, 1.0)).rgb;
    vec3 j = texture(uSource, uv + texel * vec2(-2.0, -2.0)).rgb;
    vec3 k = texture(uSource, uv + texel * vec2(0.0, -2.0)).rgb;
    vec3 l = texture(uSource, uv + texel * vec2(2.0, -2.0)).rgb;
    vec3 m = texture(uSource, uv + texel * vec2(-2.0, 2.0)).rgb;
    vec3 n = texture(uSource, uv + texel * vec2(2.0, 2.0)).rgb;

    vec3 g0 = (a + b + d + e) * 0.25;
    vec3 g1 = (b + c + e + f) * 0.25;
    vec3 g2 = (d + e + g + h) * 0.25;
    vec3 g3 = (e + f + h + i) * 0.25;
    vec3 g4 = (j + k + e + d) * 0.25;
    vec3 g5 = (k + l + f + e) * 0.25;
    vec3 g6 = (d + e + m + j) * 0.25;
    vec3 g7 = (e + f + n + i) * 0.25;

    float w0 = 0.5 / (1.0 + jiLuma(g0));
    float w1 = 0.5 / (1.0 + jiLuma(g1));
    float w2 = 0.5 / (1.0 + jiLuma(g2));
    float w3 = 0.5 / (1.0 + jiLuma(g3));
    float w4 = 0.125 / (1.0 + jiLuma(g4));
    float w5 = 0.125 / (1.0 + jiLuma(g5));
    float w6 = 0.125 / (1.0 + jiLuma(g6));
    float w7 = 0.125 / (1.0 + jiLuma(g7));
    vec3 result = (g0 * w0 + g1 * w1 + g2 * w2 + g3 * w3 + g4 * w4 + g5 * w5 + g6 * w6 + g7 * w7)
        / max(w0 + w1 + w2 + w3 + w4 + w5 + w6 + w7, 1e-4);
    result = jiPrefilter(result, uPush.PostParams0.x);
    OutColor = vec4(result, 1.0);
}
)GLSL";

inline constexpr const char* KBloomUpFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uSource;
layout(location = 0) out vec4 OutColor;

void main()
{
    // 9-tap tent upsample; the pipeline blends ADDITIVE into the next-larger level.
    vec2 texel = uPush.PostParams0.zw;
    vec3 sum = texture(uSource, vUV).rgb * 4.0;
    sum += texture(uSource, vUV + vec2(-texel.x, 0.0)).rgb * 2.0;
    sum += texture(uSource, vUV + vec2(texel.x, 0.0)).rgb * 2.0;
    sum += texture(uSource, vUV + vec2(0.0, -texel.y)).rgb * 2.0;
    sum += texture(uSource, vUV + vec2(0.0, texel.y)).rgb * 2.0;
    sum += texture(uSource, vUV + vec2(-texel.x, -texel.y)).rgb;
    sum += texture(uSource, vUV + vec2(texel.x, -texel.y)).rgb;
    sum += texture(uSource, vUV + vec2(-texel.x, texel.y)).rgb;
    sum += texture(uSource, vUV + vec2(texel.x, texel.y)).rgb;
    OutColor = vec4(sum / 16.0 * uPush.PostParams0.x, 1.0);
}
)GLSL";

inline constexpr const char* KToneMapFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uHdr;
layout(set = 0, binding = 5) uniform sampler2D uAoVolume;
layout(set = 0, binding = 6) uniform sampler2D uBloom;
layout(location = 0) out vec4 OutColor;

void main()
{
    vec3 hdr = texture(uHdr, vUV).rgb;
    vec4 aov = texture(uAoVolume, vUV);
    vec3 bloom = texture(uBloom, vUV).rgb;

    float ao = mix(1.0, aov.r, 0.85);
    vec3 volumetric = aov.gba;

    // Bloom is a broad additive term, so a blue sky makes it a blue VEIL over the whole frame.
    // Lower and warm-tinted: the glow stays around the sun instead of tinting the shadows.
    vec3 color = hdr * mix(0.55, 1.0, ao) + bloom * vec3(0.26) * vec3(1.08, 1.0, 0.90) + volumetric;

    // ---- procedural sun glare + lens ghosts (only when the sun is on screen) ----
    vec4 sunClip = uScene.ViewProj * vec4(uScene.CameraPos.xyz + uScene.SunDir.xyz * 800.0, 1.0);
    vec2 sunUV = sunClip.xy / max(sunClip.w, 1e-4) * 0.5 + 0.5;
    float sunOnScreen = step(0.0, sunUV.x) * step(sunUV.x, 1.0) * step(0.0, sunUV.y)
        * step(sunUV.y, 1.0);
    float dSun = length((vUV - sunUV) * vec2(uScene.ScreenParams.x / max(uScene.ScreenParams.y, 1.0), 1.0));
    color += uScene.SunColor.rgb * exp(-dSun * 5.5) * 0.26 * sunOnScreen;
    vec2 ghostUV = (vUV - 0.5) * -1.0 + 0.5;
    float dGhost = length((vUV - ghostUV) * vec2(1.0, 1.0));
    color += uScene.SunColor.rgb * 0.022 * exp(-dGhost * 16.0) * sunOnScreen;

    // ---- cool/warm split-tone, vignette, damage pulse, low-health desaturation ----
    //  .8 rather than 1.15: the LDR target is sRGB now, so the display finally applies the real

    // transfer curve and the old exposure (tuned against a mis-encoded, too-dark image) over-brightened

    // every frame into a milky blue wash.

    float exposure = uScene.PostParams.x * 0.80;
    color *= exposure;
    color = mix(color, color * vec3(0.98, 1.0, 1.02), 0.10);
    float damage = uScene.PostParams.y;
    float low = uScene.PostParams.z;

    vec2 centered = vUV * 2.0 - 1.0;
    float vignette = 1.0 - dot(centered, centered) * (0.22 + 0.30 * low + 0.35 * damage);
    color *= clamp(vignette, 0.0, 1.0);

    float grey = jiLuma(color);
    color = mix(color, vec3(grey) * vec3(1.02, 0.99, 0.96), low * 0.55);

    // ---- ACES / AgX blend: ACES keeps the contrast, AgX holds the fire highlights ----
    vec3 mappedAces = jiAcesTone(color, 1.0);
    vec3 mappedAgx = jiAgxTone(color, 1.0);
    vec3 mapped = mix(mappedAces, mappedAgx, 0.55);



    // ---- display-referred grade: contrast + saturation, applied AFTER the tone curve ----

    mapped = pow(jiSaturate3(mapped), vec3(1.18));

    float graded = jiLuma(mapped);

    mapped = mix(vec3(graded), mapped, 1.14);

    // ---- film grain + blue-noise dither (kills 8-bit banding in the night gradients) ----
    float grain = (jiHash12(gl_FragCoord.xy + uScene.MiscParams.z * 37.0) - 0.5);
    mapped += grain * 0.018;
    mapped += (jiIgn(gl_FragCoord.xy) - 0.5) / 255.0;

    // ---- damage: a red rim pulse ---- 
    float rim = smoothstep(0.35, 1.15, length(centered));
    mapped = mix(mapped, vec3(0.42, 0.02, 0.02), rim * damage * 0.75);

    // ---- screen fade for the title / results cards ----
    mapped = mix(mapped, vec3(0.0), clamp(uScene.PostParams.w, 0.0, 1.0));
    OutColor = vec4(jiSaturate3(mapped), 1.0);
}
)GLSL";

inline constexpr const char* KFxaaFragment = R"GLSL(
layout(location = 0) in vec2 vUV;
layout(set = 0, binding = 4) uniform sampler2D uSource;
layout(location = 0) out vec4 OutColor;

void main()
{
    vec2 texel = uPush.PostParams0.zw;
    vec3 rgbM = texture(uSource, vUV).rgb;
    vec3 rgbNW = texture(uSource, vUV + vec2(-texel.x, -texel.y)).rgb;
    vec3 rgbNE = texture(uSource, vUV + vec2(texel.x, -texel.y)).rgb;
    vec3 rgbSW = texture(uSource, vUV + vec2(-texel.x, texel.y)).rgb;
    vec3 rgbSE = texture(uSource, vUV + vec2(texel.x, texel.y)).rgb;

    float lumaM = jiLuma(rgbM);
    float lumaNW = jiLuma(rgbNW);
    float lumaNE = jiLuma(rgbNE);
    float lumaSW = jiLuma(rgbSW);
    float lumaSE = jiLuma(rgbSE);
    float lumaMin = min(lumaM, min(min(lumaNW, lumaNE), min(lumaSW, lumaSE)));
    float lumaMax = max(lumaM, max(max(lumaNW, lumaNE), max(lumaSW, lumaSE)));

    if (lumaMax - lumaMin < max(0.025, lumaMax * 0.12))
    {
        OutColor = vec4(rgbM, 1.0);
        return;
    }

    vec2 dir = vec2(-((lumaNW + lumaNE) - (lumaSW + lumaSE)), ((lumaNW + lumaSW) - (lumaNE + lumaSE)));
    float dirReduce = max((lumaNW + lumaNE + lumaSW + lumaSE) * 0.03125, 1.0 / 128.0);
    float rcpDirMin = 1.0 / (min(abs(dir.x), abs(dir.y)) + dirReduce);
    dir = clamp(dir * rcpDirMin, vec2(-8.0), vec2(8.0)) * texel;

    vec3 rgbA = 0.5 * (texture(uSource, vUV + dir * (1.0 / 3.0 - 0.5)).rgb
        + texture(uSource, vUV + dir * (2.0 / 3.0 - 0.5)).rgb);
    vec3 rgbB = rgbA * 0.5 + 0.25 * (texture(uSource, vUV + dir * -0.5).rgb
        + texture(uSource, vUV + dir * 0.5).rgb);
    float lumaB = jiLuma(rgbB);
    OutColor = vec4(((lumaB < lumaMin) || (lumaB > lumaMax)) ? rgbA : rgbB, 1.0);
}
)GLSL";

// ==============================================================================================
// 10) The sky IBL bake (compute): one 256x128 equirect probe, written to a storage image
// ==============================================================================================

inline constexpr const char* KEnvBakeCompute = R"GLSL(
layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform EnvBakeBlock
{
    vec4 SunDirAndTime;
    vec4 SunColorAndFlash;
    vec4 HorizonPalette;
    vec4 HorizonAwayPalette;
} uEnv;

layout(set = 0, binding = 4) uniform sampler2D uNoise;
layout(set = 0, binding = 16, rgba16f) uniform image2D uEnvImage;

void main()
{
    ivec2 texel = ivec2(gl_GlobalInvocationID.xy);
    ivec2 extent = imageSize(uEnvImage);
    if (texel.x >= extent.x || texel.y >= extent.y)
    {
        return;
    }
    vec2 uv = (vec2(texel) + 0.5) / vec2(extent);
    vec3 dir = jiEquirectToDir(uv);

    FJimaoSkyPalette pal;
    pal.SunDir = normalize(uEnv.SunDirAndTime.xyz);
    pal.SunColor = uEnv.SunColorAndFlash.rgb;
    pal.Horizon = uEnv.HorizonPalette.rgb;
    pal.HorizonAway = uEnv.HorizonAwayPalette.rgb;
    vec3 radiance = jiSkyRadiance(uNoise, pal, normalize(dir), uEnv.SunDirAndTime.w,
        uEnv.SunColorAndFlash.w, 1.0);
    // The probe is a DIFFUSE irradiance source for the whole scene, so it is stored at a fraction of
    // the visible sky's radiance: a 1:1 copy blows every lit surface out to white once the tonemapper
    // applies the exposure curve.
    imageStore(uEnvImage, texel, vec4(radiance * 0.55, 1.0));
}
)GLSL";

} // namespace Maho::JimaoRender
