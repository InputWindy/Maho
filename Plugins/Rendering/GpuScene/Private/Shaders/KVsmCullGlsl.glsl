#version 450
// UE 5.6.1 NaniteCullingCommon.ush:424-444, NaniteClusterCulling.usf:
// 748-777,791-853. Each workgroup visits one scene slot, including
// offscreen instances. Carry the set of writable levels with the cluster:
// the raster pass opens its GPAG once for all overlapping page windows.
const uint VS_CUT_ERROR=1u<<8u;
const uint VS_GPAG_ERROR=1u<<9u;
const uint VS_TASK_OVERFLOW=1u<<10u;

bool vsCutReady() {
    if (uint(vQueue.length())<=VC_HEADER || !vcDirectoryFits() ||
        gsTable[0]!=GS_VERSION || vcHighWater()>gsTable[1] ||
        uvec2(gTable[1],gTable[2])!=vfInstallation()) return false;
    return vQueue[27]==1u && vQueue[28]==lgWork.View &&
        (vQueue[2]|vQueue[4]|vQueue[9]|vQueue[11])==0u &&
        vQueue[1]<=vcInstances() && vQueue[3]<=vcCapacity() &&
        vQueue[8]<=vcParts() && vQueue[10]<=vcDemands();
}

// A source operand at exponent >= -102 has normal spacing after
// halving. Retain uncertain boxes instead of losing a possible caster.
bool vsTiny(vec3 p) {
    uvec3 mag=floatBitsToUint(p)&uvec3(0x7fffffffu);
    return any(lessThan(mag-uvec3(1u),uvec3((25u<<23u)-1u)));
}

uint vsOverlaps(VcTransform t,vec3 lo,vec3 hi,uint levels,bool dynamic) {
    if (!vfFinite(lo) || !vfFinite(hi) || any(greaterThan(lo,hi))) {
        vsFault(VS_GPAG_ERROR);
        return 0u;
    }
    if (vsTiny(lo) || vsTiny(hi) || vsTiny(t.axes[0]) ||
        vsTiny(t.axes[1]) || vsTiny(t.axes[2])) return levels;
    // KViewCastersGlsl: center and half-width each evaluated in the
    // camera-relative frame. Bound both the box and transformed corners
    // with absolute magnitudes before cancellation. 64u covers the GPAG
    // box allowance (16u), two model transforms (8u each), projection
    // dots, scaling, translation and rounded endpoint additions.
    mat3 magnitude=vcAbs(t.axes);
    precise vec3 center=t.axes*(lo*0.5+hi*0.5)+t.translation;
    precise vec3 extent=magnitude*(hi*0.5-lo*0.5);
    precise vec3 bound=magnitude*max(abs(lo),abs(hi))+abs(t.translation);
    vec3 u=abs(vsAxis(0u)),v=abs(vsAxis(1u));
    precise vec2 radius=vec2(dot(u,extent),dot(v,extent));
    precise vec2 envelope=vec2(dot(u,bound),dot(v,bound));
    uint mask=0u;
    while (levels!=0u) {
        uint l=uint(findLSB(levels));
        levels&=levels-1u;
        precise vec2 p=vsProject(l,center).xy;
        precise vec2 error=(64.0/16777216.0)*(envelope*vsScale(l)+abs(vsOrigin(l)))+
            64.0*uintBitsToFloat(0x00800000u);
        // A rounded vertex can extend the bounds by half a subpixel.
        precise vec2 r=radius*vsScale(l)+error+0.5/256.0;
        vec2 a=p-r,b=p+r;
        if (any(isnan(a)) || any(isnan(b)) || any(isinf(a)) || any(isinf(b))) {
            mask|=1u<<l;
            continue;
        }
        uvec4 rect=vsRect(l);
        vec2 first=max(floor(a/128.0),vec2(rect.xy));
        vec2 last=min(floor(b/128.0),vec2(rect.zw));
        if (any(greaterThan(first,last))) continue;
        for (uint y=uint(first.y);y<=uint(last.y);++y) {
            for (uint x=uint(first.x);x<=uint(last.x);++x) {
                // Static casters only target pages whose static slice is
                // dirty; dynamic casters only target dynamic dirty pages.
                if ((dynamic?vsDirtyDynamicPage(l,uvec2(x,y)):vsDirtyStaticPage(l,uvec2(x,y)))==0u) continue;
                mask|=1u<<l;
                break;
            }
            if ((mask&(1u<<l))!=0u) break;
        }
    }
    return mask;
}

