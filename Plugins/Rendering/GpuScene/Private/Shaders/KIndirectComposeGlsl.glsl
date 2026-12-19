#version 450
// Combine the two irradiances in linear space before the material.
// UE 5.6.1 SkyLightingDiffuseShared.ush:129-134 and
// IndirectLightRendering.cpp:1885-1924 apply material and exposure later.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
bool ilPublication() {
    if (ilSize()>uint(ilIrradiance.length())/4u || ilSize()>uint(ilShadow.length())/4u ||
        ilSize()>uint(ilPixels.length())/4u || ilShadowReport[15]!=0u ||
        ilReport[29]!=ilSize() || ilReport[23]>ilSize() || ilReport[24]>ilReport[23] ||
        ilReport[25]>ilReport[24] || ilReport[23]!=ilShadowReport[16] ||
        ilReport[24]!=ilShadowReport[17] || ilReport[23]!=ilShadowReport[25] ||
        ilShadowReport[24]>ilReport[24]) return false;
#ifdef IL_WITH_MATERIAL
    // The compact material GBuffer carries two uvec4 per pixel.
    if (ilSize()>uint(mGBuffer.length())/2u) return false;
#endif
#ifdef IL_WITH_CONTACT
    if (ilWork.ContactEnabled==0u || uint(ilContact.length())<ilSize() ||
        uint(ilShadowTerms.length())<8u*ilSize()) return false;
#endif
    uint words[23];
    ilHeader(words);
    // Field 15 is a sticky atomic fault in both passes. Do not read or
    // reset it here while other groups may be reporting composition errors.
    for (uint i=0u;i<23u;++i) if (i!=15u && ilReport[i]!=words[i]) return false;
    for (uint i=0u;i<12u;++i) if (ilShadowReport[i]!=words[i]) return false;
    return true;
}

vec3 ilCompose(uint a,out uint flags) {
    vec3 sky=uintBitsToFloat(uvec3(ilIrradiance[a],ilIrradiance[a+1u],ilIrradiance[a+2u]));
    vec3 direct=uintBitsToFloat(uvec3(ilShadow[a],ilShadow[a+1u],ilShadow[a+2u]));
    flags=ilShadow[a+3u];
#ifdef IL_WITH_CONTACT
    if (ilWork.ContactEnabled!=0u) {
        uint b=8u*(a/4u);
        vec3 sun=uintBitsToFloat(uvec3(ilShadowTerms[b],ilShadowTerms[b+1u],ilShadowTerms[b+2u]));
        vec3 local=uintBitsToFloat(uvec3(ilShadowTerms[b+4u],ilShadowTerms[b+5u],ilShadowTerms[b+6u]));
        float contact=uintBitsToFloat(ilContact[a/4u]);
        if (ilShadowTerms[b+3u]!=flags || !(contact>=0.0 && contact<=1.0) ||
            any(isnan(sun)) || any(isinf(sun)) || any(lessThan(sun,vec3(0.0))) ||
            any(isnan(local)) || any(isinf(local)) || any(lessThan(local,vec3(0.0)))) {
            ilFault(64u);
            return vec3(0.0);
        }
        direct=sun*contact+local;
    }
#endif
    bool covered=(flags&1u)!=0u;
    if (ilIrradiance[a+3u]!=(flags&IL_RECEIVER_FLAGS) || (flags&~(IL_RECEIVER_FLAGS|3840u))!=0u ||
        (flags&768u)==768u || (!covered && flags!=0u) || !ilEnergy(sky) || !ilEnergy(direct) ||
        (ilWork.Present==0u && ilLit(sky)) ||
        ((flags&32u)==0u && (flags>=256u || ilLit(sky) || ilLit(direct)))) {
        ilFault(16u);
        return vec3(0.0);
    }
    if (!covered) return vec3(0.0);
    // glslangValidator 1.4.357 crashes on a `precise` vector that is later
    // combined with the material GBuffer decode; the material path only has a
    // lower-bound contract (direct + indirect <= composed), so it uses plain
    // precision. The legacy branch keeps its exact precise add.
#ifdef IL_WITH_MATERIAL
    vec3 combined=direct+sky;
#else
    precise vec3 combined=direct+sky;
#endif
#ifdef IL_WITH_MATERIAL
    // Emissive is added after lighting and is never multiplied by AO or any
    // BRDF (UE BasePassPixelShader.usf:1741-1769). Pixels without a valid
    // normal stay exactly zero, matching the receiver contract above.
    if ((flags&32u)!=0u) {
        const MatGBuffer MaterialRaw=MatGBuffer(mGBuffer[2u*(a/4u)],mGBuffer[2u*(a/4u)+1u]);
        if (matGBufferCovered(MaterialRaw))
            combined+=matUnpackGBuffer(MaterialRaw).Emissive;
    }
#endif
    if (!ilEnergy(combined)) {
        ilFault(32u);
        return vec3(0.0);
    }
    atomicAdd(ilCounts[0],1u);
    if (ilLit(combined)) atomicAdd(ilCounts[1],1u);
    if (ilLit(direct)) atomicAdd(ilCounts[2],1u);
    return combined;
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane<4u) ilCounts[lane]=0u;
    if (lane==0u) {
        ilReady=uint(ilPublication());
        if (ilReady==0u && ilGroup()==0u) ilFault(8u);
    }
    barrier();
    uint pixel=ilGroup()*gl_WorkGroupSize.x+lane;
    if (pixel<ilSize() && pixel<uint(ilPixels.length())/4u) {
        uint flags=0u;
        vec3 sum=vec3(0.0);
        if (ilReady!=0u) sum=ilCompose(4u*pixel,flags);
        for (uint j=0u;j<3u;++j) ilPixels[4u*pixel+j]=floatBitsToUint(sum[j]);
        ilPixels[4u*pixel+3u]=flags;
        atomicAdd(ilCounts[3],1u);
    }
    ilFlush(lane,26u,30u);
}
