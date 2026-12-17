#version 450
// UE 5.6 ClusteredDeferredShadingPixelShader.usf:141-191,320-328.
// This stage tests direct-light support at actual covered samples. It
// does not evaluate materials, sample a shadow map or integrate sky.
//@MAHO_UBO_BLOCK@
shared uvec4 lgSums[64];

uvec4 lgConsume(uvec2 pixel,LgRange range) {
    if (any(greaterThanEqual(pixel,lgSize()))) return uvec4(0u);
    uint masks=lgWork.Inspect!=0u?(lgWork.HighWater+31u)/32u:0u;
    uint a=(pixel.y*lgWork.Width+pixel.x)*(3u+masks);
    for (uint i=0u;i<masks;++i) lgPixels[a+3u+i]=0u;
    vec3 point;
    DrVisibility hit;
    bool covered=lgReceiver(pixel,point,hit);
    uvec2 triangle;
    if (covered && !drResolve(hit,triangle)) {
        lgFault(128u);
        covered=false;
    }
    uint count=0u,casters=0u,signature=0u;
    if (covered) {
        uint globalCount=lgGrid[16];
        for (uint i=0u;i<globalCount+range.count;++i) {
            bool local=i>=globalCount;
            uint index=i;
            if (local) index=lgLocalIndex(range,i-globalCount);
            uint row,hash;
            if (!lgResolve(local?LG_LOCAL:LG_DIRECTIONAL,index,row,hash)) continue;
            if (local && !lgSupport(row,point,point,false)) continue;
            ++count;
            casters+=(lgTable[row]>>1u)&1u;
            // Include the resolved intensity and the cone sines. Use a
            // commutative fold over complete records, independent of
            // atomic allocation order. Inspect records exact membership.
            for (uint j=32u;j<LG_ROW;++j) hash=lgHash(hash,lgTable[row+j]);
            signature+=hash;
            if (masks!=0u) {
                uint slot=row/LG_ROW;
                lgPixels[a+3u+(slot>>5u)]|=1u<<(slot&31u);
            }
        }
    }
    lgPixels[a]=covered?1u+count:0u;
    lgPixels[a+1u]=casters;
    lgPixels[a+2u]=signature;
    return uvec4(uint(covered),covered?range.count:0u,count,casters);
}

void main() {
    uint t=lgGroup();
    if (t>=lgTileCount().x*lgTileCount().y) return;
    LgRange range=lgCandidates(t);
    uint lane=gl_LocalInvocationID.x;
    uvec2 origin=lgTileOrigin(t);
    // At most 256 * floor(128 MiB / (36 * 4)) per component here.
    uvec4 counts=uvec4(0u);
    for (uint i=lane;i<LG_TILE*LG_TILE;i+=gl_WorkGroupSize.x)
        counts+=lgConsume(lgTilePixel(origin,i),range);
    lgSums[lane]=counts;
    barrier();
    for (uint stride=gl_WorkGroupSize.x/2u;stride!=0u;stride/=2u) {
        if (lane<stride) lgSums[lane]+=lgSums[lane+stride];
        barrier();
    }
    if (lane!=0u) return;
    counts=lgSums[0];
    if (counts.x!=lgGrid[lgTile(t)+2u]) lgFault(64u);
    if (counts.x==0u) return;
    atomicAdd(lgGrid[22],counts.x);
    if (range.rescan) atomicAdd(lgGrid[23],counts.x);
    lgAddPair(26u,counts.y);
    lgAddPair(28u,counts.z);
    lgAddPair(30u,counts.w);
}
