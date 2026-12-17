#version 450
// UE 5.6 LightGridInjection.usf:147-201,392-470,538-620. A single
// depth-adaptive layer per tile. Only final covered receivers need
// illumination. Reduce their actual positions instead of intersecting
// the whole frustum slice between the nearest and furthest samples.
shared vec3 lgMinimum[64];
shared vec3 lgMaximum[64];
shared uint lgCovered[64];
shared uint lgAttempts;

void main() {
    uint t=lgGroup();
    if (t>=lgTileCount().x*lgTileCount().y) return;
    uint lane=gl_LocalInvocationID.x;
    uvec2 origin=lgTileOrigin(t);
    vec3 lo=vec3(uintBitsToFloat(0x7f7fffffu)),hi=-lo;
    uint coverage=0u;
    for (uint i=lane;i<LG_TILE*LG_TILE;i+=gl_WorkGroupSize.x) {
        vec3 point;
        DrVisibility hit;
        if (!lgReceiver(lgTilePixel(origin,i),point,hit)) continue;
        lo=min(lo,point);
        hi=max(hi,point);
        ++coverage;
    }
    lgMinimum[lane]=lo;
    lgMaximum[lane]=hi;
    lgCovered[lane]=coverage;
    if (lane==0u) lgAttempts=0u;
    barrier();
    for (uint stride=gl_WorkGroupSize.x/2u;stride!=0u;stride/=2u) {
        if (lane<stride) {
            lgMinimum[lane]=min(lgMinimum[lane],lgMinimum[lane+stride]);
            lgMaximum[lane]=max(lgMaximum[lane],lgMaximum[lane+stride]);
            lgCovered[lane]+=lgCovered[lane+stride];
        }
        barrier();
    }
    uint a=lgTile(t);
    uint base=a+LG_TILE_WORDS;
    if (lgCovered[0]!=0u) {
        for (uint j=lane;j<lgGrid[18];j+=gl_WorkGroupSize.x) {
            uint row,hash;
            if (!lgResolve(LG_LOCAL,j,row,hash) || !lgSupport(row,lgMinimum[0],lgMaximum[0],true)) continue;
            uint offset=atomicAdd(lgAttempts,1u);
            if (offset<lgWork.TileCapacity) lgGrid[base+offset]=j;
        }
    }
    barrier();
    if (lane!=0u) return;
    bool overflow=lgAttempts>lgWork.TileCapacity;
    lgGrid[a]=lgAttempts;
    lgGrid[a+1u]=overflow?0u:lgAttempts;
    lgGrid[a+2u]=lgCovered[0];
    lgGrid[a+3u]=base;
    if (lgCovered[0]==0u) return;
    for (uint i=0u;i<3u;++i) {
        lgGrid[a+4u+i]=floatBitsToUint(lgMinimum[0][i]);
        lgGrid[a+7u+i]=floatBitsToUint(lgMaximum[0][i]);
    }
    atomicAdd(lgGrid[20],1u);
    if (overflow) atomicAdd(lgGrid[21],1u);
    lgAddPair(24u,lgAttempts);
}
