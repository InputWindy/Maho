#version 450
// Compact Material GBuffer codec shared by the material writer and the
// direct/indirect consumers.
//
// The bit layout is the one documented in GpuScene/ISurfaceMaterial.h:
//   Data0.x packUnorm4x8(LinearToSrgb(BaseColor.rgb), MaterialAO)
//   Data0.y packUnorm4x8(Metallic, Specular, Roughness, ShadingModelType/255)
//   Data0.z packSnorm2x16(Octahedral(ShadingWorldNormal))
//   Data0.w packHalf2x16(Emissive.rg)
//   Data1.x packHalf2x16(Emissive.b, Custom0)
//   Data1.y packHalf2x16(Custom1, Custom2)
//   Data1.z packHalf2x16(Custom3, 0)
//   Data1.w MaterialFlags (bit 8 = FPbrShadingDesc::EnergyConservation)
// CustomData stays in linear half precision; the sqrt/square trick of UE's
// 8 bit GBufferD is unnecessary here and is deliberately not copied.
//
// UE 5.6 sources: Engine/Shaders/Private/OctahedralCommon.ush:18-47,
// Engine/Shaders/Private/GammaCorrectionCommon.ush:37-52.

// ---------------------------------------------------------------------------
// Octahedral normal encoding (UE UnitVectorToOctahedron / OctahedronToUnitVector)
// ---------------------------------------------------------------------------
vec2 matUnitVectorToOctahedron(vec3 N)
{
	float L1 = abs(N.x) + abs(N.y) + abs(N.z);
	if (!(L1 > 0.0) || isinf(L1) || isnan(L1))
	{
		N = vec3(0.0, 0.0, 1.0);
		L1 = 1.0;
	}
	N.xy /= L1;
	if (N.z <= 0.0)
	{
		// select(N.xy >= 0, 1, -1) written branch-free for GLSL.
		const vec2 Positive = mix(vec2(-1.0), vec2(1.0), step(vec2(0.0), N.xy));
		N.xy = (1.0 - abs(N.yx)) * Positive;
	}
	return N.xy;
}

vec3 matOctahedronToUnitVector(vec2 Oct)
{
	vec3 N = vec3(Oct, 1.0 - abs(Oct.x) - abs(Oct.y));
	const float T = max(-N.z, 0.0);
	// select(N.xy >= 0, -t, t)
	const vec2 Offset = mix(vec2(T), vec2(-T), step(vec2(0.0), N.xy));
	N.xy += Offset;
	return normalize(N);
}

uint matPackOctahedral16(vec3 N)
{
	return packSnorm2x16(matUnitVectorToOctahedron(N));
}

vec3 matUnpackOctahedral16(uint Packed)
{
	return matOctahedronToUnitVector(unpackSnorm2x16(Packed));
}

// ---------------------------------------------------------------------------
// sRGB <-> linear (UE LinearToSrgbBranchingChannel / sRGBToLinear)
// ---------------------------------------------------------------------------
float matLinearToSrgbChannel(float Lin)
{
	// UE uses the exact threshold 0.00313067 (GammaCorrectionCommon.ush:43).
	if (Lin < 0.00313067) return Lin * 12.92;
	return pow(Lin, 1.0 / 2.4) * 1.055 - 0.055;
}

vec3 matLinearToSrgb(vec3 Lin)
{
	return vec3(matLinearToSrgbChannel(Lin.r),
		matLinearToSrgbChannel(Lin.g),
		matLinearToSrgbChannel(Lin.b));
}

float matSrgbToLinearChannel(float Color)
{
	// UE GammaCorrectionCommon.ush:56-58.
	if (Color > 0.04045) return pow(abs(Color) * (1.0 / 1.055) + 0.0521327, 2.4);
	return Color * (1.0 / 12.92);
}

vec3 matSrgbToLinear(vec3 Color)
{
	return vec3(matSrgbToLinearChannel(Color.r),
		matSrgbToLinearChannel(Color.g),
		matSrgbToLinearChannel(Color.b));
}

// ---------------------------------------------------------------------------
// Normal map unpack (UE Common.ush:1698-1711) plus the material strength.
// ---------------------------------------------------------------------------
vec3 matUnpackNormalMap(vec2 Rg, float Strength)
{
	vec2 XY = Rg * 2.0 - 1.0;
	XY *= Strength;
	const float Z = sqrt(clamp(1.0 - dot(XY, XY), 0.0, 1.0));
	return vec3(XY, Z);
}

