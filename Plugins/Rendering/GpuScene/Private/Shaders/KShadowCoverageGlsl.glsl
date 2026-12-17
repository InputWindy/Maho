#version 450
// RayTracingMaterialHitShaders.usf:837-880. Any-hit rejection leaves
// the remaining ray segment intact, including other faces of this cluster.
struct ShMask {
    vec2 uv;
    vec2 dx;
    vec2 dy;
    float alpha;
    float lod;
    uint flags;
    uint resourceIndex;
    uint levels;
};

#ifdef VF_WITH_TEXTURES
void shWriteLevel(uint a,VtLevel v) {
    shBuffer[a]=v.requested;
    shBuffer[a+1u]=v.page;
    shBuffer[a+2u]=v.mip;
    shBuffer[a+3u]=v.slot;
    shBuffer[a+4u]=v.generation.x;
    shBuffer[a+5u]=v.generation.y;
}
#endif

void shWriteMask(uint a,ShRay ray,uint caster,uint cluster,uint faceIndex,VfFace face,float cutoff,ShHit hit,ShMask m) {
    shBuffer[a]=ray.pixel;
    shBuffer[a+1u]=ray.slot;
    shBuffer[a+2u]=caster;
    shBuffer[a+3u]=cluster;
    shBuffer[a+4u]=faceIndex;
    shBuffer[a+5u]=face.words[0];
    shBuffer[a+6u]=face.binding.material;
    atomicExchange(shBuffer[a+7u],m.flags);
    for (uint k=0u;k<2u;++k) {
        shBuffer[a+8u+k]=floatBitsToUint(m.uv[k]);
        shBuffer[a+10u+k]=floatBitsToUint(m.dx[k]);
        shBuffer[a+12u+k]=floatBitsToUint(m.dy[k]);
    }
    shBuffer[a+14u]=floatBitsToUint(m.alpha);
    shBuffer[a+15u]=floatBitsToUint(cutoff);
    shBuffer[a+16u]=floatBitsToUint(m.lod);
    shBuffer[a+17u]=m.resourceIndex;
    shBuffer[a+30u]=floatBitsToUint(hit.t);
    shBuffer[a+31u]=m.levels;
}

// Igehy 1999 ray differentials, as derived in RenderShadowCoverage.md.
// Projecting along D cancels the plane-normal correction parallel to D.
// Solve the remaining 2x2 system in the same shear as the actual hit.
vec2 shUvDerivative(ShRay ray,ShHit hit,vec3 dp,vec2 ab,vec2 ac) {
    vec2 u=shProject(ray,ray.local?(1.0-hit.t)*dp:dp);
    float b=shEdge(u,hit.edgeC)/hit.determinantBC;
    float c=shEdge(hit.edgeB,u)/hit.determinantBC;
    precise vec2 derivative=ab*b+ac*c;
    return derivative;
}

bool shMask(ShRay ray,VfCluster c,uint cluster,uint faceIndex,VfFace face,GsRaster raster,ShHit hit) {
    GsTexture ref;
    bool albedo=gsTexture(face.binding,GS_ALBEDO,ref);
    ShMask m=ShMask(vec2(0),vec2(0),vec2(0),0.0,0.0,0u,ref.resourceIndex,0u);
    vec2 corners[3];
    bool hasUv=false;
    for (uint i=0u;i<3u;++i) {
        if (!vfMaskVertex(c,face,raster,face.words[2u+i],corners[i],hasUv)) {
            shFault(32u);
            return false;
        }
    }
    if (hasUv) {
        vec2 ab=corners[1]-corners[0],ac=corners[2]-corners[0];
        precise vec2 uv=corners[0]+(ab*hit.bc.x+ac*hit.bc.y);
        m.uv=uv;
        m.dx=shUvDerivative(ray,hit,shVector(shPixel(ray.pixel)+3u),ab,ac);
        m.dy=shUvDerivative(ray,hit,shVector(shPixel(ray.pixel)+6u),ab,ac);
        if (!vfFinite(vec3(uv,m.dx.x)) || !vfFinite(vec3(m.dx.y,m.dy))) {
            shFault(32u);
            return false;
        }
    }
    uint n=shCount(18u,1u);
    bool inspect=lgWork.Inspect!=0u && n<SH_WITNESSES;
    uint witness=SH_HEADER+SH_SAMPLE*n;
    // Protect diagnostic stores against reusing a ticket on counter wrap.
    if (inspect) inspect=atomicCompSwap(shBuffer[witness+7u],0u,~0u)==0u;
    bool sampled=hasUv && albedo;
    float colorAlpha=0.0;
    if (sampled) {
#ifdef VF_WITH_TEXTURES
        VtSample tex;
        if (!vtSample(ref.resourceIndex,ref.generation,vfMapping(),ref.layer,
                      m.uv,true,m.dx,m.dy,0.0,1u,true,tex)) {
            shFault(64u);
            return false;
        }
        colorAlpha=tex.rgba.a;
        m.lod=tex.lod;
        m.levels=tex.levels;
        shCount(20u,1u);
        shCount(21u,tex.count*tex.levels);
        if (inspect) {
            shWriteLevel(witness+18u,tex.fine);
            if (tex.levels==2u) shWriteLevel(witness+24u,tex.coarse);
        }
#else
        shFault(64u);
        return false;
#endif
    }
    bool available;
    bool pass=vfCoverage(raster,albedo,sampled,colorAlpha,m.alpha,available);
    if (!pass) shCount(19u,1u);
    if (inspect) {
        m.flags=(hit.front?1u:0u)|(raster.twoSided?2u:0u)|(hasUv?4u:0u)|
                (albedo?8u:0u)|(sampled?16u:0u)|(pass?32u:0u)|
                ((c.scene.flags&GS_MIRRORED)!=0u?64u:0u);
        shWriteMask(witness,ray,c.scene.slot,cluster,faceIndex,face,raster.alphaCutoff,hit,m);
    }
    return pass;
}
