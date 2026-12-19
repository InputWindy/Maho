#version 450
// UE 5.6 VirtualShadowMapProjectionDirectional.ush:16-36,38-145,153-164,204-220
// and VirtualShadowMapProjectionCommon.ush:193-297,388-437. Physical depth
// and the receiver use the same signed light-axis metres at every level.
// Only the texel spacing changes across mappings.
const float VS_PI=3.14159265358979323846;

float vsMaxComponent(vec3 p) { return max(max(p.x,p.y),p.z); }

// Existing hard-shadow start-distance roundoff budget in metres
// (KShadowRayGlsl.shGenerate), applied on the comparison axis.
bool vsRoundoff(vec3 p,out float start) {
    float magnitude=vsMaxComponent(abs(p));
    float radius=magnitude>0.0?magnitude*length(p/magnitude):0.0;
    if (floatBitsToUint(radius)>0x7f7fffffu-16u) return false;
    start=max(0.00390625/100.0,uintBitsToFloat(floatBitsToUint(radius)+16u)-radius);
    return true;
}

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
    vec3 p=vsVector(base);
    float start;
    if (!vsRoundoff(p,start)) return false;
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
    if (physical>=vMeta[2] || physical>=uint(vDepth.length())/(2u*VS_AREA)) return false;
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

// UE VirtualShadowMapProjectionCommon.ush:365-442 single-tap path. It keeps
// the geometric-plane bias so the Point mode remains the analytic fallback.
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
    float occluder=vsDecode(key)-vsDepthDeltaW();
    float bias;
    if (isnan(occluder) || isinf(occluder) ||
        !vsBias(pixel,tapLevel,vec2(texel)+0.5-tapProjected.xy,bias)) return false;
    blocked=occluder-bias>tapProjected.z;
    return true;
}

// ---------------------------------------------------------------------------
// UE 5.6 directional SMRT (VirtualShadowMapProjectionDirectional.ush:16-164,
// VirtualShadowMapSMRTCommon.ush:38-67, MonteCarlo.ush:113-135,
// RandomInterleavedGradientNoise.ush:11-18, VirtualShadowMapSMRTTemplate.ush:26-137)
// ---------------------------------------------------------------------------
vec2 vsR2Sequence(int n) {
    return fract(float(n)*vec2(0.754877669,0.569840296));
}

// RandomInterleavedGradientNoise.ush:11-18 with the static single-frame
// FrameId=0 so one capture is deterministic and cannot boil between frames.
float vsInterleavedGradientNoise(vec2 uv) {
    return fract(52.9829189*fract(dot(uv,vec2(0.06711056,0.00583715))));
}

// MonteCarlo.ush:113-135. Epsilon 2^-64 keeps the radius in [0,1) and
// removes the 0/0 case; the sign of p is copied onto the disk coordinate.
vec2 vsUniformSampleDiskConcentric(vec2 E) {
    vec2 p=2.0*E-0.99999994;
    vec2 a=abs(p);
    float lo=min(a.x,a.y);
    float hi=max(a.x,a.y);
    float phi=VS_PI*0.25*(lo/(hi+5.421010862427522e-20)+2.0*(a.y>=a.x?1.0:0.0));
    vec2 disk=hi*vec2(cos(phi),sin(phi));
    disk.x=p.x<0.0?-abs(disk.x):abs(disk.x);
    disk.y=p.y<0.0?-abs(disk.y):abs(disk.y);
    return disk;
}

// VirtualShadowMapProjectionDirectional.ush:153-164. The ray direction only
// depends on the light disk sample; texel dither never moves the direction.
vec3 vsRandomRayDir(vec3 L,float sourceRadius,vec2 E) {
    if (!(sourceRadius>0.0)) return L;
    vec2 disk=vsUniformSampleDiskConcentric(E)*sourceRadius;
    vec3 N=L;
    vec3 dPdu=cross(N,abs(N.x)>1e-6?vec3(1.0,0.0,0.0):vec3(0.0,1.0,0.0));
    vec3 dPdv=cross(dPdu,N);
    return normalize(N+dPdu*disk.x+dPdv*disk.y);
}

