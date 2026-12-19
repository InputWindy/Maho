#version 450
// Shared reverse-Z Furthest-HZB ray stepping, GGX/cosine sampling, split-sum
// BRDF and screen vignette helpers for SSR and SSGI. UE 5.6
// SSRT/SSRTRayCast.ush, MonteCarlo.ush, RandomPCG.ush,
// RandomInterleavedGradientNoise.ush, BRDF.ush and
// ReflectionEnvironmentShared.ush. The camera basis and projection
// coefficients are the exact values the depth publication was rasterized with
// (FDepthWork), with the engine's forward-positive depth convention:
//   view = transpose(basis) * (world - camera), ndc = Projection.xy * view.xy/view.z + JitterNdc,
//   deviceZ = DepthB / view.z - DepthA,
// which is the reverse-Z Y-down transform used by KDepthCommonGlsl.glsl.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

const float SSR_PI = 3.14159265358979323846;
const float SSR_PI_HALF = 1.57079632679489661923;
const float SSR_EPSILON = 1.0e-6;

bool ssrFinite(float v) { return !isnan(v) && !isinf(v); }
bool ssrFinite(vec2 v) { return !any(isnan(v)) && !any(isinf(v)); }
bool ssrFinite(vec3 v) { return !any(isnan(v)) && !any(isinf(v)); }
bool ssrFinite(vec4 v) { return !any(isnan(v)) && !any(isinf(v)); }

// Common.ush:2257-2271 SafeSaturate: D3D saturate also maps NaN to zero, GLSL
// does not, so every screen-space value that can be NaN goes through this.
float ssrSafeSaturate(float v) {
    if (isnan(v)) return 0.0;
    if (isinf(v)) return v > 0.0 ? 1.0 : 0.0;
    return clamp(v, 0.0, 1.0);
}

// SSRTRayCast.ush:727-737 SampleScreenColor: NaNs and negative radiance are
// black (explicit tests, not min() NaN semantics).
vec3 ssrCleanRadiance(vec3 c) {
    c.x = ssrFinite(c.x) ? max(c.x, 0.0) : 0.0;
    c.y = ssrFinite(c.y) ? max(c.y, 0.0) : 0.0;
    c.z = ssrFinite(c.z) ? max(c.z, 0.0) : 0.0;
    return c;
}

float ssrLuma(vec3 c) {
    return dot(c, vec3(0.2126, 0.7152, 0.0722));
}

// ssrFullDepth* read the unmodified reverse-Z high word of one depth pair. The
// depth publication is KDepthHeaderWords followed by (low, high) per pixel.
float ssrFullDepthPixel(uvec2 p, uvec2 size) {
    uvec2 q = min(p, size - 1u);
    uint index = q.y * size.x + q.x;
    return uintBitsToFloat(reflectDepth[32u + 2u * index + 1u]);
}

float ssrFullDepthUv(vec2 uv, uvec2 size) {
    vec2 clamped = clamp(uv, vec2(0.0), vec2(1.0));
    uvec2 q = min(uvec2(floor(clamped * vec2(size))), size - 1u);
    return ssrFullDepthPixel(q, size);
}

// KGtaoIntegrateGlsl.glsl occHzbDepth: the Furthest HZB is tightly packed with
// no padding, level 0 is already ceil(W/2) x ceil(H/2) and stores the minimum
// reverse-Z value. Every level's offset is the sum of the previous level sizes.
float ssrHzbDepthPixel(uvec2 p, uint mip, uvec2 size, uint levels) {
    if (levels == 0u || reflectPyramid.length() == 0u) return ssrFullDepthPixel(p, size);
    if (mip >= levels) mip = levels - 1u;
    uvec2 levelSize = size;
    uint offset = 0u;
    for (uint m = 0u; m <= mip; ++m) {
        uvec2 next = (levelSize + 1u) >> 1u;
        if (m == mip) { levelSize = next; break; }
        offset += next.x * next.y;
        levelSize = next;
    }
    vec2 full = vec2(size);
    vec2 coordF = (vec2(p) + 0.5) * vec2(levelSize) / full;
    uvec2 coord = min(uvec2(floor(coordF)), levelSize - 1u);
    return uintBitsToFloat(reflectPyramid[offset + coord.y * levelSize.x + coord.x]);
}

float ssrHzbDepthUv(vec2 uv, uint mip, uvec2 size, uint levels) {
    vec2 clamped = clamp(uv, vec2(0.0), vec2(1.0));
    uvec2 q = min(uvec2(floor(clamped * vec2(size))), size - 1u);
    return ssrHzbDepthPixel(q, mip, size, levels);
}

