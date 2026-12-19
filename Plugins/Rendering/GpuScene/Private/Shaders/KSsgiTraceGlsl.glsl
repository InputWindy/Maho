#version 450
// Single-bounce screen-space diffuse indirect. UE 5.6
// SSRT/SSRTDiffuseIndirect.usf:370-590: cosine-weighted hemisphere rays,
// Furthest-HZB marching, Karis-weighted hits, a miss of zero (never a sky
// fallback), and AO = 1 - hit fraction. The output is diffuse irradiance in the
// same E/pi unit as GetSkySHDiffuse, so the material applies
// BaseColor * (1 - Metallic) at composition time. SkyLight diffuse remains a
// separate contract and is never double counted here.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint SSGI_VERSION = 1u;
const uint SSGI_DEPTH_VERSION = 2u;
const uint SSGI_FAULT_INPUT = 1u;
const uint SSGI_FAULT_NUMERIC = 2u;

vec3 ssgiReadRadiance(uvec2 p, uvec2 size) {
    uvec2 q = min(p, size - 1u);
    uint base = 4u * (q.y * size.x + q.x);
    return vec3(uintBitsToFloat(reflectRadiance[base]),
                uintBitsToFloat(reflectRadiance[base + 1u]),
                uintBitsToFloat(reflectRadiance[base + 2u]));
}

// Distance from the ray origin to the hit reconstructed from the hit texel's
// reverse-Z depth. Same camera-space reconstruction the surface publication
// uses (KDepthReceiverGlsl.glsl), with the jittered NDC undone first.
float ssgiHitDistance(vec3 originCamRel, mat3 basis, vec2 projectionScale, float depthA,
    float depthB, vec2 jitterNdc, vec2 hitUv, float hitDepth) {
    float linear = depthB / (hitDepth + depthA);
    if (!(linear > 0.0) || !ssrFinite(linear)) return 1.0e9;
    vec2 ndc = hitUv * 2.0 - 1.0 - jitterNdc;
    vec3 view = vec3(ndc.x * linear / projectionScale.x, ndc.y * linear / projectionScale.y, linear);
    vec3 hitCamRel = transpose(basis) * view;
    vec3 delta = hitCamRel - originCamRel;
    float distance = length(delta);
    return ssrFinite(distance) ? distance : 1.0e9;
}

