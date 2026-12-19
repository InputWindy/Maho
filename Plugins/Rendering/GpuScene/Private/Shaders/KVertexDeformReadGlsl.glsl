#version 450
//@MAHO_UBO_BLOCK@
// Shared O(1) accessor for the double-buffered deformed vertex store. Data is
// a header, a slot map (scene slot -> one-based instance entry), an instance
// table and the packed vertex records produced by GpuScene.VertexDeform.SkinWpo.
// Reading a non-deformed instance costs one SSBO word.

bool vdLookup(uint slot,out uint baseVertex,out uint vertexCount,out float boundsPad) {
    baseVertex=0u;
    vertexCount=0u;
    boundsPad=0.0;
    const uint words=uint(vdData.length());
    if (words<16u || vdData[0]!=1u || slot>=vdData[1]) return false;
    const uint mapOffset=vdData[4];
    const uint tableOffset=vdData[5];
    if (mapOffset>words || words-mapOffset<1u || slot>=words-mapOffset) return false;
    const uint entryPlus1=vdData[mapOffset+slot];
    if (entryPlus1==0u || tableOffset>words) return false;
    const uint entryIndex=entryPlus1-1u;
    if (entryIndex>(words-tableOffset)/16u) return false;
    const uint entry=tableOffset+entryIndex*16u;
    if (entry>words || words-entry<6u) return false;
    baseVertex=vdData[entry+2u];
    vertexCount=vdData[entry+3u];
    boundsPad=uintBitsToFloat(vdData[entry+4u]);
    return true;
}

// Fetch an already-deformed vertex by its original mesh vertex index. The
// caller maps the cluster-local vertex through geoVertex's column 2.
bool vdFetchDeformed(uint slot,uint originalVertex,out vec3 currPos,out vec3 prevPos,
                     out vec3 normal,out vec4 tangent) {
    currPos=vec3(0.0);
    prevPos=vec3(0.0);
    normal=vec3(0.0,1.0,0.0);
    tangent=vec4(1.0,0.0,0.0,1.0);
    uint base,count;
    float pad;
    if (!vdLookup(slot,base,count,pad) || originalVertex>=count) return false;
    const uint words=uint(vdData.length());
    const uint vertexOffset=vdData[6];
    if (vertexOffset>words || base>words || originalVertex>words) return false;
    const uint originalIndex=base+originalVertex;
    if (originalIndex>(words-vertexOffset)/16u) return false;
    const uint offset=vertexOffset+originalIndex*16u;
    if (offset>words || words-offset<16u) return false;
    const uint flags=vdData[offset+3u];
    if ((flags&1u)==0u) return false;
    currPos=uintBitsToFloat(uvec3(vdData[offset],vdData[offset+1u],vdData[offset+2u]));
    prevPos=uintBitsToFloat(uvec3(vdData[offset+4u],vdData[offset+5u],vdData[offset+6u]));
    if ((flags&2u)!=0u)
        normal=uintBitsToFloat(uvec3(vdData[offset+8u],vdData[offset+9u],vdData[offset+10u]));
    if ((flags&4u)!=0u)
        tangent=uintBitsToFloat(uvec4(vdData[offset+12u],vdData[offset+13u],vdData[offset+14u],vdData[offset+15u]));
    return true;
}

// Current local position of a cluster-local vertex, or the caller's rest
// geometry when the slot is not deformed. The GPAG column 2 record is the
// original mesh vertex index (KGeometryFetchGlsl geoVertex).
bool vdFetchDeformedLocal(GeometryCluster mesh,uint slot,uint vertex,out vec3 currPos) {
    currPos=vec3(0.0);
    uint original;
    if (!geoWord(mesh,2u,vertex,original)) return false;
    vec3 prev;
    vec3 normal;
    vec4 tangent;
    return vdFetchDeformed(slot,original,currPos,prev,normal,tangent);
}

bool vdFetchDeformedLocalFull(GeometryCluster mesh,uint slot,uint vertex,
                              out vec3 currPos,out vec3 prevPos,out vec3 normal,out vec4 tangent) {
    currPos=vec3(0.0);
    prevPos=vec3(0.0);
    normal=vec3(0.0,1.0,0.0);
    tangent=vec4(1.0,0.0,0.0,1.0);
    uint original;
    if (!geoWord(mesh,2u,vertex,original)) return false;
    return vdFetchDeformed(slot,original,currPos,prevPos,normal,tangent);
}
