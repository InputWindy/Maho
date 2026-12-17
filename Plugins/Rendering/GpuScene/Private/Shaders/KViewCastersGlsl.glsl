#version 450
// One workgroup per range of scene slots. See RenderShadowHierarchy.md,
// UE 5.6.1 SceneCullingBuildExplicitBounds.usf:15-26,54-113,122-174
// and DynamicBVH.h:1278-1293. Rebuild from this view's published tree
// and transform, never from the primary frustum or its HZB result.
struct VcNode {
    vec3 lo;
    vec3 hi;
    uint state; // 0 empty, 1 finite interval, 2 descend unconditionally
    uint count;
};

shared VcNode vcNodes[VC_BLOCK_NODES];
shared vec3 vcLow[VC_BLOCK_SLOTS];
shared vec3 vcHigh[VC_BLOCK_SLOTS];
shared uint vcKeys[VC_BLOCK_SLOTS];

VcNode vcEmpty() { return VcNode(vec3(0.0),vec3(0.0),0u,0u); }

VcNode vcLeaf(uint slot) {
    if (slot>=vcHighWater()) return vcEmpty();
    uvec4 id=gsIdentity(slot);
    bool caster=gsLive(id) && (id.z&(GS_VISIBLE|GS_SHADOW))==(GS_VISIBLE|GS_SHADOW);
    uint n=vQueue[vcSlotMap()+slot];
    if (caster!=(n!=0u)) { vfScanError(38u,slot); return vcEmpty(); }
    if (!caster) return vcEmpty();
    GsInstance i;
    uint d,base;
    if (!vcReadInstance(n-1u,i,d,base) || i.slot!=slot || i.generation!=id.xy ||
        i.updated==uvec2(0u) || i.updated.y>vfWork.SceneHi ||
        (i.updated.y==vfWork.SceneHi && i.updated.x>vfWork.SceneLo) ||
        i.sections!=gDirectory[d+17u]) {
        vfScanError(38u,slot);
        return vcEmpty();
    }

    vec3 lo,hi;
    bool tiny;
    vec4 x=gsRow(i,0u),y=gsRow(i,1u),z=gsRow(i,2u);
    if (!vcRoot(i.geometry,d,lo,hi,tiny) || !vcFinite(x.xyz) || !vcFinite(y.xyz) ||
        !vcFinite(z.xyz) || !vcFinite(vec3(x.w,y.w,z.w))) {
        vfScanError(39u,slot);
        return vcEmpty();
    }

    // Flushed operands can be amplified by a large scale or coordinate.
    // Keep those candidates, including any overflow in the wide phase.
    VcNode uncertain=VcNode(vec3(0.0),vec3(0.0),2u,1u);
    if (tiny || vcTiny(x.xyz,0x00800000u) || vcTiny(y.xyz,0x00800000u) ||
        vcTiny(z.xyz,0x00800000u)) return uncertain;
    VcTransform t=vcRows(x,y,z);
    mat3 magnitude=vcAbs(t.axes);
    precise vec3 scale=magnitude*max(abs(lo),abs(hi))+abs(t.translation);
    // Reserve headroom for the independently bounded ray origin, the
    // difference and the existing per-node shBox interval evaluation.
    if (!vcFinite(scale) || any(greaterThan(scale,vec3(uintBitsToFloat(0x7e7fffffu))))) return uncertain;
    precise vec3 center=t.axes*(lo*0.5+hi*0.5)+t.translation;
    precise vec3 extent=magnitude*(hi*0.5-lo*0.5);
    // Per axis, in units u=2^-24 times the absolute envelope: 16 for
    // shBox expansion, two center/extent evaluations (<= 8 each),
    // two translations with residuals, endpoints and both slab tests.
    // 64 covers these paths and rounding the envelope itself. Include
    // a normal floor for flushed results. The query adds the origin's
    // share separately, so cancellation cannot shrink either allowance.
    precise vec3 pad=(64.0/16777216.0)*scale+64.0*uintBitsToFloat(0x00800000u);
    precise vec3 lower=center-extent-pad;
    precise vec3 upper=center+extent+pad;
    if (!vcFinite(lower) || !vcFinite(upper)) return uncertain;
    return VcNode(lower,upper,1u,1u);
}

// UE 5.6.1 MortonCode.ush:43-51, DynamicBVH.cpp:14-36. A degenerate
// axis contributes zero bits. Equal codes still have separate leaves.
uint vcMorton3(uint x) {
    x&=0x000003ffu;
    x=(x^(x<<16u))&0xff0000ffu;
    x=(x^(x<<8u))&0x0300f00fu;
    x=(x^(x<<4u))&0x030c30c3u;
    return (x^(x<<2u))&0x09249249u;
}

