#version 450
// UE ClusteredDeferredShadingPixelShader.usf:139-194,
// DeferredLightingCommon.ush:355-363,454-455. Keep the unoccluded
// evaluation and shadow consumption on exactly the same light loop.
bool shPublication() {
    if (!shStorage()) return false;
#ifdef SH_PREPARE
    return lgWork.Width*lgWork.Height<=uint(shDifferentials.length())/8u;
#else
    if (shBuffer[0]!=DL_VERSION || shBuffer[15]!=0u ||
        shBuffer[23]!=lgWork.Width*lgWork.Height || shBuffer[17]>shBuffer[16]) return false;
    for (uint k=1u;k<=14u;++k) if (shBuffer[k]!=lgGrid[k]) return false;
    return true;
#endif
}

#ifdef SH_PREPARE
void shPrepareLight(uint slot) {
    uint a=shLight(slot),row=slot*LG_ROW;
    if (lgTable[row]==0u) {
        for (uint k=0u;k<12u;++k) shBuffer[a+k]=0u;
        return;
    }
    uint type=lgTable[row+1u];
    if (!lgSlotValid(row,slot,type)) { lgFault(8u); return; }
    shBuffer[a]=lgTable[row];
    shBuffer[a+1u]=type;
    for (uint k=0u;k<6u;++k) shBuffer[a+2u+k]=lgTable[row+4u+k];
    vec3 target=type==0u?-lgVec(row+28u):lgVec(row+12u);
    for (uint k=0u;k<3u;++k) shBuffer[a+8u+k]=floatBitsToUint(target[k]);
    shBuffer[a+11u]=slot;
}

void shPreparePixel(uint pixel) {
    uint a=shPixel(pixel),p=pixel*8u;
    for (uint k=0u;k<3u;++k) shBuffer[a+k]=dlSurface[p+k];
    for (uint k=0u;k<8u;++k) shBuffer[a+3u+k]=shDifferentials[p+k];
    uint flags=dlSurface[p+6u];
    vec3 normal=uintBitsToFloat(uvec3(dlSurface[p+3u],dlSurface[p+4u],dlSurface[p+5u]));
    float size=max(max(abs(normal.x),abs(normal.y)),abs(normal.z));
    float magnitude=size>0.0?size*length(normal/size):0.0;
    bool valid=(flags&33u)==33u && !any(isnan(normal)) && !any(isinf(normal)) &&
        magnitude>0.0 && !isinf(magnitude);
    normal=valid?normal/magnitude:vec3(0.0);
    if (valid && (flags&2u)==0u) normal=-normal;
    for (uint k=0u;k<3u;++k) shBuffer[a+12u+k]=floatBitsToUint(normal[k]);
    // This invocation owns the complete request bitmap and occlusion array.
    for (uint k=0u;k<shWords();++k) shBuffer[shRequest(pixel)+k]=0u;
    for (uint k=0u;k<shFactorWords();++k) shBuffer[shFactor(pixel)+k]=0u;
}
#else
bool shMatch(uint row,uint slot) {
    uint a=shLight(slot);
    uint type=lgTable[row+1u];
    if (!lgSlotValid(row,slot,type) || shBuffer[a]!=lgTable[row] ||
        shBuffer[a+1u]!=type || shBuffer[a+11u]!=slot) return false;
    for (uint k=0u;k<6u;++k) if (shBuffer[a+2u+k]!=lgTable[row+4u+k]) return false;
    vec3 target=type==0u?-lgVec(row+28u):lgVec(row+12u);
    for (uint k=0u;k<3u;++k) if (shBuffer[a+8u+k]!=floatBitsToUint(target[k])) return false;
    return true;
}
#endif

vec3 shTerm(uint pixel,uint row,vec3 term) {
    uint slot=row/LG_ROW;
    uint a=shRequest(pixel)+(slot>>5u);
    uint bit=1u<<(slot&31u);
    bool request=(lgTable[row]&2u)!=0u && any(greaterThan(term,vec3(0.0)));
#ifdef SH_PREPARE
    // This invocation owns both complete arrays for this pixel.
    if (request) shBuffer[a]|=bit;
    return term;
#else
    uint occlusion=(shBuffer[shFactor(pixel)+(slot>>1u)]>>(16u*(slot&1u)))&0xffffu;
    if (!shMatch(row,slot) || ((shBuffer[a]&bit)!=0u)!=request || (!request && occlusion!=0u))
        lgFault(8u);
    float visibility=1.0-float(occlusion)/65535.0;
    return term*visibility;
#endif
}

#if defined(DL_WITH_MATERIAL) && !defined(SH_PREPARE)
// Visibility of one light for the material apply pass. The request bitmap is
// written by Shadow.PrepareMaterial from the same PBR response, so a light
// that did not request a shadow (normal map moved an originally back-facing
// pixel into the light, or an Unlit/zero-response light) returns 1.0 instead
// of reporting the legacy request mismatch. A requested slot still validates
// the light table identity and applies the 16-bit occlusion.
float shMaterialVisibility(uint pixel,uint row) {
    uint slot=row/LG_ROW;
    uint a=shRequest(pixel)+(slot>>5u);
    uint bit=1u<<(slot&31u);
    if ((shBuffer[a]&bit)==0u) return 1.0;
    if (!shMatch(row,slot)) { lgFault(8u); return 1.0; }
    uint occlusion=(shBuffer[shFactor(pixel)+(slot>>1u)]>>(16u*(slot&1u)))&0xffffu;
    return 1.0-float(occlusion)/65535.0;
}
#endif
