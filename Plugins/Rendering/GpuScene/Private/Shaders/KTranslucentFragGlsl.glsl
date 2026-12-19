#version 450
// Sorted forward translucency + Single Layer Water fragment stage.
//
// UE 5.6 sources (read-only corpus):
//   Engine/Shaders/Private/SingleLayerWaterShading.ush:96-162   refraction + 4-point protection
//   Engine/Shaders/Private/SingleLayerWaterShading.ush:171      BehindWaterDeltaDepth
//   Engine/Shaders/Private/SingleLayerWaterShading.ush:184-190  extinction / albedo
//   Engine/Shaders/Private/SingleLayerWaterShading.ush:234-239  Beer-Lambert + in-scattering
//   Engine/Shaders/Private/SingleLayerWaterShading.ush:246-248  Fresnel energy split
//   Engine/Shaders/Private/DistortionCommon.ush:9-74            screen-space refraction offset
//   Engine/Source/Runtime/Renderer/Private/SingleLayerWaterRendering.cpp:1305-1311  0.55 px guard band
//   Engine/Shaders/Private/HeightFogCommon.ush:190-199,213-386  analytic height fog
//   Engine/Shaders/Private/HeightFogCommon.ush:469              froxel over law
//   Engine/Shaders/Private/SkyAtmosphereCommon.ush:147-153      AP over law
//   Engine/Shaders/Private/BasePassPixelShader.usf:2456-2468    fog coupling per blend mode
//   Engine/Shaders/Private/BasePassRendering.cpp:352-371        reverse-Z depth read-only state
//   Engine/Shaders/Private/BRDF.ush:284-288,346-353             GGX D / Smith visibility
//   Engine/Source/Runtime/RHI/Public/RHIDefinitions.h:400       CF_DepthNearOrEqual == GreaterEqual
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
//@MAHO_UBO_BLOCK@
layout(location = 0) out vec4 OutColor;

layout(binding = 4) uniform sampler2D uSceneColorCopy;
layout(binding = 5) uniform sampler2D uSceneDepthCopy;
layout(binding = 6) uniform sampler3D uFroxelVolume;
layout(binding = 7) uniform sampler3D uAerialPerspectiveVolume;

layout(location = 0) in vec3 vWorldPos;
layout(location = 1) in vec3 vNormal;
layout(location = 2) in vec2 vUv;
layout(location = 3) in vec4 vColor;

const uint TL_SURFACE_STANDARD = 0u;
const uint TL_SURFACE_WATER = 1u;
const uint TL_BLEND_ALPHA = 0u;
const uint TL_BLEND_PREMULTIPLIED = 1u;
const uint TL_BLEND_ADDITIVE = 2u;
const uint TL_BLEND_MODULATE = 3u;
const float TL_HALF_MAX = 65000.0;
const float TL_PI = 3.14159265358979323846;

// UE BRDF.ush:284-288
float TL_D_GGX(float a2, float NoH)
{
    float d = (NoH * a2 - NoH) * NoH + 1.0;
    return a2 / (TL_PI * max(d * d, 1.0e-12));
}

// UE BRDF.ush:346-353 (Vis_SmithJointApprox, where a2 = Pow4(Roughness))
float TL_VisSmithJointApprox(float a2, float NoV, float NoL)
{
    float a = sqrt(a2);
    float VisV = NoL * (NoV * (1.0 - a) + a);
    float VisL = NoV * (NoL * (1.0 - a) + a);
    return 0.5 / max(VisV + VisL, 1.0e-5);
}

// GGX direct specular with F_Schlick (`BRDF.ush:376-383`).
vec3 TL_DirectSpecular(vec3 N, vec3 V, vec3 L, vec3 Light, float Roughness, float F0)
{
    float NoL = clamp(dot(N, L), 0.0, 1.0);
    if (!(NoL > 0.0))
    {
        return vec3(0.0);
    }
    float NoV = max(clamp(dot(N, V), 0.0, 1.0), 1.0e-4);
    vec3 H = normalize(V + L);
    float NoH = clamp(dot(N, H), 0.0, 1.0);
    float VoH = clamp(dot(V, H), 0.0, 1.0);
    float a = Roughness * Roughness;
    float a2 = a * a;
    float D = TL_D_GGX(a2, NoH);
    float Vis = TL_VisSmithJointApprox(a2, NoV, NoL);
    float F = F0 + (1.0 - F0) * pow(1.0 - VoH, 5.0);
    return Light * (D * Vis * F * NoL);
}

