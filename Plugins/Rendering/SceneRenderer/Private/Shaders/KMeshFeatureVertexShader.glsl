#version 450

layout(location = 0) in vec3 InPosition;
layout(location = 1) in vec3 InNormal;
layout(location = 2) in vec2 InUV;
layout(location = 3) in vec4 InTangent;

// The scene block (`set = 0, binding = 0`) and the per-draw PUSH range are GENERATED: the `.block`
// files `Private/Shaders/Blocks/MeshSceneUniform.block` and `.../MeshObjectPush.block` are their only
// source of truth, and each marker below sits at the EXACT position its hand-written
// `layout(...) uniform ... { ... } uScene;` / `... uObject;` declaration used to occupy.
// `SpliceBlockMarkers` (`MeshFeatureModule.cpp`) replaces them IN THIS ORDER (scene, push) when the
// module assembles the stage, and `CountBlockMarkers` pins the count at BUILD time.
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@

layout(location = 0) out vec3 vWorldPosition;
layout(location = 1) out vec3 vWorldNormal;
layout(location = 2) out vec4 vBaseColor;
layout(location = 3) out vec2 vUV;
layout(location = 4) out vec3 vWorldTangent;

void main()
{
    const mat3 NormalMatrix = mat3(uObject.Model);
    const vec4 WorldPosition = uObject.Model * vec4(InPosition, 1.0);
    vWorldPosition = WorldPosition.xyz;
    vWorldNormal   = normalize(NormalMatrix * InNormal);
    // xyz = tangent, w = bitangent handedness: the fragment stage rebuilds the tangent frame from
    // these two vectors, which is the whole reason the stream exists.
    vWorldTangent  = NormalMatrix * InTangent.xyz * InTangent.w;
    vBaseColor     = uObject.BaseColor;
    vUV            = InUV;
    gl_Position    = uScene.ViewProj * WorldPosition;
}