uint vcKey(uint state,vec3 center) {
    if (state!=1u) return state==0u?~0u:1u<<30u;
    vec3 span=vcHigh[0]-vcLow[0];
    uvec3 q=uvec3(0u);
    for (uint k=0u;k<3u;++k) {
        if (span[k]>=uintBitsToFloat(0x00800000u))
            q[k]=uint(((center[k]-vcLow[0][k])/span[k])*1023.0);
    }
    return vcMorton3(q.x)|(vcMorton3(q.y)<<1u)|(vcMorton3(q.z)<<2u);
}

void vcStoreNode(uint block,uint index,VcNode node,uint payload) {
    vcNodes[index]=node;
    uint a=vcBlockAt(block)+VC_NODE_WORDS*index;
    for (uint k=0u;k<3u;++k) {
        vQueue[a+k]=floatBitsToUint(node.lo[k]);
        vQueue[a+4u+k]=floatBitsToUint(node.hi[k]);
    }
    vQueue[a+3u]=node.state;
    vQueue[a+7u]=payload;
}

// Each child belongs to exactly one parent. Componentwise min/max
// preserves the leaves' outward endpoints without further rounding.
VcNode vcUnion(uint index) {
    VcNode result=vcEmpty();
    for (uint k=0u;k<4u;++k) {
        VcNode child=vcNodes[4u*index+1u+k];
        if (child.state==0u) continue;
        result.lo=result.state==0u?child.lo:min(result.lo,child.lo);
        result.hi=result.state==0u?child.hi:max(result.hi,child.hi);
        result.state=max(result.state,child.state);
        result.count+=child.count;
    }
    if (result.state==2u) { result.lo=vec3(0.0); result.hi=vec3(0.0); }
    return result;
}

void main() {
    uint block=vfWorkIndex(),lane=gl_LocalInvocationID.x;
    if (!vcShadows() || !vcDirectoryFits()) { vfScanError(38u); return; }
    if (block>=vcBlockCount()) return;
    // The only early exits above are workgroup-uniform. Even a partial
    // last group or failed input initializes every node of its block.
    bool ready=gsTable[0]==GS_VERSION && vcHighWater()<=gsTable[1] &&
        vQueue[vQueue.length()-1]==vcHighWater() && vQueue[27]==1u && vQueue[28]==vfWork.View &&
        vQueue[29]==vcInstances() && vQueue[30]==vcParts() && vQueue[31]==vcDemands() &&
        vQueue[1]<=vcInstances() && vQueue[3]<=vcCapacity();
    if (!ready) vfScanError(38u);
    VcNode leaf=vcEmpty();
    if (ready) leaf=vcLeaf(block*VC_BLOCK_SLOTS+lane);
    vec3 center=leaf.lo*0.5+leaf.hi*0.5;
    vec3 limit=vec3(uintBitsToFloat(0x7f7fffffu));
    vcLow[lane]=leaf.state==1u?center:limit;
    vcHigh[lane]=leaf.state==1u?center:-limit;
    for (uint width=VC_BLOCK_SLOTS/2u;width!=0u;width>>=1u) {
        barrier();
        if (lane<width) {
            vcLow[lane]=min(vcLow[lane],vcLow[lane+width]);
            vcHigh[lane]=max(vcHigh[lane],vcHigh[lane+width]);
        }
    }
    barrier();
    uint key=vcKey(leaf.state,center);
    vcKeys[lane]=key;
    barrier();

    // Fixed-size parallel ranking. The pair (Morton code, original lane)
    // is unique even for empty slots, so no two lanes write the same leaf.
    uint rank=0u;
    for (uint other=0u;other<VC_BLOCK_SLOTS;++other)
        rank+=uint(vcKeys[other]<key || (vcKeys[other]==key && other<lane));
    vcStoreNode(block,VC_BLOCK_LEAVES+rank,leaf,leaf.state==0u?0u:lane);

    // HZB.usf:244-289. Each level reads a complete, disjoint child
    // layer in shared memory. The graph publishes SSBO stores to Trace.
    for (uint width=VC_BLOCK_SLOTS/4u;width!=0u;width>>=2u) {
        barrier();
        if (lane<width) {
            uint index=(width-1u)/3u+lane;
            VcNode parent=vcUnion(index);
            vcStoreNode(block,index,parent,parent.count);
        }
    }
}
