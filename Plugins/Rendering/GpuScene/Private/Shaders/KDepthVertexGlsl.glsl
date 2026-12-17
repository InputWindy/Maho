#version 450
// UE 5.6 NaniteRasterizer.usf:1926-1940,2575-2623. Each invocation
// preserves the actual clip position of its own corner. All three emit
// the same original-face data for depth, independent of provoking order.
layout(location=0) flat out uvec2 drTriangle;
layout(location=1) flat out uvec3 drBinding;
layout(location=2) flat out ivec2 drPoints[3];
layout(location=5) flat out vec3 drDepths;
layout(location=6) flat out uint drDomain;

void main() {
    uint index=uint(gl_InstanceIndex);
    if (vfWork.Count!=0u) {
        // Binned draw: exactly three corners per original face.
        drTriangle=drTriangleKey(drTarget[drFaceAddress(false,index)]);
    } else {
        if (vfWork.Phase==DR_MAIN || vfWork.Phase==DR_POST)
            index=drTarget[drList(vfWork.Phase==DR_MAIN?0u:2u)+index];
        drTriangle=uvec2(index,uint(gl_VertexIndex)/3u);
    }
    drBinding=uvec3(0u);
    drDomain=0u;
    drPoints=ivec2[3](ivec2(0),ivec2(0),ivec2(0));
    drDepths=vec3(0.0);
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
    // DepthPasses::Draw supplies the device subpixel precision in the
    // classifier's HistoryLo slot, or zero outside the fixed-point domain.
    if (vfWork.HistoryLo==DR_GRID_BITS) {
        DrScreen screen;
        uint reason;
        if (!drRoute(c,face,screen,reason)) { drFault(16u,drTriangle,corner); return; }
        gl_Position=screen.clip[corner];
        drPoints=screen.point;
        drDepths=drCornerZ(screen);
        drDomain=screen.trusted;
        if (reason==0u || reason==DR_POLICY) drDomain|=DR_PLANE;
    } else {
        uint original=vfOrder(c.scene,false)[corner];
        vec4 clip;
        if (!drClip(c,face.words[2u+original],clip)) { drFault(16u,drTriangle,corner); return; }
        gl_Position=clip;
    }
}
