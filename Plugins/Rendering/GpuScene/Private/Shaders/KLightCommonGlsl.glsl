#version 450
// UE 5.6 LightGridCommon.ush:41-60,163-220. The three independent
// lists occupy disjoint bounded ranges within this graph and revision.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

const uint LG_ROW=36u;
const uint LG_HEADER=32u;
const uint LG_ENTRY=4u;
const uint LG_TILE=16u;
const uint LG_TILE_WORDS=10u;
const uint LG_DIRECTIONAL=0u;
const uint LG_SKY=1u;
const uint LG_LOCAL=2u;
const float LG_ROUNDOFF=1.0/16777216.0;
const float LG_MIN_NORMAL=1.17549435e-38;

uint lgGroup() { return gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x; }
uint lgEntry(uint list,uint i) { return LG_HEADER+(list*lgWork.HighWater+i)*LG_ENTRY; }
uvec2 lgSize() { return uvec2(lgWork.Width,lgWork.Height); }
// Sub-pixel camera jitter travels as snorm16x2; zero is exactly zero.
vec2 lgJitterPixels() { return unpackSnorm2x16(lgWork.PackedJitter); }
vec2 lgJitterNdc() { return (2.0*lgJitterPixels())/vec2(lgSize()); }
uvec2 lgTileCount() { return (lgSize()+LG_TILE-1u)/LG_TILE; }
uint lgTile(uint i) { return lgEntry(3u,0u)+i*(LG_TILE_WORDS+lgWork.TileCapacity); }

vec3 lgVec(uint a) { return uintBitsToFloat(uvec3(lgTable[a],lgTable[a+1u],lgTable[a+2u])); }
vec3 lgCenter(uint row) { return lgVec(row+12u)-vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ); }
mat3 lgBasis() {
    return mat3(vec3(lgWork.RightX,lgWork.RightY,lgWork.RightZ),
                vec3(lgWork.UpX,lgWork.UpY,lgWork.UpZ),
                vec3(lgWork.ForwardX,lgWork.ForwardY,lgWork.ForwardZ));
}
bool lgFinite(vec3 p) { return !any(isnan(p)) && !any(isinf(p)); }
float lgMax(vec3 v) { return max(max(v.x,v.y),v.z); }
uint lgHash(uint h,uint word) { return (h^word)*16777619u; }

// Live rows may also be reached through the full table when the actual
// surface receiver lies outside the domain of the depth-based grid.
bool lgSlotValid(uint row,uint slot,uint type) {
    uvec2 updated=uvec2(lgTable[row+8u],lgTable[row+9u]);
    return !((lgTable[row]&1u)==0u || type>4u || lgTable[row+10u]!=1u || lgTable[row+11u]!=slot ||
        (lgTable[row+4u]|lgTable[row+5u])==0u || (lgTable[row+6u]|lgTable[row+7u])==0u ||
        updated==uvec2(0u) || updated.y>lgWork.RevisionHi ||
        (updated.y==lgWork.RevisionHi && updated.x>lgWork.RevisionLo));
}
