#version 450
// UE 5.6.1 NaniteCullingCommon.ush:447-491, NaniteClusterCulling.usf:853-879.
// Read-only camera, installation, scene, tasks and furthest pyramid. Each
// invocation owns either one original task or one entry in the deferred list.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint DR_NO_HISTORY=1u;
const uint DR_NO_TRANSFORM=2u;
const uint DR_UNCERTAIN=3u;
const uint DR_VISIBLE=4u;
const uint DR_OCCLUDED=5u;

struct DrTest {
    uint state;
    uint level;
    uvec2 lo;
    uvec2 hi;
    float nearest;
    uint furthest;
};

// gsPreviousRow represents *one* display step. A completed pyramid may
// be older if more displays are in flight. In that case the current row
// is usable only if unchanged since that pyramid, including slot resets.
bool drHistoryTransform(GsInstance i,uvec2 old,out VcTransform t) {
    uvec2 now=vfDisplay();
    if (old.y>now.y || (old.y==now.y && old.x>=now.x)) return false;
    if (old+uvec2(1u,uint(old.x==~0u))==now) {
        if (!gsHistory(i,now)) return false;
        t=vcRows(gsPreviousRow(i,now,0u),gsPreviousRow(i,now,1u),gsPreviousRow(i,now,2u));
    } else {
        if (i.updated.y>old.y || (i.updated.y==old.y && i.updated.x>old.x)) return false;
        t=vcTransform(i);
    }
    return true;
}

// NaniteHZBCull.ush:444-540. For positive W, each extremum of an affine
// ratio over the box occurs at a corner. Bound both corner evaluation
// and raster vertex evaluation using the absolute-dot envelope of vcBox.
// See docs/ue_distill/RenderTemporalOcclusion.md for the error model.
bool drFootprint(VcTransform t,vec3 lo,vec3 hi,out uvec2 first,out uvec2 last,out float nearest) {
    vec3 bound=vcEnvelope(vcView(),t,lo,hi);
    vec2 scale=abs(vec2(vfWork.ScaleX,vfWork.ScaleY));
    vec4 magnitude=vec4(bound.xy*scale,abs(vfWork.DepthB)+abs(vfWork.DepthA)*bound.z,bound.z);
    if (any(isnan(magnitude)) || any(isinf(magnitude))) return false;
    // The clip x/y carries p.z*jitterNdc as well. Its magnitude bound is
    // abs(jitterNdc)*bound.z; the zero encoding leaves the old terms intact.
    if (vfWork.PackedJitter!=0u) magnitude.xy+=abs(drJitterNdc())*bound.z;
    // Two three-term dots, translation, projection and envelope arithmetic
    // fit the same 16-roundoff bound per path as view culling. Include an
    // absolute floor for flush-to-zero and propagate it through projection.
    const float u=1.0/16777216.0;
    const float gamma16=(16.0*u)/(1.0-16.0*u);
    float tiny=uintBitsToFloat(0x00800000u);
    vec4 error=2.0*gamma16*magnitude+32.0*tiny*(1.0+vec4(scale,abs(vfWork.DepthA),1.0));
    // Outward rounding of endpoints, division and viewport conversion.
    const float gamma8=(8.0*u)/(1.0-8.0*u);
    vec2 lower=vec2(uintBitsToFloat(0x7f7fffffu)),upper=-lower;
    nearest=0.0;
    for (uint k=0u;k<8u;++k) {
        vec3 point=mix(lo,hi,notEqual(uvec3(k)&uvec3(1u,2u,4u),uvec3(0u)));
        DrProjection projection;
        vec4 h=drProject(t,point,projection);
        vec4 a=h-error,b=h+error;
        // Never reject at a near, eye or far-plane ambiguity.
        if (!(a.z>0.0 && a.w>b.z && b.w>=a.w) || any(isinf(b))) return false;
        vec3 mn=a.xyz/mix(vec3(a.w),vec3(b.w),greaterThan(a.xyz,vec3(0.0)));
        vec3 mx=b.xyz/mix(vec3(b.w),vec3(a.w),greaterThan(b.xyz,vec3(0.0)));
        if (!vfFinite(mn) || !vfFinite(mx)) return false;
        lower=min(lower,mn.xy);
        upper=max(upper,mx.xy);
        nearest=max(nearest,mx.z);
    }
    nearest+=gamma8*nearest+8.0*tiny;
    if (!(nearest>0.0 && nearest<1.0)) return false;
    // A full pixel of outward rounding also covers subpixel snapping at
    // either endpoint. Clamp before integer conversion for offscreen boxes.
    vec2 size=vec2(drWidth(),drHeight());
    if (any(greaterThan(lower,vec2(1.0+gamma8))) || any(lessThan(upper,vec2(-1.0-gamma8))))
        return false;
    vec2 begin=(max(lower,vec2(-1.0))+1.0-gamma8)*(0.5*size);
    vec2 end=(min(upper,vec2(1.0))+1.0+gamma8)*(0.5*size);
    first=uvec2(max(floor(begin)-1.0,vec2(0.0)));
    last=uvec2(min(ceil(end),size-1.0));
    return all(lessThanEqual(first,last));
}

