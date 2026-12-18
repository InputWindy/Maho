#version 450
// UE 5.6 NaniteClusterCulling.usf:899-952, NaniteDataDecode.ush:1075-1106.
// Publish a complete partition or zero both commands, never a prefix.
//@MAHO_UBO_BLOCK@
layout(local_size_x=1) in;

void main() {
    uint phase=vfWork.Phase;
    uint command=phase==0u?5u:15u+8u*(phase-1u);
    if (command+8u>uint(drArgs.length())) { drFault(29u,uvec2(command,phase),0u); return; }
    uint hardware=0u,software=0u,swClusters=0u;
    bool valid=drTarget[13]==0u && drBinRange() && drTarget[10]<=vfWork.Capacity;
    if (valid) {
        uint header=drBinHeader();
        hardware=drTarget[header];
        software=drTarget[header+1u];
        uint translucent=drTarget[header+4u];
        swClusters=drTarget[header+16u];
        uint expected=drTarget[11];
        if (phase==DR_MAIN) {
            valid=drTarget[25]<=drTarget[10];
            expected=drTarget[29];
        } else if (phase==DR_POST) {
            valid=drTarget[26]==drTarget[25] && drTarget[27]<=drTarget[26] &&
                  drTarget[29]+drTarget[30]+drTarget[31]==drTarget[11];
            expected=drTarget[30];
        }
        uint reasons=drTarget[header+2u]+drTarget[header+3u]+drTarget[header+5u];
        uint previousHw=drPreviousHwFaces();
        uint previousSw=drPreviousSwClusters();
        valid=valid && hardware<=drFaceCapacity() && software<=drFaceCapacity() &&
              swClusters<=software && translucent<=drFaceCapacity() &&
              (software==0u)==(swClusters==0u) && drTarget[header+17u]==0u &&
              expected<=drTarget[11] && drTarget[11]<=128u*drTarget[10] &&
              hardware+software+translucent==expected && hardware==reasons &&
              previousHw+hardware+previousSw+swClusters<=drFaceCapacity();
    }
    if (!valid) {
        drFault(29u,uvec2(hardware,software),phase);
        hardware=0u;
        swClusters=0u;
    }
    drArgs[command]=3u;
    drArgs[command+1u]=hardware;
    drArgs[command+2u]=0u;
    drArgs[command+3u]=0u;
    drArgs[command+4u]=0u;
    uvec3 groups=vfDispatchSize(swClusters);
    for (uint i=0u;i<3u;++i) drArgs[command+5u+i]=groups[i];
}
