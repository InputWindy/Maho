#version 450
// UE 5.6 NaniteHierarchyTraversal.ush:63-99,116-154,365-403 and
// NaniteClusterCulling.usf:392-471,484-546. The spatial tree enumerates
// parts. Whole-group selection then follows the separate reduction DAG.
// One workgroup exclusively owns one visible instance's arena, so each
// breadth and DAG level can finish with a workgroup-local barrier.
shared uint vcTail;
shared uint vcFirst;
const uint VC_DIRECT=0x80000000u;

void vcVisit(VcTransform t,uint d,uint instanceIndex,uint nodes,uint groups,uint s,bool caster) {
    uint part=gDirectory[s+12u],child=gDirectory[s+13u];
    if (part==~0u && child==~0u) return;
    atomicAdd(vQueue[6],1u);
    uint clip;
    bool candidate=vcBox(t,vcVector(s),vcVector(s+4u),clip);
    // A caster may lie outside every camera plane. Request its whole
    // cut, but only enqueue camera work for the original visible parts.
    if (!candidate && !caster) {
        // A part's own box need not include other members or the coarser
        // representation. The local cube enclosing its shared LOD sphere
        // contains even the corners of those cluster AABBs. Parent cubes
        // enclose child cubes by the GPAG outward rounding contract.
        vec3 center=vcVector(s+8u);
        float radius=uintBitsToFloat(gDirectory[s+11u]);
        if (!vcBox(t,center-radius,center+radius,clip)) {
            atomicAdd(vQueue[7],1u);
            return;
        }
    }
    if (child!=~0u) {
        uint n=atomicAdd(vcTail,1u);
        if (n>=gDirectory[d+24u]) { vfScanError(34u,child); return; }
        vQueue[nodes+n]=child;
        return;
    }
    // Request before testing residency. All parts of a group agree on
    // the sphere and error, so this only elects the group for one test.
    uint g=gDirectory[gcParts(d)+4u*part];
    if (g!=~0u) {
        atomicOr(vQueue[groups+g],VC_DIRECT);
        atomicMin(vcFirst,g);
    }
    if (!candidate) return;
    uint n=atomicAdd(vQueue[8],1u);
    if (n>=vfWork.PartLimit) return;
    uint a=vcPartAt(n);
    vQueue[a]=instanceIndex;
    vQueue[a+1u]=part;
}

uint vcParent(uint d,uint g) {
    return gcClusters(d)+20u*gDirectory[gcGroups(d)+4u*g];
}

// GeometryPagesIndex.h:134-185 authenticates sorted levels and strict
// increases on every upstream edge, including edges skipping levels.
uint vcLevelEnd(uint d,uint begin,uint end) {
    uint level=gDirectory[vcParent(d,begin)+2u];
    uint lo=begin+1u,hi=end;
    while (lo<hi) {
        uint mid=lo+(hi-lo)/2u;
        if (gDirectory[vcParent(d,mid)+2u]==level) lo=mid+1u;
        else hi=mid;
    }
    return lo;
}