void main() {
    uint pixel = gl_GlobalInvocationID.x;
    uvec2 size = uvec2(max(ssgiParams.Extent.x, 1u), max(ssgiParams.Extent.y, 1u));
    uint pixels = size.x * size.y;

    if (pixel == 0u && ssgiReport.length() >= 32u) {
        ssgiReport[0] = SSGI_VERSION;
        ssgiReport[1] = ssgiParams.ViewInfo.x;
        ssgiReport[2] = size.x;
        ssgiReport[3] = size.y;
        ssgiReport[4] = ssgiParams.SnapLo.x;
        ssgiReport[5] = ssgiParams.SnapHi.x;
        ssgiReport[6] = ssgiParams.SnapLo.y;
        ssgiReport[7] = ssgiParams.SnapHi.y;
        ssgiReport[8] = ssgiParams.SnapLo.z;
        ssgiReport[9] = ssgiParams.SnapHi.z;
        ssgiReport[10] = ssgiParams.SnapLo.w;
        ssgiReport[11] = ssgiParams.SnapHi.w;
    }

    bool inputsOk = ssgiReport.length() >= 32u &&
        reflectDepth.length() >= 32u + 2u * pixels &&
        reflectSurface.length() >= 8u * pixels &&
        reflectRadiance.length() >= 4u * pixels &&
        (ssgiParams.ViewInfo.y == 0u || reflectPyramid.length() >= 1u);
    if (!inputsOk) {
        if (pixel == 0u && ssgiReport.length() >= 32u) atomicOr(ssgiReport[12], SSGI_FAULT_INPUT);
        if (pixel < pixels) {
            for (uint j = 0u; j < 3u; ++j) ssgiOut[4u * pixel + j] = 0u;
            ssgiOut[4u * pixel + 3u] = floatBitsToUint(1.0);
        }
        return;
    }
    if (pixel >= pixels) return;

    bool depthOk = reflectDepth[0] == SSGI_DEPTH_VERSION &&
        reflectDepth[1] == ssgiParams.ViewInfo.x &&
        reflectDepth[2] == size.x && reflectDepth[3] == size.y &&
        reflectDepth[13] == 0u &&
        reflectDepth[4] == ssgiParams.SnapLo.x && reflectDepth[5] == ssgiParams.SnapHi.x &&
        reflectDepth[6] == ssgiParams.SnapLo.y && reflectDepth[7] == ssgiParams.SnapHi.y &&
        reflectDepth[8] == ssgiParams.SnapLo.z && reflectDepth[9] == ssgiParams.SnapHi.z;
    if (!depthOk) {
        if (pixel == 0u) atomicOr(ssgiReport[12], SSGI_FAULT_INPUT);
        for (uint j = 0u; j < 3u; ++j) ssgiOut[4u * pixel + j] = 0u;
        ssgiOut[4u * pixel + 3u] = floatBitsToUint(1.0);
        return;
    }

    uint surfaceBase = 8u * pixel;
    uint surfaceFlags = reflectSurface[surfaceBase + 6u];
    bool covered = (surfaceFlags & 1u) != 0u;
    bool normalValid = (surfaceFlags & 32u) != 0u;
    if (covered && ssgiParams.ViewInfo.w != 0u) atomicAdd(ssgiReport[13], 1u);

    float depthBits = uintBitsToFloat(reflectDepth[32u + 2u * pixel + 1u]);
    if (!covered || !normalValid || !(depthBits > 0.0) || !ssrFinite(depthBits)) {
        for (uint j = 0u; j < 3u; ++j) ssgiOut[4u * pixel + j] = 0u;
        ssgiOut[4u * pixel + 3u] = floatBitsToUint(1.0);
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
    if (!ssrFinite(camRel) || !ssrFinite(worldNormal) || !(normalLength > 1.0e-6) ||
        !ssrFinite(normalLength)) {
        for (uint j = 0u; j < 3u; ++j) ssgiOut[4u * pixel + j] = 0u;
        ssgiOut[4u * pixel + 3u] = floatBitsToUint(1.0);
        return;
    }
    vec3 N = worldNormal / normalLength;

    vec2 resolution = vec2(size);
    vec2 pixelCenter = vec2(pixel % size.x, pixel / size.x) + 0.5;
    uint frameIndex = ssgiParams.ViewInfo.z;

    mat3 cameraBasis = mat3(ssgiParams.Right.xyz, ssgiParams.Up.xyz, ssgiParams.Forward.xyz);
    vec2 projectionScale = ssgiParams.Projection.xy;
    float depthA = ssgiParams.Projection.z;
    float depthB = ssgiParams.Projection.w;
    vec2 jitterNdc = ssgiParams.JitterNdc.xy;
    float surfaceDepth = depthB / (depthBits + depthA);
    float thickness = ssgiParams.SsgiParams.y;
    float slopeScale = max(ssgiParams.SsgiParams.z, 1.0e-6);
    float maxRayDistance = max(ssgiParams.SsgiParams.w, 1.0e-6);
    float maxRadiance = max(ssgiParams.SsgiParams2.x, 0.0);
    float normalBias = ssgiParams.SsgiParams2.y;
    vec3 originCamRel = camRel + N * normalBias;

    uint rayCount = max(ssgiParams.Extent.z, 1u);
    uint numSteps = max(ssgiParams.Extent.w, 1u);
    uint frameMod8 = frameIndex & 7u;
    uvec2 seed = ssrRand3DPCG16(uvec3(uint(pixel % size.x), uint(pixel / size.x), frameMod8)).xy;
    float stepOffset = ssrIGNFrame(pixelCenter, float(frameMod8)) - 0.9;
    mat3 tangent = ssrTangentBasis(N);

    atomicAdd(ssgiReport[16], 1u);

    vec3 colorSum = vec3(0.0);
    uint hitCount = 0u;
    for (uint ray = 0u; ray < rayCount; ++ray) {
        vec2 E = ssrHammersley16(ray, rayCount, seed);
        vec3 tangentL = ssrCosineSampleHemisphereConcentric(E).xyz;
        vec3 L = normalize(tangent * tangentL);
        vec2 hitUv;
        float hitDepth = 0.0;
        // Diffuse rays have no material roughness: UE's SSGI starts at the
        // HZB's StartMipLevel and does not ladder the HZB mip with roughness
        // (the ladder is an SSR material-roughness term, SSRTRayCast.ush). A
        // diffuse ray that ladders to the coarsest mips loses every small
        // emitter whose Furthest-HZB cell touches the background.
        bool hit = ssrCastScreenRay(originCamRel, L, surfaceDepth,
            min(surfaceDepth, maxRayDistance), 0.0, cameraBasis, projectionScale, depthA, depthB,
            jitterNdc, size, ssgiParams.ViewInfo.y, numSteps, slopeScale, thickness, stepOffset,
            false, hitUv, hitDepth);
        if (!hit) continue;

        uvec2 hitPixel = min(uvec2(floor(hitUv * resolution)), size - 1u);
        vec3 color = ssrCleanRadiance(ssgiReadRadiance(hitPixel, size));
        color = min(color, vec3(maxRadiance));

        float hitDistance = ssgiHitDistance(originCamRel, cameraBasis, projectionScale, depthA,
            depthB, jitterNdc, hitUv, hitDepth);
        float normalized = clamp(hitDistance / maxRayDistance, 0.0, 1.0);
        color *= clamp(1.0 - normalized * normalized, 0.0, 1.0);
        // SSRTDiffuseIndirect.usf:491-496 Karis weighting.
        color *= 1.0 / (1.0 + ssrLuma(color));
        if (!ssrFinite(color)) continue;
        colorSum += color;
        ++hitCount;
    }

    float hitFraction = float(hitCount) / float(rayCount);
    vec3 diffuse = colorSum / float(rayCount);
    // SSRTDiffuseIndirect.usf:562-573 average then the inverse Karis weight,
    // with the guarded denominator the distill report requires.
    diffuse /= max(1.0 - ssrLuma(diffuse), 1.0e-3);
    diffuse *= max(ssgiParams.SsgiParams.x, 0.0);
    if (!ssrFinite(diffuse)) {
        if (pixel == 0u) atomicOr(ssgiReport[12], SSGI_FAULT_NUMERIC);
        diffuse = vec3(0.0);
    }
    diffuse = min(ssrCleanRadiance(diffuse), vec3(maxRadiance));
    if (hitCount > 0u) atomicAdd(ssgiReport[17], 1u);

    float ao = ssrSafeSaturate(1.0 - hitFraction);
    ssgiOut[4u * pixel] = floatBitsToUint(diffuse.r);
    ssgiOut[4u * pixel + 1u] = floatBitsToUint(diffuse.g);
    ssgiOut[4u * pixel + 2u] = floatBitsToUint(diffuse.b);
    ssgiOut[4u * pixel + 3u] = floatBitsToUint(ao);
}
