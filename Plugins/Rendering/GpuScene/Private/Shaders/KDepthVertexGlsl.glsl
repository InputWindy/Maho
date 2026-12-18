#version 450
// UE 5.6 NaniteRasterizer.usf:1926-1940,2575-2623. Each invocation
// transforms only its own corner. Translucent faces leave the visibility
// raster before any fragment work; a clipped degenerate triangle produces
// no fragments. All three invocations emit the same original-face data.
layout(location=0) flat out uvec2 drTriangle;
layout(location=1) flat out uvec3 drBinding;

void main() {
    uint index=uint(gl_InstanceIndex);
    if (vfWork.Count!=0u) {
        // Binned draw: exactly three corners per original face.
        drTriangle=drTriangleKey(drTarget[drHwFaceAddress(index)]);
    } else {
        if (vfWork.Phase==DR_MAIN || vfWork.Phase==DR_POST)
            index=drTarget[drList(vfWork.Phase==DR_MAIN?0u:2u)+index];
        drTriangle=uvec2(index,uint(gl_VertexIndex)/3u);
    }
    drBinding=uvec3(0u);
    // The tail of a short task is a set of fully clipped triangles.
    gl_Position=vec4(0.0,0.0,-1.0,1.0);
    uint corner=uint(gl_VertexIndex)%3u;
    if (drTriangle.x>=vfQueue[1]) { drFault(10u,drTriangle,corner); return; }
    if (drTriangle.y>=vfQueue[VF_HEADER+drTriangle.x*VF_TASK+14u]) {
        if (vfWork.Count!=0u) drFault(27u,drTriangle,corner);
        return;
    }
    VfCluster c;
    VfFace face;
    uint error=drOpen(drTriangle,c,face);
    if (error!=0u) { drFault(error,drTriangle,corner); return; }
    drBinding=uvec3(face.binding.material,face.binding.bindingAddress,face.binding.materialAddress);
    // Translucent surfaces never enter the opaque/masked visibility raster.
    if (gsRaster(face.binding).blendModeType>VF_MASKED) return;
    uint original=vfOrder(c.scene,false)[corner];
    vec4 clip;
    if (!drClip(c,face.words[2u+original],clip)) { drFault(16u,drTriangle,corner); return; }
    gl_Position=clip;
}
