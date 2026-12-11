#version 450

// The camera block (`set = 0, binding = 0`) is GENERATED: `Private/Shaders/Blocks/ThinNormal.block`
// is its only source of truth, and the marker below sits at the EXACT position its hand-written
// `layout(set = 0, binding = 0) uniform ThinNormalBlock { ... } uThin;` declaration used to occupy.
// `SpliceBlockMarkers` (`MeshFeatureModule.cpp`) replaces it when the module assembles the stage.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler2D uSceneDepth;

layout(location = 0) out vec4 OutNormalRoughness;

// Reverse-Z device depth -> LINEAR view depth along the camera's forward axis (the exact inverse of the
// projection `IRenderKitService` sized the depth target with). `DeviceZ <= 0` is the CLEARED value, i.e.
// "no surface here", and must decode to 0 rather than to the far plane.
float ThinLinearDepth(float DeviceZ)
{
    if (!(DeviceZ > 0.0))
    {
        return 0.0;
    }
    const float Near  = max(uThin.CameraRight.w, 1.0e-4);
    const float Far   = max(uThin.CameraUp.w, Near + 1.0);
    const float Denom = Far - Near;
    const float Scale = DeviceZ + Near / Denom;
    return (Scale > 1.0e-9) ? ((Far * Near) / (Denom * Scale)) : 0.0;
}

/// @brief The world position of the sample at `Pixel`, given its linear view depth.
vec3 ThinPixelWorld(ivec2 Pixel, float LinearDepth)
{
    const vec2 Extent = max(uThin.Viewport.xy, vec2(1.0));
    const float Tan   = max(uThin.CameraPosition.w, 1.0e-6);
    const float Asp   = max(uThin.CameraForward.w, 1.0e-6);
    const float NdcX  = 2.0 * (float(Pixel.x) + 0.5) / Extent.x - 1.0;
    const float NdcY  = 2.0 * (float(Pixel.y) + 0.5) / Extent.y - 1.0;
    const vec3  Dir   = uThin.CameraForward.xyz
                      + uThin.CameraRight.xyz * (NdcX * Asp * Tan)
                      + uThin.CameraUp.xyz * (-NdcY * Tan);
    const float Cos   = max(dot(normalize(Dir), uThin.CameraForward.xyz), 1.0e-6);
    return uThin.CameraPosition.xyz + normalize(Dir) * (LinearDepth / Cos);
}

void main()
{
    const ivec2 Pixel = ivec2(gl_FragCoord.xy);
    const float DeviceZ = texelFetch(uSceneDepth, Pixel, 0).r;
    const float Center  = ThinLinearDepth(DeviceZ);
    if (!(Center > 0.0))
    {
        // SKY: no surface, so no normal. The tracer replaces this pixel with sky radiance itself.
        OutNormalRoughness = vec4(0.0, 1.0, 0.0, uThin.Viewport.w);
        return;
    }

    const vec3 P = ThinPixelWorld(Pixel, Center);

    // One-sided differences, each kept only when the neighbour is a REAL surface at a compatible depth: a
    // neighbour 20% further away is the wall behind a silhouette, and mixing it in is what produces a
    // normal that points into the gap instead of along the surface.
    const float Tolerance = max(0.05, Center * 0.02);
    const ivec2 Offsets[4] = ivec2[4](ivec2(-1, 0), ivec2(1, 0), ivec2(0, -1), ivec2(0, 1));
    vec3  NeighbourWorld[4];
    float NeighbourValid[4];
    for (int Index = 0; Index < 4; ++Index)
    {
        const float NeighbourDepth = ThinLinearDepth(
            texelFetch(uSceneDepth, Pixel + Offsets[Index], 0).r);
        const bool bValid = (NeighbourDepth > 0.0) && (abs(NeighbourDepth - Center) <= Tolerance);
        NeighbourWorld[Index] = bValid ? ThinPixelWorld(Pixel + Offsets[Index], NeighbourDepth) : P;
        NeighbourValid[Index] = bValid ? 1.0 : 0.0;
    }

    vec3 TangentX = vec3(0.0);
    if (NeighbourValid[0] > 0.5 && NeighbourValid[1] > 0.5)
    {
        TangentX = NeighbourWorld[1] - NeighbourWorld[0];
    }
    else if (NeighbourValid[1] > 0.5)
    {
        TangentX = NeighbourWorld[1] - P;
    }
    else if (NeighbourValid[0] > 0.5)
    {
        TangentX = P - NeighbourWorld[0];
    }

    vec3 TangentY = vec3(0.0);
    if (NeighbourValid[2] > 0.5 && NeighbourValid[3] > 0.5)
    {
        TangentY = NeighbourWorld[3] - NeighbourWorld[2];
    }
    else if (NeighbourValid[3] > 0.5)
    {
        TangentY = NeighbourWorld[3] - P;
    }
    else if (NeighbourValid[2] > 0.5)
    {
        TangentY = P - NeighbourWorld[2];
    }

    vec3 Normal = vec3(0.0, 1.0, 0.0);
    if (dot(TangentX, TangentX) > 1.0e-12 && dot(TangentY, TangentY) > 1.0e-12)
    {
        const vec3 Crossed = cross(TangentX, TangentY);
        if (dot(Crossed, Crossed) > 1.0e-18)
        {
            Normal = normalize(Crossed);
        }
    }
    // ORIENT TOWARD THE EYE: the screen-space sign of `cross(dx, dy)` depends on Vulkan's y-down NDC, and a
    // normal that flipped with it would shade every floor as a ceiling. Facing the camera is the same rule
    // the forward path uses (a two-sided surface flips its normal on a back face).
    if (dot(Normal, uThin.CameraPosition.xyz - P) < 0.0)
    {
        Normal = -Normal;
    }

    OutNormalRoughness = vec4(Normal, uThin.Viewport.z);
}
