#version 450
// Shared tiled-list reader. Never mix graph/view keys or use a partial
// tile segment. UE 5.6 LightGridCommon.ush:81-129,163-220.
bool lgResolve(uint list,uint index,out uint row,out uint hash) {
    if (index>=lgWork.HighWater || index>=lgGrid[16u+list]) { lgFault(4u); return false; }
    uint a=lgEntry(list,index);
    uint slot=lgGrid[a];
    if (slot>=lgWork.HighWater) { lgFault(4u); return false; }
    row=slot*LG_ROW;
    hash=lgGrid[a+3u];
    uint type=lgTable[row+1u];
    if ((lgTable[row]&1u)==0u || lgTable[row+6u]!=lgGrid[a+1u] ||
        lgTable[row+7u]!=lgGrid[a+2u] || lgTable[row+11u]!=slot ||
        (list==LG_LOCAL?(type<1u || type>3u):type!=0u)) {
        lgFault(8u);
        return false;
    }
    return true;
}

// LightGridInjection.usf:216-297 and Common.ush:1918-1922. Box to
// sphere distance, then exclusion by the outer cone. At a point this
// becomes an inclusive radius and an exact transverse/axial cone test.
// Keep the emitter apex and hard edges. Do not widen a narrow cone by
// adding tolerances to a cosine near one. Emission points FROM the lamp.
bool lgSupport(uint row,vec3 lo,vec3 hi,bool box) {
    vec3 p=lgCenter(row);
    vec3 a=lo-p,b=hi-p;
    if (!lgFinite(a) || !lgFinite(b)) { lgFault(32u); return false; }
    float r=uintBitsToFloat(lgTable[row+15u]);
    // Relative world coordinates bound cancellation in (receiver-light).
    // Binary32: reciprocal depth, XY divide and projection, basis dot,
    // subtraction, normalization and a three-component norm. The box
    // path includes the point's outward rounding plus support arithmetic.
    float n=box?64.0:32.0;
    float span=max(lgMax(abs(p)),lgMax(max(abs(lo),abs(hi))));
    float tolerance=n*LG_ROUNDOFF*span+n*LG_MIN_NORMAL;
    vec3 gap=max(max(a,-b),vec3(0.0));
    float scale=lgMax(gap);
    if (scale>r+tolerance) return false;
    if (scale>tolerance && length(gap/scale)>(r+tolerance)/scale) return false;
    if (lgTable[row+1u]!=2u) return true;

    // For each coordinate of cross(D,axis), subtract the maximum change
    // across the box to bound transverse distance from below. Bound axial
    // distance from above using the box support function. This includes
    // the tangent plane test's degenerate axis without normalizing a zero
    // normal. Scale before length/dot to avoid squaring large distances.
    scale=lgMax(max(abs(a),abs(b)));
    if (scale<=tolerance) return true;
    a/=scale;
    b/=scale;
    vec3 d=box?(a+b)*0.5:a;
    vec3 e=box?(b-a)*0.5:vec3(0.0);
    vec3 axis=lgVec(row+28u);
    vec3 change=e.yzx*abs(axis.zxy)+e.zxy*abs(axis.yzx);
    float radial=length(max(abs(cross(d,axis))-change,vec3(0.0)));
    float axial=dot(d,axis)+dot(e,abs(axis));
    float band=tolerance/scale;
    return axial>=-band &&
        radial*uintBitsToFloat(lgTable[row+27u])<=axial*uintBitsToFloat(lgTable[row+33u])+band;
}

uvec2 lgTileOrigin(uint t) {
    uint width=lgTileCount().x;
    return uvec2(t%width,t/width)*LG_TILE;
}

uvec2 lgTilePixel(uvec2 origin,uint index) {
    return origin+uvec2(index%LG_TILE,index/LG_TILE);
}

// Access for any downstream receiver sharing this exact final depth.
// The index range is EITHER tile-local indirection OR a full rescan.
// Overflow never combines a truncated prefix with another list.
struct LgRange {
    uint count;
    uint base;
    bool rescan;
};

LgRange lgCandidates(uint tile) {
    uint a=lgTile(tile);
    bool overflow=lgGrid[a]>lgWork.TileCapacity;
    return LgRange(overflow?lgGrid[18]:lgGrid[a+1u],lgGrid[a+3u],overflow);
}

uint lgLocalIndex(LgRange range,uint i) {
    if (range.rescan) return i;
    return lgGrid[range.base+i];
}
