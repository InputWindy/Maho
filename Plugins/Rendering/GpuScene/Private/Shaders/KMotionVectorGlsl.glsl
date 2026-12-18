#version 450
// Per-pixel screen velocity of one view (UE 5.6 VelocityCommon.ush:9-21,
// VelocityShader.usf:73-97, SceneData.ush:1225-1251). The scene table already
// tracks each instance's previous 3x4 transform; the visibility buffer already
// names the winning task of every pixel. One pass therefore reproduces the exact
// world-space motion of covered pixels and the exact camera motion of the far
// plane, in the contract the temporal resolve consumes: UNJITTERED UV units,
// `PrevUv - UnjitteredUv`, Vulkan Y-down.
//@MAHO_UBO_BLOCK@

layout(local_size_x=64) in;
// The storage-image group begins at binding 20 (KStorageImageBindingBase).
layout(binding=20,rg16f) uniform image2D mvVelocityOut;

void main()
{
    ivec2 Size = imageSize(mvVelocityOut);
    uint width = uint(mvParams.ExtentAndJitter.x);
    uint height = uint(mvParams.ExtentAndJitter.y);
    uint pixel = gl_GlobalInvocationID.x;
    if (width == 0u || height == 0u || uint(Size.x) != width || uint(Size.y) != height) {
        return;
    }
    if (pixel >= width * height) {
        return;
    }
    ivec2 coord = ivec2(pixel % width, pixel / width);
    vec2 SizeF = vec2(width, height);
    // The output grid pixel centre and its UNJITTERED sample position. The jitter
    // is subtracted exactly once, here (UE 5.6 VelocityCommon.ush:11-15).
    vec2 Uv = (vec2(coord) + 0.5) / SizeF;
    vec2 Jitter = mvParams.ExtentAndJitter.zw / SizeF;
    vec2 Unjittered = Uv - Jitter;

    // A camera cut frame has no valid previous view: publish zero, never a
    // reprojection against a projection that belongs to another shot.
    if (mvParams.Meta.z != 0u) {
        imageStore(mvVelocityOut, coord, vec4(0.0));
        return;
    }

    uvec2 now = uvec2(mvParams.Meta.x, mvParams.Meta.y);
    uint word = DR_HEADER + 2u * pixel;
    uvec2 words = uvec2(drSource[word], drSource[word + 1u]);
    float depth = uintBitsToFloat(words.y);
    vec2 VelocityUv = vec2(0.0);

    if (words.x != 0u && depth > 0.0) {
        // Reconstruct the CURRENT world position of this pixel's sample from the
        // unjittered NDC point, then move it to where the winning instance was
        // in the previous frame.
        vec4 CurrHom = mvParams.CurrInvViewProj * vec4(Unjittered * 2.0 - 1.0, depth, 1.0);
        float CurrW = (abs(CurrHom.w) < 1.0e-8) ? 1.0 : CurrHom.w;
        vec3 CurrWorld = CurrHom.xyz / CurrW;

        DrVisibility hit = drDecode(words);
        uvec2 triangle = uvec2(0u);
        if (drResolve(hit, triangle)) {
            VfTask task = vfTask(triangle.x);
            GsInstance inst;
            if (gsResolve(task.slot, task.generation, inst)) {
                vec3 PrevWorld = CurrWorld;
                // `updated == now` with history is exactly the case where the
                // previous column of this row was uploaded (moving instance); for
                // every other row `gsPreviousRow` would return the current one.
                bool bHasInstanceHistory = (inst.updated == now) && gsHistory(inst, now);
                if (bHasInstanceHistory) {
                    // The scene row is a 3x4 ROW-major affine transform:
                    //   world = R * local + t,  with R's rows r0.xyz, r1.xyz, r2.xyz.
                    // GLSL's `mat3(a, b, c)` fills its COLUMNS with a, b, c, so
                    // `mat3(r0.xyz, r1.xyz, r2.xyz)` is R^T. Transposing it yields
                    // the R that satisfies `A * local + t == world`; using the raw
                    // constructor would silently rotate every moving object the
                    // opposite way.
                    vec4 r0 = gsRow(inst, 0u);
                    vec4 r1 = gsRow(inst, 1u);
                    vec4 r2 = gsRow(inst, 2u);
                    vec3 Translation = vec3(r0.w, r1.w, r2.w);
                    mat3 A = transpose(mat3(r0.xyz, r1.xyz, r2.xyz));
                    float Det = determinant(A);
                    if (abs(Det) > 1.0e-12) {
                        vec3 Local = inverse(A) * (CurrWorld - Translation);
                        vec4 p0 = gsPreviousRow(inst, now, 0u);
                        vec4 p1 = gsPreviousRow(inst, now, 1u);
                        vec4 p2 = gsPreviousRow(inst, now, 2u);
                        PrevWorld = vec3(dot(p0, vec4(Local, 1.0)),
                                         dot(p1, vec4(Local, 1.0)),
                                         dot(p2, vec4(Local, 1.0)));
                    }
                }
                vec4 PrevClip = mvParams.PrevViewProj * vec4(PrevWorld, 1.0);
                if (abs(PrevClip.w) > 1.0e-8) {
                    vec2 PrevUv = (PrevClip.xy / PrevClip.w) * 0.5 + 0.5;
                    VelocityUv = PrevUv - Unjittered;
                }
            }
        }
    } else {
        // Background / far plane: reproject the homogeneous far point through the
        // previous view-projection. A static translation of the camera has no
        // effect on an infinite point, so only rotation moves the sky -- while a
        // static camera collapses this to exactly zero.
        vec4 FarPoint = mvParams.CurrInvViewProj * vec4(Unjittered * 2.0 - 1.0, 0.0, 1.0);
        vec4 PrevClip = mvParams.PrevViewProj * FarPoint;
        vec2 PrevUv = Unjittered;
        if (abs(PrevClip.w) > 1.0e-8) {
            PrevUv = (PrevClip.xy / PrevClip.w) * 0.5 + 0.5;
        }
        VelocityUv = PrevUv - Unjittered;
    }

    if (any(isnan(VelocityUv)) || any(isinf(VelocityUv))) {
        VelocityUv = vec2(0.0);
    }
    imageStore(mvVelocityOut, coord, vec4(VelocityUv, 0.0, 0.0));
}
