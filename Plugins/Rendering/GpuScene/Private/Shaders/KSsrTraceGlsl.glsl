#version 450
// Hi-Z SSR with an energy-conserving specular IBL fallback. UE 5.6
// SSRT/SSRTReflections.usf:105-415, SSRT/SSRTRayCast.ush,
// BRDF.ush:565-604 and ReflectionEnvironmentPixelShader.usf:149-221.
// The output is the final indirect specular radiance and the SSR coverage;
// coverage == 1 is pure SSR, coverage == 0 is pure IBL, intermediate values
// are a linear partition: coverage * ssr + (1 - coverage) * ibl.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
layout(set=0,binding=4) uniform samplerCube uSpecularCube;
layout(set=0,binding=5) uniform sampler2D uBrdfLut;

const uint SSR_VERSION = 1u;
const uint SSR_DEPTH_VERSION = 2u;
const uint SSR_FAULT_INPUT = 1u;
const uint SSR_FAULT_NUMERIC = 2u;

vec4 ssrSkyVector(uint index) {
    uint base = 4u * index;
    return vec4(uintBitsToFloat(ssrSky[base]), uintBitsToFloat(ssrSky[base + 1u]),
                uintBitsToFloat(ssrSky[base + 2u]), uintBitsToFloat(ssrSky[base + 3u]));
}

// ReflectionEnvironmentShared.ush:84-103 GetSkySHDiffuse: the packed 8xfloat4
// UE SH9 layout, returning irradiance / pi. Used only when neither the
// prefiltered cubemap nor the analytic two-hemisphere sky is available.
vec3 ssrSkyShDiffuse(vec3 normal) {
    if (ssrSky.length() < 32u) return vec3(0.0);
    vec4 nv = vec4(normal, 1.0);
    vec3 i0 = vec3(dot(ssrSkyVector(0u), nv), dot(ssrSkyVector(1u), nv), dot(ssrSkyVector(2u), nv));
    vec4 vb = nv.xyzz * nv.yzzx;
    vec3 i1 = vec3(dot(ssrSkyVector(3u), vb), dot(ssrSkyVector(4u), vb), dot(ssrSkyVector(5u), vb));
    float vc = nv.x * nv.x - nv.y * nv.y;
    vec3 i2 = ssrSkyVector(6u).xyz * vc;
    return ssrCleanRadiance(i0 + i1 + i2);
}

vec3 ssrIblRadiance(vec3 reflectionDir, float roughness) {
    float intensity = max(ssrParams.SsrParams2.y, 0.0);
    if (ssrParams.Flags.y != 0u) {
        float mip = ssrReflectionCaptureMip(roughness, ssrParams.SsrParams2.x);
        return ssrCleanRadiance(textureLod(uSpecularCube, reflectionDir, mip).rgb) * intensity;
    }
    if (ssrParams.Flags2.x != 0u) {
        vec3 radiance = reflectionDir.y >= 0.0 ? ssrParams.SkyUpper.rgb : ssrParams.SkyLower.rgb;
        return ssrCleanRadiance(radiance) * intensity;
    }
    if (ssrParams.Flags.w != 0u) {
        return ssrSkyShDiffuse(reflectionDir) * intensity;
    }
    return vec3(0.0);
}

vec3 ssrEnvBrdfFor(vec3 f0, float roughness, float NoV) {
    if (ssrParams.Flags.z != 0u) {
        vec2 ab = textureLod(uBrdfLut, vec2(clamp(NoV, 0.0, 1.0), clamp(roughness, 0.0, 1.0)), 0.0).rg;
        if (!ssrFinite(ab)) ab = vec2(0.0);
        float f90 = ssrSafeSaturate(50.0 * f0.g);
        return f0 * ab.x + f90 * ab.y;
    }
    return ssrEnvBRDFApprox(f0, roughness, NoV);
}

vec3 ssrReadRadiance(uvec2 p, uvec2 size) {
    uvec2 q = min(p, size - 1u);
    uint base = 4u * (q.y * size.x + q.x);
    return vec3(uintBitsToFloat(reflectRadiance[base]),
                uintBitsToFloat(reflectRadiance[base + 1u]),
                uintBitsToFloat(reflectRadiance[base + 2u]));
}

