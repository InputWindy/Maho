
layout(set = 0, binding = 4) uniform sampler2D uHdrColor;   // the LINEAR R16G16B16A16_SFloat scene

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 oColor;

void main()
{
    const vec2 Uv = clamp(vUV, vec2(0.0), vec2(1.0));
    vec3 Color = max(texture(uHdrColor, Uv).rgb * max(uHdr.CameraUp.w, 0.0), vec3(0.0));

    const vec3 Mapped = PostProcessToneMap(Color, int(uHdr.Params.x + 0.5), uHdr.Params.y);
    vec3 Srgb = PostProcessLinearToSrgb(clamp(Mapped, vec3(0.0), vec3(1.0)));
    // One LSB of IGN dither in the ENCODED domain, where the 8-bit quantisation happens.
    const vec2 Pixel = Uv * uHdr.Viewport.xy;
    Srgb += vec3(PostProcessIgn(Pixel, 0.0) - 0.5) * (uHdr.Params.z / 255.0);
    oColor = vec4(clamp(Srgb, vec3(0.0), vec3(1.0)), 1.0);
}