#ifdef VD_DEFORM
// Deformed casters expand the GPAG root and cluster bounds by the
// per-instance margin recorded in the deformation publication (UE
// InstanceDataManager.cpp:31-56,609-633).
uint vsOverlapsPadded(VcTransform t,vec3 lo,vec3 hi,uint levels,bool dynamic,float pad) {
    if (pad>0.0 && !isnan(pad) && !isinf(pad)) {
        lo-=vec3(pad);
        hi+=vec3(pad);
    }
    return vsOverlaps(t,lo,hi,levels,dynamic);
}
#endif

// The slot map binds each scene incarnation to the completed View.Tree
// expansion mask. The hierarchy's terminal boxes are indexed in parallel;
// part ownership and replacement must both agree with that mask.
void vsVisitPart(GsInstance i,VcTransform t,GeometryResource ref,uint d,uint maps,
                 uint groups,uint leaf,uint partId,uint levels,bool dynamic
#ifdef VD_DEFORM
                 ,float pad
#endif
                 ) {
    if (partId>=gDirectory[d+23u]) { vsFault(VS_GPAG_ERROR); return; }
    uint part=gcParts(d)+4u*partId;
    uint group=gDirectory[part];
    if (group!=~0u) {
        if (group>=gDirectory[d+22u]) { vsFault(VS_GPAG_ERROR); return; }
        if (vQueue[groups+group]==0u) return;
    }
    uint overlap;
#ifdef VD_DEFORM
    overlap=vsOverlapsPadded(t,vcVector(leaf),vcVector(leaf+4u),levels,dynamic,pad);
#else
    overlap=vsOverlaps(t,vcVector(leaf),vcVector(leaf+4u),levels,dynamic);
#endif
    if (overlap==0u) return;
    uint pageId=gDirectory[part+1u],range=gDirectory[part+2u];
    uint start=range&65535u,count=range>>16u;
    GeometryPage page;
    if (!geoResolvePage(ref,d,maps,pageId,page) || !geoRange(start,count,page.count)) {
        vsFault(VS_GPAG_ERROR);
        return;
    }
    for (uint k=start;k<start+count;++k) {
        uint id=gPool[page.base+4u+4u*k];
        if (id>=gDirectory[d+21u]) { vsFault(VS_GPAG_ERROR); return; }
        uint row=gcClusters(d)+20u*id;
        uint finer=gDirectory[row+3u];
        if (gDirectory[row]!=pageId || gDirectory[row+1u]!=k || gDirectory[row+4u]!=group ||
            (finer!=~0u && finer>=gDirectory[d+22u])) { vsFault(VS_GPAG_ERROR); return; }
        if (finer!=~0u && vQueue[groups+finer]!=0u) continue;
        uint mask;
#ifdef VD_DEFORM
        mask=vsOverlapsPadded(t,vcVector(row+8u),vcVector(row+12u),overlap,dynamic,pad);
#else
        mask=vsOverlaps(t,vcVector(row+8u),vcVector(row+12u),overlap,dynamic);
#endif
        if (mask==0u) continue;
        uint n=vsCount(9u,1u);
        if (n>=vMeta[3]) { vsFault(VS_TASK_OVERFLOW); return; }
        uint a=vsTask(n);
        vMeta[a]=i.slot;
        vMeta[a+1u]=i.generation.x;
        vMeta[a+2u]=i.generation.y;
        vMeta[a+3u]=id;
        vMeta[a+4u]=mask;
    }
}

