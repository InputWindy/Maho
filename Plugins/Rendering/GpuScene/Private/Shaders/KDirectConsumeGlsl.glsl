#version 450
// RGB illumination is available to the next graph consumer even in
// production frames that read back only a 128-byte completion record.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;
shared uint dlLit;
shared uint dlConsumed;

vec3 dlRead(uint a) {
    return uintBitsToFloat(uvec3(dlTerms[a],dlTerms[a+1u],dlTerms[a+2u]));
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        dlLit=0u;
        dlConsumed=0u;
    }
    barrier();
    uint group=gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x;
    uint pixel=group*gl_WorkGroupSize.x+lane;
    if (pixel<lgWork.Width*lgWork.Height) {
        uint a=pixel*8u;
        uint flags=dlTerms[a+3u],count=dlTerms[a+7u];
        vec3 sun=dlRead(a),local=dlRead(a+4u);
        vec3 sum=sun+local;
        bool lit=any(greaterThan(sum,vec3(0.0)));
        bool covered=(flags&1u)!=0u;
        if (any(isnan(sum)) || any(isinf(sum)) || any(lessThan(min(sun,local),vec3(0.0))) ||
            (flags&~(47u|3840u))!=0u || (flags&768u)==768u || (!covered && flags!=0u) ||
            ((flags&32u)==0u && (count!=0u || flags>=256u)) || count>lgWork.Live ||
            lit!=(count!=0u)) {
            atomicOr(dlReport[15],128u);
        } else if (covered) {
            atomicAdd(dlConsumed,1u);
            if (lit) atomicAdd(dlLit,1u);
        }
        for (uint k=0u;k<3u;++k) dlPixels[pixel*4u+k]=floatBitsToUint(sum[k]);
        dlPixels[pixel*4u+3u]=flags;
    }
    barrier();
    if (lane==0u && dlConsumed!=0u) {
        atomicAdd(dlReport[24],dlLit);
        atomicAdd(dlReport[25],dlConsumed);
    }
}
