#version 450
// Shared temporal variance-clamping filter for SSR and SSGI (one program, both
// signals; the caller binds its own current/history/depth surfaces). UE 5.6
// SSDTemporalAccumulation.usf:897-987: reproject the current world position,
// reject disoccluded history with the previous depth, clamp history to
// M1 +/- 1.25 * StdDev of the 3x3 current neighbourhood, and blend. The
// previous depth is a linear view depth produced by this same program on the
// previous frame, so the comparison is in world units rather than in a
// near/far-dependent reverse-Z value.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint TEMPORAL_DEPTH_VERSION = 2u;

bool ssrFinite(float v) { return !isnan(v) && !isinf(v); }
bool ssrFinite(vec2 v) { return !any(isnan(v)) && !any(isinf(v)); }
bool ssrFinite(vec3 v) { return !any(isnan(v)) && !any(isinf(v)); }
bool ssrFinite(vec4 v) { return !any(isnan(v)) && !any(isinf(v)); }

vec4 temporalRead4(uint bufferBase) {
    return vec4(uintBitsToFloat(temporalCurrent[bufferBase]),
                uintBitsToFloat(temporalCurrent[bufferBase + 1u]),
                uintBitsToFloat(temporalCurrent[bufferBase + 2u]),
                uintBitsToFloat(temporalCurrent[bufferBase + 3u]));
}

vec4 temporalReadHistory(uint bufferBase) {
    return vec4(uintBitsToFloat(temporalHistory[bufferBase]),
                uintBitsToFloat(temporalHistory[bufferBase + 1u]),
                uintBitsToFloat(temporalHistory[bufferBase + 2u]),
                uintBitsToFloat(temporalHistory[bufferBase + 3u]));
}

void temporalWriteHistory(uint bufferBase, vec4 value) {
    temporalHistoryOut[bufferBase] = floatBitsToUint(value.x);
    temporalHistoryOut[bufferBase + 1u] = floatBitsToUint(value.y);
    temporalHistoryOut[bufferBase + 2u] = floatBitsToUint(value.z);
    temporalHistoryOut[bufferBase + 3u] = floatBitsToUint(value.w);
}

void temporalWriteOutput(uint bufferBase, vec4 value) {
    temporalOutput[bufferBase] = floatBitsToUint(value.x);
    temporalOutput[bufferBase + 1u] = floatBitsToUint(value.y);
    temporalOutput[bufferBase + 2u] = floatBitsToUint(value.z);
    temporalOutput[bufferBase + 3u] = floatBitsToUint(value.w);
}

float temporalReadPrevDepth(uint pixel) {
    return uintBitsToFloat(temporalPrevDepth[pixel]);
}

