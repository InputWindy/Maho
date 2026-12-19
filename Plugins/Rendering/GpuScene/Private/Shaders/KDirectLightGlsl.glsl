#version 450
// UE 5.6.1 DeferredLightingCommon.ush:251-291,538-580 and
// DynamicLightingCommon.ush:58-66. See RenderDirectLighting.md for
// project units, zero source radius, hard cones and two-sided normals.

// cos(phi) - cos(outer) = sin(outer-phi) * (sin(outer)+sin(phi))
//                        / (1+cos(outer-phi)).
// Divide the corresponding differences for the inner and sample angles.
// Use axial and transverse lengths even for a cone so narrow that both
// stored cosines round to one. Test equal authored angles as a hard edge.
float dlCone(uint row,vec3 fromLight) {
    vec3 axis=lgVec(row+28u);
    precise float z=dot(axis,fromLight);
    if (z<=0.0) return 0.0;
    precise vec3 cr=fromLight.yzx*axis.zxy-fromLight.zxy*axis.yzx;
    float radius=lgMax(abs(cr));
    float r=radius>0.0?radius*length(cr/radius):0.0;
    float co=uintBitsToFloat(lgTable[row+27u]),so=uintBitsToFloat(lgTable[row+33u]);
    float ci=uintBitsToFloat(lgTable[row+31u]),si=uintBitsToFloat(lgTable[row+34u]);
    precise float outer=z*so-r*co;
    if (outer<0.0) return 0.0;
    precise float inner=z*si-r*ci;
    if (inner>=0.0 || lgTable[row+24u]==lgTable[row+25u]) return 1.0;
    if (outer==0.0) return 0.0;
    float lengthZR=length(vec2(z,r));
    precise float width=ci*so-si*co;
    if (!(width>0.0)) { lgFault(32u); return 0.0; }
    float t=(outer/width)*((so+r/lengthZR)/(so+si))*((1.0+ci*co+si*so)/(lengthZR+z*co+r*so));
    t=clamp(t,0.0,1.0);
    return t*t;
}

// UE CapsuleLightIntegrate.ush:51-73, CapsuleLight.ush:95-127.
// ProjectImporterTypes.h uses squared emitting radius as distance bias.
// Keep the emitting radius independent of the finite influence sphere.
float dlCosine(float n,float s) {
    if (n>=s || s==0.0) return clamp(n,0.0,1.0);
    float h=s+max(n,-s);
    return h*(h/s)*0.25;
}

vec3 dlTerm(uint row,bool local,vec3 point,vec3 normal,inout uint flags) {
    bool resolved=(lgTable[row]&8u)!=0u;
    vec3 axis=lgVec(row+28u);
    float factor=1.0;
    if (local) {
        // Avoid losing a small emitter separation to the intermediate
        // camera translation. Keep Q - Eye in two limbs until subtracting
        // the actual camera-relative triangle position.
        vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
        SurfacePair center=surfacePair(lgVec(row+12u),-eye);
        precise vec3 delta=surfaceSubtract(center,SurfacePair(point,vec3(0.0))).hi;
        if (!lgFinite(delta)) { lgFault(32u); return vec3(0.0); }
        float scale=lgMax(abs(delta));
        float radius=uintBitsToFloat(lgTable[row+15u]);
        if (scale>radius) return vec3(0.0);
        if (scale==0.0) {
            flags|=DL_COINCIDENT;
            if (!resolved) flags|=DL_UNRESOLVED;
            return vec3(0.0);
        }
        vec3 offset=delta/scale;
        float dist=length(offset);
        float ratio=(scale/radius)*dist;
        if (ratio>=1.0) return vec3(0.0);
        float cone=lgTable[row+1u]==2u?dlCone(row,-offset):1.0;
        if (cone==0.0) return vec3(0.0);
        if (!resolved) { flags|=DL_UNRESOLVED; return vec3(0.0); }
        float source=uintBitsToFloat(lgTable[row+19u]);
        float unit=max(source,scale);
        float d=(scale/unit)*dist;
        float r=source/unit;
        float inv=1.0/(d*d+r*r);
        float n=dlCosine(dot(normal,offset/dist),min(1.0,r*sqrt(inv)));
        float q=ratio*ratio;
        float window=1.0-q*q;
        factor=(((n*window*window*cone)*inv)/unit)/unit;
    } else {
        if (!resolved) { flags|=DL_UNRESOLVED; return vec3(0.0); }
        factor=clamp(dot(normal,-axis),0.0,1.0);
    }
    vec3 value=lgVec(row+20u)*(uintBitsToFloat(lgTable[row+32u])*factor);
    if (!lgFinite(value) || any(lessThan(value,vec3(0.0)))) lgFault(64u);
    return value;
}

// Kahan compensated accumulation. The tile and view use atomic allocation
// and may deliver the same set in different orders.
struct DlSum {
    vec3 total;
    vec3 correction;
};

