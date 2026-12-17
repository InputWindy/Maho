#version 450
//@MAHO_UBO_BLOCK@
// Indirect argument production consumes exactly one sealed layer. Empty
// layers overwrite all three words, never inheriting prior dispatches.
void main() {
    if (gl_GlobalInvocationID.x != 0u) return;
    uint q = gWork.Queue, n;
    if (q == ~0u) n = min(gStream[6],gWork.SampleLimit);
    else {
        n = min(gState[q],gState[q+2u]);
        gState[q+1u] = n;
        gState[q] = 0u;
    }
    gIndirect[0] = (n+63u)/64u;
    gIndirect[1] = 1u;
    gIndirect[2] = 1u;
}
