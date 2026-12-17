#version 450
// VirtualShadowMapProjectionCommon.ush:193-297,388-437 and
// ShadowFilteringCommon.ush:97-119,244-261. Physical depth and the
// receiver use the same signed light-axis metres at every level. Only
// the texel spacing changes across mappings.
float vsMaxComponent(vec3 p) { return max(max(p.x,p.y),p.z); }
bool vsBias(uint pixel,uint level,vec2 delta,out float bias) {
    uint base=shPixel(pixel);
    vec3 dx=vsVector(base+3u),dy=vsVector(base+6u);
    float x=vsMaxComponent(abs(dx)),y=vsMaxComponent(abs(dy));
    if (!(x>0.0 && y>0.0)) return false;
    vec3 u=dx/x,v=dy/y;
    precise vec3 n=u.yzx*v.zxy-u.zxy*v.yzx;
    float span=vsMaxComponent(abs(n));
    if (!(span>0.0) || !vsFinite(n)) return false;
    n/=span;
    // Solve n dot (dU,dV,dW) = 0 at the actual sampled texel centre.
    // UE bounds the positive double slope term by 100 cm. A grazing
    // plane has no finite slope; clamp it to one metre instead of
    // dividing by zero or taking the sign of zero.
    float z=dot(n,vsAxis(2u));
    vec2 planar=vec2(dot(n,vsAxis(0u)),dot(n,vsAxis(1u)));
    float absZ=abs(z);
    float slope=0.0;
    if (absZ==0.0) slope=1.0;
    else {
        float rise=-dot(planar,delta/vsScale(level))*(z>0.0?1.0:-1.0);
        slope=rise>0.0?(2.0*rise>=absZ?1.0:2.0*rise/absZ):0.0;
    }
    // Existing hard-shadow start-distance roundoff budget in metres
    // (KShadowRayGlsl.shGenerate), applied on the comparison axis.
    vec3 p=vsVector(base);
    float magnitude=vsMaxComponent(abs(p));
    float radius=magnitude>0.0?magnitude*length(p/magnitude):0.0;
    if (floatBitsToUint(radius)>0x7f7fffffu-16u) return false;
    float start=max(0.00390625/100.0,uintBitsToFloat(floatBitsToUint(radius)+16u)-radius);
    bias=slope+start;
    return !isnan(bias) && !isinf(bias);
}

// Resolve one virtual texel against the page table. `centre` is the
// base-level texel centre of the tap; a page with LOD offset falls back
// to an integer parent page and reprojects this tap through the same
// affine transform UE uses. A missing entry simply invalidates the tap.
bool vsResolveTap(uint level,vec3 projected,vec3 point,vec2 centre,
    out uint tapLevel,out vec3 tapProjected,out uvec2 page,out uint physical,out uint offset) {
    page=uvec2(centre)/VS_PAGE;
    uint entry=vMeta[vsAddress(level,page)];
    offset=(entry>>20u)&63u;
    if ((entry&VS_VALID)==0u || offset>=VS_LEVELS-level) return false;
    physical=entry&VS_INDEX;
    if (physical>=vMeta[7] || physical>=uint(vDepth.length())/VS_AREA) return false;
    tapLevel=level;
    tapProjected=projected;
    if (offset!=0u) {
        for (uint k=0u;k<offset;++k) page=vsParent(level+k,page);
        tapLevel=level+offset;
        precise vec3 tapPoint=point+
            (vsAxis(0u)*(centre.x-projected.x)+vsAxis(1u)*(centre.y-projected.y))/vsScale(level);
        tapProjected=vsProject(tapLevel,tapPoint);
        if (!vsFinite(tapProjected)) return false;
    }
    return vsPage(tapLevel,page)==physical+1u;
}

bool vsSample(uint pixel,out bool blocked) {
    vec3 point;
    uint level;
    vec3 projected;
    if (!vsReceiverPoint(pixel,point) || !vsReceiverLevel(point,level,projected)) return false;
    uint tapLevel;
    vec3 tapProjected;
    uvec2 page;
    uint physical,offset;
    if (!vsResolveTap(level,projected,point,projected.xy,tapLevel,tapProjected,page,physical,offset))
        return false;
    if (offset!=0u) vsCount(16u,1u);
    // Integer parent transforms identify the exact page even if float
    // rounding put the reprojected point on the adjacent page boundary.
    uvec2 first=page*VS_PAGE;
    uvec2 texel=clamp(uvec2(max(tapProjected.xy,vec2(0.0))),first,first+(VS_PAGE-1u));
    uvec2 local=texel-first;
    uint key=vDepth[physical*VS_AREA+local.y*VS_PAGE+local.x];
    blocked=false;
    if (key==0u) return true;
    float occluder=vsDecode(key),bias;
    if (isnan(occluder) || isinf(occluder) ||
        !vsBias(pixel,tapLevel,vec2(texel)+0.5-tapProjected.xy,bias)) return false;
    blocked=occluder-bias>tapProjected.z;
    return true;
}

