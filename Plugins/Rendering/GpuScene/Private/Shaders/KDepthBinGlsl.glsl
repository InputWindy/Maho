#version 450
// UE 5.6 NaniteClusterCulling.usf:627-658, NaniteRasterBinning.usf:165-218,
// 296-336, 390-455. One group per task. The directory AABB and maximum edge
// length route the complete cluster before a face is examined; no vertex is
// decoded. Translucent faces are counted and culled here, before either
// raster backend.
layout(local_size_x=64) in;

shared uint sReason;
shared uint sOpaque[64];
shared uint sTranslucent[64];
shared uint sPrefix[64];
shared uint sBase;
shared uint sSlot;
shared uint sBad;
shared uint sOpenBad;
shared VfCluster sCluster;

void main() {
    uint n=vfWorkIndex();
    uint tasks=drTarget[10];
    if (n>=tasks) return;
    if (!drBinRange() || tasks>vfWork.Capacity || tasks>vfQueue[1]) {
        drFault(28u,uvec2(n,tasks),vfWork.Capacity);
        return;
    }
    uint index=n;
    if (vfWork.Phase==DR_MAIN) {
        if (drTarget[25]>tasks || n>=tasks-drTarget[25]) return;
        index=drTarget[drList(0u)+n];
    } else if (vfWork.Phase==DR_POST) {
        if (drTarget[27]>drTarget[26] || n>=drTarget[26]-drTarget[27]) return;
        index=drTarget[drList(2u)+n];
    }
    if (index>=tasks) { drFault(27u,uvec2(index,n),tasks); return; }
    uint lane=gl_LocalInvocationID.x;
    if (lane==0u) {
        sOpenBad=0u;
        VfTask task=vfTask(index);
        if (task.faces==0u || task.faces>128u) {
            drFault(27u,uvec2(index,task.faces),0u);
            sOpenBad=1u;
        } else {
            VfCluster c;
            uint error=vfOpen(task,vfDisplay(),vfInstallation(),c);
            if (error!=0u) {
                drFault(error,uvec2(index,0u),0u);
                sOpenBad=1u;
            } else sCluster=c;
        }
    }
    barrier();
    if (sOpenBad!=0u) return;
    VfCluster c=sCluster;
    if (lane==0u) {
        sReason=drClusterReason(c);
        sBad=0u;
    }
    barrier();
    uint reason=sReason;
    // Each lane owns at most two faces because a cluster has at most 128.
    uint opaqueFaces[2];
    uint opaque=0u,translucent=0u;
    for (uint face=lane;face<c.mesh.faces;face+=gl_WorkGroupSize.x) {
        VfFace t;
        uint error=vfTriangle(c,face,t);
        if (error!=0u) {
            drFault(error,uvec2(index,face),0u);
            atomicOr(sBad,1u);
            break;
        }
        if (gsRaster(t.binding).blendModeType>VF_MASKED) ++translucent;
        else {
            opaqueFaces[opaque]=face;
            ++opaque;
        }
    }
    sOpaque[lane]=opaque;
    sTranslucent[lane]=translucent;
    barrier();
    if (sBad!=0u) return;

    // Group-coalesced allocation: one atomic per cluster for each list.
    // The hardware keys grow from the start of the face region, software
    // cluster task indices grow from its end.
    if (lane==0u) {
        uint sum=0u,tr=0u;
        for (uint i=0u;i<gl_WorkGroupSize.x;++i) {
            sPrefix[i]=sum;
            sum+=sOpaque[i];
            tr+=sTranslucent[i];
        }
        uint header=drBinHeader();
        sBase=0u;
        sSlot=~0u;
        if (reason!=0u) {
            if (sum>0u) {
                sBase=atomicAdd(drTarget[header],sum);
                atomicAdd(drTarget[header+1u+reason],sum);
            }
        } else if (sum>0u) {
            atomicAdd(drTarget[header+1u],sum);
            sSlot=atomicAdd(drTarget[header+16u],1u);
        }
        if (tr>0u) atomicAdd(drTarget[header+4u],tr);
    }
    barrier();

    if (reason!=0u) {
        uint prior=drPreviousHwFaces();
        uint slot=sBase+sPrefix[lane];
        for (uint i=0u;i<opaque;++i) {
            uint at=slot+i;
            if (prior>=drFaceCapacity() || at>=drFaceCapacity()-prior) {
                drFault(28u,uvec2(index,opaqueFaces[i]),at);
                continue;
            }
            drTarget[drHwFaceAddress(at)]=(reason<<29u)|(index<<7u)|opaqueFaces[i];
        }
    } else if (lane==0u && sSlot!=~0u) {
        uint prior=drPreviousSwClusters();
        if (prior>=drFaceCapacity() || sSlot>=drFaceCapacity()-prior) {
            drFault(28u,uvec2(index,sSlot),0u);
        } else {
            drTarget[drClusterAddress(sSlot)]=index;
        }
    }
}