// UE HeightFogCommon.ush:469 / SkyAtmosphereCommon.ush:147-153:
// `(A.rgb + B.rgb * A.a, A.a * B.a)`.
vec4 TL_Over(vec4 A, vec4 B)
{
    return vec4(A.rgb + B.rgb * A.a, A.a * B.a);
}

// UE HeightFogCommon.ush:477-492 folded into the FTranslucentFogParams z-params.
float TL_VolumeW(float Depth, vec4 ZParams)
{
    if (!(ZParams.z > 0.0) || !(ZParams.w > 0.0))
    {
        return 0.0;
    }
    float Raw = log2(max(Depth * ZParams.x + ZParams.y, 1.0e-6)) * ZParams.z * ZParams.w;
    return clamp(Raw, 0.0, 1.0);
}

// UE HeightFogCommon.ush:190-199, 213-386. Returns a premultiplied fog layer.
vec4 TL_HeightFog(vec3 CameraPos, vec3 WorldPos, vec3 WorldDir, float RayDistance)
{
    float Start = max(tlFrame.FogDensityParams.w, 0.0);
    // HeightFogCommon.ush:402-408: the Froxel volume owns [0, MaxDistance].
    if (tlFrame.FogFlags.z > 0.5 && tlFrame.FogSunInscattering.w > 0.0)
    {
        float CosView = dot(WorldDir, tlFrame.ViewForward.xyz);
        float InvCos = CosView > 1.0e-4 ? 1.0 / CosView : 0.0;
        Start = max(Start, tlFrame.FogSunInscattering.w * InvCos);
    }
    Start = min(Start, RayDistance);
    float Segment = RayDistance - Start;
    if (!(Segment > 0.0))
    {
        return vec4(0.0, 0.0, 0.0, 1.0);
    }
    float Y0 = CameraPos.y + WorldDir.y * Start - tlFrame.FogDensityParams.z;
    float Y1 = WorldPos.y - tlFrame.FogDensityParams.z;
    float DeltaY = Y1 - Y0;
    float Falloff = max(-127.0, tlFrame.FogDensityParams.y * DeltaY);
    const float Ln2 = 0.693147180559945309;
    float Shape;
    if (abs(Falloff) < 1.0e-4)
    {
        // Taylor expansion of (1 - 2^-x) / x around zero.
        Shape = Ln2 - 0.5 * Ln2 * Ln2 * Falloff;
    }
    else
    {
        Shape = (1.0 - exp2(-Falloff)) / Falloff;
    }
    float Exponent = clamp(-tlFrame.FogDensityParams.y * Y0, -126.0, 126.0);
    float OriginTerms = tlFrame.FogDensityParams.x * exp2(Exponent);
    float Optical = max(OriginTerms * Segment * Shape, 0.0);
    float MaxOpacity = clamp(tlFrame.FogInscattering.w, 0.0, 1.0);
    float Transmittance = max(clamp(exp2(-Optical), 0.0, 1.0), 1.0 - MaxOpacity);
    vec3 SunRaw = tlFrame.FogSunDirection.xyz;
    float SunLength = length(SunRaw);
    vec3 SunDir = SunLength > 1.0e-6 ? SunRaw / SunLength : vec3(0.0, -1.0, 0.0);
    float CosSun = max(dot(WorldDir, -SunDir), 0.0);
    float Directional = pow(CosSun, max(tlFrame.FogSunDirection.w, 0.0));
    vec3 Inscattering = tlFrame.FogInscattering.rgb + tlFrame.FogSunInscattering.rgb * Directional;
    return vec4(Inscattering * (1.0 - Transmittance), Transmittance);
}

// Analytic aerial perspective when no 3D volume is supplied.
vec4 TL_AnalyticAerialPerspective(float RayDistance)
{
    vec3 Extinction = tlFrame.AerialPerspectiveExtinction.rgb;
    float Scale = max(tlFrame.AerialPerspectiveColor.w, 0.0);
    vec3 Transmittance = exp(-Extinction * RayDistance * Scale);
    vec3 Color = tlFrame.AerialPerspectiveColor.rgb * (1.0 - Transmittance);
    return vec4(Color, dot(Transmittance, vec3(1.0 / 3.0)));
}