void ssrReadMaterial(uint pixel, out vec3 baseColor, out float roughness, out float metallic) {
    baseColor = ssrParams.MaterialBaseColor.rgb;
    roughness = ssrParams.MaterialDefaults.x;
    metallic = ssrParams.MaterialDefaults.y;
    if (ssrParams.Flags.x != 0u) {
        uint m = 8u * pixel;
        if (ssrParams.Flags2.y != 0u) {
            // Wave 2M compact Material GBuffer: sRGB8 BaseColor + AO, byte packed
            // Metallic/Specular/Roughness/ShadingModel, octahedral normal and the
            // Data1.w flag word whose bit 0 is the covered mask. Decode through the
            // shared KMaterialGBufferGlsl codec so this reader can never drift from
            // the producer ABI (ISurfaceMaterial.h). Uncovered records keep the
            // explicit defaults above.
            const MatGBuffer Material = MatGBuffer(
                uvec4(reflectMaterial[m], reflectMaterial[m + 1u],
                    reflectMaterial[m + 2u], reflectMaterial[m + 3u]),
                uvec4(reflectMaterial[m + 4u], reflectMaterial[m + 5u],
                    reflectMaterial[m + 6u], reflectMaterial[m + 7u]));
            if (matGBufferCovered(Material)) {
                const MatGBufferData Decoded = matUnpackGBuffer(Material);
                if (ssrFinite(Decoded.BaseColor) && ssrFinite(Decoded.Roughness) &&
                    ssrFinite(Decoded.Metallic)) {
                    baseColor = clamp(Decoded.BaseColor, vec3(0.0), vec3(1.0));
                    roughness = clamp(Decoded.Roughness, 0.0, 1.0);
                    metallic = clamp(Decoded.Metallic, 0.0, 1.0);
                }
            }
            return;
        }
        vec3 recordColor = vec3(uintBitsToFloat(reflectMaterial[m]),
                                uintBitsToFloat(reflectMaterial[m + 1u]),
                                uintBitsToFloat(reflectMaterial[m + 2u]));
        float recordRoughness = uintBitsToFloat(reflectMaterial[m + 3u]);
        float recordMetallic = uintBitsToFloat(reflectMaterial[m + 4u]);
        // Words 5..7 are MaterialAO, Flags and Reserved of the
        // MaterialGBuffer ABI; this version consumes only the geometry
        // material inputs and never interprets the reserved bits.
        if (ssrFinite(recordColor) && ssrFinite(recordRoughness) && ssrFinite(recordMetallic)) {
            baseColor = clamp(recordColor, vec3(0.0), vec3(1.0));
            roughness = clamp(recordRoughness, 0.0, 1.0);
            metallic = clamp(recordMetallic, 0.0, 1.0);
        }
    }
}

