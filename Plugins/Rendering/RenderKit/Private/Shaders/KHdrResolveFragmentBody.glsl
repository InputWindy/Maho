
layout(set = 0, binding = 4) uniform sampler2D uHdrColor;   // the LINEAR R16G16B16A16_SFloat scene

layout(location = 0) in vec2 vUV;
layout(location = 0) out vec4 oColor;

void main()
{
    const vec2 Uv = clamp(vUV, vec2(0.0), vec2(1.0));
    const vec3 Scene = texture(uHdrColor, Uv).rgb;

    // ── THE TWO TRANSFER FUNCTIONS (see `ERenderKitResolveType` in `RenderKit/IRenderKit.h`) ─────────
    //
    // `uHdr.Params2.w` selects WHICH one this frame resolves through: `0` = the authored SCENE look
    // (exposure -> tone curve -> dither), `1` = the MEASUREMENT encode a shader debug view needs.
    //
    // A debug view writes a RAW LINEAR channel value into the HDR image (a shadow mask, an albedo, a
    // world normal), so it is read as a NUMBER. Resolving it through the scene's look is what made a bare
    // `1.0` come out as `0..3/255` behind a locked EV100 5.6 window: the instrument was measuring the
    // tone curve instead of the channel. `uHdr.CameraUp.w` -- the exposure multiplier -- is therefore NOT
    // read on the measurement path at all (the CPU side publishes exactly `1.0` into it anyway, through
    // `ResolveRenderKitExposureScale`), no tone curve runs, and no dither is added: one LSB of noise on a
    // value that is read back as a measurement is a wrong value.
    const bool bMeasurementResolve = uHdr.Params2.w > 0.5;
    vec3 DisplayLinear;
    if (bMeasurementResolve)
    {
        // MEASUREMENT: the channel value AS IT WAS WRITTEN, clamped into the display domain.
        DisplayLinear = clamp(Scene, vec3(0.0), vec3(1.0));
    }
    else
    {
        // SCENE: the authored look -- exposure, then the scene's tone curve, then the display clamp.
        const vec3 Exposed = max(Scene * max(uHdr.CameraUp.w, 0.0), vec3(0.0));
        DisplayLinear = clamp(PostProcessToneMap(Exposed, int(uHdr.Params.x + 0.5), uHdr.Params.y),
            vec3(0.0), vec3(1.0));
    }
    vec3 Srgb = PostProcessLinearToSrgb(DisplayLinear);
    if (!bMeasurementResolve)
    {
        // One LSB of IGN dither in the ENCODED domain, where the 8-bit quantisation happens.
        const vec2 Pixel = Uv * uHdr.Viewport.xy;
        Srgb += vec3(PostProcessIgn(Pixel, 0.0) - 0.5) * (uHdr.Params.z / 255.0);
    }
    oColor = vec4(clamp(Srgb, vec3(0.0), vec3(1.0)), 1.0);
}
