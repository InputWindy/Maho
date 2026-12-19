#version 450
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
// Compute pass GpuScene.VertexDeform.SkinWpo. One workgroup owns one active
// instance and each lane owns a strided set of its source vertices. Output:
// header, O(1) slot map, instance table and packed 64-byte vertex records
// (UE GPUSkinCache layout: current + previous local position, current normal
// and tangent). GpuSkinCacheComputeShader.usf:177-262,344-365.

layout(local_size_x=64) in;

const uint VD_VERSION=1u;
const uint VD_HEADER=16u;
const uint VD_INSTANCE_OUT=16u;
const uint VD_VERTEX_OUT=16u;
const uint VD_INSTANCE_IN=48u;
const uint VD_SOURCE_IN=24u;
const uint VD_BONE_IN=12u;

shared uint VdCounts[5];

bool vdReadBone(uint base,uint index,out vec4 r0,out vec4 r1,out vec4 r2) {
    const uint words=uint(vdBones.length());
    const uint b=(base+index)*VD_BONE_IN;
    if (b>words || words-b<VD_BONE_IN) return false;
    r0=uintBitsToFloat(uvec4(vdBones[b],vdBones[b+1u],vdBones[b+2u],vdBones[b+3u]));
    r1=uintBitsToFloat(uvec4(vdBones[b+4u],vdBones[b+5u],vdBones[b+6u],vdBones[b+7u]));
    r2=uintBitsToFloat(uvec4(vdBones[b+8u],vdBones[b+9u],vdBones[b+10u],vdBones[b+11u]));
    return true;
}

// UE GpuSkinCommon.ush:224-241 blends the complete 3x4 matrix including its
// translation row. We normalize the influence weights and fall back to the
// identity for a zero sum so a degenerate asset cannot collapse to the origin.
void vdBlendBones(uint base,uint boneCount,uvec4 indices,vec4 weights,
                  out vec4 r0,out vec4 r1,out vec4 r2,out bool fallback) {
    r0=vec4(1.0,0.0,0.0,0.0);
    r1=vec4(0.0,1.0,0.0,0.0);
    r2=vec4(0.0,0.0,1.0,0.0);
    fallback=false;
    float sum=weights.x+weights.y+weights.z+weights.w;
    if (!(sum>1.0e-8) || boneCount==0u) {
        fallback=true;
        return;
    }
    vec4 w=weights/sum;
    r0=vec4(0.0);
    r1=vec4(0.0);
    r2=vec4(0.0);
    for (uint k=0u;k<4u;++k) {
        float wk=w[k];
        if (!(wk>0.0)) continue;
        uint index=indices[k];
        if (index>=boneCount) index=0u;
        vec4 a,b,c;
        if (!vdReadBone(base,index,a,b,c)) {
            fallback=true;
            continue;
        }
        r0+=a*wk;
        r1+=b*wk;
        r2+=c*wk;
    }
    if (r0==vec4(0.0) && r1==vec4(0.0) && r2==vec4(0.0)) {
        r0=vec4(1.0,0.0,0.0,0.0);
        r1=vec4(0.0,1.0,0.0,0.0);
        r2=vec4(0.0,0.0,1.0,0.0);
        fallback=true;
    }
}

