#version 450
void main() {
    if (gl_GlobalInvocationID.x != 0u) return;
    gStream[8] = gTable[1];
    gStream[9] = gTable[2];
    if (gState[2] != gWork.Roots || uvec2(gTable[1],gTable[2]) != gwSnapshot()) {
        gwFault(6u);
        return;
    }
    gState[0] = gState[1] == 0u ? 1u : 0u;
    gStream[10] = gState[0];
}
