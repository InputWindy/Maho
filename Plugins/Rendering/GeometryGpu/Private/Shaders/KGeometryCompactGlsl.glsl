#version 450
void main() {
    uint r,p,bits;
    if (!gwPop(false,r,p,bits)) return;
    uint i = gl_GlobalInvocationID.x;
    atomicAdd(gStream[3],1u);
    if (i >= gWork.PageLimit) { atomicAdd(gStream[11],1u); return; }
    gStream[16u+i*3u] = r;
    gStream[17u+i*3u] = p;
    gStream[18u+i*3u] = bits;
}
