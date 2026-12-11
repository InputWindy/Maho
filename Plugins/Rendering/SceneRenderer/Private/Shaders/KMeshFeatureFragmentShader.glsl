#version 450

layout(location = 0) in vec3 vWorldPosition;
layout(location = 1) in vec3 vWorldNormal;
layout(location = 2) in vec4 vBaseColor;
layout(location = 3) in vec2 vUV;
layout(location = 4) in vec3 vWorldTangent;

// The scene block (`set = 0, binding = 0`) is GENERATED: `Private/Shaders/Blocks/
// MeshSceneUniform.block` is its only source of truth, and the marker below sits at the EXACT
// position its hand-written `layout(set = 0, binding = 0) uniform SceneUniformBlock { ... } uScene;`
// declaration used to occupy. It is the SAME `.block` the vertex stage splices -- one 96 B upload
// read by two stages cannot drift into two layouts.
// `SpliceBlockMarkers` (`MeshFeatureModule.cpp`) replaces it when the module assembles the stage.
//@MAHO_UBO_BLOCK@

layout(set = 0, binding = 4) uniform sampler2D uAlbedoMap;

layout(location = 0) out vec4 OutColor;

void main()
{
    const vec4  Albedo   = texture(uAlbedoMap, vUV);
    // Re-orthogonalize the shading normal against the interpolated tangent: for a mesh whose normal
    // and tangent are already perpendicular (every generated / Assimp-baked frame) this is the normal
    // itself, and a skewed tangent frame can no longer tilt the lighting.
    const vec3  Tangent  = normalize(vWorldTangent);
    const vec3  RawNormal = normalize(vWorldNormal);
    const vec3  OrthoDelta = RawNormal - Tangent * dot(RawNormal, Tangent);
    const vec3  Normal   = (length(OrthoDelta) > 1.0e-4) ? normalize(OrthoDelta) : RawNormal;
    const vec3  ToLight  = normalize(uScene.LightDirectionAndAmbient.xyz);
    const float Ambient  = uScene.LightDirectionAndAmbient.w;
    const vec3  Base     = vBaseColor.rgb * Albedo.rgb;

    const float LambertDiffuse = max(dot(Normal, ToLight), 0.0);
    // Hemisphere ambient: bright from above, darker from below, so silhouettes stay readable.
    const float Hemisphere = 0.5 + 0.5 * Normal.y;
    vec3 Color = Base * Ambient * (0.35 + 0.65 * Hemisphere) + Base * LambertDiffuse;

    const vec3  ToCamera    = normalize(uScene.CameraPos.xyz - vWorldPosition);
    const vec3  HalfVector  = normalize(ToLight + ToCamera);
    const float SpecularDot = pow(max(dot(Normal, HalfVector), 0.0), 48.0);
    Color += vec3(SpecularDot * 0.22);

    OutColor = vec4(clamp(Color, vec3(0.0), vec3(1.0)), vBaseColor.a * Albedo.a);
}
