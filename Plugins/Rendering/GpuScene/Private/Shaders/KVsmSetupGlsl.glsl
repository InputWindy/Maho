#version 450
// VirtualShadowMapClipmap.cpp:29-34,160-165,198-239,342-388.
// Derive finite reverse-Z near distance from the camera's published
// projection. Levels are measured in metres, independent of UE units.
bool vsInputs() {
    return shStorage() && shBuffer[0]==1u && shBuffer[1]==lgWork.View &&
        shBuffer[2]==lgWork.Width && shBuffer[3]==lgWork.Height &&
        shBuffer[4]==lgWork.SceneLo && shBuffer[5]==lgWork.SceneHi &&
        shBuffer[6]==lgWork.GeometryLo && shBuffer[7]==lgWork.GeometryHi &&
        shBuffer[8]==lgWork.TextureLo && shBuffer[9]==lgWork.TextureHi &&
        shBuffer[10]==lgWork.RevisionLo && shBuffer[11]==lgWork.RevisionHi &&
        shBuffer[12]==lgWork.HighWater && shBuffer[13]==lgWork.Live &&
        shBuffer[14]==lgWork.TileCapacity && shBuffer[15]==0u;
}
void vsStoreAxis(uint axis,vec3 value) {
    for (uint k=0u;k<3u;++k) vMeta[24u+axis*3u+k]=floatBitsToUint(value[k]);
}

// Light-axis depth origin guard in metres. A cached texel is stored relative
// to cacheOriginW; beyond this offset the binary32 cancellation between the
// cached depth and the current eye would no longer be negligible, so the pool
// is invalidated and re-anchored. UE protects the depth range per clipmap
// level (VirtualShadowMapCacheManager.cpp:213-222).
const float VS_CACHE_ORIGIN_LIMIT=4096.0;

