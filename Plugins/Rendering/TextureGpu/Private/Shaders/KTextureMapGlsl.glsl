#version 450
//@MAHO_UBO_BLOCK@
// The host admitted disjoint updates against the last accepted submission.
// All table writes are separated from sampling by an RDG dependency.
void main() {
    uint i=gl_GlobalInvocationID.x;
    if (i==0u) {
        vtTable[8]=vtFeedback[4]=vtWork.SnapshotLo;
        vtTable[9]=vtFeedback[5]=vtWork.SnapshotHi;
        vtFeedback[3]=vtWork.View;
        vtFeedback[6]=vtWork.PageLimit;
    }
    if (i>=vtWork.Changes) return;
    uint a=i*6u,r=vtInput[a],p=vtInput[a+1u],s=vtInput[a+2u];
    uvec2 gen=uvec2(vtInput[a+3u],vtInput[a+4u]);
    bool add=vtInput[a+5u]!=0u;
    if (r>=vtTable[0] || p==0u || p>vtTable[vtResource(r)+11u] ||
        s>=vtTable[4] || gen==uvec2(0u)) { vtFault(1u); return; }
    uint o=vtOwner(s),e=vtEntry(vtIndex(r,p));
    if (add) {
        uvec2 prev=vtPair(o+4u);
        if (vtTable[e]!=0u || vtTable[o+3u]!=0u ||
            gen.y<prev.y || (gen.y==prev.y && gen.x<=prev.x)) { vtFault(2u); return; }
        vtTable[o]=r;
        vtTable[o+1u]=vtTable[vtResource(r)];
        vtTable[o+2u]=vtTable[vtResource(r)+1u];
        vtTable[o+3u]=p;
        vtTable[o+4u]=gen.x;
        vtTable[o+5u]=gen.y;
        vtTable[e]=s+1u;
        vtTable[e+1u]=gen.x;
        vtTable[e+2u]=gen.y;
    } else {
        if (vtTable[e]!=s+1u || vtPair(e+1u)!=gen || !vtOwned(r,p,s,gen)) { vtFault(3u); return; }
        vtTable[o+3u]=0u;
        vtTable[e]=0u;
        vtTable[e+1u]=0u;
        vtTable[e+2u]=0u;
    }
}