// ---------------------------------------------------------------------------
// GBuffer record and codec.
// ---------------------------------------------------------------------------
struct MatGBuffer
{
	uvec4 Data0;
	uvec4 Data1;
};

struct MatGBufferData
{
	vec3 BaseColor;          // linear
	float MaterialAO;        // linear, material AO (not screen-space AO)
	float Metallic;
	float Specular;
	float Roughness;
	uint ShadingModelType;   // 0 DefaultLit, 2 SubsurfaceFoliage, 5 Unlit
	vec3 ShadingWorldNormal; // world normal after normal map and facing flip
	vec3 Emissive;           // linear HDR, already clamped
	float Custom0;
	float Custom1;
	float Custom2;
	float Custom3;
	uint MaterialFlags;
};

const uint MAT_GBUFFER_FLAG_COVERED = 1u;
const uint MAT_GBUFFER_FLAG_FRONT_FACING = 2u;
const uint MAT_GBUFFER_FLAG_TWO_SIDED = 4u;
const uint MAT_GBUFFER_FLAG_NORMAL_MAP = 8u;
const uint MAT_GBUFFER_FLAG_ORM = 16u;
const uint MAT_GBUFFER_FLAG_EMISSIVE = 32u;
const uint MAT_GBUFFER_FLAG_CLEAR_COAT = 64u;
const uint MAT_GBUFFER_FLAG_UNLIT = 128u;
// Material.Shade publishes FPbrShadingDesc::EnergyConservation in bit 8 so the
// direct and indirect BxDF consumers carry the exact per-view switch without
// touching the light-grid push block or any per-pixel field width.
const uint MAT_GBUFFER_FLAG_ENERGY_CONSERVATION = 256u;

MatGBuffer matPackGBuffer(MatGBufferData D)
{
	MatGBuffer Out;
	// Byte 3 of Data0.y is the shading model nibble over 255. The full flag
	// word lives in Data1.w so no bit is stored twice.
	const float ShadingModel = float(D.ShadingModelType & 0xFu) / 255.0;
	Out.Data0.x = packUnorm4x8(vec4(matLinearToSrgb(D.BaseColor), D.MaterialAO));
	Out.Data0.y = packUnorm4x8(vec4(D.Metallic, D.Specular, D.Roughness, ShadingModel));
	Out.Data0.z = matPackOctahedral16(D.ShadingWorldNormal);
	Out.Data0.w = packHalf2x16(vec2(D.Emissive.r, D.Emissive.g));
	Out.Data1.x = packHalf2x16(vec2(D.Emissive.b, D.Custom0));
	Out.Data1.y = packHalf2x16(vec2(D.Custom1, D.Custom2));
	Out.Data1.z = packHalf2x16(vec2(D.Custom3, 0.0));
	Out.Data1.w = D.MaterialFlags;
	return Out;
}

MatGBufferData matUnpackGBuffer(MatGBuffer G)
{
	MatGBufferData D;
	const vec4 ColorAo = unpackUnorm4x8(G.Data0.x);
	D.BaseColor = matSrgbToLinear(ColorAo.rgb);
	D.MaterialAO = ColorAo.a;
	const vec4 MetalSpecRoughModel = unpackUnorm4x8(G.Data0.y);
	D.Metallic = MetalSpecRoughModel.x;
	D.Specular = MetalSpecRoughModel.y;
	D.Roughness = MetalSpecRoughModel.z;
	D.ShadingModelType = uint(round(MetalSpecRoughModel.w * 255.0)) & 0xFu;
	D.ShadingWorldNormal = matUnpackOctahedral16(G.Data0.z);
	const vec2 EmissiveRg = unpackHalf2x16(G.Data0.w);
	const vec2 EmissiveB0 = unpackHalf2x16(G.Data1.x);
	const vec2 Custom12 = unpackHalf2x16(G.Data1.y);
	const vec2 Custom3Zero = unpackHalf2x16(G.Data1.z);
	D.Emissive = vec3(EmissiveRg.x, EmissiveRg.y, EmissiveB0.x);
	D.Custom0 = EmissiveB0.y;
	D.Custom1 = Custom12.x;
	D.Custom2 = Custom12.y;
	D.Custom3 = Custom3Zero.x;
	D.MaterialFlags = G.Data1.w;
	return D;
}

bool matGBufferCovered(MatGBuffer G)
{
	return (G.Data1.w & MAT_GBUFFER_FLAG_COVERED) != 0u;
}
