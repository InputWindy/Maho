#version 450
// UE 5.6.1 NaniteDataDecode.ush:354-403,813-847. The caller supplies a
// covered winner from drSource. Look up the original queue record of that
// exact publication, never a replacement LOD or current physical address.
bool drResolve(DrVisibility hit,out uvec2 triangle) {
    uint capacity=vfQueue[7];
    uint count=drSource[10];
    uint pixels=drSource[2]*drSource[3];
    if (drSource[0]!=DR_VERSION || drSource[13]!=0u || vfQueue[5]!=VF_VERSION ||
        vfQueue[6]!=drSource[1] || vfQueue[1]!=count || vfQueue[2]!=0u || vfQueue[3]!=0u ||
        vfPair(8u)!=uvec2(drSource[4],drSource[5]) ||
        vfPair(10u)!=uvec2(drSource[6],drSource[7]) ||
        vfPair(12u)!=uvec2(drSource[8],drSource[9]) ||
        hit.rank>=count || count>capacity || capacity>DR_MAX_COUNT ||
        capacity>(uint(vfQueue.length())-VF_HEADER)/VF_TASK ||
        drAfterTables(pixels,capacity)>uint(drSource.length())) return false;
    uint task=drSource[drRankTable(pixels)+hit.rank];
    if (task>=count || drSource[drTaskTable(pixels,capacity)+task]!=hit.rank) return false;
    triangle=uvec2(task,hit.face);
    return hit.face<vfTask(task).faces;
}
