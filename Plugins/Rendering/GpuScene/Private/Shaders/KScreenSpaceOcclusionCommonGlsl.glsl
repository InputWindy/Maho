#version 450
// Shared reverse-Z, screen-space and report ABI for GTAO and contact
// shadows. UE 5.6.1 PostProcessAmbientOcclusion.usf:697-922 and
// ScreenSpaceShadowRayCast.ush:9-65. The camera basis and projection
// coefficients are the exact values used by DepthRaster.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint OC_VERSION=1u;
const uint OC_DEPTH_VERSION=2u;
const float OC_PI=3.141592653589793;
const float OC_PI_HALF=1.5707963267948966;
const uint OC_FAULT_INPUT=1u;
const uint OC_FAULT_NUMERIC=2u;
const uint OC_FAULT_REPORT=4u;
const uint OC_FAULT_LIGHT=8u;

shared uint occReady;

uint occGroup() { return gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x; }
uint occSize() { return occWork.Width*occWork.Height; }

mat3 occBasis() {
    return mat3(vec3(occWork.RightX,occWork.RightY,occWork.RightZ),
                vec3(occWork.UpX,occWork.UpY,occWork.UpZ),
                vec3(occWork.ForwardX,occWork.ForwardY,occWork.ForwardZ));
}

vec2 occJitterPixels() { return unpackSnorm2x16(occWork.PackedJitter); }
vec2 occJitterNdc() { return (2.0*occJitterPixels())/vec2(occWork.Width,occWork.Height); }

// Exact mirror of KDepthReceiverGlsl: the zero-jitter path keeps the
// integer pixel form so an unjittered frame stays bit-identical.
vec2 occNdc(uvec2 pixel) {
    vec2 j=occJitterPixels();
    vec2 size=vec2(occWork.Width,occWork.Height);
    if (j==vec2(0.0))
        return vec2(ivec2(2u*pixel+1u)-ivec2(occWork.Width,occWork.Height))/size;
    return (2.0*(vec2(pixel)+0.5-j)-size)/size;
}

vec3 occViewLocal(uvec2 pixel,float depthBits) {
    precise float d=occWork.DepthB/(depthBits+occWork.DepthA);
    precise vec2 ndc=occNdc(pixel);
    precise vec3 local=vec3(d*(ndc/vec2(occWork.ScaleX,occWork.ScaleY)),d);
    return local;
}

float occLinearDepth(float depthBits) { return occWork.DepthB/(depthBits+occWork.DepthA); }
float occProjectZ(float viewZ) { return (occWork.DepthB-viewZ*occWork.DepthA)/viewZ; }

// PPAO.usf:799-802. The no-frame interleaved gradient noise.
float occIGN(vec2 pos) {
    return fract(52.9829189*fract(pos.x*0.06711056+pos.y*0.00583715));
}

// RandomInterleavedGradientNoise.ush:11-18. Contact shadows carry a frame.
float occIGNFrame(vec2 uv,uint frame) {
    uv+=float(frame)*(vec2(47.0,17.0)*0.695);
    const vec3 magic=vec3(0.06711056,0.00583715,52.9829189);
    return fract(magic.z*fract(dot(uv,magic.xy)));
}

bool occFinite(float v) { return !isnan(v) && !isinf(v); }
bool occFinite(vec3 v) { return !any(isnan(v)) && !any(isinf(v)); }

void occFault(uint bits) { atomicOr(occReport[12],bits); }

// Depth is the final visibility target of this view. Its header carries the
// three scene snapshots; the report copies them so the CPU can authenticate
// the exact publication pair.
bool occDepthReady() {
    if (occReport.length()<32u) return false;
    uint pixels=occSize();
    if (occDepth.length()<32u+2u*pixels) return false;
    if (occDepth[0]!=OC_DEPTH_VERSION || occDepth[1]!=occWork.View ||
        occDepth[2]!=occWork.Width || occDepth[3]!=occWork.Height ||
        occDepth[13]!=0u) return false;
    return true;
}

bool occIdentityBase() {
    if (occReport[0]!=OC_VERSION || occReport[1]!=occWork.View ||
        occReport[2]!=occWork.Width || occReport[3]!=occWork.Height) return false;
    for (uint i=0u;i<6u;++i)
        if (occReport[4u+i]!=occDepth[4u+i]) return false;
    return true;
}

void occWriteIdentity(uint revisionLo,uint revisionHi) {
    occReport[0]=OC_VERSION;
    occReport[1]=occWork.View;
    occReport[2]=occWork.Width;
    occReport[3]=occWork.Height;
    for (uint i=0u;i<6u;++i) occReport[4u+i]=occDepth[4u+i];
    occReport[10]=revisionLo;
    occReport[11]=revisionHi;
}