// Explicit Maho thickness extension (distill section 5.3): convert the
// world-space thickness at a reverse-Z depth to a device-depth window. The
// depth publication linearizes as viewZ = DepthB / (deviceZ + DepthA), so the
// conservative window is |deviceZ(L) - deviceZ(L + thickness)|.
float ssrThicknessScale(float deviceZ, float depthA, float depthB, float thickness) {
    float linear = depthB / (deviceZ + depthA);
    if (!(linear > 0.0) || !ssrFinite(linear)) return 0.0;
    return depthB * thickness / max(linear * (linear + thickness), 1.0e-8);
}

// SSRTRayCast.ush:46-56 GetStepScreenFactorToClipAtScreenEdge in NDC. A zero
// step has no direction and is rejected by the caller.
float ssrStepScreenFactor(vec2 startNdc, vec2 stepNdc) {
    float invFactor = 0.5 * length(stepNdc);
    if (!(invFactor > 1.0e-7)) return 0.0;
    vec2 absStep = max(abs(stepNdc), vec2(1.0e-7));
    vec2 s = vec2(1.0) - max(abs(stepNdc + startNdc * invFactor) - invFactor, vec2(0.0)) / absStep;
    return clamp(min(s.x, s.y) / invFactor, 0.0, 1.0);
}

// SSRTRayCast.ush:674-681 ComputeHitVignetteFromScreenPos, with SafeSaturate.
float ssrHitVignette(vec2 screenPosNdc) {
    vec2 a = abs(screenPosNdc) * 5.0 - 4.0;
    vec2 v = vec2(ssrSafeSaturate(a.x), ssrSafeSaturate(a.y));
    return ssrSafeSaturate(1.0 - dot(v, v));
}

// RandomPCG.ush Rand3DPCG16: two Feistel MAD rounds, return the top 16 bits.
uvec3 ssrRand3DPCG16(uvec3 p) {
    uvec3 v = p;
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return v >> 16u;
}

// MonteCarlo.ush Hammersley16.
vec2 ssrHammersley16(uint index, uint count, uvec2 random) {
    float e1 = fract(float(index) / max(float(count), 1.0) + float(random.x) * (1.0 / 65536.0));
    float e2 = float((bitfieldReverse(index) >> 16u) ^ random.y) * (1.0 / 65536.0);
    return vec2(e1, clamp(e2, 0.0, 0.999999));
}

// RandomInterleavedGradientNoise.ush:11-18. The frame is the
// StateFrameIndexMod8 value, exactly like UE.
float ssrIGNFrame(vec2 uv, float frame) {
    uv += frame * (vec2(47.0, 17.0) * 0.695);
    const vec3 magic = vec3(0.06711056, 0.00583715, 52.9829189);
    return fract(magic.z * fract(dot(uv, magic.xy)));
}

// MonteCarlo.ush:11-23 Duff 2017 tangent basis. The HLSL matrix is built from
// the three basis vectors as rows, so the GLSL columns are (Tx, Ty, N).
mat3 ssrTangentBasis(vec3 tangentZ) {
    float sign = tangentZ.z >= 0.0 ? 1.0 : -1.0;
    float denominator = sign + tangentZ.z;
    if (abs(denominator) < 1.0e-6) {
        vec3 helper = abs(tangentZ.y) < 0.999 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
        vec3 tx = normalize(cross(helper, tangentZ));
        vec3 ty = cross(tangentZ, tx);
        return mat3(tx, ty, tangentZ);
    }
    float a = -1.0 / denominator;
    float b = tangentZ.x * tangentZ.y * a;
    vec3 tx = vec3(1.0 + sign * a * tangentZ.x * tangentZ.x, sign * b, -sign * tangentZ.x);
    vec3 ty = vec3(b, sign + a * tangentZ.y * tangentZ.y, -tangentZ.y);
    return mat3(tx, ty, tangentZ);
}

// MonteCarlo.ush ImportanceSampleGGX: second argument is a2 = Pow4(Roughness).
vec4 ssrImportanceSampleGGX(vec2 e, float a2) {
    float phi = 2.0 * SSR_PI * e.x;
    float ey = clamp(e.y, 0.0, 0.999999);
    float cosTheta = sqrt((1.0 - ey) / max(1.0 + (a2 - 1.0) * ey, 1.0e-7));
    cosTheta = clamp(cosTheta, 0.0, 1.0);
    float sinTheta = sqrt(max(1.0 - cosTheta * cosTheta, 0.0));
    vec3 h = vec3(sinTheta * cos(phi), sinTheta * sin(phi), cosTheta);
    float d = (cosTheta * a2 - cosTheta) * cosTheta + 1.0;
    float distribution = a2 / (SSR_PI * d * d);
    return vec4(h, distribution * cosTheta);
}