void vcRefine(GsInstance i,VcTransform t,float stretch,uint d,uint groups,uint g) {
    uint mark=vQueue[groups+g];
    if (mark==0u) return;
    uint parent=vcParent(d,g);
    uint direct=(mark&VC_DIRECT)!=0u?vcPriority(t,stretch,parent):0u;
    uint priority=max(direct,mark&~VC_DIRECT);
    // The demand retains the priority. The shared cut stores only the
    // intersection with residency for both primary and secondary rays.
    vQueue[groups+g]=0u;
    if (priority==0u) return;
    uint count=gDirectory[gcGroups(d)+4u*g+1u];
    for (uint p=0u;p<count;++p) {
        uint ancestor=gDirectory[parent+20u*p+4u];
        if (ancestor==~0u) continue;
        // This bit is stable from the preceding tree barrier until the
        // ancestor's own level. Concurrent contributions change only the
        // low 31 bits, even when parents belong to different groups.
        uint flag=atomicAdd(vQueue[groups+ancestor],0u)&VC_DIRECT;
        atomicMax(vQueue[groups+ancestor],flag|priority);
    }
    // Both the demand set above and A9's installed set are upward closed.
    // Their intersection therefore replaces *every* parent or none.
    uint expanded=gState[gcExpanded(i.geometry,g)];
    vQueue[groups+g]=expanded;
    uint n=atomicAdd(vQueue[10],1u);
    if (expanded!=0u) atomicAdd(vQueue[12],1u);
    if (direct!=0u) atomicAdd(vQueue[13],1u);
    if (n>=vfWork.DemandLimit) return;
    uint a=vcDemandAt(n);
    vQueue[a]=i.slot;
    vQueue[a+1u]=i.generation.x;
    vQueue[a+2u]=i.generation.y;
    vQueue[a+3u]=i.instance;
    vQueue[a+4u]=i.geometry;
    vQueue[a+5u]=i.geometryGeneration.x;
    vQueue[a+6u]=i.geometryGeneration.y;
    vQueue[a+7u]=g;
    vQueue[a+8u]=priority;
    vQueue[a+9u]=expanded;
    vQueue[a+10u]=direct;
    vQueue[a+11u]=gDirectory[parent+2u];
}

void main() {
    uint n=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (n>=vQueue[1]) return;
    GsInstance i;
    uint d,nodes;
    if (!vcReadInstance(n,i,d,nodes)) { vfScanError(35u,n); return; }
    VcTransform t=vcTransform(i);
    bool caster=vcShadows() && (i.flags&GS_SHADOW)!=0u;
    uint nodeCount=gDirectory[d+24u],groupCount=gDirectory[d+22u];
    uint groups=nodes+nodeCount;
    if (lane==0u) {
        vcTail=1u;
        vcFirst=groupCount;
        vQueue[nodes]=0u;
    }
    for (uint g=lane;g<groupCount;g+=gl_WorkGroupSize.x) vQueue[groups+g]=0u;
    groupMemoryBarrier();
    barrier();

    uint first=0u,last=1u;
    while (first<last) {
        if (lane==0u) atomicAdd(vQueue[5],last-first);
        for (uint k=lane;k<4u*(last-first);k+=gl_WorkGroupSize.x) {
            uint node=vQueue[nodes+first+k/4u];
            uint s=vcTree(d)+64u*node+16u*(k%4u);
            vcVisit(t,d,n,nodes,groups,s,caster);
        }
        groupMemoryBarrier();
        barrier();
        first=last;
        last=vcTail;
        // All lanes must take the same snapshot of the end of this breadth
        // before any writer can start allocating the following breadth.
        barrier();
        if (last>nodeCount) return;
    }

    if (caster) {
        // GPAG CheckTree guarantees exactly one parent per non-root
        // node. Reuse the exhausted FIFO to encode the DFS return path
        // of NaniteRayTrace.ush:230-281 without its fixed stack limit.
        if (last!=nodeCount) { vfScanError(37u,n); return; }
        for (uint k=lane;k<4u*nodeCount;k+=gl_WorkGroupSize.x) {
            uint child=gDirectory[vcTree(d)+16u*k+13u];
            if (child!=~0u) vQueue[nodes+child]=k;
        }
    }

    float stretch=vcStretch(t);
    first=vcFirst;
    while (first<groupCount) {
        last=vcLevelEnd(d,first,groupCount);
        for (uint g=first+lane;g<last;g+=gl_WorkGroupSize.x)
            vcRefine(i,t,stretch,d,groups,g);
        groupMemoryBarrier();
        barrier();
        first=last;
    }
    // The exhausted root entry becomes the per-instance contribution bit.
    // Its next users are in a different dispatch after the graph barrier.
    if (lane==0u) {
        vQueue[nodes]=0u;
        if (caster) vQueue[vcSlotMap()+i.slot]=n+1u;
    }
}
