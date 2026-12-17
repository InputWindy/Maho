#version 450
// Per-view atomics, packed feedback, two bounded work queues, then an arena
// of per-instance node FIFOs and group priorities. One graph owns the arena.
// The tree kernel exchanges FIFO entries between lanes in the same group.
coherent
//@MAHO_UBO_BLOCK@
const uint VC_HEADER=32u;
const uint VC_DEMAND=12u;
const uint VC_INSTANCE=4u;
const uint VC_PART=2u;
const uint VC_BLOCK_SLOTS=64u;
const uint VC_BLOCK_LEAVES=1u+4u+16u; // first leaf's breadth-first index
const uint VC_BLOCK_NODES=VC_BLOCK_LEAVES+VC_BLOCK_SLOTS;
const uint VC_NODE_WORDS=8u;
const uint VC_BLOCK_WORDS=VC_BLOCK_NODES*VC_NODE_WORDS;

uint vcDemandAt(uint n) { return VC_HEADER+VC_DEMAND*n; }
#ifdef SH_TRACING
// Immutable input. The indirect producer published these limits and
// wrote an ordered caster directory after completing the node FIFOs.
uint vcDemands() { return vQueue[31]; }
uint vcInstances() { return vQueue[29]; }
uint vcParts() { return vQueue[30]; }
uint vcHighWater() { return vQueue[vQueue.length()-1]; }
bool vcShadows() { return true; }
#else
uint vcDemands() { return vfWork.DemandLimit; }
uint vcInstances() { return vfWork.InstanceLimit; }
uint vcParts() { return vfWork.PartLimit; }
uint vcHighWater() { return vfWork.Count; }
// Phase bit 0 selects the indirect stage. Bit 1 adds full caster cuts
// and a scene-slot directory without changing the camera feedback ABI.
bool vcShadows() { return (vfWork.Phase&2u)!=0u; }
#endif
uint vcInstanceAt(uint n) { return vcDemandAt(vcDemands())+VC_INSTANCE*n; }
uint vcPartAt(uint n) { return vcInstanceAt(vcInstances())+VC_PART*n; }
uint vcArena() { return vcPartAt(vcParts()); }
uint vcSlotMap() { return uint(vQueue.length())-(vcShadows()?vcHighWater()+1u:0u); }
uint vcBlockCount() {
    // Phase bit 2 keeps the full cut and slot map but omits the ray tree.
#ifdef VSM_CULL
    return 0u;
#else
#ifndef SH_TRACING
    if ((vfWork.Phase&4u)!=0u) return 0u;
#endif
    if (!vcShadows() || vcHighWater()==0u) return 0u;
    return 1u+(vcHighWater()-1u)/VC_BLOCK_SLOTS;
#endif
}

// The binding covers exactly this view's workspace. Check every subtraction
// and stride before deriving an address, even for a corrupt published header.
bool vcDirectoryFits() {
    uint n=uint(vQueue.length());
    if (n<VC_HEADER) return false;
    n-=VC_HEADER;
    if (vcDemands()>n/VC_DEMAND) return false;
    n-=vcDemands()*VC_DEMAND;
    if (vcInstances()>n/VC_INSTANCE) return false;
    n-=vcInstances()*VC_INSTANCE;
    if (vcParts()>n/VC_PART) return false;
    n-=vcParts()*VC_PART;
    if (!vcShadows()) return true;
    return vcHighWater()<n && vcBlockCount()<=(n-vcHighWater()-1u)/VC_BLOCK_WORDS;
}

uint vcBlockAt(uint block) { return vcSlotMap()-(vcBlockCount()-block)*VC_BLOCK_WORDS; }
uint vcCapacity() { return vcDirectoryFits()?vcBlockAt(0u)-vcArena():0u; }
