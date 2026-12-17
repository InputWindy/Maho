#version 450
//@MAHO_UBO_BLOCK@
// NaniteStreamOut.usf:271-312. The dispatch count comes exclusively from
// the GPU reservation count after the entire scan has completed.
layout(local_size_x=1) in;
void main() {
    if (gArgs.length() < 3 || uint(gStream.length()) < gsHeader) return;
    uint attempted = gStream[0];
    uint count = min(attempted,gsCapacity());
    gStream[1] = count;
    gStream[2] = attempted - count;
    gArgs[0] = count;
    gArgs[1] = 1u;
    gArgs[2] = 1u;
}