// VirtualShadowMapProjectionDirectional.ush:16-29 in metres per virtual
// texel. The Plane equation nu*du+nv*dv+nz*dz=0 gives
// dz/dtexel = -(nu,nv)/(nz*scale). UE clamps the equivalent UV slope to
// +-0.05; with a 4R level width, ZRange=2000R and 16384 texels that is
// 25 texelSize per texel, i.e. 25/scale in this metric space.
vec2 vsDepthSlopeDirectional(vec3 normal,uint level) {
    float scale=vsScale(level);
    float maxSlope=25.0/(scale>0.0?scale:1.0);
    if (!(scale>0.0)) return vec2(0.0);
    float nu=dot(normal,vsAxis(0u));
    float nv=dot(normal,vsAxis(1u));
    float nz=dot(normal,vsAxis(2u));
    // Guard the grazing case without inventing a slope: saturate through the
    // same clamp UE applies, preserving the sign of the planar components.
    float nzSafe=nz>=0.0?max(nz,1e-4):min(nz,-1e-4);
    vec2 slope=-vec2(nu,nv)/(nzSafe*scale);
    return clamp(slope,vec2(-maxSlope),vec2(maxSlope));
}

// VirtualShadowMapProjectionDirectional.ush:31-36 with the UE one-metre
// (100 cm) hard clamp from VirtualShadowMapProjectionCommon.ush:285-294.
float vsSlopeBiasDirectional(vec2 slope,vec2 offset) {
    return min(2.0*max(0.0,dot(slope,offset)),1.0);
}

// VirtualShadowMapSMRTTemplate.ush:9-10 contract: ReferenceDepth is set even
// when the sample is invalid. Empty texels (key == 0u) and missing/out-of-
// range pages are both invalid; neither is a legal depth and therefore
// neither can become an occluder or pollute the ray history/slope.
struct VsSmrtSample {
    bool bValid;
    float sampleDepth;
    float referenceDepth;
};

VsSmrtSample vsSmrtFindSample(uint level,vec3 rayStart,vec3 rayStep,float t,float depthDelta) {
    VsSmrtSample result;
    result.bValid=false;
    result.sampleDepth=0.0;
    result.referenceDepth=0.0;
    vec3 samplePos=rayStart+rayStep*t;
    result.referenceDepth=samplePos.z;
    if (!vsFinite(samplePos)) return result;
    if (any(lessThan(samplePos.xy,vec2(0.0))) || any(greaterThanEqual(samplePos.xy,vec2(VS_TEXELS))))
        return result;
    float scale=vsScale(level);
    if (!(scale>0.0)) return result;
    vec2 origin=vsOrigin(level);
    // Reconstruct the world point at the ray position so an LODOffset page
    // can be reprojected exactly: all levels share the same light-axis z.
    precise vec3 point=(vsAxis(0u)*(samplePos.x-origin.x)+vsAxis(1u)*(samplePos.y-origin.y))/scale+
        vsAxis(2u)*samplePos.z;
    uint tapLevel;
    vec3 tapProjected;
    uvec2 page;
    uint physical,offset;
    if (!vsResolveTap(level,samplePos,point,samplePos.xy,tapLevel,tapProjected,page,physical,offset))
        return result;
    uvec2 first=page*VS_PAGE;
    uvec2 texel=clamp(uvec2(max(tapProjected.xy,vec2(0.0))),first,first+(VS_PAGE-1u));
    uvec2 local=texel-first;
    uint key=vDepth[physical*VS_AREA+local.y*VS_PAGE+local.x];
    if (key==0u) return result;
    // Cached texels are relative to cacheOriginW; restore this frame's
    // camera-relative light-axis depth before the ray history sees it.
    float depth=vsDecode(key)-depthDelta;
    if (isnan(depth) || isinf(depth)) return result;
    result.sampleDepth=depth;
    result.bValid=true;
    return result;
}