void main() {
    uint slot=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (!vsCutReady()) { vsFault(VS_CUT_ERROR); return; }
    if (slot>=vcHighWater()) return;
    uvec4 id=gsIdentity(slot);
    bool caster=gsLive(id) && (id.z&(GS_VISIBLE|GS_SHADOW))==(GS_VISIBLE|GS_SHADOW);
    uint n=vQueue[vcSlotMap()+slot];
    if (caster!=(n!=0u) || n>vQueue[1]) { vsFault(VS_CUT_ERROR); return; }
    if (!caster) return;
    uint a=vcInstanceAt(n-1u);
    GsInstance i;
    if (vQueue[a]!=slot || id.xy!=uvec2(vQueue[a+1u],vQueue[a+2u]) ||
        !gsInstance(slot,id,i) || i.updated==uvec2(0u) ||
        i.updated.y>lgWork.SceneHi || (i.updated.y==lgWork.SceneHi && i.updated.x>lgWork.SceneLo)) {
        vsFault(VS_CUT_ERROR);
        return;
    }
    if (lane==0u) vsCount(8u,1u);
    // Nothing is rasterized when no dynamic dirty page exists; a pure static
    // dirty page always also carries the dynamic dirty bit. Static casters are
    // skipped entirely when the static layer has no work (zero static redraw).
    // Instances that exist in the deformation store always use the dynamic
    // slice, matching UE ShouldCacheInstanceAsStatic for skinned/WPO meshes.
#ifdef VD_DEFORM
    bool dynamic=(id.z&GS_DYNAMIC)!=0u;
    uint vdBase,vdCount;
    float vdPad=0.0;
    if (vdLookup(slot,vdBase,vdCount,vdPad)) dynamic=true;
#else
    const bool dynamic=(id.z&GS_DYNAMIC)!=0u;
#endif
    if (vMeta[57u]==0u) return;
    if (!dynamic && vMeta[53u]==0u) return;
    GeometryResource ref=GeometryResource(i.geometry,i.geometryGeneration,vfInstallation());
    uint d,maps;
    if (!geoResource(ref,d,maps) || gDirectory[d+17u]!=i.sections) { vsFault(VS_GPAG_ERROR); return; }
    uint nodes=gDirectory[d+24u],first=vQueue[a+3u],end=d+gTable[11u+8u*i.geometry];
    if (nodes==0u || !geoRange(first,nodes,vQueue[3]) ||
        !geoRange(first+nodes,gDirectory[d+22u],vQueue[3]) ||
        gDirectory[d+22u]>(end-gcGroups(d))/4u ||
        gDirectory[d+23u]>(end-gcParts(d))/4u) { vsFault(VS_GPAG_ERROR); return; }
    uint tree=gcParts(d)+4u*gDirectory[d+23u];
    if (nodes>(end-tree)/64u) { vsFault(VS_GPAG_ERROR); return; }
    uint groups=vcArena()+first+nodes;
    VcTransform t=vcTransform(i);
    vec3 lo=vcVector(tree),hi=vcVector(tree+4u);
    for (uint k=1u;k<4u;++k) {
        uint s=tree+16u*k;
        if (gDirectory[s+12u]==~0u && gDirectory[s+13u]==~0u) break;
        lo=min(lo,vcVector(s));
        hi=max(hi,vcVector(s+4u));
    }
    uint levels;
#ifdef VD_DEFORM
    levels=vsOverlapsPadded(t,lo,hi,vMeta[5],dynamic,vdPad);
#else
    levels=vsOverlaps(t,lo,hi,vMeta[5],dynamic);
#endif
    if (levels==0u) return;
    for (uint k=lane;k<4u*nodes;k+=gl_WorkGroupSize.x) {
        uint s=tree+16u*k;
        uint part=gDirectory[s+12u];
        if (part!=~0u) vsVisitPart(i,t,ref,d,maps,groups,s,part,levels,dynamic
#ifdef VD_DEFORM
            ,vdPad
#endif
            );
    }
}
