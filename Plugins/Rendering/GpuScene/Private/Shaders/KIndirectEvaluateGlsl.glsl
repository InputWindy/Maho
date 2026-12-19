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
#ifdef IL_WITH_MATERIAL
    // The compact material GBuffer carries two uvec4 per pixel.
    if (ilSize()>uint(mGBuffer.length())/2u) return false;
#endif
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

#ifdef IL_WITH_MATERIAL
// Cosine-convolved irradiance of the same two uniform radiance hemispheres
// for a unit normal. Matches the legacy analytic integral exactly; the
// material path uses it for the shading normal (and its back side for
// TwoSidedFoliage) without the legacy AO multiplication, because the PBR
// diffuse term applies pbrAOMultiBounce(combinedAO) instead.
vec3 ilMaterialIrradiance(vec3 n) {
    precise vec2 t=abs(n.xz);
    precise float divisor=2.0*(1.0+abs(n.y));
    precise float weight=dot(t,t)/divisor;
    vec3 nearSide=n.y>=0.0?ilUpper:ilLower;
    vec3 farSide=n.y>=0.0?ilLower:ilUpper;
    precise vec3 weak=((farSide*t.x)*t.x+(farSide*t.y)*t.y)/divisor;
    return 3.141592653589793*(nearSide*(1.0-weight)+weak);
}

vec3 ilEvaluateMaterial(uint pixel,out uint flags) {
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
    if (ilWork.Present==0u) return vec3(0.0);

    const MatGBuffer MaterialRaw=MatGBuffer(mGBuffer[2u*pixel],mGBuffer[2u*pixel+1u]);
    if (!matGBufferCovered(MaterialRaw)) {
        ilFault(2u);
        return vec3(0.0);
    }
    const MatGBufferData mat=matUnpackGBuffer(MaterialRaw);
    // Unlit contributes no indirect light; the compose pass adds its emissive.
    if (mat.ShadingModelType==5u) return vec3(0.0);

    // The material GBuffer normal already contains the normal-map perturbation
    // and the two-sided facing flip. GTAO bends it toward the bent normal.
    vec3 shadingNormal=mat.ShadingWorldNormal;
    float ao=1.0;
#ifdef IL_WITH_AO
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
        if (weight>0.0 && blen>1e-6 && !isinf(blen) && !isnan(blen)) {
            vec3 bn=bent/blen;
            vec3 blendedNormal=shadingNormal+(bn-shadingNormal)*weight;
            // glslangValidator 1.4.357 crashes on a `precise` local fed by
            // length() in this translation unit; the value only gates the
            // unit-normal blend, so plain precision is equivalent here.
            float blendedLength=length(blendedNormal);
            if (blendedLength>1e-6 && !isinf(blendedLength) && !isnan(blendedLength))
                shadingNormal=blendedNormal/blendedLength;
        }
    }
#endif
    const float combinedAO=clamp(mat.MaterialAO*ao,0.0,1.0);

    // Indirect diffuse: UE BasePassPixelShader.usf:1486 and
    // DeferredShadingCommon.ush:1287-1294. The sky irradiance is divided by
    // pi once; the material AO uses the multi-bounce fit.
    const vec3 skyIrradiance=ilMaterialIrradiance(shadingNormal);
    const vec3 diffuseColor=pbrComputeDiffuseColor(mat.BaseColor,mat.Metallic);
    const vec3 diffuseAO=pbrAOMultiBounce(mat.BaseColor,combinedAO);
    vec3 indirect=(skyIrradiance/PBR_PI)*diffuseColor*diffuseAO;
    if (mat.ShadingModelType==2u) {
        // UE BasePassPixelShader.usf:1450-1486 bEvaluateBackface: the opposite
        // hemisphere reads through the leaf color and opacity.
        const vec3 backIrradiance=ilMaterialIrradiance(-shadingNormal);
        const vec3 subsurface=vec3(mat.Custom1,mat.Custom2,mat.Custom3);
        indirect+=(backIrradiance/PBR_PI)*subsurface*clamp(mat.Custom0,0.0,1.0)*diffuseAO;
    }

    // Indirect specular. The two-hemisphere environment is the baseline until
    // the 2A reflection capture/IBL merge supplies a directional radiance
    // probe: the direction is the off-specular peak reflection direction and
    // the radiance is the upper/lower hemisphere mix along that direction.
    const vec3 point=uintBitsToFloat(uvec3(ilSurface[a],ilSurface[a+1u],ilSurface[a+2u]));
    const float pointLength=length(point);
    const vec3 V=(pointLength>0.0 && !isinf(pointLength) && !isnan(pointLength))
        ? -point/pointLength : vec3(0.0,0.0,1.0);
    vec3 R=reflect(-V,shadingNormal);
    R=pbrGetOffSpecularPeakReflectionDir(shadingNormal,R,mat.Roughness);
    const vec3 envRadiance=mix(ilLower,ilUpper,clamp(R.y*0.5+0.5,0.0,1.0));
    const float NoV=pbrSaturate(abs(dot(shadingNormal,V))+1e-5);
    const float specOcc=pbrGetSpecularOcclusion(NoV,mat.Roughness*mat.Roughness,combinedAO);
    const vec3 specularColor=pbrComputeF0(mat.Specular,mat.BaseColor,mat.Metallic);
    const bool energy=(mat.MaterialFlags&MAT_GBUFFER_FLAG_ENERGY_CONSERVATION)!=0u;
    vec3 envBrdf=pbrEnvBRDFApprox(specularColor,mat.Roughness,NoV);
    envBrdf*=pbrGGXSpecEnergyTerms(mat.Roughness,NoV,specularColor,energy).W;
    vec3 specular=envRadiance*envBrdf*pbrAOMultiBounce(specularColor,specOcc);
    if ((mat.MaterialFlags&MAT_GBUFFER_FLAG_CLEAR_COAT)!=0u && mat.Custom0>0.0) {
        // UE 5.6 ClearCoat reflection layering
        // (ClearCoatCommon.ush:59-72, ReflectionEnvironmentPixelShader.usf:184-268):
        // the coat attenuates the bottom reflection by (1 - clearCoat*F_coat_nv)
        // and adds the top-layer EnvBRDF reflection.
        const float clearCoat=clamp(mat.Custom0,0.0,1.0);
        const float coatRoughness=max(mat.Custom1,0.02);
        const vec3 coatBrdf=pbrEnvBRDFApprox(vec3(0.04),coatRoughness,NoV);
        const float coatFresnel=coatBrdf.x;
        specular*=vec3(mix(1.0,1.0-coatFresnel,clearCoat));
        specular+=clearCoat*envRadiance*coatBrdf*specOcc;
    }

    vec3 total=indirect+specular;
    if (any(isnan(total)) || any(isinf(total))) {
        ilFault(4u);
        total=vec3(0.0);
    }
    total=pbrSanitizeColor(total);
    if (ilLit(total)) atomicAdd(ilCounts[2],1u);
    return total;
}
#endif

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
#ifdef IL_WITH_MATERIAL
        if (ilReady!=0u) sky=ilEvaluateMaterial(pixel,flags);
#else
        if (ilReady!=0u) sky=ilEvaluate(pixel,flags);
#endif
        for (uint j=0u;j<3u;++j) ilIrradiance[4u*pixel+j]=floatBitsToUint(sky[j]);
        ilIrradiance[4u*pixel+3u]=flags;
        atomicAdd(ilCounts[3],1u);
    }
    ilFlush(lane,23u,29u);
}
