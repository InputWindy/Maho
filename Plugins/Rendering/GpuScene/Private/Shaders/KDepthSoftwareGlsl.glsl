#version 450
// UE 5.6 NaniteRasterizer.usf:28-179,698-783. One 64-lane group rasterizes
// one software cluster. Every unique vertex is projected once into shared
// memory; each lane then owns at most two faces and reads those vertices
// from LDS. Lane zero resolves the cluster, transform, view and rank once
// and broadcasts them through shared memory. Translucent faces were
// already culled by binning.
layout(local_size_x=64) in;

shared ivec2 GroupPos[256];
shared float GroupZ[256];
shared uint GroupFault;
shared uint GroupBad;
shared uint GroupOpenBad;
shared uint GroupExecuted[64];
shared uint GroupDegenerate[64];
shared uint GroupFragments[64];
shared uint GroupAccepted[64];
shared uint GroupBackRejected[64];
shared uint GroupTaskIndex;
shared uint GroupRank;
shared uint GroupRankValid;
shared VfCluster GroupCluster;
shared VcTransform GroupTransform;
shared mat3 GroupView;
shared uvec3 GroupOrder;

void main() {
    uint header=drBinHeader();
    uint n=vfWorkIndex();
    if (n>=drTarget[header+16u]) return;
    uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        GroupFault=0u;
        GroupBad=0u;
        GroupOpenBad=0u;
        uint taskIndex=drTarget[drClusterAddress(n)];
        GroupTaskIndex=taskIndex;
        if (taskIndex>=vfQueue[1]) {
            drFault(27u,uvec2(taskIndex,n),0u);
            GroupOpenBad=1u;
        } else {
            VfTask task=vfTask(taskIndex);
            if (task.faces==0u || task.faces>128u) {
                drFault(27u,uvec2(taskIndex,task.faces),0u);
                GroupOpenBad=1u;
            } else {
                VfCluster c;
                uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
                if (error!=0u) {
                    drFault(error,uvec2(taskIndex,0u),0u);
                    GroupOpenBad=1u;
                } else {
                    uint pixels=vfWork.Width*vfWork.Height;
                    uint rank=drTarget[drTaskTable(pixels,vfWork.Capacity)+taskIndex];
                    GroupCluster=c;
                    GroupTransform=vcTransform(c.scene);
                    GroupView=vcView();
                    GroupOrder=vfOrder(c.scene,false);
                    GroupRank=rank;
                    GroupRankValid=(rank<drTarget[10] &&
                        drTarget[drRankTable(pixels)+rank]==taskIndex)?1u:0u;
                }
            }
        }
    }
    barrier();
    if (GroupOpenBad!=0u) return;

    uint taskIndex=GroupTaskIndex;
    VfCluster c=GroupCluster;
    VcTransform transform=GroupTransform;
    mat3 view=GroupView;
    uvec3 order=GroupOrder;
    uint rank=GroupRank;
    bool rankValid=GroupRankValid!=0u;
    uint pixels=vfWork.Width*vfWork.Height;

    // Stage 1: unpack and project each unique vertex exactly once.
    vec2 scale=vec2(vfWork.Width,vfWork.Height)*float(DR_SUBPIXEL)*0.5;
    for (uint v=lane;v<c.mesh.vertices;v+=gl_WorkGroupSize.x) {
        vec4 h;
        if (!drClip(c,transform,view,v,h)) { atomicOr(GroupFault,1u); continue; }
        float w=h.w;
        if (w<uintBitsToFloat(0x0c800000u) || w>uintBitsToFloat(0x7e800000u) ||
            any(greaterThan(abs(h.xy),vec2(w))) || h.z<0.0 || h.z>w) {
            atomicOr(GroupFault,1u);
            continue;
        }
        precise vec2 ndc=h.xy/w;
        precise vec2 subpixel=ndc*scale+scale;
        GroupPos[v]=ivec2(roundEven(subpixel));
        GroupZ[v]=drDeviceZ(h.zw);
    }
    barrier();
    if (GroupFault!=0u) { drFault(16u,uvec2(taskIndex,0u),0u); return; }

    // Stage 2: each lane rasterizes its faces straight from shared memory.
    // Opaque and rejected pixels accumulate into lane-private counters and
    // compete directly for the VisBuffer; masked coverage keeps the exact
    // drMask/drWitness/drCover path.
    uint executed=0u,degenerate=0u,fragments=0u,accepted=0u,backRejected=0u;
    bool inspect=vfWork.Inspect!=0u;
    for (uint face=lane;face<c.mesh.faces;face+=gl_WorkGroupSize.x) {
        VfFace t;
        uint error=vfTriangle(c,face,t);
        if (error!=0u) {
            drFault(error,uvec2(taskIndex,face),0u);
            atomicOr(GroupBad,1u);
            break;
        }
        GsRaster raster=gsRaster(t.binding);
        if (raster.blendModeType>VF_MASKED) continue;
        ++executed;
        ivec2 point[3]=ivec2[3](GroupPos[t.words[2u+order.x]],
            GroupPos[t.words[2u+order.y]],GroupPos[t.words[2u+order.z]]);
        vec3 z=vec3(GroupZ[t.words[2u+order.x]],GroupZ[t.words[2u+order.y]],
            GroupZ[t.words[2u+order.z]]);
        DrEdges e=drSetup(point[0],point[1],point[2]);
        if (e.area==0) { ++degenerate; continue; }
        bool front=e.area<0; // CCW on a positive-height Vulkan viewport
        ivec2 lo=min(point[0],min(point[1],point[2]));
        ivec2 hi=max(point[0],max(point[1],point[2]));
        ivec2 begin=(lo+DR_HALF-1)/DR_SUBPIXEL;
        ivec2 end=(hi+DR_HALF-1)/DR_SUBPIXEL;
        begin=max(begin,ivec2(0));
        end=min(end,ivec2(vfWork.Width,vfWork.Height));
        if (any(greaterThanEqual(begin,end))) continue;
        bool backface=!front && !raster.twoSided;
        bool masked=raster.blendModeType==VF_MASKED;
        ivec2 origin=begin*DR_SUBPIXEL+DR_HALF;
        ivec3 start=drWeights(e,point,origin);
        ivec3 dx=-ivec3(e.e0.y,e.e1.y,e.e2.y)*DR_SUBPIXEL;
        ivec3 dy=ivec3(e.e0.x,e.e1.x,e.e2.x)*DR_SUBPIXEL;
        ivec3 row=start;
        for (int y=begin.y;y<end.y;++y) {
            ivec3 weights=row;
            for (int x=begin.x;x<end.x;++x) {
                if (all(greaterThanEqual(weights,e.threshold))) {
                    ivec2 p=ivec2(x,y)*DR_SUBPIXEL+DR_HALF;
                    if (backface) {
                        if (inspect) {
                            float deviceZ=drInterpolate(point,z,p,weights);
                            if (!(deviceZ>=0.0 && deviceZ<=1.0)) {
                                drFault(22u,uvec2(taskIndex,face),~0u);
                            } else {
                                uint bits=floatBitsToUint(deviceZ)&0x7fffffffu;
                                uint rejected=drAfterTables(pixels,vfWork.Capacity)+
                                    uint(y)*vfWork.Width+uint(x);
                                atomicMax(drTarget[rejected],bits+1u);
                                ++fragments;
                                ++backRejected;
                            }
                        } else {
                            // A rejected back face can never write the
                            // VisBuffer, so production skips its depth.
                            ++fragments;
                            ++backRejected;
                        }
                    } else if (masked) {
                        drCover(uvec2(taskIndex,face),t.binding,front,vec2(x,y)+0.5,
                            drInterpolate(point,z,p,weights));
                    } else {
                        float deviceZ=drInterpolate(point,z,p,weights);
                        if (!(deviceZ>=0.0 && deviceZ<=1.0)) {
                            drFault(22u,uvec2(taskIndex,face),~0u);
                        } else {
                            ++fragments;
                            if (!rankValid) {
                                drFault(34u,uvec2(taskIndex,face),rank);
                            } else {
                                ++accepted;
                                uint pixel=uint(y)*vfWork.Width+uint(x);
                                uint bits=floatBitsToUint(deviceZ)&0x7fffffffu;
                                uint id=drPayload(rank,face,front);
                                atomicMax(drWinners[DR_HEADER/2u+pixel],
                                    (uint64_t(bits)<<32u)|uint64_t(id));
                            }
                        }
                    }
                }
                weights+=dx;
            }
            row+=dy;
        }
    }
    GroupExecuted[lane]=executed;
    GroupDegenerate[lane]=degenerate;
    GroupFragments[lane]=fragments;
    GroupAccepted[lane]=accepted;
    GroupBackRejected[lane]=backRejected;
    barrier();
    if (GroupBad!=0u) return;
    if (lane==0u) {
        uint totalExecuted=0u,totalDegenerate=0u,totalFragments=0u,totalAccepted=0u,totalBack=0u;
        for (uint i=0u;i<gl_WorkGroupSize.x;++i) {
            totalExecuted+=GroupExecuted[i];
            totalDegenerate+=GroupDegenerate[i];
            totalFragments+=GroupFragments[i];
            totalAccepted+=GroupAccepted[i];
            totalBack+=GroupBackRejected[i];
        }
        // One group-coalesced update per counter replaces the per-pixel
        // global atomics on the opaque and back-face fast paths.
        if (totalExecuted>0u) drCount(header+6u,totalExecuted,uvec2(taskIndex,0u));
        if (totalDegenerate>0u) drCount(header+7u,totalDegenerate,uvec2(taskIndex,0u));
        if (totalFragments>0u) drEvent(17u,8u,totalFragments,uvec2(taskIndex,0u));
        if (totalBack>0u) drEvent(18u,12u,totalBack,uvec2(taskIndex,0u));
        if (totalAccepted>0u) drEvent(22u,9u,totalAccepted,uvec2(taskIndex,0u));
    }
}
