#version 450
// Publish the final reverse-Z depth and the linear HDR irradiance for a
// temporal consumer, with the Wave 2A SSR/SSGI result folded into the same
// pass. This is the GpuScene.Frame.ExportReflection program; the existing
// GpuScene.Frame.Export program stays byte-identical for the off path.
//
// The Wave 2M compact Material GBuffer is decoded with the shared codec so the
// coverage flag (bit 0) is the exact producer contract. SSGI is added as
// screen-space diffuse irradiance times BaseColor * (1 - Metallic); the
// SkyLight diffuse contribution is independent and already present in the
// indirect publication. SSR is added only on pixels with a screen-space hit so
// the IBL fallback in SsrPixels never double counts the existing indirect
// environment specular.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
layout(binding=20,r32f) uniform image2D feDepthOut;
layout(binding=21,rgba16f) uniform image2D feColorOut;

const uint FE_HEADER=32u;
const uint FE_PIXEL=4u;
const float FE_HALF_MAX=65000.0;
const uint FE_FLAG_SSR=1u;
const uint FE_FLAG_SSGI=2u;
const uint FE_FLAG_PACKED=4u;

bool feFinite(float v) { return !isnan(v) && !isinf(v); }
bool feFinite(vec3 v) { return !any(isnan(v)) && !any(isinf(v)); }
vec3 feSanitize(vec3 c) {
    c.x = feFinite(c.x) ? clamp(c.x,0.0,FE_HALF_MAX) : 0.0;
    c.y = feFinite(c.y) ? clamp(c.y,0.0,FE_HALF_MAX) : 0.0;
    c.z = feFinite(c.z) ? clamp(c.z,0.0,FE_HALF_MAX) : 0.0;
    return c;
}

void main() {
    uint pixel=gl_GlobalInvocationID.x;
    uint pixels=feReflectionWork.Width*feReflectionWork.Height;
    if (pixel>=pixels) return;
    ivec2 coord=ivec2(pixel%feReflectionWork.Width,pixel/feReflectionWork.Width);
    uint depthWord=feDepth[FE_HEADER+2u*pixel+1u];
    float depth=uintBitsToFloat(depthWord);
    imageStore(feDepthOut,coord,vec4(depth,0.0,0.0,1.0));

    uint a=FE_PIXEL*pixel;
    vec3 color=uintBitsToFloat(uvec3(fePixels[a],fePixels[a+1u],fePixels[a+2u]));

    const uint Flags=feReflectionWork.Flags;
    if ((Flags&FE_FLAG_PACKED)!=0u && (Flags&(FE_FLAG_SSR|FE_FLAG_SSGI))!=0u) {
        const uint m=8u*pixel;
        const MatGBuffer Material=MatGBuffer(
            uvec4(feMaterial[m],feMaterial[m+1u],feMaterial[m+2u],feMaterial[m+3u]),
            uvec4(feMaterial[m+4u],feMaterial[m+5u],feMaterial[m+6u],feMaterial[m+7u]));
        if (matGBufferCovered(Material)) {
            const MatGBufferData Decoded=matUnpackGBuffer(Material);
            if (feFinite(Decoded.BaseColor) && feFinite(Decoded.Roughness) &&
                feFinite(Decoded.Metallic)) {
                const float Metallic=clamp(Decoded.Metallic,0.0,1.0);
                const vec3 DiffuseColor=clamp(Decoded.BaseColor,vec3(0.0),vec3(1.0))*(1.0-Metallic);
                if ((Flags&FE_FLAG_SSGI)!=0u) {
                    const uint s=FE_PIXEL*pixel;
                    const vec3 Diffuse=feSanitize(uintBitsToFloat(uvec3(
                        feSsgi[s],feSsgi[s+1u],feSsgi[s+2u])));
                    // SSGI misses are zero and SkyLight diffuse is a separate
                    // contributor, so this only adds the screen-space bounce.
                    color+=Diffuse*DiffuseColor;
                }
                if ((Flags&FE_FLAG_SSR)!=0u) {
                    const uint r=FE_PIXEL*pixel;
                    const vec3 Specular=feSanitize(uintBitsToFloat(uvec3(
                        feSsr[r],feSsr[r+1u],feSsr[r+2u])));
                    const float RawCoverage=uintBitsToFloat(feSsr[r+3u]);
                    const float Coverage=feFinite(RawCoverage)?clamp(RawCoverage,0.0,1.0):0.0;
                    // SsrPixels already partitions ssr hits against the IBL
                    // fallback. Adding only when a screen-space hit exists keeps
                    // the existing environment specular for miss pixels.
                    if (Coverage>0.0) color+=Specular;
                }
            }
        }
    }

    vec3 scaled=color*feReflectionWork.ExposureScale;
    for (uint i=0u;i<3u;++i) {
        if (isnan(scaled[i]) || isinf(scaled[i]) || scaled[i]<0.0) scaled[i]=0.0;
        scaled[i]=min(scaled[i],FE_HALF_MAX);
    }
    imageStore(feColorOut,coord,vec4(scaled,1.0));
}
