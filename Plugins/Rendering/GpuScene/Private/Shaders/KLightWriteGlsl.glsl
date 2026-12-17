#version 450
void lgFault(uint bits) { atomicOr(lgGrid[15],bits); }

// Each increment fits one word. The low-word RMW totally orders the
// increments, so no carry can be lost or counted twice. The pair is only
// read after all writes complete. Products are bounded by pixels * slots.
void lgAddPair(uint a,uint n) {
    uint old=atomicAdd(lgGrid[a],n);
    if (n>~old) atomicAdd(lgGrid[a+1u],1u);
}
