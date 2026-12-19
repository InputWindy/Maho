#version 450
// UE 5.6.1 Shadows/ShadowSceneRenderer.cpp:292-347,349-509 and
// ShadowSetup.cpp:1101-1148. Collect cast-shadow Point (6 faces) and
// Spot (1 face) lights from the published light table. The light snapshot is
// compared across frames so a moved/rotated/resized light invalidates pages;
// InvalidateCache forces the same full invalidation path.
void vlPointBasis(uint face,out vec3 u,out vec3 v,out vec3 w) {
    if (face==0u) { w=vec3(1.0,0.0,0.0); u=vec3(0.0,0.0,-1.0); v=vec3(0.0,1.0,0.0); }
    else if (face==1u) { w=vec3(-1.0,0.0,0.0); u=vec3(0.0,0.0,1.0); v=vec3(0.0,1.0,0.0); }
    else if (face==2u) { w=vec3(0.0,1.0,0.0); u=vec3(1.0,0.0,0.0); v=vec3(0.0,0.0,-1.0); }
    else if (face==3u) { w=vec3(0.0,-1.0,0.0); u=vec3(1.0,0.0,0.0); v=vec3(0.0,0.0,1.0); }
    else if (face==4u) { w=vec3(0.0,0.0,1.0); u=vec3(1.0,0.0,0.0); v=vec3(0.0,1.0,0.0); }
    else { w=vec3(0.0,0.0,-1.0); u=vec3(-1.0,0.0,0.0); v=vec3(0.0,1.0,0.0); }
}
void vlWriteFace(uint face,uint light,uint faceWithinLight,uint type,vec3 u,vec3 v,vec3 w,
    float tanHalf,float nearZ,float farZ,vec3 lightPos,uint slot,float cosOuter) {
    uint a=vlFaceBase(face);
    vlMeta[a]=light;
    vlMeta[a+1u]=faceWithinLight;
    vlMeta[a+2u]=type;
    vlMeta[a+3u]=0u;
    for (uint k=0u;k<3u;++k) {
        vlMeta[a+4u+k]=floatBitsToUint(u[k]);
        vlMeta[a+7u+k]=floatBitsToUint(v[k]);
        vlMeta[a+10u+k]=floatBitsToUint(w[k]);
        vlMeta[a+16u+k]=floatBitsToUint(lightPos[k]);
    }
    vlMeta[a+13u]=floatBitsToUint(tanHalf);
    vlMeta[a+14u]=floatBitsToUint(nearZ);
    vlMeta[a+15u]=floatBitsToUint(farZ);
    vlMeta[a+19u]=slot;
    vlMeta[a+20u]=floatBitsToUint(cosOuter);
}
bool vlSetupInputs() {
    return shStorage() && shBuffer[0]==1u && shBuffer[1]==lgWork.View &&
        shBuffer[2]==lgWork.Width && shBuffer[3]==lgWork.Height &&
        shBuffer[4]==lgWork.SceneLo && shBuffer[5]==lgWork.SceneHi &&
        shBuffer[6]==lgWork.GeometryLo && shBuffer[7]==lgWork.GeometryHi &&
        shBuffer[8]==lgWork.TextureLo && shBuffer[9]==lgWork.TextureHi &&
        shBuffer[10]==lgWork.RevisionLo && shBuffer[11]==lgWork.RevisionHi &&
        shBuffer[12]==lgWork.HighWater && shBuffer[13]==lgWork.Live &&
        shBuffer[14]==lgWork.TileCapacity && shBuffer[15]==0u;
}
shared uint vlSetupReady;
shared uint vlSetupFull;
void main() {
    uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        vlSetupReady=0u;
        vlSetupFull=0u;
        uint metaWords=uint(vlMeta.length());
        uint pageWords=uint(vlPageMeta.length());
        uint lightWords=uint(vlLightTable.length());
        if (!vlSetupInputs()) { vlFault(VL_FAULT_INPUT); }
        else if (metaWords<VL_TABLE_END || (metaWords-VL_TABLE_END)%VL_TASKS!=0u ||
            pageWords<VL_PM_HEADER || (pageWords-VL_PM_HEADER)%VL_PM_WORDS!=0u ||
            lightWords/36u<lgWork.HighWater) {
            vlFault(VL_FAULT_INPUT);
        } else {
            uint capacity=(pageWords-VL_PM_HEADER)/VL_PM_WORDS;
            uint tasks=(metaWords-VL_TABLE_END)/VL_TASKS;
            if (capacity==0u || tasks==0u) vlFault(VL_FAULT_INPUT);
            else {
                vlMeta[0]=1u;
                vlMeta[2]=capacity;
                vlMeta[3]=tasks;
                vec3 eye=vec3(lgWork.EyeX,lgWork.EyeY,lgWork.EyeZ);
                uint lights=0u,faces=0u,skipped=0u;
                for (uint slot=0u;slot<lgWork.HighWater;++slot) {
                    uint row=slot*36u;
                    uint flags=vlLightTable[row];
                    uint type=vlLightTable[row+1u];
                    if ((flags&3u)!=3u || (type!=1u && type!=2u)) continue;
                    uint lamp=shLight(slot);
                    if (lamp+12u>uint(shBuffer.length()) || (shBuffer[lamp]&11u)!=11u ||
                        shBuffer[lamp+1u]!=type || shBuffer[lamp+11u]!=slot) continue;
                    vec3 worldPos=uintBitsToFloat(uvec3(vlLightTable[row+12u],
                        vlLightTable[row+13u],vlLightTable[row+14u]));
                    vec3 dir=uintBitsToFloat(uvec3(vlLightTable[row+28u],
                        vlLightTable[row+29u],vlLightTable[row+30u]));
                    float radius=uintBitsToFloat(vlLightTable[row+15u]);
                    if (!vlFinite(worldPos) || !vlFinite(dir) || !(radius>0.0) ||
                        isinf(radius) || isnan(radius)) { ++skipped; continue; }
                    // Point lights (type 1) have no emission axis in the light
                    // table; only a spot light needs a finite, normalised direction.
                    if (type==2u) {
                        float directionLength=vlLengthSafe(dir);
                        if (!(directionLength>0.0) || isinf(directionLength)) { ++skipped; continue; }
                        dir/=directionLength;
                    }
                    float nearZ=max(0.01,radius*1.0e-4);
                    float farZ=radius;
                    if (!(farZ>nearZ)) { ++skipped; continue; }
                    float tanHalf=1.0,cosOuter=1.0;
                    if (type==2u) {
                        cosOuter=uintBitsToFloat(vlLightTable[row+27u]);
                        if (!(cosOuter>1.0e-4) || isinf(cosOuter) || isnan(cosOuter)) {
                            ++skipped; continue;
                        }
                        cosOuter=min(cosOuter,1.0);
                        float sinOuter=sqrt(max(1.0-cosOuter*cosOuter,0.0));
                        tanHalf=sinOuter/cosOuter;
                        if (!(tanHalf>0.0) || isinf(tanHalf) || isnan(tanHalf)) {
                            ++skipped; continue;
                        }
                    }
                    uint needed=type==1u?6u:1u;
                    if (lights>=VL_MAX_LIGHTS || faces+needed>VL_MAX_FACES) {
                        ++skipped; continue;
                    }
                    uint light=lights;
                    uint firstFace=faces;
                    uint lb=vlLightBase(light);
                    vec3 relPos=worldPos-eye;
                    vlMeta[lb]=3u;
                    vlMeta[lb+1u]=type;
                    vlMeta[lb+2u]=slot;
                    vlMeta[lb+3u]=firstFace;
                    vlMeta[lb+4u]=needed;
                    for (uint k=0u;k<3u;++k) {
                        vlMeta[lb+5u+k]=floatBitsToUint(relPos[k]);
                        vlMeta[lb+8u+k]=floatBitsToUint(dir[k]);
                    }
                    vlMeta[lb+11u]=floatBitsToUint(radius);
                    vlMeta[lb+12u]=floatBitsToUint(cosOuter);
                    vlMeta[lb+13u]=floatBitsToUint(tanHalf);
                    vlMeta[lb+14u]=floatBitsToUint(nearZ);
                    vlMeta[lb+15u]=floatBitsToUint(farZ);
                    if (type==1u) {
                        for (uint face=0u;face<6u;++face) {
                            vec3 u,v,w;
                            vlPointBasis(face,u,v,w);
                            vlWriteFace(firstFace+face,light,face,type,u,v,w,tanHalf,nearZ,farZ,
                                relPos,slot,cosOuter);
                        }
                        faces+=6u;
                    } else {
                        vec3 a=abs(dir);
                        vec3 helper=a.x<=min(a.y,a.z)?vec3(1.0,0.0,0.0):
                            (a.y<=a.z?vec3(0.0,1.0,0.0):vec3(0.0,0.0,1.0));
                        vec3 u=normalize(cross(helper,dir));
                        vec3 v=cross(dir,u);
                        if (!vlFinite(u) || !vlFinite(v)) { ++skipped; continue; }
                        vlWriteFace(firstFace,light,0u,type,u,v,dir,tanHalf,nearZ,farZ,
                            relPos,slot,cosOuter);
                        faces+=1u;
                    }
                    ++lights;
                }
                vlMeta[4]=lights;
                vlMeta[5]=faces;
                vlMeta[14]=skipped;
                // Snapshot compare. World position is recomputed so camera motion
                // never invalidates an unchanged light.
                bool changed=vlPageMeta[VL_PM_LIGHT_COUNT]!=lights ||
                    vlPageMeta[VL_PM_FACE_COUNT]!=faces;
                for (uint i=0u;i<lights;++i) {
                    uint lb=vlLightBase(i);
                    uint sb=VL_PM_LIGHTS+i*VL_PM_LIGHT_WORDS;
                    vec3 relPos=vlVector(lb+5u);
                    vec3 worldPos=relPos+eye;
                    vec3 dir=vlVector(lb+8u);
                    uint current[12];
                    current[0]=vlMeta[lb+1u];
                    current[1]=vlMeta[lb+2u];
                    for (uint k=0u;k<3u;++k) {
                        current[2u+k]=floatBitsToUint(worldPos[k]);
                        current[5u+k]=floatBitsToUint(dir[k]);
                    }
                    current[8]=vlMeta[lb+11u];
                    current[9]=vlMeta[lb+13u];
                    current[10]=vlMeta[lb+12u];
                    current[11]=vlMeta[lb+4u];
                    for (uint k=0u;k<12u;++k) {
                        if (vlPageMeta[sb+k]!=current[k]) changed=true;
                        vlPageMeta[sb+k]=current[k];
                    }
                }
                vlPageMeta[VL_PM_LIGHT_COUNT]=lights;
                vlPageMeta[VL_PM_FACE_COUNT]=faces;
                bool cacheEnabled=(vlMeta[VL_HDR_CACHE_FLAGS]&1u)!=0u;
                bool requested=(vlMeta[VL_HDR_CACHE_FLAGS]&2u)!=0u;
                bool full=!cacheEnabled || requested || changed;
                if (full) vlMeta[VL_HDR_CACHE_FLAGS]|=2u;
                vlSetupFull=full?1u:0u;
                vlSetupReady=1u;
            }
        }
    }
    barrier();
    if (vlSetupReady==0u) return;
    uint capacity=vlMeta[2];
    const bool full=vlSetupFull!=0u;
    for (uint i=lane;i<VL_MAX_FACES*VL_FACE_PAGES;i+=gl_WorkGroupSize.x) {
        uint address=VL_TABLE_BASE+i;
        if (full) vlMeta[address]=0u;
        else vlMeta[address]&=~(VL_REQUEST|VL_ANCESTOR|VL_DIRTY_ANY);
    }
    barrier();
    for (uint page=lane;page<capacity;page+=gl_WorkGroupSize.x) {
        uint base=vlPmBase(page);
        if (full) {
            vlPageMeta[base]=0u;
            vlPageMeta[base+1u]=0u;
            vlPageMeta[base+2u]=0u;
            vlPageMeta[base+3u]=0u;
        } else {
            vlPageMeta[base]&=~(VL_PM_DIRTY_DYNAMIC|VL_PM_DIRTY_STATIC);
        }
        if ((vlPageMeta[base]&VL_PM_VALID)!=0u) {
            if (!full) {
                // The page table is transient (VsmLocal.Meta is rebuilt every
                // frame), so reconstruct the resident mapping from the
                // persistent physical page metadata, exactly like the
                // directional Vsm.PageUpdate. Owner word is the table-entry
                // offset recorded when the page was claimed.
                uint owner=vlPageMeta[base+1u];
                if (owner>=VL_MAX_FACES*VL_FACE_PAGES) vlFault(VL_FAULT_INPUT);
                else vlMeta[VL_TABLE_BASE+owner]=(vlMeta[VL_TABLE_BASE+owner]&
                    (VL_REQUEST|VL_ANCESTOR))|VL_RESIDENT|(page&VL_INDEX);
            }
            vlCount(VL_HDR_MAPPED,1u);
        }
    }
}
