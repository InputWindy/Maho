#version 450
// Publish the final reverse-Z depth and the linear HDR irradiance for a
// temporal consumer. The depth target keeps the visibility high word (zero
// for background). The colour is sanitized before the binary16 store: only
// finite, non-negative channels below the 65000 clamp reach the image.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
layout(binding=20,r32f) uniform image2D feDepthOut;
layout(binding=21,rgba16f) uniform image2D feColorOut;
const uint FE_HEADER=32u;
const uint FE_PIXEL=4u;
const float FE_HALF_MAX=65000.0;

void main() {
    uint pixel=gl_GlobalInvocationID.x;
    uint pixels=feWork.Width*feWork.Height;
    if (pixel>=pixels) return;
    ivec2 coord=ivec2(pixel%feWork.Width,pixel/feWork.Width);
    uint depthWord=feDepth[FE_HEADER+2u*pixel+1u];
    float depth=uintBitsToFloat(depthWord);
    imageStore(feDepthOut,coord,vec4(depth,0.0,0.0,1.0));
    uint a=FE_PIXEL*pixel;
    vec3 color=uintBitsToFloat(uvec3(fePixels[a],fePixels[a+1u],fePixels[a+2u]));
    vec3 scaled=color*feWork.ExposureScale;
    for (uint i=0u;i<3u;++i) {
        if (isnan(scaled[i]) || isinf(scaled[i]) || scaled[i]<0.0) scaled[i]=0.0;
        scaled[i]=min(scaled[i],FE_HALF_MAX);
    }
    imageStore(feColorOut,coord,vec4(scaled,1.0));
}