// One tap of the 4x4 source footprint. Invalid pages and out-of-range
// texels drop their weight; the caller renormalizes over valid taps.
bool vsTap(uint pixel,uint level,vec3 projected,vec3 point,ivec2 vt,
    out bool valid,out bool coarse,out float visibility) {
    valid=false;
    coarse=false;
    visibility=1.0;
    if (vt.x<0 || vt.y<0 || vt.x>=int(VS_TEXELS) || vt.y>=int(VS_TEXELS)) return true;
    uint tapLevel;
    vec3 tapProjected;
    uvec2 page;
    uint physical,offset;
    if (!vsResolveTap(level,projected,point,vec2(vt)+0.5,tapLevel,tapProjected,page,physical,offset))
        return true;
    valid=true;
    coarse=offset!=0u;
    uint key;
    vec2 delta;
    if (offset==0u) {
        uvec2 local=uvec2(vt)-page*VS_PAGE;
        key=vDepth[physical*VS_AREA+local.y*VS_PAGE+local.x];
        delta=vec2(vt)+0.5-projected.xy;
    } else {
        uvec2 first=page*VS_PAGE;
        uvec2 texel=clamp(uvec2(max(tapProjected.xy,vec2(0.0))),first,first+(VS_PAGE-1u));
        uvec2 local=texel-first;
        key=vDepth[physical*VS_AREA+local.y*VS_PAGE+local.x];
        delta=vec2(texel)+0.5-tapProjected.xy;
    }
    if (key==0u) return true;
    float occluder=vsDecode(key),bias;
    if (isnan(occluder) || isinf(occluder) || !vsBias(pixel,tapLevel,delta,bias)) return false;
    float receiverDepth=offset==0u?projected.z:tapProjected.z;
    visibility=occluder-bias>receiverDepth?0.0:1.0;
    return true;
}

bool vsPcf(uint pixel,out float visibility) {
    visibility=0.0;
    vec3 point;
    uint level;
    vec3 projected;
    if (!vsReceiverPoint(pixel,point) || !vsReceiverLevel(point,level,projected)) return false;
    // The centre receiver page must be served; neighbouring pages may be
    // unallocated and only lose their tap weight.
    uint centerLevel;
    vec3 centerProjected;
    uvec2 centerPage;
    uint centerPhysical,centerOffset;
    if (!vsResolveTap(level,projected,point,projected.xy,centerLevel,centerProjected,
        centerPage,centerPhysical,centerOffset)) return false;
    vec2 texelPos=projected.xy-0.5;
    vec2 fracPos=fract(texelPos);
    ivec2 baseTexel=ivec2(floor(texelPos))-ivec2(1);
    float wx[4]=float[4](1.0-fracPos.x,1.0,1.0,fracPos.x);
    float wy[4]=float[4](1.0-fracPos.y,1.0,1.0,fracPos.y);
    float visSum=0.0,wSum=0.0;
    bool usedCoarse=false;
    for (int iy=0;iy<4;++iy) {
        for (int ix=0;ix<4;++ix) {
            float w=wx[ix]*wy[iy];
            if (w<=0.0) continue;
            bool valid;
            bool coarse;
            float vis;
            if (!vsTap(pixel,level,projected,point,baseTexel+ivec2(ix,iy),valid,coarse,vis)) return false;
            if (!valid) continue;
            usedCoarse=usedCoarse || coarse;
            visSum+=w*vis;
            wSum+=w;
        }
    }
    if (!(wSum>0.0)) return false;
    if (usedCoarse) vsCount(16u,1u);
    visibility=clamp(visSum/wSum,0.0,1.0);
    return true;
}

void main() {
    uint pixel=vsThread(),pixels=lgWork.Width*lgWork.Height;
    if (pixel>=pixels || !shStorage()) return;
    if (pixel==0u) {
        for (uint j=0u;j<4u;++j) shBuffer[18u+j]=vMeta[12u+j];
        shBuffer[22]=vMeta[8];
        if (atomicOr(vMeta[1],0u)!=0u) atomicOr(shBuffer[15],1u);
    }
    uint light=vMeta[4],request=shRequest(pixel),factor=shFactor(pixel);
    for (uint word=0u;word<shWords();++word) {
        uint bits=shBuffer[request+word];
        if (bits==0u) continue;
        bool ok=light!=0u && word==(light-1u)/32u && bits==(1u<<((light-1u)&31u));
        float visibility=0.0;
        if (ok) {
            uint filterType=uint(vMeta[38]);
            if (filterType==0u) {
                bool blocked;
                if (!vsSample(pixel,blocked)) ok=false;
                else visibility=blocked?0.0:1.0;
            } else if (filterType==1u) {
                if (!vsPcf(pixel,visibility)) ok=false;
            } else ok=false;
        }
        if (!ok) {
            vsCount(17u,bitCount(bits));
            vsFault(32u);
            atomicOr(shBuffer[15],1u);
            continue;
        }
        uint slot=light-1u;
        uint occlusion=uint(clamp(round((1.0-visibility)*65535.0),0.0,65535.0));
        uint lane=slot>>1u,shift=16u*(slot&1u);
        shBuffer[factor+lane]=(shBuffer[factor+lane]&~(0xffffu<<shift))|(occlusion<<shift);
        atomicAdd(shBuffer[16],1u);
        if (occlusion==65535u) atomicAdd(shBuffer[17],1u);
    }
    atomicAdd(shBuffer[23],1u);
}