// MonteCarlo.ush:121-136 ConcentricDiskSamplingHelper.
vec3 ssrConcentricDiskHelper(vec2 e) {
    vec2 p = 2.0 * e - 0.99999994;
    vec2 a = abs(p);
    float lo = min(a.x, a.y);
    float hi = max(a.x, a.y);
    float epsilon = 5.42101086243e-20;
    float phi = (SSR_PI / 4.0) * (lo / (hi + epsilon) + 2.0 * float(a.y >= a.x));
    vec2 disk = vec2(cos(phi), sin(phi));
    const uint signMask = 0x80000000u;
    uvec2 bits = (floatBitsToUint(disk) & ~signMask) | (floatBitsToUint(p) & signMask);
    disk = uintBitsToFloat(bits);
    return vec3(disk, hi);
}

// MonteCarlo.ush:252-260 CosineSampleHemisphereConcentric (PDF = cos(theta)/pi).
vec4 ssrCosineSampleHemisphereConcentric(vec2 e) {
    vec3 result = ssrConcentricDiskHelper(e);
    float sinTheta = result.z;
    float cosTheta = sqrt(max(1.0 - sinTheta * sinTheta, 0.0));
    return vec4(result.xy * sinTheta, cosTheta, cosTheta / SSR_PI);
}

// BRDF.ush:583-604 EnvBRDFApproxLazarov.
vec2 ssrEnvBRDFApproxLazarov(float roughness, float NoV) {
    const vec4 c0 = vec4(-1.0, -0.0275, -0.572, 0.022);
    const vec4 c1 = vec4(1.0, 0.0425, 1.04, -0.04);
    vec4 r = roughness * c0 + c1;
    float a004 = min(r.x * r.x, exp2(-9.28 * NoV)) * r.x + r.y;
    return vec2(-1.04, 1.04) * a004 + r.zw;
}

vec3 ssrEnvBRDFApprox(vec3 f0, float roughness, float NoV) {
    vec2 ab = ssrEnvBRDFApproxLazarov(clamp(roughness, 0.0, 1.0), clamp(NoV, 0.0, 1.0));
    float f90 = ssrSafeSaturate(50.0 * f0.g);
    return f0 * ab.x + f90 * ab.y;
}

// ReflectionEnvironmentShared.ush:26-33 ComputeReflectionCaptureMipFromRoughness.
// CubemapMaxMip is the highest mip index (MipCount - 1).
float ssrReflectionCaptureMip(float roughness, float cubemapMaxMip) {
    float levelFrom1x1 = 1.0 - 1.2 * log2(max(roughness, 0.001));
    return clamp(cubemapMaxMip - 1.0 - levelFrom1x1, 0.0, max(cubemapMaxMip, 0.0));
}

