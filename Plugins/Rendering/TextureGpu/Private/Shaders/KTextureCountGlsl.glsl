#version 450
//@MAHO_UBO_BLOCK@
// Keep the queue independent of readback capacity. Even on overflow
// the following compact pass clears the entire touched set.
void main() {
    if (gl_GlobalInvocationID.x!=0u) return;
    uint n=vtFeedback[0];
    if (n>vtTable[1]) vtFault(4u);
    vtFeedback[8]=n-min(n,vtWork.PageLimit);
    vtArgs[0]=(min(n,vtTable[1])+63u)/64u;
    vtArgs[1]=1u;
    vtArgs[2]=1u;
}
