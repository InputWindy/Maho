#version 450
// UE 5.6.1 GPUSort.cpp:591-690 carries payloads through ping-pong
// permutations. Here the keys are multiword and unique: use Batcher
// bitonic tiles and parallel merge by binary rank (RenderVisibilityOrder).
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(local_size_x=128) in;

struct DrItem {
    uvec4 guid;
    uint cluster;
    uint task;
};

shared DrItem drTile[128];

DrItem drInvalid() { return DrItem(uvec4(0u),0u,~0u); }

DrItem drItem(uint task,uint count) {
    if (task<count) {
        VfTask t=vfTask(task);
        if (t.instance<gsTable[3] && t.faces>0u && t.faces<=128u) {
            // gsTable stores High and Low as two little-endian pairs.
            // The catalog forbids a repeated GUID. One active instance
            // has one resource, including its coarse and fine clusters.
            uvec4 id=gsQuad(gsTable[4]+4u*t.instance).yxwz;
            return DrItem(id,t.cluster,task);
        }
    }
    drFault(32u,uvec2(task,~0u),drOrder.Phase);
    return drInvalid();
}

bool drLess(DrItem a,DrItem b) {
    // Inactive lanes are larger than every real key. Never break a tie
    // by queue index, physical address, or the order of GPU arrival.
    if (a.task==~0u || b.task==~0u) return a.task!=~0u;
    if (a.guid.x!=b.guid.x) return a.guid.x<b.guid.x;
    if (a.guid.y!=b.guid.y) return a.guid.y<b.guid.y;
    if (a.guid.z!=b.guid.z) return a.guid.z<b.guid.z;
    if (a.guid.w!=b.guid.w) return a.guid.w<b.guid.w;
    return a.cluster<b.cluster;
}

void drLocalSort(uint index,uint count) {
    uint lane=gl_LocalInvocationID.x;
    DrItem item=drInvalid();
    if (index<count) item=drItem(index,count);
    drTile[lane]=item;
    barrier();
    for (uint width=2u;width<=gl_WorkGroupSize.x;width*=2u) {
        for (uint stepSize=width/2u;stepSize!=0u;stepSize/=2u) {
            // Exactly one writer per pair, also for a partial last tile.
            if (lane<gl_WorkGroupSize.x/2u) {
                uint lo=2u*lane-(lane&(stepSize-1u));
                uint hi=lo+stepSize;
                DrItem a=drTile[lo],b=drTile[hi];
                if ((lo&width)==0u?drLess(b,a):drLess(a,b)) {
                    drTile[lo]=b;
                    drTile[hi]=a;
                }
            }
            barrier();
        }
    }
    if (index<count) drTarget[drOrder.Destination+index]=drTile[lane].task;
}

DrItem drSorted(uint index,uint count) {
    return drItem(drTarget[drOrder.Source+index],count);
}

// A left item counts strictly smaller keys on the right. A right item
// counts all smaller or equal keys on the left. Even invalid duplicates
// therefore get distinct destinations, then fail the strict-order test.
void drMerge(uint index,uint count) {
    uint span=drOrder.Span;
    uint base=index&~(2u*span-1u);
    uint mid=base+span;
    bool right=index>=mid;
    uint start=right?base:mid;
    uint lo=start,hi=min(count,start+span);
    DrItem item=drSorted(index,count);
    while (lo<hi) {
        uint j=(lo+hi)/2u;
        DrItem other=drSorted(j,count);
        if (right?!drLess(item,other):drLess(other,item)) lo=j+1u;
        else hi=j;
    }
    uint rank=base+(index-(right?mid:base))+(lo-start);
    drTarget[drOrder.Destination+rank]=item.task;
}

void drInvert(uint rank,uint count) {
    DrItem item=drSorted(rank,count);
    if (item.task>=count) return;
    if (rank>0u && !drLess(drSorted(rank-1u,count),item)) {
        drFault(33u,uvec2(item.task,rank),item.cluster);
        return;
    }
    drTarget[drOrder.Destination+item.task]=rank;
}

bool drOrderRange(uint count) {
    uint pixels=drOrder.Pixels,capacity=drOrder.Capacity;
    uint words=uint(drTarget.length());
    if (capacity==0u || capacity>DR_MAX_COUNT || count>capacity ||
        vfQueue[7]!=capacity || capacity>(uint(vfQueue.length())-VF_HEADER)/VF_TASK ||
        pixels!=drTarget[2]*drTarget[3] || pixels>(words-DR_HEADER)/2u ||
        drAfterTables(pixels,capacity)>words || gsTable[4]>uint(gsTable.length()) ||
        gsTable[3]>(uint(gsTable.length())-gsTable[4])/4u) return false;
    uint first=drRankTable(pixels),second=drTaskTable(pixels,capacity);
    bool forward=drOrder.Source==first && drOrder.Destination==second;
    bool reverse=drOrder.Source==second && drOrder.Destination==first;
    if (drOrder.Phase==1u) {
        uint span=drOrder.Span;
        if (span<gl_WorkGroupSize.x || span>=capacity || (span&(span-1u))!=0u) return false;
    }
    return forward || (drOrder.Phase<2u && reverse);
}

void main() {
    uint index=vfWorkIndex()*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    // Separate dispatches make each permutation visible before it is read.
    // Only the final dispatch reads the fault and may change the count.
    if (drOrder.Phase==3u) {
        if (index==0u && drTarget[13]!=0u) {
            drTarget[10]=0u;
            drArgs[1]=0u;
        }
        return;
    }
    uint count=drTarget[10];
    if (!drOrderRange(count)) {
        if (index==0u) drFault(31u,uvec2(count,drOrder.Capacity),drOrder.Phase);
        return;
    }
    if (drOrder.Phase==0u) {
        if (vfWorkIndex()*gl_WorkGroupSize.x<count) drLocalSort(index,count);
    } else if (index<count) {
        if (drOrder.Phase==1u) drMerge(index,count);
        else drInvert(index,count);
    }
}