void main() {
    uint pixel = gl_GlobalInvocationID.x;
    uvec2 size = uvec2(max(ssrParams.Extent.x, 1u), max(ssrParams.Extent.y, 1u));
    uint pixels = size.x * size.y;

    if (pixel == 0u && ssrReport.length() >= 32u) {
        ssrReport[0] = SSR_VERSION;
        ssrReport[1] = ssrParams.ViewInfo.x;
        ssrReport[2] = size.x;
        ssrReport[3] = size.y;
        ssrReport[4] = ssrParams.SnapLo.x;
        ssrReport[5] = ssrParams.SnapHi.x;
        ssrReport[6] = ssrParams.SnapLo.y;
        ssrReport[7] = ssrParams.SnapHi.y;
        ssrReport[8] = ssrParams.SnapLo.z;
        ssrReport[9] = ssrParams.SnapHi.z;
        ssrReport[10] = ssrParams.SnapLo.w;
        ssrReport[11] = ssrParams.SnapHi.w;
    }

    bool inputsOk = ssrReport.length() >= 32u &&
        reflectDepth.length() >= 32u + 2u * pixels &&
        reflectSurface.length() >= 8u * pixels &&
        reflectRadiance.length() >= 4u * pixels &&
        (ssrParams.Flags.x == 0u || reflectMaterial.length() >= 8u * pixels) &&
        (ssrParams.ViewInfo.y == 0u || reflectPyramid.length() >= 1u);
    if (!inputsOk) {
        if (pixel == 0u && ssrReport.length() >= 32u) atomicOr(ssrReport[12], SSR_FAULT_INPUT);
        if (pixel < pixels) {
            for (uint j = 0u; j < 4u; ++j) ssrOut[4u * pixel + j] = 0u;
        }
        return;
    }
    if (pixel >= pixels) return;

    bool depthOk = reflectDepth[0] == SSR_DEPTH_VERSION &&
        reflectDepth[1] == ssrParams.ViewInfo.x &&
        reflectDepth[2] == size.x && reflectDepth[3] == size.y &&
        reflectDepth[13] == 0u &&
        reflectDepth[4] == ssrParams.SnapLo.x && reflectDepth[5] == ssrParams.SnapHi.x &&
        reflectDepth[6] == ssrParams.SnapLo.y && reflectDepth[7] == ssrParams.SnapHi.y &&
        reflectDepth[8] == ssrParams.SnapLo.z && reflectDepth[9] == ssrParams.SnapHi.z;
    if (!depthOk) {
        if (pixel == 0u) atomicOr(ssrReport[12], SSR_FAULT_INPUT);
        for (uint j = 0u; j < 4u; ++j) ssrOut[4u * pixel + j] = 0u;
        return;
    }

    uint surfaceBase = 8u * pixel;
    uint surfaceFlags = reflectSurface[surfaceBase + 6u];
    bool covered = (surfaceFlags & 1u) != 0u;
    bool normalValid = (surfaceFlags & 32u) != 0u;
    if (covered && ssrParams.ViewInfo.w != 0u) atomicAdd(ssrReport[13], 1u);

    float depthBits = uintBitsToFloat(reflectDepth[32u + 2u * pixel + 1u]);
    if (!covered || !normalValid || !(depthBits > 0.0) || !ssrFinite(depthBits)) {
        for (uint j = 0u; j < 4u; ++j) ssrOut[4u * pixel + j] = 0u;
        return;
    }

    vec3 camRel = vec3(uintBitsToFloat(reflectSurface[surfaceBase]),
                       uintBitsToFloat(reflectSurface[surfaceBase + 1u]),
                       uintBitsToFloat(reflectSurface[surfaceBase + 2u]));
    vec3 worldNormal = vec3(uintBitsToFloat(reflectSurface[surfaceBase + 3u]),
                            uintBitsToFloat(reflectSurface[surfaceBase + 4u]),
                            uintBitsToFloat(reflectSurface[surfaceBase + 5u]));
    if ((surfaceFlags & 2u) == 0u) worldNormal = -worldNormal;

    float normalLength = length(worldNormal);
    float camRelLength = length(camRel);
    if (!ssrFinite(camRel) || !ssrFinite(worldNormal) || !(normalLength > 1.0e-6) ||
        !(camRelLength > 1.0e-6) || !ssrFinite(normalLength) || !ssrFinite(camRelLength)) {
        for (uint j = 0u; j < 4u; ++j) ssrOut[4u * pixel + j] = 0u;
        return;
    }
    vec3 N = worldNormal / normalLength;
    vec3 V = -camRel / camRelLength;

    vec2 resolution = vec2(size);
    vec2 pixelCenter = vec2(pixel % size.x, pixel / size.x) + 0.5;
    uint frameIndex = ssrParams.ViewInfo.z;
    uint frameMod8 = frameIndex & 7u;

    vec3 baseColor;
    float roughness;
    float metallic;
    ssrReadMaterial(pixel, baseColor, roughness, metallic);
    float specular = clamp(ssrFinite(ssrParams.MaterialDefaults.z) ? ssrParams.MaterialDefaults.z : 0.5, 0.0, 1.0);
    vec3 f0 = clamp(mix(vec3(0.08 * specular), baseColor, metallic), vec3(0.0), vec3(1.0));

    float NoV = clamp(dot(N, V), 1.0e-4, 1.0);
    vec3 reflectionDir = reflect(-V, N);
    vec3 iblRadiance = ssrIblRadiance(reflectionDir, roughness);
    vec3 envBrdf = ssrEnvBrdfFor(f0, roughness, NoV);

    float maxRoughness = max(ssrParams.SsrParams.x, 1.0e-4);
    float roughnessFade = ssrSafeSaturate(2.0 - 2.0 * roughness / maxRoughness);
    vec3 ssrRadiance = vec3(0.0);
    float ssrCoverage = 0.0;

    if (roughnessFade > 0.0 && roughness < ssrParams.SsrParams.x) {
        atomicAdd(ssrReport[14], 1u);
        uint rayCount = max(ssrParams.Extent.z, 1u);
        vec3 cameraRight = ssrParams.Right.xyz;
        vec3 cameraUp = ssrParams.Up.xyz;
        vec3 cameraForward = ssrParams.Forward.xyz;
        mat3 cameraBasis = mat3(cameraRight, cameraUp, cameraForward);
        vec2 projectionScale = ssrParams.Projection.xy;
        float depthA = ssrParams.Projection.z;
        float depthB = ssrParams.Projection.w;
        vec2 jitterNdc = ssrParams.JitterNdc.xy;
        float surfaceDepth = depthB / (depthBits + depthA);
        float thickness = ssrParams.SsrParams.z;
        float normalBias = ssrParams.MaterialDefaults.w;
        vec3 originCamRel = camRel + N * normalBias;
        mat3 tangent = ssrTangentBasis(N);
        uvec2 seed = ssrRand3DPCG16(uvec3(uint(pixel % size.x), uint(pixel / size.x), frameMod8)).xy;
        float stepOffset = ssrIGNFrame(pixelCenter, float(frameMod8)) - 0.5;
        float alpha2 = roughness * roughness * roughness * roughness;
        bool mirror = roughness < 0.02;

        vec3 hitColorSum = vec3(0.0);
        uint hitCount = 0u;
        for (uint ray = 0u; ray < rayCount; ++ray) {
            vec3 L;
            if (mirror) {
                L = reflectionDir;
            } else {
                vec2 E = ssrHammersley16(ray, rayCount, seed);
                vec3 tangentH = ssrImportanceSampleGGX(E, alpha2).xyz;
                vec3 H = normalize(tangent * tangentH);
                L = normalize(2.0 * dot(V, H) * H - V);
            }
            vec2 hitUv;
            float hitDepth = 0.0;
            bool hit = ssrCastScreenRay(originCamRel, L, surfaceDepth, surfaceDepth, roughness,
                cameraBasis, projectionScale, depthA, depthB, jitterNdc, size,
                ssrParams.ViewInfo.y, max(ssrParams.Extent.w, 1u), ssrParams.SsrParams.w,
                thickness, stepOffset, roughness < 0.1, hitUv, hitDepth);
            if (!hit) continue;
            uvec2 hitPixel = min(uvec2(floor(hitUv * resolution)), size - 1u);
            vec3 color = ssrCleanRadiance(ssrReadRadiance(hitPixel, size));
            color *= ssrHitVignette(hitUv * 2.0 - 1.0);
            // SSRTReflections.usf:357-361 Karis weighting per ray.
            color *= 1.0 / (1.0 + ssrLuma(color));
            hitColorSum += color;
            ++hitCount;
        }

        float hitFraction = float(hitCount) / float(rayCount);
        vec3 averageHit = hitCount > 0u ? hitColorSum / float(hitCount) : vec3(0.0);
        if (hitCount > 0u) {
            // SSRTReflections.usf:374 inverse Karis, with the safe denominator
            // the distill report requires (the original can explode at 1).
            averageHit /= max(1.0 - ssrLuma(averageHit), 1.0e-3);
            averageHit = ssrCleanRadiance(averageHit);
            atomicAdd(ssrReport[15], 1u);
        }
        ssrCoverage = ssrSafeSaturate(hitFraction * roughnessFade);
        // The SSR rgb already carries the coverage weight; the fallback below
        // receives exactly (1 - coverage), so energy is never counted twice.
        ssrRadiance = ssrCoverage * averageHit;
    }

    vec3 finalSpecular = (ssrRadiance + (1.0 - ssrCoverage) * iblRadiance) *
        envBrdf * max(ssrParams.SsrParams.y, 0.0);
    if (!ssrFinite(finalSpecular) || !ssrFinite(ssrCoverage)) {
        if (pixel == 0u) atomicOr(ssrReport[12], SSR_FAULT_NUMERIC);
        finalSpecular = vec3(0.0);
        ssrCoverage = 0.0;
    }
    finalSpecular = ssrCleanRadiance(finalSpecular);

    ssrOut[4u * pixel] = floatBitsToUint(finalSpecular.r);
    ssrOut[4u * pixel + 1u] = floatBitsToUint(finalSpecular.g);
    ssrOut[4u * pixel + 2u] = floatBitsToUint(finalSpecular.b);
    ssrOut[4u * pixel + 3u] = floatBitsToUint(ssrSafeSaturate(ssrCoverage));
}