// VirtualShadowMapSMRTTemplate.ush:26-137. Samples walk from the light-side
// end of the ray back to the receiver. SampleTime is Pow2(x) = x*x.
void vsSmrtRayCast(uint level,vec3 rayStart,vec3 rayStep,uint numSteps,float stepOffset,
    float extrapolateSlope,float depthDelta,out bool bHit) {
    bHit=false;
    bool hasHistory=false;
    float depthHistory=0.0;
    float depthHistoryTime=-1.0;
    float depthSlope=0.0;
    float prevReferenceDepth=-1.0;
    float timeScale=-1.0/float(numSteps);
    float timeBias=1.0+(1.0-stepOffset)*timeScale;
    for (int s=0;s<=int(numSteps);++s) {
        float sampleTime=(s==int(numSteps))?0.0:(timeScale*float(s)+timeBias)*(timeScale*float(s)+timeBias);
        VsSmrtSample tap=vsSmrtFindSample(level,rayStart,rayStep,sampleTime,depthDelta);
        if (!tap.bValid) continue;
        float referenceDepth=tap.referenceDepth;
        float sampleDepth=tap.sampleDepth;
        if (!hasHistory) {
            hasHistory=true;
            depthHistory=sampleDepth;
            depthHistoryTime=sampleTime;
            if (sampleDepth>referenceDepth) { bHit=true; return; }
        } else {
            float deltaReference=referenceDepth-prevReferenceDepth;
            float compareTolerance=abs(deltaReference)*1.05;
            bool bBehind=(sampleDepth-referenceDepth)>compareTolerance;
            float depthForComparison=sampleDepth;
            float deltaHistoryTime=sampleTime-depthHistoryTime;
            if (bBehind) {
                if (extrapolateSlope>0.0) depthForComparison=depthSlope*deltaHistoryTime+depthHistory;
                else depthForComparison=depthHistory;
            } else if (sampleDepth!=depthHistory && abs(deltaHistoryTime)>1e-7) {
                depthSlope=(sampleDepth-depthHistory)/deltaHistoryTime;
                depthSlope=clamp(depthSlope,-extrapolateSlope,extrapolateSlope);
                depthHistory=sampleDepth;
                depthHistoryTime=sampleTime;
            }
            float depthDiff=referenceDepth-depthForComparison;
            float halfTolerance=0.5*compareTolerance;
            if (abs(depthDiff+halfTolerance)<halfTolerance) { bHit=true; return; }
        }
        prevReferenceDepth=referenceDepth;
    }
}