void main() {
    const uint group=gl_WorkGroupID.x;
    const uint lane=gl_LocalInvocationID.x;
    const uint vertexOutput=VD_HEADER+vdWork.SlotCapacity+vdWork.ActiveInstances*VD_INSTANCE_OUT;
    if (group==0u && lane==0u) {
        vdOutput[0]=VD_VERSION;
        vdOutput[1]=vdWork.SlotCapacity;
        vdOutput[2]=vdWork.ActiveInstances;
        vdOutput[3]=vdWork.TotalVertices;
        vdOutput[4]=VD_HEADER;
        vdOutput[5]=VD_HEADER+vdWork.SlotCapacity;
        vdOutput[6]=vertexOutput;
    }
    if (group>=vdWork.ActiveInstances) return;
    if (lane<5u) VdCounts[lane]=0u;
    barrier();
    const uint ib=group*VD_INSTANCE_IN;
    const uint inputWords=uint(vdInstances.length());
    if (ib>inputWords || inputWords-ib<VD_INSTANCE_IN) return;

    const uint sceneSlot=vdInstances[ib];
    const uint deformType=vdInstances[ib+1u];
    const uint vertexOffset=vdInstances[ib+2u];
    const uint vertexCount=vdInstances[ib+3u];
    const uint outOffset=vdInstances[ib+4u];
    const uint currBoneOffset=vdInstances[ib+5u];
    const uint prevBoneOffset=vdInstances[ib+6u];
    const uint boneCount=vdInstances[ib+7u];
    const uint flags=vdInstances[ib+8u];
    const vec3 origin=uintBitsToFloat(uvec3(vdInstances[ib+9u],vdInstances[ib+10u],vdInstances[ib+11u]));
    const uint boundsPadBits=vdInstances[ib+12u];
    const vec3 currDir=uintBitsToFloat(uvec3(vdInstances[ib+13u],vdInstances[ib+14u],vdInstances[ib+15u]));
    const float currStrength=uintBitsToFloat(vdInstances[ib+16u]);
    const float currTime=uintBitsToFloat(vdInstances[ib+17u]);
    const float currGust=uintBitsToFloat(vdInstances[ib+18u]);
    const float currFrequency=uintBitsToFloat(vdInstances[ib+19u]);
    const float currTurbulence=uintBitsToFloat(vdInstances[ib+20u]);
    const float currHeight=uintBitsToFloat(vdInstances[ib+21u]);
    const float currBend=uintBitsToFloat(vdInstances[ib+22u]);
    const float currExtent=uintBitsToFloat(vdInstances[ib+23u]);
    const float currPerturb=uintBitsToFloat(vdInstances[ib+24u]);
    const vec3 prevDir=uintBitsToFloat(uvec3(vdInstances[ib+25u],vdInstances[ib+26u],vdInstances[ib+27u]));
    const float prevStrength=uintBitsToFloat(vdInstances[ib+28u]);
    const float prevTime=uintBitsToFloat(vdInstances[ib+29u]);
    const float prevGust=uintBitsToFloat(vdInstances[ib+30u]);
    const float prevFrequency=uintBitsToFloat(vdInstances[ib+31u]);
    const float prevTurbulence=uintBitsToFloat(vdInstances[ib+32u]);
    const float prevHeight=uintBitsToFloat(vdInstances[ib+33u]);
    const float prevBend=uintBitsToFloat(vdInstances[ib+34u]);
    const float prevExtent=uintBitsToFloat(vdInstances[ib+35u]);
    const float prevPerturb=uintBitsToFloat(vdInstances[ib+36u]);
    const bool hasSkin=(deformType==1u) || (deformType==3u);
    const bool hasWind=(deformType==2u) || (deformType==3u);
    const bool resetHistory=(flags&2u)!=0u;

    if (lane==0u) {
        // Slot map entries are one-based; zero means "not deformed".
        vdOutput[VD_HEADER+sceneSlot]=group+1u;
        const uint table=VD_HEADER+vdWork.SlotCapacity+group*VD_INSTANCE_OUT;
        vdOutput[table]=sceneSlot;
        vdOutput[table+1u]=deformType;
        vdOutput[table+2u]=outOffset;
        vdOutput[table+3u]=vertexCount;
        vdOutput[table+4u]=boundsPadBits;
        vdOutput[table+5u]=1u;
        for (uint k=6u;k<VD_INSTANCE_OUT;++k) vdOutput[table+k]=0u;
    }

    for (uint v=lane;v<vertexCount;v+=gl_WorkGroupSize.x) {
        const uint sb=(vertexOffset+v)*VD_SOURCE_IN;
        const uint sourceWords=uint(vdSource.length());
        if (sb>sourceWords || sourceWords-sb<VD_SOURCE_IN) {
            atomicAdd(VdCounts[0],1u);
            atomicOr(vdOutput[7],1u);
            continue;
        }
        atomicAdd(VdCounts[0],1u);
        const vec3 restPos=uintBitsToFloat(uvec3(vdSource[sb],vdSource[sb+1u],vdSource[sb+2u]));
        const vec3 restNormal=uintBitsToFloat(uvec3(vdSource[sb+3u],vdSource[sb+4u],vdSource[sb+5u]));
        const vec4 restTangent=uintBitsToFloat(uvec4(vdSource[sb+6u],vdSource[sb+7u],vdSource[sb+8u],vdSource[sb+9u]));
        const uvec4 boneIndices=uvec4(vdSource[sb+10u],vdSource[sb+11u],vdSource[sb+12u],vdSource[sb+13u]);
        const vec4 boneWeights=uintBitsToFloat(uvec4(vdSource[sb+14u],vdSource[sb+15u],vdSource[sb+16u],vdSource[sb+17u]));
        const float windWeight=uintBitsToFloat(vdSource[sb+18u]);
        const float windPhase=uintBitsToFloat(vdSource[sb+19u]);
        const vec3 windAnchor=uintBitsToFloat(uvec3(vdSource[sb+20u],vdSource[sb+21u],vdSource[sb+22u]));

        vec4 c0=vec4(1.0,0.0,0.0,0.0),c1=vec4(0.0,1.0,0.0,0.0),c2=vec4(0.0,0.0,1.0,0.0);
        bool fallback=false;
        if (hasSkin) vdBlendBones(currBoneOffset,boneCount,boneIndices,boneWeights,c0,c1,c2,fallback);
        if (fallback) atomicAdd(VdCounts[3],1u);
        vec3 currPos=vdApplySkin(c0,c1,c2,restPos);
        vec3 skinNormal=vdSafeNormalize(vdRotateSkin(c0,c1,c2,restNormal),vec3(0.0,1.0,0.0));
        vec4 skinTangent=vec4(vdSafeNormalize(vdRotateSkin(c0,c1,c2,restTangent.xyz),vec3(1.0,0.0,0.0)),restTangent.w);
        if (hasSkin) atomicAdd(VdCounts[1],1u);

        vec3 windOffset=vec3(0.0);
        if (hasWind) {
            bool windClamped=false;
            windOffset=vdWindOffset(restPos,windWeight,windPhase,windAnchor,origin,
                currDir,currStrength,currTime,currGust,currFrequency,currTurbulence,
                currHeight,currBend,currExtent,windClamped);
            atomicAdd(VdCounts[2],1u);
            if (windClamped) atomicAdd(VdCounts[4],1u);
        }
        currPos+=windOffset;
        vec3 finalNormal=skinNormal;
        vec4 finalTangent=skinTangent;
        // Gram-Schmidt is always applied to the blended basis: a non-uniform
        // scale or a multi-bone blend can leave the independently transformed
        // tangent non-orthogonal to the normal even without any wind.
        if (hasSkin || hasWind) {
            vdBasis(skinNormal,skinTangent,windOffset,windWeight,restPos,windAnchor,
                currHeight,currBend,currPerturb,finalNormal,finalTangent);
        }

        // The previous pose is re-evaluated from the previous bone matrices
        // and wind parameters. First frame, pause and a pose revision skip all
        // fall back to the current position (UE GPUSkinVertexFactory.h:257-318).
        vec3 prevPos=currPos;
        if (!resetHistory) {
            vec4 p0=vec4(1.0,0.0,0.0,0.0),p1=vec4(0.0,1.0,0.0,0.0),p2=vec4(0.0,0.0,1.0,0.0);
            bool prevFallback=false;
            if (hasSkin) vdBlendBones(prevBoneOffset,boneCount,boneIndices,boneWeights,p0,p1,p2,prevFallback);
            prevPos=vdApplySkin(p0,p1,p2,restPos);
            if (hasWind) {
                bool prevClamped=false;
                prevPos+=vdWindOffset(restPos,windWeight,windPhase,windAnchor,origin,
                    prevDir,prevStrength,prevTime,prevGust,prevFrequency,prevTurbulence,
                    prevHeight,prevBend,prevExtent,prevClamped);
                if (prevClamped) atomicAdd(VdCounts[4],1u);
            }
            if (any(isnan(prevPos)) || any(isinf(prevPos))) prevPos=currPos;
        }

        uint valid=1u;
        if (any(isnan(currPos)) || any(isinf(currPos))) {
            currPos=restPos;
            prevPos=restPos;
            valid=0u;
        }
        if (any(isnan(prevPos)) || any(isinf(prevPos))) prevPos=currPos;
        uint normalValid=1u;
        if (any(isnan(finalNormal)) || any(isinf(finalNormal)) || length(finalNormal)<1.0e-6) {
            finalNormal=vec3(0.0,1.0,0.0);
            normalValid=0u;
        } else {
            finalNormal=normalize(finalNormal);
        }
        uint tangentValid=1u;
        if (any(isnan(finalTangent)) || any(isinf(finalTangent)) || length(finalTangent.xyz)<1.0e-6) {
            finalTangent=vec4(1.0,0.0,0.0,restTangent.w);
            tangentValid=0u;
        } else {
            finalTangent=vec4(normalize(finalTangent.xyz),finalTangent.w);
        }

        // vertexOutput and outOffset are word/vertex units respectively:
        // the header stores the word offset of the first vertex record.
        const uint w=vertexOutput+(outOffset+v)*VD_VERTEX_OUT;
        vdOutput[w]=floatBitsToUint(currPos.x);
        vdOutput[w+1u]=floatBitsToUint(currPos.y);
        vdOutput[w+2u]=floatBitsToUint(currPos.z);
        vdOutput[w+3u]=valid|(normalValid<<1u)|(tangentValid<<2u);
        vdOutput[w+4u]=floatBitsToUint(prevPos.x);
        vdOutput[w+5u]=floatBitsToUint(prevPos.y);
        vdOutput[w+6u]=floatBitsToUint(prevPos.z);
        vdOutput[w+7u]=0u;
        vdOutput[w+8u]=floatBitsToUint(finalNormal.x);
        vdOutput[w+9u]=floatBitsToUint(finalNormal.y);
        vdOutput[w+10u]=floatBitsToUint(finalNormal.z);
        vdOutput[w+11u]=0u;
        vdOutput[w+12u]=floatBitsToUint(finalTangent.x);
        vdOutput[w+13u]=floatBitsToUint(finalTangent.y);
        vdOutput[w+14u]=floatBitsToUint(finalTangent.z);
        vdOutput[w+15u]=floatBitsToUint(finalTangent.w);
    }
    barrier();
    if (lane==0u) {
        for (uint k=0u;k<5u;++k) {
            if (VdCounts[k]!=0u) atomicAdd(vdOutput[8u+k],VdCounts[k]);
        }
    }
}
