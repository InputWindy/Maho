#version 450
// UE 5.6 SceneVisibility.cpp:5447-5502, LightGridInjection.cpp:891-951.
// The GPU tests the attenuation sphere, including for spot and point-
// compatible rectangle lights. No distance or apparent-size policy.
bool lgIntersectsView(uint row) {
    vec3 c=lgCenter(row);
    float r=uintBitsToFloat(lgTable[row+15u]);
    vec3 p=transpose(lgBasis())*c;
    if (!lgFinite(p)) return true;
    // Finite reverse Z. Derive both endpoints from the actual projection.
    float nearZ=lgWork.DepthB/(1.0+lgWork.DepthA);
    float farZ=lgWork.DepthB/lgWork.DepthA;
    // Absolute roundoff envelope for the eye subtraction, three-component
    // dots, projection, plane norms, and the receiver's inverse transform.
    // It includes the receiver and tile outward error bands. Non-finite
    // comparisons never cull. Planes use positive forward depth.
    float e=128.0*LG_ROUNDOFF*max(lgMax(abs(c)),r)+128.0*LG_MIN_NORMAL;
    if (p.z+r+e<nearZ || p.z-r-e>farZ) return false;
    vec2 scale=abs(vec2(lgWork.ScaleX,lgWork.ScaleY));
    vec2 limit=p.zz+(r+e)*sqrt(vec2(1.0)+scale*scale);
    // The raster side planes include p.z*jitterNdc. Retain a light whose
    // jittered projection could still touch the view; zero jitter skips.
    if (lgWork.PackedJitter!=0u) limit+=abs(p.zz)*abs(lgJitterNdc());
    return !any(greaterThan(abs(p.xy)*scale,limit));
}

bool lgInputs() {
    return drSource[0]==DR_VERSION && drSource[1]==lgWork.View && drSource[2]==lgWork.Width &&
        drSource[3]==lgWork.Height && drSource[4]==lgWork.SceneLo && drSource[5]==lgWork.SceneHi &&
        drSource[6]==lgWork.GeometryLo && drSource[7]==lgWork.GeometryHi &&
        drSource[8]==lgWork.TextureLo && drSource[9]==lgWork.TextureHi && drSource[13]==0u &&
        lgWork.HighWater<=uint(lgTable.length())/LG_ROW;
}

void main() {
    uint slot=lgGroup()*gl_WorkGroupSize.x+gl_LocalInvocationID.x;
    if (slot==0u) {
        lgGrid[0]=1u;
        lgGrid[1]=lgWork.View;
        lgGrid[2]=lgWork.Width;
        lgGrid[3]=lgWork.Height;
        for (uint i=4u;i<10u;++i) lgGrid[i]=drSource[i];
        lgGrid[10]=lgWork.RevisionLo;
        lgGrid[11]=lgWork.RevisionHi;
        lgGrid[12]=lgWork.HighWater;
        lgGrid[13]=lgWork.Live;
        lgGrid[14]=lgWork.TileCapacity;
    }
    if (!lgInputs()) { if (slot==0u) lgFault(1u); return; }
    if (slot>=lgWork.HighWater) return;
    uint row=slot*LG_ROW;
    if (lgTable[row]==0u) return;
    uint type=lgTable[row+1u];
    if (!lgSlotValid(row,slot,type)) {
        lgFault(2u);
        return;
    }
    uint list=type==0u?LG_DIRECTIONAL:(type==4u?LG_SKY:LG_LOCAL);
    if (list==LG_LOCAL && !lgIntersectsView(row)) {
        atomicAdd(lgGrid[19],1u);
        return;
    }
    uint index=atomicAdd(lgGrid[16u+list],1u);
    uint a=lgEntry(list,index);
    uint hash=2166136261u;
    for (uint i=0u;i<32u;++i) hash=lgHash(hash,lgTable[row+i]);
    lgGrid[a]=slot;
    lgGrid[a+1u]=lgTable[row+6u];
    lgGrid[a+2u]=lgTable[row+7u];
    lgGrid[a+3u]=hash;
}