// VirtualShadowMapProjectionDirectional.ush:175-317.
bool vsSmrt(uint pixel,out float visibility) {
    visibility=1.0;
    uint base=shPixel(pixel);
    vec3 point;
    uint level;
    vec3 projected;
    if (!vsReceiverPoint(pixel,point) || !vsReceiverLevel(point,level,projected)) return false;
    // GetMappedClipmapId (:38-71): start the ray in the coarse clipmap that
    // actually owns the mapped page instead of falling back inside every
    // sample. A missing centre page is an unserved fault.
    uint mappedLevel;
    vec3 mappedProjected;
    uvec2 mappedPage;
    uint mappedPhysical,mappedOffset;
    if (!vsResolveTap(level,projected,point,projected.xy,mappedLevel,mappedProjected,
        mappedPage,mappedPhysical,mappedOffset)) return false;
    if (mappedOffset!=0u) {
        vsCount(16u,1u);
        level=mappedLevel;
        projected=mappedProjected;
    }
    float scale=vsScale(level);
    if (!(scale>0.0)) return false;
    const float depthDelta=vsDepthDeltaW();
    vec3 L=vsAxis(2u);
    // UE uses the G-Buffer shading normal, not a dx cross dy triangle normal.
    vec3 normal=vsVector(base+12u);
    float normalLength=vsLengthSafe(normal);
    if (!(normalLength>0.0) || !vsFinite(normal) || isinf(normalLength)) normal=L;
    else normal/=normalLength;
    vec2 depthSlope=vsDepthSlopeDirectional(normal,level);
    float distanceToEye=vsLengthSafe(point);
    if (!(distanceToEye>=0.0) || isinf(distanceToEye)) return false;
    uint rayCount=max(1u,uint(vMeta[39]));
    uint samplesPerRay=max(1u,uint(vMeta[40]));
    float rayLengthScale=uintBitsToFloat(vMeta[41]);
    float extrapolateMaxSlope=uintBitsToFloat(vMeta[42]);
    float texelDitherScale=uintBitsToFloat(vMeta[43]);
    float sourceAngleDegrees=uintBitsToFloat(vMeta[44]);
    float sourceRadius=sin(0.5*radians(max(0.0,sourceAngleDegrees)));
    // VirtualShadowMapProjectionDirectional.ush:118. UE's |CVar * _33| in
    // clip-depth/t equals CVar centimetres per t in world space
    // (VirtualShadowMapClipmap.cpp:440-447), hence the exact metre convert.
    float extrapolateSlope=max(0.0,extrapolateMaxSlope*0.01);
    float rayLength=max(rayLengthScale*distanceToEye,1e-3);
    int first=int(vMeta[33]);
    float lodBias=uintBitsToFloat(vMeta[34]);
    // Directional.ush:213-220 converted from UV to this level's virtual
    // texels: 0.5 * TexelDitherScale * Distance / exp2(level - bias).
    float ditherScaleTexels=0.5*texelDitherScale*distanceToEye/exp2(float(first+int(level))-lodBias);
    if (!(ditherScaleTexels>=0.0) || isinf(ditherScaleTexels) || isnan(ditherScaleTexels))
        ditherScaleTexels=0.0;
    uint px=pixel%lgWork.Width,py=pixel/lgWork.Width;
    vec2 pixelPos=vec2(px,py);
    // Projection.usf:807: one scalar per pixel shared by every ray.
    float stepOffset=vsInterleavedGradientNoise(pixelPos+0.5);
    // Cranley-Patterson rotation per pixel; R2 supplies the low-discrepancy
    // ray/dither pair without a blue-noise texture (SMRTCommon.ush:38-67).
    vec2 rotRay=vec2(stepOffset,vsInterleavedGradientNoise(pixelPos+vec2(17.5,31.5)));
    vec2 rotDither=vec2(vsInterleavedGradientNoise(pixelPos+vec2(43.5,11.5)),
        vsInterleavedGradientNoise(pixelPos+vec2(7.5,59.5)));
    float startRoundoff;
    if (!vsRoundoff(point,startRoundoff)) return false;
    uint missCount=0u;
    for (uint i=0u;i<rayCount;++i) {
        vec2 randRay=fract(vsR2Sequence(int(i))+rotRay);
        vec2 randDither=fract(vsR2Sequence(int(i+rayCount))+rotDither);
        vec3 rayDir=vsRandomRayDir(L,sourceRadius,randRay);
        vec2 texelOffset=(randDither-0.5)*ditherScaleTexels;
        float optimalBias=vsSlopeBiasDirectional(depthSlope,texelOffset);
        // Screen-space ray start is not wired in this milestone, so the
        // world offset is zero but the subtraction structure stays in place.
        const float rayStartOffset=0.0;
        optimalBias=max(0.0,optimalBias-abs(rayStartOffset));
        vec3 rayStart=point+rayDir*rayStartOffset;
        vec3 rayVector=rayDir*rayLength;
        vec3 rayStartProjected=vsProject(level,rayStart);
        vec3 rayStepProjected=vec3(dot(rayVector,vsAxis(0u)),dot(rayVector,vsAxis(1u)),
            dot(rayVector,vsAxis(2u)))*vec3(scale,scale,1.0);
        rayStartProjected.xy+=texelOffset;
        rayStartProjected.z+=optimalBias+startRoundoff;
        if (!vsFinite(rayStartProjected) || !vsFinite(rayStepProjected)) return false;
        bool hit;
        vsSmrtRayCast(level,rayStartProjected,rayStepProjected,samplesPerRay,stepOffset,
            extrapolateSlope,depthDelta,hit);
        if (!hit) ++missCount;
    }
    visibility=float(missCount)/float(rayCount);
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
        // VS_FLAG_LOCAL_VSM = 4u: leave Point/Spot request bits to
        // VsmLocal.Project. The flag-off path below is unchanged.
        if ((vMeta[45u]&4u)!=0u) {
            uint local=0u,remaining=bits;
            while (remaining!=0u) {
                uint bit=uint(findLSB(remaining));
                remaining&=remaining-1u;
                uint slot=32u*word+bit;
                if (slot<lgWork.HighWater) {
                    uint type=shBuffer[shLight(slot)+1u];
                    if (type==1u || type==2u) local|=1u<<bit;
                }
            }
            bits&=~local;
            if (bits==0u) continue;
        }
        bool ok=light!=0u && word==(light-1u)/32u && bits==(1u<<((light-1u)&31u));
        float visibility=0.0;
        if (ok) {
            uint filterType=uint(vMeta[38]);
            if (filterType==0u) {
                bool blocked;
                if (!vsSample(pixel,blocked)) ok=false;
                else visibility=blocked?0.0:1.0;
            } else if (filterType==1u) {
                if (!vsSmrt(pixel,visibility)) ok=false;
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
