#version 450
// Latch the first fault. Only that invocation writes the witness.
//@MAHO_UBO_BLOCK@
void drFault(uint code,uvec2 triangle,uint corner) {
    if (atomicCompSwap(drTarget[13],0u,code)==0u) {
        drTarget[14]=triangle.x;
        drTarget[15]=triangle.y;
        drTarget[16]=corner;
    }
}
