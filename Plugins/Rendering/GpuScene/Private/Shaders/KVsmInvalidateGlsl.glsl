#version 450
// Per-bounds shadow-caster invalidation. UE FInvalidateInstancePagesLoadBalancerCS
// / VirtualShadowMapCacheInvalidation.ush projects the old and new caster
// bounds against the current frame page table. One workgroup owns one
// uploaded record and lane l owns clipmap level l, so all 32 levels are
// projected in parallel. The projection uses the exact 64-ULP error envelope
// of KVsmCullGlsl so the invalidated page window is a strict superset of the
// pages the raster pass can touch.
const uint VS_INV_GPAG_ERROR=1u<<9u;
const uint VS_INV_HEADER=4u;
const uint VS_INV_RECORD=16u;

struct VsInvTransform {
    mat3 axes;
    vec3 translation;
};

vec3 vsInvVector(uint p) {
    return uintBitsToFloat(uvec3(gDirectory[p],gDirectory[p+1u],gDirectory[p+2u]));
}
mat3 vsInvAbs(mat3 m) { return mat3(abs(m[0]),abs(m[1]),abs(m[2])); }
bool vsInvFinite(vec3 p) { return !any(isnan(p)) && !any(isinf(p)); }
bool vsInvTiny(vec3 p) {
    uvec3 mag=floatBitsToUint(p)&uvec3(0x7fffffffu);
    return any(lessThan(mag-uvec3(1u),uvec3((25u<<23u)-1u)));
}

// The GPAG root bounds of KVsmCullGlsl::vcRoot. Every table and directory
// offset is validated before the root tree is read, so a corrupt or stale
// invalidation record cannot dereference outside the bound buffers.
bool vsInvRoot(uint geometry,out vec3 lo,out vec3 hi,out bool tiny) {
    const uint tn=uint(gTable.length()),dn=uint(gDirectory.length());
    if (tn<8u || gTable[0]!=1u || gTable[3]>(tn-8u)/8u || geometry>=gTable[3]) return false;
    const uint entry=8u+8u*geometry;
    const uint d=gTable[entry+2u],words=gTable[entry+3u];
    if (words<28u || d>dn || words>dn-d) return false;
    const uint sections=gDirectory[d+17u],rows=(words-28u)/20u;
    if (sections>rows || gDirectory[d+21u]>rows-sections) return false;
    const uint end=d+words;
    const uint clusters=d+28u+20u*sections;
    if (clusters>end) return false;
    const uint groups=clusters+20u*gDirectory[d+21u];
    if (groups>end) return false;
    const uint parts=groups+4u*gDirectory[d+22u];
    if (parts>end) return false;
    const uint tree=parts+4u*gDirectory[d+23u];
    const uint nodes=gDirectory[d+24u];
    if (nodes==0u || tree>end || nodes>(end-tree)/64u) return false;
    lo=vec3(0.0);
    hi=vec3(0.0);
    tiny=false;
    for (uint k=0u;k<4u;++k) {
        const uint s=tree+16u*k;
        if (gDirectory[s+12u]==~0u && gDirectory[s+13u]==~0u) return k!=0u;
        const vec3 a=vsInvVector(s),b=vsInvVector(s+4u);
        if (!vsInvFinite(a) || !vsInvFinite(b) || any(greaterThan(a,b))) return false;
        tiny=tiny || vsInvTiny(a) || vsInvTiny(b);
        lo=k==0u?a:min(lo,a);
        hi=k==0u?b:max(hi,b);
    }
    return true;
}

// Mark one resident physical page. A page requested this frame (pinned) is
// marked dirty in place, so its static slice survives a dynamic-only
// invalidation. A retained page records a persistent pending invalidation
// bit that Vsm.PageUpdate consumes only when the page is requested again.
void vsInvalidatePage(uint level,uvec2 page,uint flags) {
    const uint address=vsAddress(level,page);
    const uint entry=atomicOr(vMeta[address],0u);
    if ((entry&VS_RESIDENT)!=VS_RESIDENT) return;
    const uint physical=entry&VS_INDEX;
    if (physical>=vMeta[2u]) { vsFault(VS_INV_GPAG_ERROR); return; }
    const uint base=VS_PM_HEADER+VS_PM_PAGE_WORDS*physical;
    const uint oldFlags=atomicOr(vPageMeta[base],0u);
    if ((oldFlags&VS_PM_VALID)==0u) { vsFault(VS_INV_GPAG_ERROR); return; }
    const bool invalidateStatic=(flags&1u)!=0u;
    if ((oldFlags&VS_PM_PINNED)==0u) {
        const uint bits=invalidateStatic?(VS_PM_INV_STATIC|VS_PM_INV_DYNAMIC):VS_PM_INV_DYNAMIC;
        const uint prior=atomicOr(vPageMeta[base],bits);
        if ((prior&bits)!=bits) vsCount(59u,1u);
        return;
    }
    const uint metaBits=invalidateStatic?(VS_PM_DIRTY_STATIC|VS_PM_DIRTY_DYNAMIC):VS_PM_DIRTY_DYNAMIC;
    const uint tableBits=invalidateStatic?(VS_DIRTY_STATIC|VS_DIRTY_DYNAMIC):VS_DIRTY_DYNAMIC;
    const uint prior=atomicOr(vPageMeta[base],metaBits);
    if ((prior&VS_PM_DIRTY_DYNAMIC)==0u) vsCount(57u,1u);
    if (invalidateStatic && (prior&VS_PM_DIRTY_STATIC)==0u) vsCount(53u,1u);
    if ((prior&metaBits)==metaBits) return;
    vsCount(59u,1u);
    atomicOr(vMeta[address],tableBits);
    const uint a=vsLevel(level);
    atomicOr(vMeta[5u],1u<<level);
    atomicMin(vMeta[a+3u],page.x);
    atomicMin(vMeta[a+4u],page.y);
    atomicMax(vMeta[a+5u],page.x);
    atomicMax(vMeta[a+6u],page.y);
}

