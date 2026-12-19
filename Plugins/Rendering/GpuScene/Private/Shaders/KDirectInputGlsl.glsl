#version 450
// The two upstream publications are immutable for both direct stages.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
const uint DL_VERSION=1u;
const uint DL_OUTSIDE=256u;
const uint DL_OVERFLOW=512u;
const uint DL_UNRESOLVED=1024u;
const uint DL_COINCIDENT=2048u;

void lgFault(uint bits) { atomicOr(dlReport[15],bits); }

bool dlPublication() {
    uint pixels=lgWork.Width*lgWork.Height;
    uint tiles=lgTileCount().x*lgTileCount().y;
#ifdef DL_WITH_MATERIAL
    // The compact material GBuffer carries two uvec4 per pixel.
    if (pixels>uint(mGBuffer.length())/2u) return false;
#endif
    if (lgWork.HighWater>uint(lgTable.length())/LG_ROW || lgWork.Live>lgWork.HighWater ||
        lgTile(tiles)>uint(lgGrid.length()) || pixels>uint(dlSurface.length())/8u ||
        lgGrid[0]!=1u || dlSurfaceReport[0]!=1u || lgGrid[15]!=0u || dlSurfaceReport[10]!=0u)
        return false;
    if (lgGrid[1]!=lgWork.View || lgGrid[2]!=lgWork.Width || lgGrid[3]!=lgWork.Height ||
        lgGrid[4]!=lgWork.SceneLo || lgGrid[5]!=lgWork.SceneHi ||
        lgGrid[6]!=lgWork.GeometryLo || lgGrid[7]!=lgWork.GeometryHi ||
        lgGrid[8]!=lgWork.TextureLo || lgGrid[9]!=lgWork.TextureHi ||
        lgGrid[10]!=lgWork.RevisionLo || lgGrid[11]!=lgWork.RevisionHi ||
        lgGrid[12]!=lgWork.HighWater || lgGrid[13]!=lgWork.Live || lgGrid[14]!=lgWork.TileCapacity)
        return false;
    for (uint j=1u;j<=9u;++j) if (dlSurfaceReport[j]!=lgGrid[j]) return false;
    for (uint j=16u;j<=19u;++j) if (lgGrid[j]>lgWork.Live) return false;
    return lgGrid[16]+lgGrid[17]+lgGrid[18]+lgGrid[19]==lgWork.Live &&
           lgGrid[22]==dlSurfaceReport[13] && lgGrid[22]<=pixels &&
           dlSurfaceReport[14]==pixels-lgGrid[22] && dlSurfaceReport[19]<=lgGrid[22];
}

vec3 dlVector(uint a) {
    return uintBitsToFloat(uvec3(dlSurface[a],dlSurface[a+1u],dlSurface[a+2u]));
}

// The grid bounds enclose depth reconstructions. A triangle position
// outside those bounds may be illuminated even by a light culled by
// Light.View. Only use the list inside both tested domains.
bool dlInGrid(uint a,vec3 point) {
    vec3 lo=uintBitsToFloat(uvec3(lgGrid[a+4u],lgGrid[a+5u],lgGrid[a+6u]));
    vec3 hi=uintBitsToFloat(uvec3(lgGrid[a+7u],lgGrid[a+8u],lgGrid[a+9u]));
    if (any(lessThan(point,lo)) || any(greaterThan(point,hi))) return false;
    vec3 view=transpose(lgBasis())*point;
    if (!lgFinite(view) || view.z<lgWork.DepthB/(1.0+lgWork.DepthA) ||
        view.z>lgWork.DepthB/lgWork.DepthA) return false;
    // The grid encloses reconstructions from the jittered raster. Test the
    // same clip quadrant: xy*scale + z*jitterNdc, exactly like drProject.
    vec2 clip=view.xy*vec2(lgWork.ScaleX,lgWork.ScaleY);
    if (lgWork.PackedJitter!=0u) clip=fma(vec2(view.z),lgJitterNdc(),clip);
    return all(lessThanEqual(abs(clip),view.zz));
}