// One reverse-Z Furthest-HZB ray. The caller supplies the exact depth
// publication camera basis and projection coefficients. Ray steps are linear
// in screen space (SSRTRayCast.ush CastScreenSpaceRay), the HZB mip rises with
// roughness and step index, and a coarse HZB indication is refined with the
// full-resolution reverse-Z depth; the final intersection is linearly
// interpolated with the previous sample (the UE TimeLerp).
//   fullResOnly: roughness < 0.1 or the SSGI style full-resolution march.
//   returns the refined hit UV and the reverse-Z depth of the hit texel.
bool ssrCastScreenRay(
    vec3 originCamRel, vec3 rayDir, float sceneDepth, float worldTMax, float rayRoughness,
    mat3 basis, vec2 projectionScale, float depthA, float depthB, vec2 jitterNdc,
    uvec2 size, uint pyramidLevels, uint numSteps, float slopeScale, float thickness,
    float stepOffset, bool fullResOnly,
    out vec2 hitUv, out float hitDepth)
{
    hitUv = vec2(0.0);
    hitDepth = 0.0;
    if (numSteps == 0u || !(sceneDepth > 0.0) || !(worldTMax > 0.0)) return false;
    if (!(abs(projectionScale.x) > 1.0e-7) || !(abs(projectionScale.y) > 1.0e-7)) return false;

    vec3 viewOrigin = transpose(basis) * originCamRel;
    vec3 viewRay = transpose(basis) * rayDir;
    if (!(viewOrigin.z > 1.0e-5)) return false;

    // UE's WorldTMax clamp plus the -0.95 near-plane limit. Forward is +Z in
    // the depth publication convention, so a ray towards the camera has
    // viewRay.z < 0 and is bounded to 95% of the origin's linear depth.
    float tMax = worldTMax;
    if (viewRay.z < 0.0) tMax = min(tMax, 0.95 * sceneDepth / max(-viewRay.z, 1.0e-6));
    if (!(tMax > 1.0e-5)) return false;

    vec3 viewEnd = viewOrigin + viewRay * tMax;
    if (!(viewEnd.z > 1.0e-5)) return false;

    vec2 startNdc = projectionScale * (viewOrigin.xy / viewOrigin.z) + jitterNdc;
    vec2 endNdc = projectionScale * (viewEnd.xy / viewEnd.z) + jitterNdc;
    vec2 startUv = startNdc * 0.5 + 0.5;
    vec2 endUv = endNdc * 0.5 + 0.5;
    float startZ = (depthB - viewOrigin.z * depthA) / viewOrigin.z;
    float endZ = (depthB - viewEnd.z * depthA) / viewEnd.z;
    vec2 stepUv = endUv - startUv;
    float stepZ = endZ - startZ;

    float clipFactor = ssrStepScreenFactor(startNdc, endNdc - startNdc);
    if (!(clipFactor > 1.0e-6)) return false;
    stepUv *= clipFactor;
    stepZ *= clipFactor;

    // CompareTolerance = max(abs(RayStep.z), (RayStart.z - RayDepth.z) * scale).
    // RayDepth.z is the device depth an offset of worldTMax along view Z would
    // produce at the origin (SSRTRayCast.ush InitScreenSpaceRayFromWorldSpace),
    // expressed with the engine's forward-positive depth convention.
    float rayDepthZ = depthB / max(viewOrigin.z + tMax, 1.0e-6) - depthA;
    float compareTolerance = max(abs(stepZ), (startZ - rayDepthZ) * slopeScale);
    compareTolerance = max(compareTolerance, 1.0e-6);

    float invSteps = 1.0 / float(numSteps);
    float tolerance = compareTolerance * invSteps;
    float startLevel = (pyramidLevels > 1u) ? 1.0 : 0.0;
    uint maxLevel = (pyramidLevels > 0u) ? (pyramidLevels - 1u) : 0u;

    for (uint i = 0u; i < numSteps; ++i) {
        float sampleTime = (stepOffset + float(i) + 1.0) * invSteps;
        vec2 uv = startUv + stepUv * sampleTime;
        float rayZ = startZ + stepZ * sampleTime;
        vec2 clampedUv = clamp(uv, vec2(0.0), vec2(1.0));
        uvec2 p = min(uvec2(floor(clampedUv * vec2(size))), size - 1u);

        bool candidate = fullResOnly;
        if (!fullResOnly) {
            float mipFloat = startLevel + 4.0 * rayRoughness * float(i) * invSteps;
            uint mip = min(uint(clamp(mipFloat, 0.0, float(maxLevel))), maxLevel);
            float hzb = ssrHzbDepthPixel(p, mip, size, pyramidLevels);
            if (hzb > 0.0) {
                float hzbThickness = ssrThicknessScale(hzb, depthA, depthB, thickness);
                float difference = hzb - rayZ;
                if (difference > 0.0 && difference < max(2.0 * tolerance, hzbThickness))
                    candidate = true;
            }
        }
        if (!candidate) continue;

        float full = ssrFullDepthPixel(p, size);
        if (!(full > 0.0)) continue;
        float fullThickness = ssrThicknessScale(full, depthA, depthB, thickness);
        float difference = full - rayZ;
        if (!(difference > 0.0) || !(difference < max(2.0 * tolerance, fullThickness)))
            continue;

        // Linear refinement against the previous sample. DepthDiff follows
        // SSRTRayCast.ush: rayZ - sceneZ; a previous far-plane sample has no
        // surface, so it interpolates to the current sample.
        float previousTime = (stepOffset + float(i)) * invSteps;
        vec2 previousUv = startUv + stepUv * previousTime;
        float previousRayZ = startZ + stepZ * previousTime;
        float previousFull = ssrFullDepthUv(previousUv, size);
        float d0 = previousFull > 0.0 ? (previousRayZ - previousFull) : 1.0e9;
        float d1 = rayZ - full;
        float denominator = abs(d0 - d1);
        float lerp = denominator > 1.0e-6 ? clamp(d0 / denominator, 0.0, 1.0) : 1.0;
        vec2 refinedUv = mix(previousUv, uv, lerp);
        hitUv = clamp(refinedUv, vec2(0.0), vec2(1.0));
        hitDepth = ssrFullDepthUv(hitUv, size);
        return true;
    }
    return false;
}
