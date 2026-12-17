#version 450
// UE 5.6.1 NaniteRayTrace.ush:131-200,203-284. Test the current camera
// cut of candidate casters, including offscreen parts.
// Only an accepted triangle terminates the search. This query promises
// binary visibility, not the nearest accepted primitive.
shared uint shReady;
shared uint shRays;
shared uint shBlocked;

bool shValid() {
    if (!shStorage() || shBuffer[0]!=1u || shBuffer[1]!=lgWork.View ||
        shBuffer[2]!=lgWork.Width || shBuffer[3]!=lgWork.Height ||
        uvec2(shBuffer[4],shBuffer[5])!=vfDisplay() ||
        uvec2(shBuffer[6],shBuffer[7])!=vfInstallation() ||
        uvec2(shBuffer[8],shBuffer[9])!=vfMapping() ||
        shBuffer[10]!=lgWork.RevisionLo || shBuffer[11]!=lgWork.RevisionHi ||
        shBuffer[12]!=lgWork.HighWater || shBuffer[13]!=lgWork.Live || shBuffer[14]!=lgWork.TileCapacity ||
        gsTable[0]!=GS_VERSION || uvec2(gTable[1],gTable[2])!=vfInstallation()) return false;
    uint n=uint(vQueue.length());
    if (n<=VC_HEADER || vcHighWater()>=n || vcHighWater()>gsTable[1] ||
        vcInstances()>n/VC_INSTANCE || vcDemands()>n/VC_DEMAND || vcParts()>n/VC_PART ||
        !vcDirectoryFits() || vQueue[27]!=1u || vQueue[28]!=lgWork.View) return false;
    return (vQueue[2]|vQueue[4]|vQueue[9]|vQueue[11])==0u && vQueue[1]<=vcInstances() &&
        vQueue[3]<=vcCapacity() && vQueue[8]<=vcParts() && vQueue[10]<=vcDemands();
}

vec3 shNodeVector(uint a) {
    return uintBitsToFloat(uvec3(vQueue[a],vQueue[a+1u],vQueue[a+2u]));
}

// Every caster must occur exactly once, even if no ray enters its block.
// Verify the complete directory independently of the ray counters. Each
// invocation owns one block at a time. Only the view total is shared.
bool shVerifyDirectory(uint block) {
    uint base=vcBlockAt(block),first=block*VC_BLOCK_SLOTS;
    uint count=min(VC_BLOCK_SLOTS,vcHighWater()-first);
    uvec2 expected=uvec2(0u),seen=uvec2(0u);
    for (uint lane=0u;lane<count;++lane) {
        uint slot=first+lane,n=vQueue[vcSlotMap()+slot];
        uvec4 id=gsIdentity(slot);
        bool caster=gsLive(id) && (id.z&(GS_VISIBLE|GS_SHADOW))==(GS_VISIBLE|GS_SHADOW);
        if (caster!=(n!=0u) || n>vQueue[1]) return false;
        if (!caster) continue;
        uint a=vcInstanceAt(n-1u);
        if (vQueue[a]!=slot || uvec2(vQueue[a+1u],vQueue[a+2u])!=id.xy) return false;
        expected[lane>>5u]|=1u<<(lane&31u);
    }
    for (uint node=0u;node<VC_BLOCK_NODES;++node) {
        uint a=base+node*VC_NODE_WORDS;
        uint state=vQueue[a+3u],value=vQueue[a+7u];
        vec3 lo=shNodeVector(a),hi=shNodeVector(a+4u);
        if (state>2u || !vfFinite(lo) || !vfFinite(hi) || any(greaterThan(lo,hi))) return false;
        if (node>=VC_BLOCK_LEAVES) {
            if (state==0u) {
                if (value!=0u) return false;
                continue;
            }
            if (value>=count) return false;
            uint word=value>>5u,bit=1u<<(value&31u);
            if ((seen[word]&bit)!=0u) return false;
            seen[word]|=bit;
            continue;
        }
        // Verify propagation of uncertainty and containment before
        // accepting any feedback, including feedback from missed blocks.
        uint status=0u,leaves=0u;
        for (uint k=1u;k<=4u;++k) {
            uint child=4u*node+k,b=base+child*VC_NODE_WORDS;
            uint flag=vQueue[b+3u];
            status=max(status,flag);
            leaves+=child<VC_BLOCK_LEAVES?vQueue[b+7u]:uint(flag!=0u);
            if (state==1u && flag==1u && (any(lessThan(shNodeVector(b),lo)) ||
                any(greaterThan(shNodeVector(b+4u),hi)))) return false;
        }
        if (state!=status || value!=leaves || value>count) return false;
    }
    if (seen!=expected) return false;
    shCount(22u,vQueue[base+7u]);
    return true;
}