float TL_DepthAt(ivec2 Pixel, ivec2 Extent)
{
    return texelFetch(uSceneDepthCopy, clamp(Pixel, ivec2(0), Extent - ivec2(1)), 0).r;
}

// UE SingleLayerWaterShading.ush:144-162: 4-point gather of the scene depth at
// the DISTORTED uv. If ANY of the four points is nearer than the water surface,
// the distortion is abandoned and the un-offset uv is used.
bool TL_RefractionBlocked(vec2 UV, float WaterDeviceZ, ivec2 Extent)
{
    ivec2 Base = ivec2(floor(UV * tlFrame.Viewport.xy));
    float D00 = TL_DepthAt(Base, Extent);
    float D10 = TL_DepthAt(Base + ivec2(1, 0), Extent);
    float D01 = TL_DepthAt(Base + ivec2(0, 1), Extent);
    float D11 = TL_DepthAt(Base + ivec2(1, 1), Extent);
    vec4 Depth4 = vec4(D00, D10, D01, D11);
    return any(greaterThan(Depth4, vec4(WaterDeviceZ)));
}

void main()
{
    ivec2 Extent = ivec2(tlFrame.Viewport.xy);
    ivec2 Pixel = ivec2(gl_FragCoord.xy);
    float SceneDeviceZ = TL_DepthAt(Pixel, Extent);

    // Reverse-Z read-only depth test. UE's translucent PSO is
    // CF_DepthNearOrEqual without a depth write (`BasePassRendering.cpp:352-371`),
    // which in reverse-Z is GreaterEqual (`RHIDefinitions.h:400`). Background
    // (0) never discards.
    if (SceneDeviceZ > 0.0 && gl_FragCoord.z < SceneDeviceZ)
    {
        discard;
    }

    // DepthA/DepthB are the Maho reverse-Z pair: z = B/d - A, d = B/(z + A).
    float DepthA = tlFrame.DepthParams.x;
    float DepthB = tlFrame.DepthParams.y;
    float FarZ = tlFrame.DepthParams.w;
    float FragLinearDepth = DepthB / max(gl_FragCoord.z + DepthA, 1.0e-6);
    float SceneLinearDepth = SceneDeviceZ > 0.0
        ? DepthB / max(SceneDeviceZ + DepthA, 1.0e-6) : FarZ;

    vec2 InvSize = tlFrame.Viewport.zw;
    vec2 ViewportUV = clamp(gl_FragCoord.xy * InvSize, vec2(0.0), vec2(1.0));
    vec2 MinUV = InvSize * 0.55;
    vec2 MaxUV = vec2(1.0) - InvSize * 0.55;

    TTranslucentItem Item = tlItem.Items[tlWork.ItemIndex];

    vec3 N = vNormal;
    float NormalLength = length(N);
    N = NormalLength > 1.0e-6 ? N / NormalLength : vec3(0.0, 0.0, 1.0);
    vec3 V = tlFrame.CameraPosition.xyz - vWorldPos;
    float ViewLength = length(V);
    V = ViewLength > 1.0e-6 ? V / ViewLength : vec3(0.0, 0.0, 1.0);
    vec3 ViewNormal = (tlFrame.ViewRotation * vec4(N, 0.0)).xyz;
    float ViewNormalLength = length(ViewNormal);
    ViewNormal = ViewNormalLength > 1.0e-6 ? ViewNormal / ViewNormalLength : vec3(0.0, 0.0, 1.0);

    vec3 BaseColor = Item.BaseColor.rgb * vColor.rgb;
    float Opacity = clamp(Item.BaseColor.a * vColor.a, 0.0, 1.0);
    vec3 SunRaw = tlFrame.SunDirection.xyz;
    float SunLength = length(SunRaw);
    vec3 SunDirection = SunLength > 1.0e-6 ? SunRaw / SunLength : vec3(0.0, -1.0, 0.0);
    vec3 SunRadiance = tlFrame.SunColorIntensity.rgb * tlFrame.SunColorIntensity.w;
    vec3 Ambient = tlFrame.Ambient.rgb;
    vec3 LightDirection = -SunDirection;

    vec3 Lit = vec3(0.0);
    float Coverage = 1.0;

    if (Item.SurfaceType == TL_SURFACE_WATER)
    {
        float IOR = Item.WaterAbsorption.w;
        float RefractionStrength = Item.WaterScattering.w;
        bool bUnder = Item.CameraUnderWater != 0u;
        float WaterDepth = bUnder ? FragLinearDepth : max(0.0, SceneLinearDepth - FragLinearDepth);

        // SingleLayerWaterShading.ush:96-103: Snell-style offset + shallow fade.
        float Fade = clamp(WaterDepth / max(Item.WaterSurface.z, 1.0e-4), 0.0, 1.0);
        vec2 RefractOffset = ViewNormal.xy * (IOR - 1.0) * RefractionStrength * Fade;
        vec2 DistortedUV = clamp(ViewportUV + RefractOffset, MinUV, MaxUV);
        if (TL_RefractionBlocked(DistortedUV, gl_FragCoord.z, Extent))
        {
            DistortedUV = ViewportUV;
        }
        else
        {
            // The unblocked path uses the depth behind the distorted sample
            // (SingleLayerWaterShading.ush:144-171).
            float UsedZ = texture(uSceneDepthCopy, DistortedUV).r;
            float UsedLinear = UsedZ > 0.0
                ? DepthB / max(UsedZ + DepthA, 1.0e-6) : FarZ;
            WaterDepth = bUnder ? FragLinearDepth : max(0.0, UsedLinear - FragLinearDepth);
        }

        // SingleLayerWaterShading.ush:234-239: Beer-Lambert + analytic in-scattering.
        vec3 Extinction = Item.WaterAbsorption.rgb + Item.WaterScattering.rgb;
        vec3 Transmittance = exp(-Extinction * WaterDepth);
        vec3 ExtinctionSafe = max(Extinction, vec3(1.0e-5));
        vec3 InScatterFactor = clamp(
            Item.WaterScattering.rgb * (1.0 - Transmittance) / ExtinctionSafe,
            vec3(0.0), vec3(1.0));
        vec3 InScatterLight = Ambient + SunRadiance * max(dot(N, -SunDirection), 0.0);
        vec3 InScatter = InScatterLight * InScatterFactor;

        // SingleLayerWaterShading.ush:246-248: Schlick Fresnel energy split.
        float NoV = clamp(dot(N, V), 0.0, 1.0);
        float F0 = Item.WaterSurface.y;
        float Fresnel = F0 + (1.0 - F0) * pow(1.0 - NoV, 5.0);
        vec3 Background = texture(uSceneColorCopy, DistortedUV).rgb * Item.WaterSurface.w;
        // The interface has no reflection-capture accessor; the frame's ambient
        // radiance is the documented environment term for the reflection lobe.
        vec3 Reflection = Ambient;
        vec3 Specular = TL_DirectSpecular(N, V, LightDirection, SunRadiance,
            Item.WaterSurface.x, F0);
        Lit = Background * Transmittance * (1.0 - Fresnel)
            + InScatter * (1.0 - Fresnel)
            + Reflection * Fresnel
            + Specular;
        Coverage = 1.0;
    }
    else
    {
        float NoL = max(dot(N, LightDirection), 0.0);
        vec3 Diffuse = BaseColor * (Ambient + SunRadiance * NoL);
        vec3 Specular = TL_DirectSpecular(N, V, LightDirection, SunRadiance,
            Item.Surface.z, Item.Surface.w);
        Lit = Diffuse + Specular + Item.Emissive.rgb;
        Coverage = Opacity;

        // DistortionCommon.ush:9-74 + SingleLayerWaterShading.ush:146-162:
        // opaque-looking translucent materials with an IOR refract the scene.
        bool bRefract = tlFrame.PassFlags.x > 0.5 && Item.Surface.x > 1.001
            && Item.Surface.y > 0.0
            && (Item.BlendType == TL_BLEND_ALPHA || Item.BlendType == TL_BLEND_PREMULTIPLIED);
        if (bRefract)
        {
            vec2 Offset = ViewNormal.xy * (Item.Surface.x - 1.0) * Item.Surface.y;
            vec2 DistortedUV = clamp(ViewportUV + Offset, MinUV, MaxUV);
            if (TL_RefractionBlocked(DistortedUV, gl_FragCoord.z, Extent))
            {
                DistortedUV = ViewportUV;
            }
            vec3 Background = texture(uSceneColorCopy, DistortedUV).rgb;
            Lit = Lit * Coverage + Background * (1.0 - Coverage);
            Coverage = 1.0;
        }
    }

    // The blend recipe's source colour + alpha, before fog. Premultiplied and
    // additive modes carry the coverage in the colour; additive writes alpha 0
    // (`BasePassRendering.cpp:524-585`).
    vec3 Color;
    float Alpha;
    if (Item.BlendType == TL_BLEND_ALPHA)
    {
        Color = Lit;
        Alpha = Coverage;
    }
    else if (Item.BlendType == TL_BLEND_PREMULTIPLIED)
    {
        Color = Lit * Coverage;
        Alpha = Coverage;
    }
    else if (Item.BlendType == TL_BLEND_ADDITIVE)
    {
        Color = Lit;
        Alpha = 0.0;
    }
    else
    {
        Color = mix(vec3(1.0), Lit, Coverage);
        Alpha = 1.0;
    }

    // Fog: height fog -> Froxel volume -> AP, composed with UE's over law.
    vec4 Fog = vec4(0.0, 0.0, 0.0, 1.0);
    if (tlFrame.PassFlags.z > 0.5)
    {
        vec3 ToWorld = vWorldPos - tlFrame.CameraPosition.xyz;
        float RayDistance = length(ToWorld);
        vec3 RayDir = RayDistance > 1.0e-6
            ? ToWorld / RayDistance : vec3(0.0, 0.0, -1.0);
        if (tlFrame.FogFlags.x > 0.5)
        {
            Fog = TL_HeightFog(tlFrame.CameraPosition.xyz, vWorldPos, RayDir, RayDistance);
        }
        if (tlFrame.FogFlags.z > 0.5)
        {
            // HeightFogCommon.ush:469: the Froxel volume is in front of the
            // analytic fog, so it is A of the over law.
            float W = TL_VolumeW(FragLinearDepth, tlFrame.FroxelZParams);
            vec4 Volume = texture(uFroxelVolume, vec3(ViewportUV, W));
            Fog = TL_Over(Volume, Fog);
        }
        if (tlFrame.FogFlags.y > 0.5)
        {
            vec4 AP;
            if (tlFrame.FogFlags.w > 0.5)
            {
                float W = TL_VolumeW(RayDistance, tlFrame.ApZParams);
                AP = texture(uAerialPerspectiveVolume, vec3(ViewportUV, W));
            }
            else
            {
                AP = TL_AnalyticAerialPerspective(RayDistance);
            }
            // SkyAtmosphereCommon.ush:147-153: AP goes below the existing fog.
            Fog = TL_Over(Fog, AP);
        }
    }

    // BasePassPixelShader.usf:2456-2468: the fog coupling depends on the blend
    // mode. `Coverage` is the translucent coverage, not the output alpha.
    if (Item.BlendType == TL_BLEND_ALPHA)
    {
        Color = Color * Fog.a + Fog.rgb;
    }
    else if (Item.BlendType == TL_BLEND_PREMULTIPLIED)
    {
        Color = Color * Fog.a + Fog.rgb * Coverage;
    }
    else if (Item.BlendType == TL_BLEND_ADDITIVE)
    {
        Color = Color * Fog.a * Coverage;
        Alpha = 0.0;
    }
    else
    {
        Color = mix(vec3(1.0), Color, Fog.a * Fog.a);
    }

    if (any(isnan(Color)) || any(isinf(Color)))
    {
        Color = vec3(0.0);
    }
    Color = clamp(Color, vec3(0.0), vec3(TL_HALF_MAX));
    if (isnan(Alpha) || isinf(Alpha))
    {
        Alpha = 0.0;
    }
    Alpha = clamp(Alpha, 0.0, 1.0);
    OutColor = vec4(Color, Alpha);
}