// NaniteHZBCull.ush:39-107,135-201. Use inclusive texels at the first
// level already reduced by two. Alignment may require one coarser level.
void drQuery(uint index,VcTransform t,uint row,inout DrTest test) {
    test.state=DR_UNCERTAIN;
    uvec2 first,last;
    float nearest;
    if (!drFootprint(t,vcVector(row+8u),vcVector(row+12u),first,last,nearest)) return;
    first>>=1u;
    last>>=1u;
    uvec2 span=last-first;
    uint level=uint(max(findMSB(max(span.x,span.y))-1,0));
    if (any(greaterThan((last>>level)-(first>>level),uvec2(3u)))) ++level;
    first>>=level;
    last>>=level;
    uvec2 size=(uvec2(drWidth(),drHeight())+1u)/2u;
    uint base=0u;
    for (uint l=0u;l<level;++l) {
        base+=size.x*size.y;
        size=(size+1u)/2u;
    }
    if (any(greaterThanEqual(last,size)) || !geoRange(base,size.x*size.y,uint(drPyramid.length()))) {
        drFault(24u,uvec2(index,level),base);
        return;
    }
    uint furthest=~0u;
    for (uint y=first.y;y<=last.y;++y)
        for (uint x=first.x;x<=last.x;++x)
            furthest=min(furthest,drPyramid[base+y*size.x+x]);
    if (furthest>floatBitsToUint(1.0)) {
        drFault(26u,uvec2(index,level),furthest);
        return;
    }
    // A zero (hole or far plane) and equality both retain the task.
    bool hidden=nearest<uintBitsToFloat(furthest);
    test=DrTest(hidden?DR_OCCLUDED:DR_VISIBLE,level,first,last,nearest,furthest);
}

void drEvidence(uint index,DrTest test) {
    uint a=drList(3u)+16u*index+(vfWork.Phase==DR_POST?8u:0u);
    drTarget[a]=test.state;
    drTarget[a+1u]=test.level;
    drTarget[a+2u]=test.lo.x;
    drTarget[a+3u]=test.lo.y;
    drTarget[a+4u]=test.hi.x;
    drTarget[a+5u]=test.hi.y;
    drTarget[a+6u]=floatBitsToUint(test.nearest);
    drTarget[a+7u]=test.furthest;
}

void main() {
    uint n=vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    if (n>=drTarget[10]) return;
    bool post=vfWork.Phase==DR_POST;
    uint index=n;
    if (post) {
        if (n>=drTarget[25]) return;
        index=drTarget[drList(1u)+n];
        if (index>=drTarget[10]) { drFault(25u,uvec2(index,n),0u); return; }
        atomicAdd(drTarget[26],1u);
    }
    VfTask task=vfTask(index);
    VfCluster c;
    uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
    if (error!=0u) { drFault(error,uvec2(index,0u),0u); return; }
    DrTest test=DrTest(DR_NO_HISTORY,0u,uvec2(0u),uvec2(0u),0.0,0u);
    uvec2 old=uvec2(vfWork.HistoryLo,vfWork.HistoryHi);
    if (post) {
        drQuery(index,vcTransform(c.scene),c.record,test);
    } else if (old!=uvec2(0u)) {
        VcTransform t;
        if (drHistoryTransform(c.scene,old,t)) {
            atomicAdd(drTarget[28],1u);
            drQuery(index,t,c.record,test);
        } else test.state=DR_NO_TRANSFORM;
    }
    if (vfWork.Inspect!=0u) drEvidence(index,test);

    // Each of the three lists has Capacity words. Depth.Prepare verified
    // nTasks<=Capacity and faces<=128*nTasks. One append per invocation
    // and a single retest per deferred index bound all counters and stores.
    if (test.state==DR_OCCLUDED) {
        if (post) {
            atomicAdd(drTarget[27],1u);
            atomicAdd(drTarget[31],task.faces);
        } else {
            uint deferred=atomicAdd(drTarget[25],1u);
            drTarget[drList(1u)+deferred]=index;
        }
    } else {
        uint slot=atomicAdd(drArgs[post?11u:6u],1u);
        drTarget[drList(post?2u:0u)+slot]=index;
        atomicAdd(drTarget[post?30u:29u],task.faces);
    }
}