bool shCluster(ShRay ray,VcTransform t,GsInstance i,uint id,uint row,GeometryResource ref) {
    GeometryCluster mesh;
    if (!geoCluster(ref,id,mesh)) { shFault(8u); return false; }
    VfCluster c=VfCluster(i,mesh,vfDisplay(),row);
    bool mirrored=(i.flags&GS_MIRRORED)!=0u;
    for (uint j=0u;j<mesh.faces;++j) {
        if (ray.receiver==uvec3(i.slot,id,j)) continue;
        VfFace face;
        if (vfTriangle(c,j,face)!=0u) { shFault(8u); return false; }
        vec3 p[3];
        for (uint k=0u;k<3u;++k) {
            uvec3 bits;
            if (!geoPosition(mesh,face.words[2u+k],bits)) { shFault(8u); return false; }
            precise vec3 vertex=t.axes*uintBitsToFloat(bits)+t.translation;
            p[k]=vertex;
        }
        ShHit hit;
        if (!shIntersect(ray,p,mirrored,hit)) continue;
        GsRaster raster=gsRaster(face.binding);
        if ((!hit.front && !raster.twoSided) || raster.blendModeType>VF_MASKED) continue;
        if (raster.blendModeType==VF_MASKED && !shMask(ray,c,id,j,face,raster,hit)) continue;
        return true;
    }
    return false;
}

// A group bit is the intersection of closure demand and complete
// installation. A part below an unexpanded group cannot be dereferenced.
bool shPart(ShRay ray,VcTransform t,GsInstance i,GeometryResource ref,uint d,uint groups,uint partId) {
    uint part=gcParts(d)+4u*partId;
    uint group=gDirectory[part];
    if (group!=~0u && vQueue[groups+group]==0u) return false;
    uint pageId=gDirectory[part+1u];
    uint range=gDirectory[part+2u],start=range&65535u,count=range>>16;
    GeometryPage page;
    if (!geoResolvePage(ref,d,gcMaps(i.geometry),pageId,page) || !geoRange(start,count,page.count)) {
        shFault(8u);
        return false;
    }
    for (uint index=start;index<start+count;++index) {
        uint id=gPool[page.base+4u+index*4u];
        if (id>=gDirectory[d+21u]) { shFault(8u); return false; }
        uint row=gcClusters(d)+id*20u;
        if (gDirectory[row]!=pageId || gDirectory[row+1u]!=index || gDirectory[row+4u]!=group) {
            shFault(8u);
            return false;
        }
        uint finer=gDirectory[row+3u];
        if (finer!=~0u && vQueue[groups+finer]!=0u) continue;
        if (shBox(ray,t,row+8u) && shCluster(ray,t,i,id,row,ref)) return true;
    }
    return false;
}

bool shCaster(ShRay ray,uint slot,uint index) {
    if (index>=vQueue[1]) { shFault(2u); return false; }
    uint a=vcInstanceAt(index);
    GsInstance i;
    if (vQueue[a]!=slot || !gsResolve(slot,uvec2(vQueue[a+1u],vQueue[a+2u]),i) ||
        (i.flags&(GS_VISIBLE|GS_SHADOW))!=(GS_VISIBLE|GS_SHADOW) ||
        i.updated.y>lgWork.SceneHi || (i.updated.y==lgWork.SceneHi && i.updated.x>lgWork.SceneLo)) {
        shFault(2u);
        return false;
    }
    GeometryResource ref=GeometryResource(i.geometry,i.geometryGeneration,vfInstallation());
    uint d,maps;
    if (!geoResource(ref,d,maps) || gDirectory[d+17u]!=i.sections) { shFault(4u); return false; }
    uint first=vQueue[a+3u],count=gDirectory[d+24u];
    if (count==0u || !geoRange(first,count+gDirectory[d+22u],vQueue[3])) { shFault(4u); return false; }
    uint nodes=vcArena()+first,groups=nodes+count;
    uint tree=gcParts(d)+4u*gDirectory[d+23u];
    VcTransform t=vcTransform(i);
    vec3 position=vec3(gsRow(i,0u).w,gsRow(i,1u).w,gsRow(i,2u).w);
    vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
    t.translation=surfaceSubtract(surfacePair(position,-eye),ray.origin).hi;
    if (!vfFinite(t.translation)) { shFault(16u); return false; }
    // DFS with one parent slot per node. CheckTree guarantees unique
    // inbound edges, increasing node indices and contiguous child slots.
    uint node=0u,lane=0u;
    for (;;) {
        if (lane==4u) {
            if (node==0u) break;
            uint parent=vQueue[nodes+node];
            if (parent/4u>=node || gDirectory[tree+16u*parent+13u]!=node) {
                shFault(4u);
                return false;
            }
            node=parent/4u;
            lane=parent%4u+1u;
            continue;
        }
        uint s=tree+16u*(4u*node+lane++);
        uint part=gDirectory[s+12u],child=gDirectory[s+13u];
        if (part==~0u && child==~0u) { lane=4u; continue; }
        if (!shBox(ray,t,s)) continue;
        if (child!=~0u) {
            if (child<=node || child>=count) { shFault(4u); return false; }
            node=child;
            lane=0u;
        } else {
            if (part>=gDirectory[d+23u]) { shFault(4u); return false; }
            if (shPart(ray,t,i,ref,d,groups,part)) return true;
        }
    }
    return false;
}

