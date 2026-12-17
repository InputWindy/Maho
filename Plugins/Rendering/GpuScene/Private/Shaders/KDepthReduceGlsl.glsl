#version 450
// HZB.usf:103-162,183-212. Reverse Z furthest = minimum. The packed
// pyramid has no padding. A clipped final footprint contains all valid
// children, including on 1xN, Nx1, and the last odd row and column.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=64) in;

void main() {
    uvec2 size=uvec2(drReduce.Width,drReduce.Height);
    uvec2 next=(size+1u)/2u;
    uint group=gl_WorkGroupID.y*gl_NumWorkGroups.x+gl_WorkGroupID.x;
    uint index=group*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    if (index>=next.x*next.y) return;
    uvec2 origin=2u*uvec2(index%next.x,index/next.x);
    uint furthest=~0u;
    for (uint k=0u;k<4u;++k) {
        uvec2 p=origin+uvec2(k&1u,k>>1u);
        if (any(greaterThanEqual(p,size))) continue;
        uint i=p.y*size.x+p.x;
        // The winner's high word is the unmodified reverse-Z value.
        // Both uncovered and far-plane samples conservatively reduce to 0.
        uint z=drReduce.First!=0u?drSource[drReduce.InputOffset+2u*i+1u]:
                                  drPyramid[drReduce.InputOffset+i];
        furthest=min(furthest,z);
    }
    drPyramid[drReduce.OutputOffset+index]=furthest;
}
