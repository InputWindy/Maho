#version 450
// UE 5.6.1 ClusteredDeferredShadingPixelShader.usf:139-194 and
// Lumen/LumenSceneDirectLighting.usf:65-108. A visibility term belongs
// inside the per-light loop. This publication retains unoccluded terms.
shared uint dlCounts[13];
shared uint dlReady;

vec3 dlContribution(uint pixel,uint row,bool local,vec3 point,vec3 normal,inout uint flags) {
    vec3 term=dlTerm(row,local,point,normal,flags);
#ifdef SH_VISIBILITY
    return shTerm(pixel,row,term);
#else
    return term;
#endif
}

uint dlEvaluate(uint pixel,out vec3 sun,out vec3 local,out uint count) {
    sun=vec3(0.0);
    local=vec3(0.0);
    count=0u;
    if (dlReady==0u) return 0u;
    uint a=pixel*8u;
    uint flags=dlSurface[a+6u]&47u;
    if ((flags&1u)==0u) {
        if (dlSurface[a+6u]!=0u) lgFault(16u);
        return 0u;
    }
    atomicAdd(dlCounts[0],1u);
    atomicAdd(dlCounts[2],1u-((flags>>1u)&1u));
    atomicAdd(dlCounts[3],(flags>>3u)&1u);
    if ((flags&32u)==0u) return flags;
    atomicAdd(dlCounts[1],1u);
    vec3 point=dlVector(a);
    vec3 normal=dlVector(a+3u);
    if (!lgFinite(point) || !lgFinite(normal) || lgMax(abs(normal))==0.0) {
        lgFault(16u);
        return flags;
    }
    // A18 has already corrected the winding of mirrored geometry.
    if ((flags&2u)==0u) normal=-normal;
    DlSum direct=DlSum(vec3(0.0),vec3(0.0));
    DlSum nearby=DlSum(vec3(0.0),vec3(0.0));
    for (uint i=0u;i<lgGrid[16];++i) {
        uint row,hash;
        if (!lgResolve(LG_DIRECTIONAL,i,row,hash)) continue;
        dlAdd(direct,dlContribution(pixel,row,false,point,normal,flags),count);
    }
    uint tests=0u;
    if (lgGrid[18]+lgGrid[19]!=0u) {
        uvec2 xy=uvec2(pixel%lgWork.Width,pixel/lgWork.Width)/LG_TILE;
        uint tile=xy.y*lgTileCount().x+xy.x;
        uint base=lgTile(tile);
        LgRange range=lgCandidates(tile);
        if (lgGrid[base]>lgGrid[18] || lgGrid[base+1u]!=(range.rescan?0u:lgGrid[base]) ||
            lgGrid[base+2u]==0u || range.base!=base+LG_TILE_WORDS) {
            lgFault(4u);
            return flags;
        }
        bool outside=!dlInGrid(base,point);
        if (outside) flags|=DL_OUTSIDE;
        else if (range.rescan) flags|=DL_OVERFLOW;
        uint limit=outside?lgWork.HighWater:range.count;
        for (uint j=0u;j<limit;++j) {
            uint row,hash;
            if (outside) {
                row=j*LG_ROW;
                if (lgTable[row]==0u) continue;
                uint type=lgTable[row+1u];
                if (!lgSlotValid(row,j,type)) { lgFault(8u); continue; }
                if (type==0u || type==4u) continue;
            } else if (!lgResolve(LG_LOCAL,lgLocalIndex(range,j),row,hash)) continue;
            ++tests;
            dlAdd(nearby,dlContribution(pixel,row,true,point,normal,flags),count);
        }
    }
    sun=direct.total;
    local=nearby.total;
    if (!lgFinite(sun) || !lgFinite(local)) lgFault(64u);
    for (uint j=0u;j<4u;++j)
        if ((flags&(DL_OUTSIDE<<j))!=0u) atomicAdd(dlCounts[4u+j],1u);
    // 64 lanes * max table rows (128 MiB / 144 bytes) fits in u32.
    atomicAdd(dlCounts[10],lgGrid[16]);
    atomicAdd(dlCounts[11],tests);
    atomicAdd(dlCounts[12],count);
    return flags;
}

void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane<13u) dlCounts[lane]=0u;
    if (lane==0u) {
        dlReady=uint(dlPublication());
#ifdef SH_VISIBILITY
        if (dlReady!=0u && !shPublication()) dlReady=0u;
#endif
        if (lgGroup()==0u) {
#ifdef SH_PREPARE
            if (dlReady!=0u) {
                shBuffer[0]=DL_VERSION;
                for (uint k=1u;k<=14u;++k) shBuffer[k]=lgGrid[k];
            }
#endif
            dlReport[0]=DL_VERSION;
            for (uint k=1u;k<=14u;++k) dlReport[k]=lgGrid[k];
            if (dlReady==0u) lgFault(1u);
        }
    }
    barrier();
    uint pixel=lgGroup()*gl_WorkGroupSize.x+lane;
#ifdef SH_PREPARE
    if (dlReady!=0u && pixel<lgWork.HighWater) shPrepareLight(pixel);
#endif
    if (pixel<lgWork.Width*lgWork.Height) {
#ifdef SH_PREPARE
        if (dlReady!=0u) shPreparePixel(pixel);
#endif
        vec3 sun,local;
        uint count;
        uint flags=dlEvaluate(pixel,sun,local,count);
#ifdef SH_PREPARE
        if (dlReady!=0u) shBuffer[shPixel(pixel)+11u]=flags;
#elif defined(SH_VISIBILITY)
        if (dlReady!=0u && shBuffer[shPixel(pixel)+11u]!=flags) lgFault(16u);
#endif
        uint a=pixel*8u;
        for (uint k=0u;k<3u;++k) {
            dlTerms[a+k]=floatBitsToUint(sun[k]);
            dlTerms[a+4u+k]=floatBitsToUint(local[k]);
        }
        dlTerms[a+3u]=flags;
        dlTerms[a+7u]=count;
    }
    barrier();
    if (lane<8u && dlCounts[lane]!=0u) atomicAdd(dlReport[16u+lane],dlCounts[lane]);
    if (lane>=10u && lane<13u && dlCounts[lane]!=0u) {
        uint a=26u+2u*(lane-10u);
        uint old=atomicAdd(dlReport[a],dlCounts[lane]);
        if (dlCounts[lane]>~old) atomicAdd(dlReport[a+1u],1u);
    }
}