// UE NaniteRayTrace.ush:111-129. The broad phase uses camera-relative
// endpoints and one reciprocal per ray. GPAG still computes its own
// origin-relative transform and performs the original closed box test.
struct ShSlab {
    vec3 origin;
    vec3 pad;
    vec3 inverseDirection;
    bvec3 parallel;
    float limit;
    bool uncertain;
};

ShSlab shSlab(ShRay ray) {
    // The producer pads by 64u*S, here we add 64u*O plus the entire
    // omitted low limb. S bounds each absolute affine row, O the origin.
    // Budget in units of 2^-24 * (S+O): 16 for the existing GPAG guard,
    // 2*8 for center/extent and dot products, 8 for the two translations
    // and subtraction, 12 for division vs reciprocal and multiplication.
    // The remaining 12 cover rounding of guards and endpoints. Each side
    // also includes 64 minimum normals for underflow. See RenderShadowHierarchy.md.
    vec3 magnitude=abs(ray.origin.hi)+abs(ray.origin.lo);
    precise vec3 pad=abs(ray.origin.lo)+(64.0/16777216.0)*magnitude+
                     64.0*uintBitsToFloat(0x00800000u);
    uvec3 bits=floatBitsToUint(ray.direction)&uvec3(0x7fffffffu);
    bvec3 parallel=equal(bits,uvec3(0u));
    // Replace only exact zero axes before the reciprocal. A subnormal
    // direction or possibly subnormal reciprocal must retain candidates.
    bits=mix(bits,uvec3(0x3f800000u),parallel);
    bool uncertain=any(lessThan(bits,uvec3(0x00800000u))) ||
        any(greaterThanEqual(bits,uvec3(0x7e800000u))) ||
        any(greaterThan(magnitude,vec3(0.25*uintBitsToFloat(0x7f7fffffu))));
    vec3 d=uncertain?vec3(1.0):mix(ray.direction,vec3(1.0),parallel);
    return ShSlab(ray.origin.hi,pad,1.0/d,parallel,
                  ray.local?1.0:uintBitsToFloat(0x7f7fffffu),uncertain);
}

bool shNodeHit(ShSlab slab,uint a) {
    uint state=vQueue[a+3u];
    if (state==0u) return false;
    if (state!=1u || slab.uncertain) return true;
    precise vec3 lo=(shNodeVector(a)-slab.origin)-slab.pad;
    precise vec3 hi=(shNodeVector(a+4u)-slab.origin)+slab.pad;
    // With producer and origin magnitudes <= FLT_MAX/4 the differences
    // are finite. Parallel axes use the closed slab containing zero.
    if (any(mix(bvec3(false),greaterThan(lo,vec3(0.0)),slab.parallel)) ||
        any(mix(bvec3(false),lessThan(hi,vec3(0.0)),slab.parallel))) return false;
    precise vec3 t0=lo*slab.inverseDirection,t1=hi*slab.inverseDirection;
    if (!vfFinite(t0) || !vfFinite(t1)) return true;
    // Do not exclude a hit on the strength of a flushed quotient.
    vec3 nearest=mix(min(abs(t0),abs(t1)),vec3(1.0),slab.parallel);
    if (any(lessThan(nearest,vec3(2.0*uintBitsToFloat(0x00800000u))))) return true;
    vec3 entry=mix(min(t0,t1),vec3(0.0),slab.parallel);
    vec3 exitAt=mix(max(t0,t1),vec3(slab.limit),slab.parallel);
    return max(0.0,shMax(entry))<=min(slab.limit,-shMax(-exitAt));
}

