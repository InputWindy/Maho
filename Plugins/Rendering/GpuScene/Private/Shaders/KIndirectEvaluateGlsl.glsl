#version 450
// UE 5.6.1 SHCommon.ush:232-249,291-314, ReflectionEnvironmentShaders.usf:
// 834-877. For two uniform hemispheres the cosine convolution has only
// constant and linear terms. See docs/ue_distill/RenderSkyIrradiance.md.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
shared vec3 ilUpper;
shared vec3 ilLower;

bool ilSource() {
    uint words[23];
    ilHeader(words);
    if (ilGroup()==0u)
        for (uint i=0u;i<23u;++i) if (i!=15u) ilReport[i]=words[i];
    if (ilSize()>uint(ilSurface.length())/8u || ilSize()>uint(ilIrradiance.length())/4u ||
        ilSurfaceReport[10]!=0u || ilSurfaceReport[13]>ilSize() ||
        ilSurfaceReport[14]!=ilSize()-ilSurfaceReport[13] ||
        ilSurfaceReport[19]>ilSurfaceReport[13]) return false;
    for (uint i=0u;i<10u;++i) if (ilSurfaceReport[i]!=words[i]) return false;
#ifdef IL_WITH_AO
    if (ilWork.AoEnabled==0u || uint(ilAo.length())<4u*ilSize()) return false;
#endif
    if ((ilWork.SkyLo|ilWork.SkyHi)==0u || ilWork.Present>1u) return false;
    if (ilWork.Present==0u)
        for (uint i=16u;i<23u;++i) if (words[i]!=0u) return false;
    vec3 color=uintBitsToFloat(uvec3(ilWork.Red,ilWork.Green,ilWork.Blue));
    float intensity=uintBitsToFloat(ilWork.Intensity);
    precise vec3 upper=color*intensity;
    ilUpper=upper;
    ilLower=uintBitsToFloat(uvec3(ilWork.LowerRed,ilWork.LowerGreen,ilWork.LowerBlue));
    return ilEnergy(color) && ilEnergy(ilLower) && ilEnergy(upper) &&
           intensity>=0.0 && !isinf(intensity) && !isnan(intensity);
}

vec3 ilEvaluate(uint pixel,out uint flags) {
    uint a=8u*pixel;
    uint source=ilSurface[a+6u];
    flags=source&IL_RECEIVER_FLAGS;
    if ((flags&1u)==0u) {
        if (source!=0u) ilFault(2u);
        return vec3(0.0);
    }
    atomicAdd(ilCounts[0],1u);
    if ((flags&32u)==0u) return vec3(0.0);
    atomicAdd(ilCounts[1],1u);

    // Surface supplies the unflipped world normal after winding correction.
    vec3 n=uintBitsToFloat(uvec3(ilSurface[a+3u],ilSurface[a+4u],ilSurface[a+5u]));
    if ((flags&2u)==0u) n=-n;
    precise float len=length(n);
    if (!(len>0.0) || isinf(len) || isnan(len)) {
        ilFault(2u);
        return vec3(0.0);
    }
    if (ilWork.Present==0u) return vec3(0.0);

#ifdef IL_WITH_AO
    vec3 shadingNormal=n;
    precise float ao=1.0;
    if (ilWork.AoEnabled!=0u) {
        uint aoBase=4u*pixel;
        vec3 bent=uintBitsToFloat(uvec3(ilAo[aoBase],ilAo[aoBase+1u],ilAo[aoBase+2u]));
        ao=uintBitsToFloat(ilAo[aoBase+3u]);
        if (!(ao>=0.0 && ao<=1.0)) {
            ilFault(64u);
            ao=1.0;
        }
        if (any(isnan(bent)) || any(isinf(bent))) {
            ilFault(64u);
            bent=vec3(0.0);
        }
        float weight=clamp(uintBitsToFloat(ilWork.BentNormalWeightBits),0.0,1.0);
        float blen=length(bent);
        vec3 nDir=n/len;
        if (weight>0.0 && blen>1e-6 && !isinf(blen) && !isnan(blen)) {
            vec3 bn=bent/blen;
            vec3 mixed=nDir+(bn-nDir)*weight;
            precise float mlen=length(mixed);
            if (mlen>1e-6 && !isinf(mlen) && !isnan(mlen))
                shadingNormal=(mixed/mlen)*len;
        }
    }
    #define IL_EVAL_NORMAL shadingNormal
#else
    #define IL_EVAL_NORMAL n
#endif

    // Evaluate (1-|Ny|)/2 as (Nx^2+Nz^2)/(2*(1+|Ny|)) for N=n/len.
    // Keep the weak-side radiance inside both products so even a tiny
    // transverse component can receive energy from a bright hemisphere.
    precise vec2 t=abs(IL_EVAL_NORMAL.xz)/len;
    precise float divisor=2.0*(1.0+abs(IL_EVAL_NORMAL.y)/len);
    precise float weight=dot(t,t)/divisor;
    vec3 nearSide=IL_EVAL_NORMAL.y>=0.0?ilUpper:ilLower;
    vec3 farSide=IL_EVAL_NORMAL.y>=0.0?ilLower:ilUpper;
    precise vec3 weak=((farSide*t.x)*t.x+(farSide*t.y)*t.y)/divisor;
    precise vec3 irradiance=3.141592653589793*(nearSide*(1.0-weight)+weak);
#ifdef IL_WITH_AO
    irradiance*=ao;
#endif
#undef IL_EVAL_NORMAL
    if (!ilEnergy(irradiance)) {
        ilFault(4u);
        return vec3(0.0);
    }
    if (ilLit(irradiance)) atomicAdd(ilCounts[2],1u);
    return irradiance;
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane<4u) ilCounts[lane]=0u;
    if (lane==0u) {
        ilReady=uint(ilSource());
        if (ilReady==0u && ilGroup()==0u) ilFault(1u);
    }
    barrier();
    uint pixel=ilGroup()*gl_WorkGroupSize.x+lane;
    if (pixel<ilSize() && pixel<uint(ilIrradiance.length())/4u) {
        uint flags=0u;
        vec3 sky=vec3(0.0);
        if (ilReady!=0u) sky=ilEvaluate(pixel,flags);
        for (uint j=0u;j<3u;++j) ilIrradiance[4u*pixel+j]=floatBitsToUint(sky[j]);
        ilIrradiance[4u*pixel+3u]=flags;
        atomicAdd(ilCounts[3],1u);
    }
    ilFlush(lane,23u,29u);
}