void main() {
    if ((vMeta[45u]&2u)!=0u) return;
    const uint count=vInvalidations[0];
    const uint item=gl_WorkGroupID.x;
    if (count==0u || item>=count) return;
    const uint lane=gl_LocalInvocationID.x;
    if (lane>=VS_LEVELS) return;
    const uint base=VS_INV_HEADER+VS_INV_RECORD*item;
    if (uint(vInvalidations.length())<base+VS_INV_RECORD) { vsFault(1u); return; }
    const uint geometry=vInvalidations[base];
    const uint flags=vInvalidations[base+1u];
    if ((flags&3u)==0u) return;
    // R[2] carries an optional local bounds expansion margin as float bits.
    // Existing scene records leave it zero; WPO / skinning casters use it to
    // invalidate every page the deformed geometry can reach.
    const float pad=uintBitsToFloat(vInvalidations[base+2u]);
    const bool padValid=pad>0.0 && !isnan(pad) && !isinf(pad);
    const uint level=lane;

    VsInvTransform t;
    vec4 r0=uintBitsToFloat(uvec4(vInvalidations[base+4u],vInvalidations[base+5u],
        vInvalidations[base+6u],vInvalidations[base+7u]));
    vec4 r1=uintBitsToFloat(uvec4(vInvalidations[base+8u],vInvalidations[base+9u],
        vInvalidations[base+10u],vInvalidations[base+11u]));
    vec4 r2=uintBitsToFloat(uvec4(vInvalidations[base+12u],vInvalidations[base+13u],
        vInvalidations[base+14u],vInvalidations[base+15u]));
    t.axes=transpose(mat3(r0.xyz,r1.xyz,r2.xyz));
    t.translation=vec3(r0.w,r1.w,r2.w)-vec3(vfWork.EyeX,vfWork.EyeY,vfWork.EyeZ);

    vec3 lo,hi;
    bool tiny;
    const bool root=vsInvRoot(geometry,lo,hi,tiny);
    if (padValid && root) {
        lo-=vec3(pad);
        hi+=vec3(pad);
    }
    uvec2 first,last;
    if (!root) {
        // A corrupt root cannot give an exact footprint: keep the complete
        // level resident set safe and report the GPAG error.
        vsFault(VS_INV_GPAG_ERROR);
        first=uvec2(0u);
        last=uvec2(VS_DIM-1u);
    } else if (tiny) {
        first=uvec2(0u);
        last=uvec2(VS_DIM-1u);
    } else {
        // KViewCastersGlsl bound path, identical to vsOverlaps.
        const mat3 magnitude=vsInvAbs(t.axes);
        precise vec3 center=t.axes*(lo*0.5+hi*0.5)+t.translation;
        precise vec3 extent=magnitude*(hi*0.5-lo*0.5);
        precise vec3 bound=magnitude*max(abs(lo),abs(hi))+abs(t.translation);
        const vec3 u=abs(vsAxis(0u)),v=abs(vsAxis(1u));
        precise vec2 radius=vec2(dot(u,extent),dot(v,extent));
        precise vec2 envelope=vec2(dot(u,bound),dot(v,bound));
        precise vec2 p=vsProject(level,center).xy;
        precise vec2 error=(64.0/16777216.0)*(envelope*vsScale(level)+abs(vsOrigin(level)))+
            64.0*uintBitsToFloat(0x00800000u);
        precise vec2 r=radius*vsScale(level)+error+0.5/256.0;
        const vec2 a=p-r,b=p+r;
        if (any(isnan(a)) || any(isnan(b)) || any(isinf(a)) || any(isinf(b))) {
            first=uvec2(0u);
            last=uvec2(VS_DIM-1u);
        } else {
            // The invalidation window is independent of this frame's dirty
            // rect: a steady frame has no dirty pages at all, yet every
            // cached physical page must still be reachable by its owner
            // mapping. Clamp only to the clipmap page range.
            const vec2 low=max(floor(a/128.0),vec2(0.0));
            const vec2 high=min(floor(b/128.0),vec2(float(VS_DIM-1u)));
            if (any(greaterThan(low,high))) return;
            first=uvec2(low);
            last=uvec2(high);
        }
    }
    for (uint y=first.y;y<=last.y;++y)
        for (uint x=first.x;x<=last.x;++x)
            vsInvalidatePage(level,uvec2(x,y),flags);
}