// Four-way breadth indices 0..20 are all the internal nodes. Their
// entire frontier fits one mask. Each has four disjoint child indices,
// hence a ray probes at most 85 nodes and visits at most 64 casters per
// block. The 128 MiB queue limit keeps each per-ray count within uint.
bool shObstructed(ShRay ray,out uvec2 counts) {
    counts=uvec2(0u);
    ShSlab slab=shSlab(ray);
    for (uint block=0u;block<vcBlockCount();++block) {
        uint base=vcBlockAt(block),pending=1u;
        uvec2 candidates=uvec2(0u);
        while (pending!=0u) {
            uint node=uint(findLSB(pending));
            pending&=pending-1u;
            ++counts.x;
            if (!shNodeHit(slab,base+node*VC_NODE_WORDS)) continue;
            uint child=4u*node+1u;
            if (child<VC_BLOCK_LEAVES) {
                pending|=15u<<child;
                continue;
            }
            for (uint k=0u;k<4u;++k) {
                uint a=base+(child+k)*VC_NODE_WORDS;
                ++counts.x;
                if (!shNodeHit(slab,a)) continue;
                uint index=vQueue[a+7u];
                if (index>=VC_BLOCK_SLOTS) { shFault(2u); return false; }
                candidates[index>>5u]|=1u<<(index&31u);
            }
        }
        // LumenSceneDirectLightingStochastic.usf:384-402. Restore the
        // original numbering, not Morton or queue order. This preserves
        // every mask sample and VT feedback up to the first accepted hit.
        for (uint word=0u;word<2u;++word) {
            uint bits=candidates[word];
            while (bits!=0u) {
                uint slot=block*VC_BLOCK_SLOTS+word*32u+uint(findLSB(bits));
                bits&=bits-1u;
                if (slot>=vcHighWater()) { shFault(2u); return false; }
                uint n=vQueue[vcSlotMap()+slot];
                if (n==0u || n>vQueue[1]) { shFault(2u); return false; }
                ++counts.y;
                if (shCaster(ray,slot,n-1u)) return true;
            }
        }
    }
    return false;
}

// Only the next pass reads the totals. Each low-word carry is added
// exactly once and shCount latches a fault on a high-word overflow.
void shCountWide(uint a,uint delta) {
    if (delta==0u) return;
    uint old=atomicAdd(shBuffer[a],delta);
    if (delta>~old) shCount(a+1u,1u);
}

void shTrace(uint pixel) {
    uint base=shRequest(pixel),factors=shFactor(pixel);
    uint rays=0u,blocked=0u;
    for (uint k=0u;k<shWords();++k) {
        uint bits=shBuffer[base+k];
        rays+=bitCount(bits);
        while (bits!=0u) {
            uint bit=uint(findLSB(bits));
            bits&=bits-1u;
            uint slot=32u*k+bit;
            ShRay ray;
            if (!shGenerate(pixel,slot,ray)) { shFault(16u); return; }
            uvec2 counts;
            if (shObstructed(ray,counts)) {
                // Full occlusion occupies the slot's 16-bit lane; a miss remains zero.
                shBuffer[factors+(slot>>1u)]|=0xffffu<<(16u*(slot&1u));
                ++blocked;
            }
            shCountWide(24u,counts.x);
            shCountWide(26u,counts.y);
        }
    }
    // 64 * (max table bytes / 144 bytes per light) fits in uint.
    if (rays!=0u) atomicAdd(shRays,rays);
    if (blocked!=0u) atomicAdd(shBlocked,blocked);
}

void main() {
    uint first=vfWorkIndex()*gl_WorkGroupSize.x;
    uint lane=gl_LocalInvocationID.x;
    uint pixels=lgWork.Width*lgWork.Height;
    if (first>=pixels) return;
    if (lane==0u) {
        shReady=uint(shValid());
        shRays=0u;
        shBlocked=0u;
        if (first==0u && shReady==0u) shFault(1u);
    }
    barrier();
    if (shReady==0u) return;
    // The final dispatch row may contain extra groups. Use the logical
    // launch width as stride, including lanes past the final pixel.
    uint stride=((pixels+gl_WorkGroupSize.x-1u)/gl_WorkGroupSize.x)*gl_WorkGroupSize.x;
    for (uint block=first+lane;block<vcBlockCount();block+=stride)
        if (!shVerifyDirectory(block)) shFault(2u);
    if (first+lane<pixels) shTrace(first+lane);
    barrier();
    if (lane==0u) {
        if (shRays!=0u) shCount(16u,shRays);
        if (shBlocked!=0u) shCount(17u,shBlocked);
        shCount(23u,min(gl_WorkGroupSize.x,pixels-first));
    }
}