void main() {
    uint pixel = gl_GlobalInvocationID.x;
    uvec2 size = uvec2(max(ssrTemporalParams.Extent.x, 1u), max(ssrTemporalParams.Extent.y, 1u));
    uint pixels = size.x * size.y;

    bool inputsOk = temporalCurrent.length() >= 4u * pixels &&
        temporalHistory.length() >= 4u * pixels &&
        temporalDepth.length() >= 32u + 2u * pixels &&
        temporalSurface.length() >= 8u * pixels &&
        temporalPrevDepth.length() >= pixels;
    if (!inputsOk) {
        if (pixel < pixels) {
            temporalWriteHistory(4u * pixel, vec4(0.0));
            temporalWriteOutput(4u * pixel, vec4(0.0));
            temporalPrevDepthOut[pixel] = 0u;
        }
        return;
    }
    if (pixel >= pixels) return;

    uint base = 4u * pixel;
    vec4 current = temporalRead4(base);
    for (uint channel = 0u; channel < 4u; ++channel) {
        if (!ssrFinite(current[channel])) current[channel] = 0.0;
    }

    bool depthOk = temporalDepth[0] == TEMPORAL_DEPTH_VERSION &&
        temporalDepth[1] == ssrTemporalParams.Extent.z &&
        temporalDepth[2] == size.x && temporalDepth[3] == size.y &&
        temporalDepth[13] == 0u;
    float depthBits = depthOk ? uintBitsToFloat(temporalDepth[32u + 2u * pixel + 1u]) : 0.0;
    if (!depthOk || !ssrFinite(depthBits)) depthBits = 0.0;

    uint surfaceBase = 8u * pixel;
    uint surfaceFlags = temporalSurface[surfaceBase + 6u];
    bool covered = (surfaceFlags & 1u) != 0u;
    bool normalValid = (surfaceFlags & 32u) != 0u;
    vec3 camRel = vec3(uintBitsToFloat(temporalSurface[surfaceBase]),
                       uintBitsToFloat(temporalSurface[surfaceBase + 1u]),
                       uintBitsToFloat(temporalSurface[surfaceBase + 2u]));
    bool valid = covered && normalValid && depthBits > 0.0 && ssrFinite(camRel);

    // Linearize the current reverse-Z depth with the current camera's
    // coefficients; PrevProjection belongs to the reprojection only.
    float depthA = ssrTemporalParams.CurrentProjection.z;
    float depthB = ssrTemporalParams.CurrentProjection.w;
    float linearDepth = valid ? depthB / (depthBits + depthA) : 0.0;
    if (!(linearDepth > 0.0) || !ssrFinite(linearDepth)) {
        linearDepth = 0.0;
        valid = false;
    }

    bool historyAccepted = ssrTemporalParams.Params.w != 0u &&
        ssrTemporalParams.Params.z == 0u && valid &&
        ssrTemporalParams.Params.x > 0.0;
    vec4 history = vec4(0.0);
    float blendWeight = 0.0;

    if (historyAccepted) {
        vec3 world = ssrTemporalParams.CameraPos.xyz + camRel;
        vec3 prevRelative = world - ssrTemporalParams.PrevCameraPos.xyz;
        mat3 prevBasis = mat3(ssrTemporalParams.PrevRight.xyz, ssrTemporalParams.PrevUp.xyz,
                              ssrTemporalParams.PrevForward.xyz);
        vec3 prevView = transpose(prevBasis) * prevRelative;
        if (prevView.z > 1.0e-5 && ssrFinite(prevView)) {
            vec2 prevNdc = ssrTemporalParams.PrevProjection.xy * (prevView.xy / prevView.z) +
                ssrTemporalParams.PrevJitterNdc.xy;
            vec2 prevUv = prevNdc * 0.5 + 0.5;
            if (prevUv.x >= 0.0 && prevUv.x <= 1.0 && prevUv.y >= 0.0 && prevUv.y <= 1.0 &&
                ssrFinite(prevUv)) {
                uvec2 prevPixel = min(uvec2(floor(prevUv * vec2(size))), size - 1u);
                float previousDepth = temporalReadPrevDepth(prevPixel.y * size.x + prevPixel.x);
                float tolerance = max(ssrTemporalParams.Params.y, 1.0e-5);
                float relative = abs(prevView.z - previousDepth) / max(prevView.z, 1.0e-5);
                if (previousDepth > 0.0 && ssrFinite(previousDepth) && relative <= tolerance) {
                    history = temporalReadHistory(4u * (prevPixel.y * size.x + prevPixel.x));
                    for (uint channel = 0u; channel < 4u; ++channel) {
                        if (!ssrFinite(history[channel])) history[channel] = 0.0;
                    }
                    blendWeight = clamp(ssrTemporalParams.Params.x, 0.0, 1.0);
                    historyAccepted = true;
                } else {
                    historyAccepted = false;
                }
            } else {
                historyAccepted = false;
            }
        } else {
            historyAccepted = false;
        }
    }

    // 3x3 neighbourhood moments of the current frame.
    vec4 moment1 = vec4(0.0);
    vec4 moment2 = vec4(0.0);
    uint count = 0u;
    ivec2 center = ivec2(pixel % size.x, pixel / size.x);
    ivec2 maxCoord = ivec2(size) - 1;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            ivec2 c = clamp(center + ivec2(dx, dy), ivec2(0), maxCoord);
            vec4 sample4 = temporalRead4(4u * (uint(c.y) * size.x + uint(c.x)));
            for (uint channel = 0u; channel < 4u; ++channel) {
                if (!ssrFinite(sample4[channel])) sample4[channel] = 0.0;
            }
            moment1 += sample4;
            moment2 += sample4 * sample4;
            ++count;
        }
    }
    vec4 mean = moment1 / float(max(count, 1u));
    vec4 variance = max(moment2 / float(max(count, 1u)) - mean * mean, vec4(0.0));
    vec4 stdDev = sqrt(variance);

    vec4 clampedHistory = current;
    if (historyAccepted) {
        vec4 lower = mean - 1.25 * stdDev;
        vec4 upper = mean + 1.25 * stdDev;
        clampedHistory = clamp(history, lower, upper);
    }
    vec4 result = mix(current, clampedHistory, blendWeight);
    for (uint channel = 0u; channel < 4u; ++channel) {
        if (!ssrFinite(result[channel])) result[channel] = 0.0;
    }

    temporalWriteHistory(base, result);
    temporalWriteOutput(base, result);
    temporalPrevDepthOut[pixel] = floatBitsToUint(linearDepth);
}
