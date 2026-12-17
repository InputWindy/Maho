#version 450
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i>=vtFeedback[0]) return;
    uint q=vtTable[11]+i*2u;
    uint r=vtFeedback[q],p=vtFeedback[q+1u];
    if (r>=vtTable[0] || p==0u || p>vtTable[vtResource(r)+11u]) { vtFault(5u); return; }
    uint index=vtIndex(r,p),c=vtTable[10]+index*3u;
    uint requests=vtFeedback[c+1u],hits=vtFeedback[c+2u];
    vtFeedback[c]=0u;
    vtFeedback[c+1u]=0u;
    vtFeedback[c+2u]=0u;
    uint e=vtEntry(index),slot=vtTable[e],b=vtResource(r);
    if ((requests|hits)==0u || (slot==0u ? hits!=0u :
        (requests>hits || !vtOwned(r,p,slot-1u,vtPair(e+1u))))) { vtFault(6u); return; }
    if (i>=vtWork.PageLimit) return;
    uint outBase=16u+10u*i;
    vtFeedback[outBase]=r;
    vtFeedback[outBase+1u]=p;
    vtFeedback[outBase+2u]=slot-1u;
    vtFeedback[outBase+3u]=vtTable[b];
    vtFeedback[outBase+4u]=vtTable[b+1u];
    vtFeedback[outBase+5u]=vtTable[e+1u];
    vtFeedback[outBase+6u]=vtTable[e+2u];
    vtFeedback[outBase+7u]=requests;
    vtFeedback[outBase+8u]=slot==0u ? requests : 0u;
    vtFeedback[outBase+9u]=hits;
    atomicAdd(vtFeedback[7],1u);
}