void dlAdd(inout DlSum sum,vec3 term,inout uint count) {
    if (!any(greaterThan(term,vec3(0.0)))) return;
    precise vec3 y=term-sum.correction;
    precise vec3 t=sum.total+y;
    precise vec3 c=(t-sum.total)-y;
    sum=DlSum(t,c);
    ++count;
}

#ifdef DL_WITH_MATERIAL
// Per-light PBR response. The light geometry, radius, cone, distance falloff
// and double-float position difference are the exact ones in dlTerm above;
// only the cosine/albedo/BRDF response is replaced by the UE 5.6 BxDF
// (ShadingModels.ush:247-341,399-614,821-833). The BxDF supplies N.L exactly
// once, so the light radiance here is deliberately NOT multiplied by the
// cosine. The early-outs and flag side effects are copied one-to-one from
// dlTerm so Shadow.PrepareMaterial and Shadow.ApplyMaterial derive identical
// flags, request bits and contribution counts.
struct DlPbrTerm
{
    vec3 Surface;
    vec3 Transmission;
};

DlPbrTerm dlPbrBxDF(uint row,bool local,vec3 point,vec3 V,MatGBufferData mat,inout uint flags) {
    DlPbrTerm result;
    result.Surface=vec3(0.0);
    result.Transmission=vec3(0.0);
    bool resolved=(lgTable[row]&8u)!=0u;
    vec3 axis=lgVec(row+28u);
    vec3 L;
    vec3 radiance;
    if (local) {
        // Avoid losing a small emitter separation to the intermediate camera
        // translation (same two-limb subtraction as dlTerm).
        vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
        SurfacePair center=surfacePair(lgVec(row+12u),-eye);
        precise vec3 delta=surfaceSubtract(center,SurfacePair(point,vec3(0.0))).hi;
        if (!lgFinite(delta)) { lgFault(32u); return result; }
        float scale=lgMax(abs(delta));
        float radius=uintBitsToFloat(lgTable[row+15u]);
        if (scale>radius) return result;
        if (scale==0.0) {
            flags|=DL_COINCIDENT;
            if (!resolved) flags|=DL_UNRESOLVED;
            return result;
        }
        vec3 offset=delta/scale;
        float dist=length(offset);
        float ratio=(scale/radius)*dist;
        if (ratio>=1.0) return result;
        float cone=lgTable[row+1u]==2u?dlCone(row,-offset):1.0;
        if (cone==0.0) return result;
        if (!resolved) { flags|=DL_UNRESOLVED; return result; }
        float source=uintBitsToFloat(lgTable[row+19u]);
        float unit=max(source,scale);
        float d=(scale/unit)*dist;
        float r=source/unit;
        float inv=1.0/(d*d+r*r);
        float q=ratio*ratio;
        float window=1.0-q*q;
        float attenuation=((window*window*cone)*inv)/unit/unit;
        L=offset/dist;
        radiance=lgVec(row+20u)*(uintBitsToFloat(lgTable[row+32u])*attenuation);
    } else {
        if (!resolved) { flags|=DL_UNRESOLVED; return result; }
        L=-axis;
        radiance=lgVec(row+20u)*uintBitsToFloat(lgTable[row+32u]);
    }
    if (!lgFinite(radiance) || any(lessThan(radiance,vec3(0.0)))) { lgFault(64u); return result; }
    // Unlit returns zero direct light (its only output is the indirect
    // compose emissive term). The loop and its flag side effects still ran.
    if (mat.ShadingModelType==5u) return result;
    const bool energy=(mat.MaterialFlags&MAT_GBUFFER_FLAG_ENERGY_CONSERVATION)!=0u;
    PbrLighting lighting;
    if (mat.ShadingModelType==2u) {
        lighting=pbrTwoSidedFoliageBxDF(mat.ShadingWorldNormal,V,L,mat.BaseColor,mat.Metallic,
            mat.Specular,mat.Roughness,vec3(mat.Custom1,mat.Custom2,mat.Custom3),mat.Custom0,energy);
    } else if ((mat.MaterialFlags&MAT_GBUFFER_FLAG_CLEAR_COAT)!=0u && mat.Custom0>0.0) {
        lighting=pbrClearCoatBxDF(mat.ShadingWorldNormal,V,L,mat.BaseColor,mat.Metallic,
            mat.Specular,mat.Roughness,mat.Custom0,mat.Custom1,energy);
    } else {
        lighting=pbrDefaultLitBxDF(mat.ShadingWorldNormal,V,L,mat.BaseColor,mat.Metallic,
            mat.Specular,mat.Roughness,energy);
    }
    result.Surface=(lighting.Diffuse+lighting.Specular)*radiance;
    result.Transmission=lighting.Transmission*radiance;
    return result;
}

// Unoccluded PBR contribution for one light (surface + foliage transmission).
vec3 dlPbrTerm(uint row,bool local,vec3 point,vec3 V,MatGBuffer mat,inout uint flags) {
    const DlPbrTerm term=dlPbrBxDF(row,local,point,V,matUnpackGBuffer(mat),flags);
    return term.Surface+term.Transmission;
}
#endif