void main() {
    if (gl_LocalInvocationID.x!=0u) return;
    uint words=uint(vMeta.length()),depthWords=uint(vDepth.length());
    // Two physical slices per page: slice 0 is the merged dynamic depth and
    // slice 1 the persistent static depth cache.
    const uint poolArea=2u*VS_AREA;
    if (words<VS_TASKS || (words-VS_TASKS)%5u!=0u || depthWords<poolArea ||
        depthWords%poolArea!=0u || depthWords/poolArea>VS_INDEX+1u || !vsInputs()) {
        vsFault(1u);
        return;
    }
    const uint capacity=depthWords/poolArea;
    // Persistent physical metadata, per-page owner/age and the eviction
    // list. Must cover every physical page twice (previous and next use).
    if (uint(vPageMeta.length())<VS_PM_HEADER+VS_PM_PAGE_WORDS*capacity+
        2u*vsPmListSize(capacity)) {
        vsFault(1u);
        return;
    }
    vMeta[0]=2u;
    vMeta[2]=capacity;
    vMeta[3]=(words-VS_TASKS)/5u;
    // Every early return below (no light, unsupported light, bad projection)
    // must invalidate the cache instead of leaving zero scroll offsets.
    for (uint level=0u;level<VS_LEVELS;++level) {
        vMeta[vsLevel(level)+14u]=0x80000000u;
        vMeta[vsLevel(level)+15u]=0u;
    }
    uint light=0u;
    for (uint slot=0u;slot<lgWork.HighWater;++slot) {
        uint row=shLight(slot);
        uint type=shBuffer[row+1u];
        if ((shBuffer[row]&3u)!=3u || type==4u) continue;
        // VS_FLAG_LOCAL_VSM = 4u: Point/Spot casters are served by
        // GpuScene.VsmLocal.*. Without the flag the original behavior is
        // byte-for-byte identical, including the unsupported-light fault.
        if ((vMeta[45u]&4u)!=0u && (type==1u || type==2u)) continue;
        if (light!=0u || type!=0u || shBuffer[row+11u]!=slot) {
            vsFault(2u);
            return;
        }
        light=slot+1u;
    }
    if (light==0u) return;
    vec3 w=vsVector(shLight(light-1u)+8u);
    if (!vsFinite(w) || !(dot(w,w)>0.0)) { vsFault(2u); return; }
    w=normalize(w);
    vec3 a=abs(w);
    vec3 helper=a.x<=min(a.y,a.z)?vec3(1,0,0):(a.y<=a.z?vec3(0,1,0):vec3(0,0,1));
    vec3 u=normalize(cross(helper,w)),v=cross(w,u);
    vsStoreAxis(0u,u);
    vsStoreAxis(1u,v);
    vsStoreAxis(2u,w);

    float nearZ=lgWork.DepthB/(1.0+lgWork.DepthA);
    float ratio=0.5*float(VS_TEXELS)/(lgWork.ScaleX*float(lgWork.Width));
    float quality=-0.5+uintBitsToFloat(vMeta[36]);
    if (!(nearZ>0.0 && ratio>0.0) || !vsFinite(vec3(nearZ,ratio,quality))) { vsFault(4u); return; }
    float bias=max(0.0,quality+log2(ratio));
    float first=floor(log2(nearZ)+bias);
    // Require normal, finite power-of-two scales and radii for every
    // represented level. Never convert an out-of-domain float to int.
    if (!(first>=-116.0 && first<=95.0)) { vsFault(4u); return; }
    vMeta[33]=uint(int(first));
    vMeta[34]=floatBitsToUint(bias);
    vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
    precise vec2 center=vec2(dot(eye,u),dot(eye,v));
    vec2 previous=vec2(0.0);
    // A cache is only reused when the persistent page space translates by
    // whole pages. Any other change invalidates the whole clipmap level.
    const bool cacheEnabled=(vMeta[45]&1u)!=0u;
    // Stored shadow depth is camera-relative along the light axis, so a W
    // translation changes every cached texel. Keep one fixed depth origin:
    // Raster stores depth + depthDeltaW and Project subtracts depthDeltaW, so
    // only the offset relative to cacheOriginW is cached. Only a true full
    // invalidation (including the precision guard below) moves the origin.
    const float currentEyeW=dot(eye,w);
    const float cacheOriginW=uintBitsToFloat(vPageMeta[VS_PM_CACHE_ORIGIN_W]);
    const float eyeDelta=currentEyeW-cacheOriginW;
    const bool finiteOrigin=!isnan(cacheOriginW) && !isinf(cacheOriginW);
    const bool finiteEye=!isnan(currentEyeW) && !isinf(currentEyeW);
    bool fullInvalidate=!cacheEnabled || (vMeta[45]&2u)!=0u ||
        !finiteOrigin || !finiteEye || abs(eyeDelta)>VS_CACHE_ORIGIN_LIMIT;
    if (fullInvalidate) {
        // PageUpdate and every downstream page pass read bit1 of this word.
        vMeta[45]=vMeta[45]|2u;
        vPageMeta[VS_PM_CACHE_ORIGIN_W]=floatBitsToUint(currentEyeW);
    }
    const float depthDeltaW=(fullInvalidate || eyeDelta==0.0)?0.0:eyeDelta;
    vMeta[VS_DEPTH_DELTA]=floatBitsToUint(depthDeltaW);
    for (uint level=0u;level<VS_LEVELS;++level) {
        uint base=vsLevel(level);
        float inverseRadius=exp2(-first-1.0-float(level));
        precise vec2 q=center*inverseRadius;
        vec2 grid=roundEven(q);
        precise vec2 origin=(vec2(2.0)+(q-grid))*float(VS_TEXELS/4u);
        if (!vsFinite(vec3(origin,inverseRadius))) { vsFault(4u); return; }
        const float scale=inverseRadius*float(VS_TEXELS/4u);
        const uint scaleBits=floatBitsToUint(scale);
        vMeta[base]=scaleBits;
        vMeta[base+1u]=floatBitsToUint(origin.x);
        vMeta[base+2u]=floatBitsToUint(origin.y);
        vMeta[base+3u]=VS_DIM;
        vMeta[base+4u]=VS_DIM;
        // Commit the current world-anchored page-grid anchor for next frame.
        const uint anchor=VS_PM_ANCHOR_BASE+VS_PM_ANCHOR_WORDS*level;
        bool levelValid=!fullInvalidate;
        int offsetX=0,offsetY=0;
        if (!fullInvalidate) {
            float prevX=uintBitsToFloat(vPageMeta[anchor]);
            float prevY=uintBitsToFloat(vPageMeta[anchor+1u]);
            const bool sameScale=vPageMeta[anchor+2u]==scaleBits;
            const float dx=grid.x-prevX,dy=grid.y-prevY;
            // |delta| >= 4 grid steps is a full 128-page shift: no page can
            // survive, exactly like UE's clipmap range invalidation. Large
            // anchors lose integer precision in binary32; never guess there.
            const bool anchorPrecise=abs(grid.x)<8388608.0 && abs(grid.y)<8388608.0;
            if (!sameScale || !anchorPrecise || !(abs(dx)<4.0) || !(abs(dy)<4.0)) levelValid=false;
            else {
                offsetX=-32*int(dx);
                offsetY=-32*int(dy);
            }
        }
        vPageMeta[anchor]=floatBitsToUint(grid.x);
        vPageMeta[anchor+1u]=floatBitsToUint(grid.y);
        vPageMeta[anchor+2u]=scaleBits;
        vPageMeta[anchor+3u]=0u;
        vMeta[base+12u]=floatBitsToUint(grid.x);
        vMeta[base+13u]=floatBitsToUint(grid.y);
        vMeta[base+14u]=levelValid?uint(offsetX):0x80000000u;
        vMeta[base+15u]=levelValid?uint(offsetY):0u;
        if (level!=0u) {
            // Integer parent transform using only adjacent centres.
            // Avoid both large absolute addresses and long integer shifts.
            vec2 delta=previous-2.0*grid;
            if (any(greaterThan(abs(delta),vec2(1.0)))) { vsFault(4u); return; }
            uvec2 offset=uvec2((vec2(2.0)+delta)*float(VS_DIM/8u));
            uint child=vsLevel(level-1u);
            vMeta[child+7u]=offset.x;
            vMeta[child+8u]=offset.y;
        }
        previous=grid;
    }
    vMeta[4]=light;
}
