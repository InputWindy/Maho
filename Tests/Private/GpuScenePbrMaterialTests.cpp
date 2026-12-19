/// Real-device regression for the Wave 2M GPU-driven PBR material path.
///
/// The fixture drives the real Vulkan headless device through depth, surface
/// resolve, the compact Material GBuffer publication, material-aware direct
/// lighting and material-aware indirect lighting. Every shaded value is
/// checked against a double-precision CPU oracle of the same UE 5.6 BxDF and
/// hemisphere formulas used by the shaders. The CPU links only public,
/// header-only interfaces (R3); plugin installation happens at run time.
#include "DirectLightingDevice.h"

#include <GpuScene/ISurfaceMaterial.h>
#include <Material/IMaterial.h>

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <span>
#include <vector>

namespace
{
using namespace Maho;
using namespace Maho::GpuScene;
using namespace Maho::Test::DirectDevice;
using namespace Maho::Test::RasterSheet;
using namespace Maho::Test::DepthDevice;
namespace TB = Maho::TextureBuilder;

constexpr double KPi = 3.14159265358979323846;

// ---------------------------------------------------------------------------
// CPU double-precision vector / BxDF oracle (mirrors KPbrBrdfGlsl.glsl)
// ---------------------------------------------------------------------------
struct DV3
{
	double X{}, Y{}, Z{};
};

inline DV3 D3(double X,double Y,double Z) { return {X,Y,Z}; }
inline DV3 operator+(DV3 A,DV3 B) { return {A.X+B.X,A.Y+B.Y,A.Z+B.Z}; }
inline DV3 operator-(DV3 A,DV3 B) { return {A.X-B.X,A.Y-B.Y,A.Z-B.Z}; }
inline DV3 operator-(DV3 A) { return {-A.X,-A.Y,-A.Z}; }
inline DV3 operator*(DV3 A,double S) { return {A.X*S,A.Y*S,A.Z*S}; }
inline DV3 operator*(double S,DV3 A) { return A*S; }
inline DV3 operator/(DV3 A,double S) { return {A.X/S,A.Y/S,A.Z/S}; }
inline DV3& operator+=(DV3& A,DV3 B) { A.X+=B.X; A.Y+=B.Y; A.Z+=B.Z; return A; }
inline DV3 Mul(DV3 A,DV3 B) { return {A.X*B.X,A.Y*B.Y,A.Z*B.Z}; }
inline double Dot(DV3 A,DV3 B) { return A.X*B.X+A.Y*B.Y+A.Z*B.Z; }
inline DV3 Cross(DV3 A,DV3 B)
{
	return {A.Y*B.Z-A.Z*B.Y,A.Z*B.X-A.X*B.Z,A.X*B.Y-A.Y*B.X};
}
inline DV3 Normalize(DV3 A)
{
	const double L = std::sqrt(Dot(A,A));
	return L>0.0 ? A/L : DV3{0.0,0.0,1.0};
}
inline double Clamp(double V,double Lo,double Hi) { return V<Lo?Lo:(V>Hi?Hi:V); }
inline double Sat(double V) { return Clamp(V,0.0,1.0); }
inline DV3 Sat(DV3 V) { return {Sat(V.X),Sat(V.Y),Sat(V.Z)}; }
inline DV3 Max(DV3 A,DV3 B) { return {A.X>B.X?A.X:B.X,A.Y>B.Y?A.Y:B.Y,A.Z>B.Z?A.Z:B.Z}; }
inline DV3 Mix(DV3 A,DV3 B,double T) { return A+(B-A)*T; }
inline double Mix(double A,double B,double T) { return A+(B-A)*T; }
inline double Max3(DV3 A) { return A.X>A.Y?(A.X>A.Z?A.X:A.Z):(A.Y>A.Z?A.Y:A.Z); }

inline double Pow4(double X) { const double X2=X*X; return X2*X2; }
inline double Pow5(double X) { const double X2=X*X; return X2*X2*X; }
inline double GGXAlpha2(double R) { return (std::max)(Pow4(R),1.e-6); }

inline DV3 ComputeF0(double Specular,DV3 Base,double Metallic)
{
	const double M = Clamp(Metallic,0.0,1.0);
	const double D = 0.08*Specular;
	return Mix(D3(D,D,D),Base,M);
}
inline DV3 ComputeDiffuseColor(DV3 Base,double Metallic)
{
	return Base - Base*Clamp(Metallic,0.0,1.0);
}
inline double F0RGBToMicroOcclusion(DV3 F0) { return Sat(50.0*Max3(F0)); }

inline double D_GGX(double A2,double NoH)
{
	const double SafeA2 = (std::max)(A2,1.e-6);
	const double SafeNoH = Clamp(NoH,0.0,0.9999);
	const double D = (SafeNoH*SafeA2 - SafeNoH)*SafeNoH + 1.0;
	return SafeA2/(KPi*D*D);
}

inline double Vis_SmithJointApprox(double A2,double NoV,double NoL)
{
	const double A = std::sqrt((std::max)(A2,0.0));
	const double V = NoL*(NoV*(1.0-A)+A);
	const double L = NoV*(NoL*(1.0-A)+A);
	return 0.5/(std::max)(V+L,1.e-8);
}

inline DV3 F_Schlick(DV3 SpecularColor,double VoH)
{
	const double Fc = Pow5(1.0-Sat(VoH));
	const double F90 = Sat(50.0*SpecularColor.Y);
	return D3(F90,F90,F90)*Fc + SpecularColor*(1.0-Fc);
}

struct FEnvAB { double X{}, Y{}; };

inline FEnvAB EnvBRDFApproxLazarov(double Roughness,double NoV)
{
	const double R0 = Roughness*-1.0 + 1.0;
	const double R1 = Roughness*-0.0275 + 0.0425;
	const double R2 = Roughness*-0.572 + 1.04;
	const double R3 = Roughness*0.022 - 0.04;
	const double MinTerm = (std::min)(R0*R0,std::exp2(-9.28*NoV));
	const double A004 = MinTerm*R0 + R1;
	return {-1.04*A004 + R2, 1.04*A004 + R3};
}

inline DV3 EnvBRDFApprox(DV3 SpecularColor,double Roughness,double NoV)
{
	const FEnvAB AB = EnvBRDFApproxLazarov(Roughness,NoV);
	const double F90 = Sat(50.0*SpecularColor.Y);
	return SpecularColor*AB.X + D3(F90,F90,F90)*AB.Y;
}

struct FEnergyTerms
{
	DV3 W{1.0,1.0,1.0};
	DV3 E{};
	double Preservation{1.0};
};

inline FEnergyTerms SpecEnergy(double Roughness,double NoV,DV3 SpecularColor,bool bEnergy)
{
	FEnergyTerms Out;
	if (!bEnergy)
	{
		Out.W = D3(1.0,1.0,1.0);
		Out.E = SpecularColor;
		Out.Preservation = 1.0;
		return Out;
	}
	const double SafeRoughness = Clamp(Roughness,0.001,1.0);
	const double SafeNoV = Sat(std::abs(NoV));
	const FEnvAB E = EnvBRDFApproxLazarov(SafeRoughness,SafeNoV);
	const double F90 = F0RGBToMicroOcclusion(SpecularColor);
	const double WScale = (1.0-E.X)/(std::max)(E.X,1.e-6);
	Out.W = D3(1.0,1.0,1.0) + SpecularColor*WScale;
	Out.E = Mul(Out.W,SpecularColor*E.X + (D3(F90,F90,F90)-SpecularColor)*E.Y);
	Out.Preservation = Clamp(1.0-Dot(Out.E,D3(0.2126,0.7152,0.0722)),0.0,1.0);
	return Out;
}

struct FBxDFContext
{
	double NoV{}, NoL{}, VoL{}, NoH{}, VoH{};
};

inline FBxDFContext MakeContext(DV3 N,DV3 V,DV3 L)
{
	FBxDFContext C;
	C.NoL = Dot(N,L);
	C.NoV = Dot(N,V);
	C.VoL = Clamp(Dot(V,L),-1.0,1.0);
	const double InvLenH = 1.0/std::sqrt((std::max)(2.0+2.0*C.VoL,1.e-6));
	C.NoH = Sat((C.NoL+C.NoV)*InvLenH);
	C.VoH = Sat(InvLenH+InvLenH*C.VoL);
	return C;
}

struct FLighting
{
	DV3 Diffuse{};
	DV3 Specular{};
	DV3 Transmission{};
};

inline FLighting DefaultLitBxDF(DV3 N,DV3 V,DV3 L,DV3 Base,double Metallic,double Specular,
	double Roughness,bool bEnergy)
{
	FLighting Out;
	const double NoL = Sat(Dot(N,L));
	if (NoL<=0.0) return Out;
	FBxDFContext C = MakeContext(N,V,L);
	C.NoV = Sat(std::abs(C.NoV)+1.e-5);
	const DV3 DiffuseColor = ComputeDiffuseColor(Base,Metallic);
	const DV3 SpecularColor = ComputeF0(Specular,Base,Metallic);
	const double A2 = GGXAlpha2(Roughness);
	const double D = D_GGX(A2,C.NoH);
	const double Vis = Vis_SmithJointApprox(A2,C.NoV,NoL);
	const DV3 F = F_Schlick(SpecularColor,C.VoH);
	const FEnergyTerms En = SpecEnergy(Roughness,C.NoV,SpecularColor,bEnergy);
	Out.Diffuse = DiffuseColor*((1.0/KPi)*(En.Preservation*NoL));
	Out.Specular = Mul(F,En.W)*(D*Vis*NoL);
	return Out;
}

inline FLighting TwoSidedFoliageBxDF(DV3 N,DV3 V,DV3 L,DV3 Base,double Metallic,double Specular,
	double Roughness,DV3 Subsurface,double Opacity,bool bEnergy)
{
	FLighting Out = DefaultLitBxDF(N,V,L,Base,Metallic,Specular,Roughness,bEnergy);
	const double Wrap = 0.5;
	const double WrapNoL = Sat((-Dot(N,L)+Wrap)/((1.0+Wrap)*(1.0+Wrap)));
	const double Scatter = D_GGX(0.36,Sat(-Dot(V,L)));
	Out.Transmission = Subsurface*(WrapNoL*Scatter*Clamp(Opacity,0.0,1.0));
	return Out;
}

inline FBxDFContext RefractClearCoatContext(FBxDFContext C)
{
	FBxDFContext R;
	R.NoV = C.NoV; R.NoL = C.NoL; R.VoL = C.VoL; R.NoH = C.NoH; R.VoH = C.VoH;
	const double Eta = 1.0/1.5;
	const double Blend = (0.63-0.22*C.VoH)*C.VoH - 0.745;
	const double Projection = Blend*C.NoH;
	R.NoV = Clamp(Eta*C.NoV - Projection,0.001,1.0);
	R.NoL = Clamp(Eta*C.NoL - Projection,0.001,1.0);
	R.VoH = Sat(Eta*C.VoH - Blend);
	R.VoL = 2.0*R.VoH*R.VoH - 1.0;
	R.NoH = C.NoH;
	return R;
}

inline DV3 SimpleClearCoatTransmittance(double NoL,double NoV,double Metallic,DV3 BaseColor)
{
	DV3 T{1.0,1.0,1.0};
	const double Coverage = Clamp(Metallic,0.0,1.0);
	if (Coverage>0.0)
	{
		const double LayerThickness = 1.0;
		const double SafeNoV = (std::max)(NoV,1.e-5);
		const double SafeNoL = (std::max)(NoL,1.e-5);
		const double ThinDistance = LayerThickness*(1.0/SafeNoV+1.0/SafeNoL);
		const DV3 TransColor = BaseColor*(1.0/KPi);
		const double ExtR = -std::log((std::max)(TransColor.X,1.e-4))/(2.0*LayerThickness);
		const double ExtG = -std::log((std::max)(TransColor.Y,1.e-4))/(2.0*LayerThickness);
		const double ExtB = -std::log((std::max)(TransColor.Z,1.e-4))/(2.0*LayerThickness);
		const double Optical = (std::max)(ThinDistance-2.0*LayerThickness,0.0);
		const DV3 Layer{std::exp(-ExtR*Optical),std::exp(-ExtG*Optical),std::exp(-ExtB*Optical)};
		T = Mix(D3(1.0,1.0,1.0),Layer,Coverage);
	}
	return T;
}

inline FLighting ClearCoatBxDF(DV3 N,DV3 V,DV3 L,DV3 Base,double Metallic,double Specular,
	double Roughness,double ClearCoat,double ClearCoatRoughness,bool bEnergy)
{
	FLighting Out;
	const double NoL = Sat(Dot(N,L));
	if (NoL<=0.0) return Out;
	const double Coat = Clamp(ClearCoat,0.0,1.0);
	const double CoatRough = (std::max)(ClearCoatRoughness,0.02);
	const DV3 DiffuseColor = ComputeDiffuseColor(Base,Metallic);
	const DV3 SpecularColor = ComputeF0(Specular,Base,Metallic);
	FBxDFContext C = MakeContext(N,V,L);
	C.NoV = Sat(std::abs(C.NoV)+1.e-5);
	const double F0 = 0.04;
	const double Fc = Pow5(1.0-C.VoH);
	const double F = Fc+(1.0-Fc)*F0;
	const FEnergyTerms EnergyCoat = SpecEnergy(CoatRough,C.NoV,D3(F0,F0,F0),bEnergy);
	const double CoatA2 = GGXAlpha2(CoatRough);
	const double CoatD = D_GGX(CoatA2,C.NoH);
	const double CoatVis = Vis_SmithJointApprox(CoatA2,C.NoV,NoL);
	Out.Specular = Mul(EnergyCoat.W,D3(F,F,F)*(Coat*NoL*CoatD*CoatVis));
	double FresnelCoeff = bEnergy ? EnergyCoat.Preservation : (1.0-F);
	FresnelCoeff *= FresnelCoeff;
	const FBxDFContext Bottom = RefractClearCoatContext(C);
	const FEnergyTerms EnergyBottom = SpecEnergy(Roughness,Bottom.NoV,SpecularColor,bEnergy);
	const DV3 Transmission = SimpleClearCoatTransmittance(Bottom.NoL,Bottom.NoV,Metallic,Base);
	const DV3 DefaultDiffuse = DiffuseColor*((1.0/KPi)*(NoL*EnergyBottom.Preservation));
	const DV3 RefractedDiffuse = Mul(Transmission*FresnelCoeff,DefaultDiffuse);
	Out.Diffuse = Mix(DefaultDiffuse,RefractedDiffuse,Coat);
	const double BottomA2 = GGXAlpha2(Roughness);
	const double D2 = D_GGX(BottomA2,Bottom.NoH);
	const double Vis2 = Vis_SmithJointApprox(BottomA2,Bottom.NoV,NoL);
	const DV3 FBottom = F_Schlick(SpecularColor,Bottom.VoH);
	const DV3 FDefault = F_Schlick(SpecularColor,C.VoH);
	const DV3 CommonSpec = D3(NoL*D2*Vis2,NoL*D2*Vis2,NoL*D2*Vis2);
	Out.Specular += Mul(CommonSpec,Mix(FDefault,Mul(FBottom,Transmission*FresnelCoeff),Coat));
	return Out;
}

inline DV3 AOMultiBounce(DV3 Base,double AO)
{
	const DV3 A = Base*2.0404 - D3(0.3324,0.3324,0.3324);
	const DV3 B = Base*-4.7951 + D3(0.6417,0.6417,0.6417);
	const DV3 C = Base*2.7552 + D3(0.6903,0.6903,0.6903);
	const double SafeAO = Clamp(AO,0.0,1.0);
	const DV3 Fit = ((A*SafeAO+B)*SafeAO+C)*SafeAO;
	return Max(D3(SafeAO,SafeAO,SafeAO),Fit);
}

inline double GetSpecularOcclusion(double NoV,double RoughnessSq,double AO)
{
	const double Base = (std::max)(NoV+AO,0.0);
	const double Exponent = (std::max)(RoughnessSq,0.0);
	const double Power = Exponent>0.0 ? std::pow(Base,Exponent) : 1.0;
	return Sat(Power-1.0+AO);
}

inline DV3 OffSpecularPeakReflectionDir(DV3 N,DV3 R,double Roughness)
{
	const double A = Clamp(Roughness,0.0,1.0)*Clamp(Roughness,0.0,1.0);
	return Mix(N,R,(1.0-A)*(std::sqrt((std::max)(1.0-A,0.0))+A));
}

inline DV3 Reflect(DV3 I,DV3 N) { return I - N*(2.0*Dot(N,I)); }

inline DV3 MaterialIrradiance(DV3 N,DV3 Upper,DV3 Lower)
{
	const double Tx = N.X, Tz = N.Z;
	const double Div = 2.0*(1.0+std::abs(N.Y));
	const double Weight = (Tx*Tx+Tz*Tz)/Div;
	const DV3 Near = N.Y>=0.0 ? Upper : Lower;
	const DV3 Far = N.Y>=0.0 ? Lower : Upper;
	return (Near*(1.0-Weight)+Far*Weight)*KPi;
}

// ---------------------------------------------------------------------------
// CPU Material GBuffer codec (mirrors KMaterialGBufferGlsl.glsl)
// ---------------------------------------------------------------------------
inline double SrgbToLinear(double C)
{
	if (C>0.04045) return std::pow(std::abs(C)*(1.0/1.055)+0.0521327,2.4);
	return C*(1.0/12.92);
}
inline double LinearToSrgb(double X)
{
	if (X<0.00313067) return X*12.92;
	return std::pow(X,1.0/2.4)*1.055-0.055;
}
inline double HalfToDouble(U32 H)
{
	const U32 Sign = (H>>15)&1u;
	const U32 Exp = (H>>10)&0x1fu;
	const U32 Mant = H&0x3ffu;
	double V;
	if (Exp==0u) V = std::ldexp(static_cast<double>(Mant),-24);
	else if (Exp==31u) V = Mant ? std::numeric_limits<double>::quiet_NaN()
		: std::numeric_limits<double>::infinity();
	else V = std::ldexp(1.0+static_cast<double>(Mant)/1024.0,static_cast<int>(Exp)-15);
	return Sign ? -V : V;
}
inline double Snorm16(U32 Bits)
{
	const int Value = static_cast<int>(static_cast<std::int16_t>(static_cast<std::uint16_t>(Bits)));
	return Value==-32768 ? -1.0 : static_cast<double>(Value)/32767.0;
}
inline DV3 OctDecode(U32 Packed)
{
	const double X = Snorm16(Packed&0xffffu);
	const double Y = Snorm16((Packed>>16)&0xffffu);
	DV3 N{X,Y,1.0-std::abs(X)-std::abs(Y)};
	const double T = (std::max)(-N.Z,0.0);
	N.X += (X>=0.0 ? -T : T);
	N.Y += (Y>=0.0 ? -T : T);
	return Normalize(N);
}

struct DMaterial
{
	DV3 Base{};
	double MaterialAO{1.0}, Metallic{}, Specular{}, Roughness{};
	U32 Model{};
	DV3 Normal{0.0,0.0,1.0};
	DV3 Emissive{};
	double Custom0{}, Custom1{}, Custom2{}, Custom3{};
	U32 Flags{};
};

inline DMaterial DecodeMaterial(const U32* G)
{
	DMaterial M;
	const U32 X = G[0];
	M.Base = D3(SrgbToLinear(static_cast<double>(X&255u)/255.0),
		SrgbToLinear(static_cast<double>((X>>8)&255u)/255.0),
		SrgbToLinear(static_cast<double>((X>>16)&255u)/255.0));
	M.MaterialAO = static_cast<double>((X>>24)&255u)/255.0;
	const U32 Y = G[1];
	M.Metallic = static_cast<double>(Y&255u)/255.0;
	M.Specular = static_cast<double>((Y>>8)&255u)/255.0;
	M.Roughness = static_cast<double>((Y>>16)&255u)/255.0;
	M.Model = ((Y>>24)&255u)&15u;
	M.Normal = OctDecode(G[2]);
	const U32 Em0 = G[3], Em1 = G[4], C12 = G[5], C3 = G[6];
	M.Emissive = D3(HalfToDouble(Em0&0xffffu),HalfToDouble((Em0>>16)&0xffffu),
		HalfToDouble(Em1&0xffffu));
	M.Custom0 = HalfToDouble((Em1>>16)&0xffffu);
	M.Custom1 = HalfToDouble(C12&0xffffu);
	M.Custom2 = HalfToDouble((C12>>16)&0xffffu);
	M.Custom3 = HalfToDouble(C3&0xffffu);
	M.Flags = G[7];
	return M;
}

inline float ReadF32(U32 Word) { return std::bit_cast<float>(Word); }

// ---------------------------------------------------------------------------
// CPU texture sampling (bilinear mip zero, mirroring vtFilter)
// ---------------------------------------------------------------------------
struct FTexSample
{
	double R{}, G{}, B{}, A{};
};

inline FTexSample SampleLayer(const std::array<std::byte,8*8*4>& Pixels,double U,double V,bool bSrgb)
{
	constexpr int W = 8, H = 8;
	const double Fx = U*W - 0.5;
	const double Fy = V*H - 0.5;
	const int X0 = static_cast<int>(std::floor(Fx));
	const int Y0 = static_cast<int>(std::floor(Fy));
	const double Wx = Fx - std::floor(Fx);
	const double Wy = Fy - std::floor(Fy);
	const auto At = [&](int X,int Y)
	{
		const int Cx = X<0 ? 0 : (X>=W ? W-1 : X);
		const int Cy = Y<0 ? 0 : (Y>=H ? H-1 : Y);
		const auto* P = Pixels.data()+4*(Cy*W+Cx);
		const auto Ch = [&](U32 C) { return static_cast<double>(std::to_integer<unsigned>(P[C]))/255.0; };
		FTexSample S;
		if (bSrgb)
		{
			S.R = SrgbToLinear(Ch(0));
			S.G = SrgbToLinear(Ch(1));
			S.B = SrgbToLinear(Ch(2));
		}
		else
		{
			S.R = Ch(0); S.G = Ch(1); S.B = Ch(2);
		}
		S.A = Ch(3);
		return S;
	};
	const FTexSample C0 = At(X0,Y0), C1 = At(X0+1,Y0), C2 = At(X0,Y0+1), C3 = At(X0+1,Y0+1);
	FTexSample O;
	O.R = Mix(Mix(C0.R,C1.R,Wx),Mix(C2.R,C3.R,Wx),Wy);
	O.G = Mix(Mix(C0.G,C1.G,Wx),Mix(C2.G,C3.G,Wx),Wy);
	O.B = Mix(Mix(C0.B,C1.B,Wx),Mix(C2.B,C3.B,Wx),Wy);
	O.A = Mix(Mix(C0.A,C1.A,Wx),Mix(C2.A,C3.A,Wx),Wy);
	return O;
}

// ---------------------------------------------------------------------------
// Shading dispatch matching KDirectLightGlsl.glsl / KIndirectEvaluateGlsl.glsl
// ---------------------------------------------------------------------------
inline DV3 BxDFTotal(const DMaterial& M,DV3 V,DV3 L)
{
	if (M.Model==5u) return {};
	const DV3 N = Normalize(M.Normal);
	const bool bEnergy = (M.Flags&256u)!=0u;
	FLighting Lighting;
	if (M.Model==2u)
	{
		const DV3 Subsurface{M.Custom1,M.Custom2,M.Custom3};
		Lighting = TwoSidedFoliageBxDF(N,V,L,M.Base,M.Metallic,M.Specular,M.Roughness,
			Subsurface,M.Custom0,bEnergy);
	}
	else if ((M.Flags&64u)!=0u && M.Custom0>0.0)
	{
		Lighting = ClearCoatBxDF(N,V,L,M.Base,M.Metallic,M.Specular,M.Roughness,M.Custom0,
			M.Custom1,bEnergy);
	}
	else
	{
		Lighting = DefaultLitBxDF(N,V,L,M.Base,M.Metallic,M.Specular,M.Roughness,bEnergy);
	}
	return Lighting.Diffuse+Lighting.Specular+Lighting.Transmission;
}

inline DV3 DirectTerm(const DMaterial& M,const U32* S,DV3 Axis,DV3 Radiance,U32 Flags)
{
	if ((Flags&33u)!=33u) return {};
	const DV3 Point{ReadF32(S[0]),ReadF32(S[1]),ReadF32(S[2])};
	const DV3 V = Normalize(Point*-1.0);
	const DV3 L = Axis*-1.0;
	return Mul(BxDFTotal(M,V,L),Radiance);
}

inline DV3 IndirectTerm(const DMaterial& M,const U32* S,DV3 Upper,DV3 Lower,bool Present,U32 Flags)
{
	if ((Flags&33u)!=33u || M.Model==5u || !Present) return {};
	const DV3 Point{ReadF32(S[0]),ReadF32(S[1]),ReadF32(S[2])};
	const DV3 V = Normalize(Point*-1.0);
	const DV3 N = Normalize(M.Normal);
	const double CombinedAO = Sat(M.MaterialAO);
	const DV3 SkyIrr = MaterialIrradiance(N,Upper,Lower);
	const DV3 DiffuseColor = ComputeDiffuseColor(M.Base,M.Metallic);
	const DV3 DiffuseAO = AOMultiBounce(M.Base,CombinedAO);
	DV3 Indirect = Mul(Mul(SkyIrr*(1.0/KPi),DiffuseColor),DiffuseAO);
	if (M.Model==2u)
	{
		const DV3 BackIrr = MaterialIrradiance(-N,Upper,Lower);
		const DV3 Subsurface{M.Custom1,M.Custom2,M.Custom3};
		Indirect += Mul(Mul(BackIrr*(1.0/KPi),Subsurface*Sat(M.Custom0)),DiffuseAO);
	}
	DV3 R = Reflect(V*-1.0,N);
	R = OffSpecularPeakReflectionDir(N,R,M.Roughness);
	const DV3 EnvRadiance = Mix(Lower,Upper,Clamp(R.Y*0.5+0.5,0.0,1.0));
	const double NoV = Sat(std::abs(Dot(N,V))+1.e-5);
	const double SpecOcc = GetSpecularOcclusion(NoV,M.Roughness*M.Roughness,CombinedAO);
	const DV3 SpecularColor = ComputeF0(M.Specular,M.Base,M.Metallic);
	const bool bEnergy = (M.Flags&256u)!=0u;
	DV3 EnvBrdf = EnvBRDFApprox(SpecularColor,M.Roughness,NoV);
	const FEnergyTerms En = SpecEnergy(M.Roughness,NoV,SpecularColor,bEnergy);
	EnvBrdf = Mul(EnvBrdf,En.W);
	DV3 Specular = Mul(Mul(EnvRadiance,EnvBrdf),AOMultiBounce(SpecularColor,SpecOcc));
	if ((M.Flags&64u)!=0u && M.Custom0>0.0)
	{
		const double ClearCoat = Clamp(M.Custom0,0.0,1.0);
		const double CoatRoughness = (std::max)(M.Custom1,0.02);
		const DV3 CoatBrdf = EnvBRDFApprox(D3(0.04,0.04,0.04),CoatRoughness,NoV);
		const double CoatFresnel = CoatBrdf.X;
		const double MixFactor = Mix(1.0,1.0-CoatFresnel,ClearCoat);
		Specular = Mul(Specular,D3(MixFactor,MixFactor,MixFactor));
		Specular += Mul(Mul(EnvRadiance,CoatBrdf),D3(SpecOcc,SpecOcc,SpecOcc))*ClearCoat;
	}
	return Max(Indirect+Specular,D3(0.0,0.0,0.0));
}

inline bool NearD(double Actual,double Expected,double Rel=3.e-3,double Abs=2.e-6)
{
	return std::isfinite(Actual) && std::abs(Actual-Expected)<=Rel*std::abs(Expected)+Abs;
}

inline DV3 LightAxis(const FLight& L)
{
	const double X = L.Direction.X, Y = L.Direction.Y, Z = L.Direction.Z;
	const double Len = std::sqrt(X*X+Y*Y+Z*Z);
	return D3(static_cast<double>(static_cast<float>(X/Len)),
		static_cast<double>(static_cast<float>(Y/Len)),
		static_cast<double>(static_cast<float>(Z/Len)));
}

inline DV3 LightRadiance(const FLight& L)
{
	const double Resolved = static_cast<double>(static_cast<float>(L.Intensity));
	return D3(static_cast<double>(L.Color.X),static_cast<double>(L.Color.Y),
		static_cast<double>(L.Color.Z))*Resolved;
}

// ---------------------------------------------------------------------------
// Test textures and catalogs
// ---------------------------------------------------------------------------
enum ELayer : U32
{
	LayerAlbedo,
	LayerNormalFlat,
	LayerNormalTilt,
	LayerOrm,
	LayerAo,
	LayerEmissive,
	LayerOrmDielectric,
	LayerCount
};

inline FCatalog BaseCatalog()
{
	FCatalog C = Catalog(false);
	for (auto& M : C.Materials) M = FMaterial{};
	return C;
}

inline U32 AddMaterial(FCatalog& C,const FMaterial& M)
{
	const U32 Index = static_cast<U32>(C.Materials.size());
	C.Materials.push_back(M);
	C.BindingSets.push_back({0,{{7u,Index,{33u,Index}}}});
	return Index;
}

inline GH::FHierarchy TangentSheet()
{
	auto Mesh = Quad();
	auto& Section = Mesh.Leaves.Sections.front();
	Section.StreamMask = Section.SourceFlags = 7;
	for (auto& V : Mesh.Clusters[0].Vertices)
	{
		V.Normal = {0,0,1};
		V.Tangent = {1,0,0,1};
	}
	return Mesh;
}

// ---------------------------------------------------------------------------
// Device fixture: the real GpuScene fixture plus the material publication.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Device fixture: the real GpuScene fixture plus the material publication.
// The shared DirectLighting FDevice is final, so the material state wraps it
// with free functions instead of inheritance.
// ---------------------------------------------------------------------------
struct FMaterialState
{
	std::unique_ptr<ISurfaceMaterial> Evaluator;
	FMaterialGBufferFrame Frame;
	FMaterialGBufferResult Result;
	FPbrShadingDesc Desc{};
	std::array<std::array<std::byte,8*8*4>,LayerCount> Texels{};
	bool First{true};
};

void FillTextures(FMaterialState& M)
{
	for (U32 Y=0; Y<8; ++Y)
		for (U32 X=0; X<8; ++X)
		{
			const U32 P = 4*(Y*8+X);
			const auto Set = [&](U32 Layer,U32 R,U32 G,U32 B,U32 A)
			{
				M.Texels[Layer][P+0] = static_cast<std::byte>(R);
				M.Texels[Layer][P+1] = static_cast<std::byte>(G);
				M.Texels[Layer][P+2] = static_cast<std::byte>(B);
				M.Texels[Layer][P+3] = static_cast<std::byte>(A);
			};
			const bool bWarm = X<4;
			Set(LayerAlbedo,bWarm?186u:32u,64u,bWarm?32u:186u,255u);
			Set(LayerNormalFlat,128u,128u,255u,255u);
			Set(LayerNormalTilt,219u,128u,216u,255u);
			Set(LayerOrm,128u,204u,255u,255u);
			Set(LayerAo,64u,0u,0u,255u);
			Set(LayerEmissive,bWarm?64u:192u,128u,bWarm?192u:64u,255u);
			Set(LayerOrmDielectric,64u,128u,0u,255u);
		}
}

bool RegisterTextures(FDevice& F,FMaterialState& M)
{
	FillTextures(M);
	TB::FInput Input;
	Input.Width = Input.Height = 8;
	Input.StorageType = TB::EStorageType::Resident;
	Input.AddressU = Input.AddressV = TB::EAddressType::Clamp;
	Input.Layers = {
		{TB::ESemanticType::ColorSrgb,0.0f,std::span<const std::byte>(M.Texels[LayerAlbedo])},
		{TB::ESemanticType::Normal,0.0f,std::span<const std::byte>(M.Texels[LayerNormalFlat])},
		{TB::ESemanticType::Normal,0.0f,std::span<const std::byte>(M.Texels[LayerNormalTilt])},
		{TB::ESemanticType::Data,0.0f,std::span<const std::byte>(M.Texels[LayerOrm])},
		{TB::ESemanticType::Data,0.0f,std::span<const std::byte>(M.Texels[LayerAo])},
		{TB::ESemanticType::ColorLinear,0.0f,std::span<const std::byte>(M.Texels[LayerEmissive])},
		{TB::ESemanticType::Data,0.0f,std::span<const std::byte>(M.Texels[LayerOrmDielectric])},
	};
	FVirtualResourceCache Cache(F.Temp.Get());
	auto Reader = std::make_shared<FVirtualResourceReader>();
	auto TexDirectory = std::make_shared<TB::FDirectory>();
	FVirtualResourceId Id;
	std::vector<std::byte> Bytes;
	if (!TB::Build(Input,Bytes) || !TB::Identity(Input,Id) ||
		Cache.Publish(Id,Bytes)!=EVirtualResourcePublication::Published ||
		!Cache.OpenVerified(Id,*Reader) ||
		!TB::DecodeDirectory(*Reader->GetDirectory(),*TexDirectory)) return false;
	TextureGpu::FStreamResource Resource{Generation,Reader,TexDirectory,{}};
	F.Data.resize(TexDirectory->Pages.size());
	const U32 Pages = static_cast<U32>(F.Data.size());
	for (U32 I=0; I<Pages; ++I)
	{
		if (!Reader->ReadPage(I+1,F.Data[I])) return false;
		Resource.Pinned.push_back({I+1,F.Data[I]});
		F.Pinned.push_back({0,I+1,I,Generation,F.Data[I]});
	}
	auto* Service = GetService<TextureGpu::ITextureGpu>();
	if (!Service) return false;
	F.Images = Service->CreateResidency();
	return F.Images && F.Images->Initialize(std::span(&Resource,1),Pages,Pages,0,F.Error);
}

bool StartMaterial(FDevice& F,FMaterialState& M,Test::FCaseContext& Context,bool Textured,U32 Capacity,
	const GH::FHierarchy& Mesh,const FCatalog* Custom)
{
	const FVirtualResourceId Dag{GH::KProducerType,GH::KVersion,
		ComputeSha256(std::as_bytes(std::span(&Session,1)))};
	if (!F.Open(Context,Mesh,Dag,Generation,1,Textured) || (Textured && !RegisterTextures(F,M))) return false;
	F.Raster = GetService<IGpuScene>()->CreateDepthRaster();
	F.TaskCapacity = Capacity;
	const U32 Instances = Custom ? static_cast<U32>(Custom->Instances.size()) : 2u;
	const FViewBudget Budget{Instances,Instances,0,
		Instances*static_cast<U32>(F.Directory->Nodes.size()),F.ShadowCasters,F.VirtualShadowMap};
	return F.Raster && F.Scene->Initialize(Custom ? *Custom : Catalog(Textured),Instances,0,F.Error) &&
		F.Factory->InitializeView(Capacity,true,Budget,F.Error) &&
		F.Raster->Initialize(F.MaxPixels,true,0,F.Error,F.Sequence ? Capacity : 0,F.RasterType,Capacity);
}

bool EnableMaterial(FDevice& F,FMaterialState& M,Test::FCaseContext& Context,const FCatalog& Custom,
	bool Textured,const GH::FHierarchy& Mesh=Sheet())
{
	F.ShadowCasters = true;
	F.MaxPixels = Area;
	F.VirtualShadowMap = F.Vsm.Pages!=0;
	F.RasterType = ERasterType::Hybrid;
	if (!StartMaterial(F,M,Context,Textured,2,Mesh,&Custom)) return false;
	auto* Gpu = GetService<IGpuScene>();
	F.Table = Gpu->CreateLightScene();
	F.Grid = Gpu->CreateLightGrid();
	F.Resolver = Gpu->CreateSurfaceResolve();
	F.Direct = Gpu->CreateDirectLighting();
	M.Evaluator = Gpu->CreateSurfaceMaterial();
	if (!F.Table || !F.Grid || !F.Resolver || !F.Direct || !M.Evaluator ||
		!F.Table->Initialize(MaxLights,F.Error) ||
		!F.Grid->Initialize(F.MaxPixels,MaxLights,8,true,F.Error) ||
		!F.Resolver->Initialize(F.MaxPixels,true,0,F.Error) ||
		!F.Direct->Initialize(F.MaxPixels,true,F.Error,F.ShadowCasters ? MaxLights : 0,F.Vsm) ||
		!M.Evaluator->Initialize(F.MaxPixels,true,F.Error)) return false;
	if (F.Sky)
	{
		F.Indirect = Gpu->CreateIndirectLighting();
		if (!F.Indirect || !F.Indirect->Initialize(F.MaxPixels,true,F.Error)) return false;
	}
	F.ConsumerPlan = SurfacePlan(Eye.Width,Eye.Height,F.ShadowCasters);
	for (const auto& P : {LightScenePlan(MaxLights),LightGridPlan(),
		DirectMaterialPlan(F.ShadowCasters,F.Vsm),F.Sky ? IndirectPlan() : FRDGPlan{}})
	{
		F.ConsumerPlan.Buffers += P.Buffers;
		F.ConsumerPlan.Textures += P.Textures;
		F.ConsumerPlan.Passes += P.Passes;
	}
	const auto Material = MaterialPlan(true);
	F.ConsumerPlan.Buffers += Material.Buffers;
	F.ConsumerPlan.Passes += Material.Passes;
	M.Desc = {};
	M.Desc.Enabled = true;
	F.AfterDepth = [Dev=&F,State=&M](IRDGBuilder& G,std::size_t Slot,FView View,FDepthFrame D,bool Inspect)
	{
		Dev->Work = {};
		if (!Dev->Table->Record(G,Slot,Dev->Frame.Scene,Dev->Sources,Dev->Work.Lights,Dev->Error) ||
			!Dev->Grid->Record(G,Slot,Dev->Work.Lights,View,D,Inspect,Dev->Work.Grid,Dev->Error) ||
			!Dev->Resolver->Record(G,Slot,View,D,Inspect,Dev->Work.Surface,Dev->Error) ||
			!State->Evaluator->Record(G,Slot,View,D,Dev->Work.Surface,State->Desc,Inspect,
				State->Frame,Dev->Error) ||
			!Dev->Direct->RecordWithMaterial(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,
				Dev->Work.Surface,&State->Frame,State->Desc,Inspect,Dev->Work.Direct,Dev->Error))
			return false;
		if (!Dev->Indirect) return true;
		return Dev->Indirect->RecordWithMaterial(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,
			Dev->Work.Surface,Dev->Work.Direct,*Dev->Sky,nullptr,&State->Frame,State->Desc,Inspect,
			Dev->Work.Indirect,Dev->Error);
	};
	M.First = true;
	return true;
}

bool ReadAllMaterial(FDevice& F,FMaterialState& M,const FFrame& Base,const FDepthFrame& D,
	const FInputs& I,const FRHIFrameReceipt& R)
{
	// Finish/Drain happens inside the shared readback. The material readback
	// ring must only be retired after that completion.
	const bool BaseOK = F.ReadAll(Base,D,I,R);
	const std::string BaseError = F.Error;
	const bool MaterialOK = M.Evaluator && M.Frame.Readback.Generation &&
		M.Evaluator->Ready(M.Frame) && M.Evaluator->Matches(M.Frame,R) &&
		M.Evaluator->Consume(M.Frame,M.Result,F.Error);
	if (!BaseOK) F.Error = BaseError;
	return BaseOK && MaterialOK;
}

bool RunMaterial(FDevice& F,FMaterialState& M,const FBatch& Batch,FView V=Eye,EMode Mode=EMode::Inspect)
{
	return F.Submit(Batch,V,Mode) && ReadAllMaterial(F,M,F.Frame,F.Depth,F.Work,F.Receipt);
}

bool RunMaterialBinding(FDevice& F,FMaterialState& M,U32 Binding,FView V=Eye,EMode Mode=EMode::Inspect)
{
	FBatch Batch{};
	Batch.Session = Session;
	Batch.Rebuild = M.First;
	Batch.Changes.push_back(Plane(0,static_cast<EBindingType>(Binding),2));
	M.First = false;
	return RunMaterial(F,M,Batch,V,Mode);
}

void CloseMaterial(FDevice& F,FMaterialState& M,Test::FCaseContext& Context)
{
	MAHO_TEST_CHECK(Context,F.Drain());
	if (M.Evaluator)
	{
		MAHO_TEST_CHECK(Context,M.Evaluator->Close());
		M.Evaluator.reset();
	}
	F.Close(Context);
}

// ---------------------------------------------------------------------------
// Frame oracle: checks every pixel of the real device outputs.
// ---------------------------------------------------------------------------
void CheckFrameOracle(Test::FCaseContext& Context,FDevice& F,FMaterialState& MS,const FLight* Light,
	const FSkySource& Sky,double Rel=3.e-3,double Abs=2.e-6)
{
	MAHO_TEST_CHECK(Context,MS.Result.Version==1 && MS.Result.View==Eye.View &&
		MS.Result.Width==Eye.Width && MS.Result.Height==Eye.Height &&
		MS.Result.SceneSnapshot==F.Surface.SceneSnapshot &&
		MS.Result.GeometrySnapshot==F.Surface.GeometrySnapshot &&
		MS.Result.TextureSnapshot==F.Surface.TextureSnapshot &&
		MS.Result.Covered==F.Surface.Covered && MS.Result.Background==F.Surface.Background &&
		MS.Result.GBuffer.size()==static_cast<std::size_t>(Area)*8);
	MAHO_TEST_CHECK(Context,F.Value.ShadowTerms.size()==F.Value.Terms.size() &&
		F.Value.ShadowTerms==F.Value.Terms);
	MAHO_TEST_CHECK(Context,F.Value.ShadowPixels.size()==F.Value.Pixels.size() &&
		F.Value.ShadowPixels==F.Value.Pixels);
	const DV3 Axis = Light ? LightAxis(*Light) : DV3{0.0,0.0,1.0};
	const DV3 Radiance = Light ? LightRadiance(*Light) : DV3{};
	const DV3 Upper = Sky.Present
		? D3(static_cast<double>(Sky.Color.X),static_cast<double>(Sky.Color.Y),
			static_cast<double>(Sky.Color.Z))*static_cast<double>(Sky.Intensity)
		: DV3{};
	const DV3 Lower = Sky.Present
		? D3(static_cast<double>(Sky.Lower.X),static_cast<double>(Sky.Lower.Y),
			static_cast<double>(Sky.Lower.Z))
		: DV3{};
	for (U32 I=0; I<Area; ++I)
	{
		const U32* S = F.Surface.Pixels.data()+8*I;
		const U32* G = MS.Result.GBuffer.data()+8*I;
		const DMaterial M = DecodeMaterial(G);
		const U32 Flags = S[6]&47u;
		const DV3 Term = DirectTerm(M,S,Axis,Radiance,Flags);
		const bool Positive = Term.X>0.0 || Term.Y>0.0 || Term.Z>0.0;
		const U32 Count = Positive ? 1u : 0u;
		const U32* T = F.Value.Terms.data()+8*I;
		const U32* P = F.Value.Pixels.data()+4*I;
		MAHO_TEST_CHECK(Context,T[3]==Flags && T[7]==Count);
		MAHO_TEST_CHECK(Context,NearD(ReadF32(T[0]),Term.X,Rel,Abs) &&
			NearD(ReadF32(T[1]),Term.Y,Rel,Abs) && NearD(ReadF32(T[2]),Term.Z,Rel,Abs) &&
			NearD(ReadF32(T[4]),0.0,Rel,Abs) && NearD(ReadF32(T[5]),0.0,Rel,Abs) &&
			NearD(ReadF32(T[6]),0.0,Rel,Abs));
		MAHO_TEST_CHECK(Context,P[3]==Flags && NearD(ReadF32(P[0]),Term.X,Rel,Abs) &&
			NearD(ReadF32(P[1]),Term.Y,Rel,Abs) && NearD(ReadF32(P[2]),Term.Z,Rel,Abs));
		const DV3 Irr = IndirectTerm(M,S,Upper,Lower,Sky.Present,Flags);
		const U32* E = F.Environment.Irradiance.data()+4*I;
		const U32* Q = F.Environment.Pixels.data()+4*I;
		const DV3 Emissive = ((Flags&32u)!=0u && (M.Flags&1u)!=0u) ? M.Emissive : DV3{};
		MAHO_TEST_CHECK(Context,E[3]==Flags && Q[3]==Flags);
		MAHO_TEST_CHECK(Context,NearD(ReadF32(E[0]),Irr.X,Rel,Abs) &&
			NearD(ReadF32(E[1]),Irr.Y,Rel,Abs) && NearD(ReadF32(E[2]),Irr.Z,Rel,Abs));
		MAHO_TEST_CHECK(Context,NearD(ReadF32(Q[0]),Term.X+Irr.X+Emissive.X,Rel,Abs) &&
			NearD(ReadF32(Q[1]),Term.Y+Irr.Y+Emissive.Y,Rel,Abs) &&
			NearD(ReadF32(Q[2]),Term.Z+Irr.Z+Emissive.Z,Rel,Abs));
	}
}

// ---------------------------------------------------------------------------
// Legacy path vs disabled material wrapper (byte identity)
// ---------------------------------------------------------------------------
bool EnableLegacy(FDevice& F,Test::FCaseContext& Context,const FCatalog& C,bool& Wrapper)
{
	if (!F.Enable(Context,8,Sheet(),false,1,&C)) return false;
	FDevice* Dev = &F;
	bool* Flag = &Wrapper;
	F.AfterDepth = [Dev,Flag](IRDGBuilder& G,std::size_t Slot,FView View,FDepthFrame D,bool Inspect)
	{
		Dev->Work = {};
		if (!Dev->Table->Record(G,Slot,Dev->Frame.Scene,Dev->Sources,Dev->Work.Lights,Dev->Error) ||
			!Dev->Grid->Record(G,Slot,Dev->Work.Lights,View,D,Inspect,Dev->Work.Grid,Dev->Error) ||
			!Dev->Resolver->Record(G,Slot,View,D,Inspect,Dev->Work.Surface,Dev->Error)) return false;
		FMaterialGBufferFrame Inactive{};
		Inactive.Desc = FPbrShadingDesc{};
		if (*Flag)
		{
			if (!Dev->Direct->RecordWithMaterial(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,
				Dev->Work.Surface,&Inactive,Inactive.Desc,Inspect,Dev->Work.Direct,Dev->Error))
				return false;
			if (!Dev->Indirect) return true;
			return Dev->Indirect->RecordWithMaterial(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,
				Dev->Work.Surface,Dev->Work.Direct,*Dev->Sky,nullptr,&Inactive,Inactive.Desc,Inspect,
				Dev->Work.Indirect,Dev->Error);
		}
		if (!Dev->Direct->Record(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,Dev->Work.Surface,
			Inspect,Dev->Work.Direct,Dev->Error)) return false;
		if (!Dev->Indirect) return true;
		return Dev->Indirect->Record(G,Slot,View,D,Dev->Work.Lights,Dev->Work.Grid,Dev->Work.Surface,
			Dev->Work.Direct,*Dev->Sky,Inspect,Dev->Work.Indirect,Dev->Error);
	};
	return true;
}
void LegacyByteIdentical(Test::FCaseContext& Context)
{
	FSkySource Sky{1,true,{0.75f,0.25f,0.5f},{0.1f,0.2f,0.3f},2.0f};
	FCatalog C = BaseCatalog();
	FMaterial& M = C.Materials[0];
	M.BaseColor = {0.1f,0.2f,0.3f,1.0f};
	M.Roughness = 0.2f; M.Metallic = 1.0f; M.Specular = 0.3f;
	M.Emissive = {0.5f,0.25f,0.125f}; M.EmissiveIntensity = 2.0f;
	M.ShadingModelType = 5u; M.ClearCoat = 0.75f; M.ClearCoatRoughness = 0.05f;
	M.SubsurfaceColor = {0.2f,0.4f,0.6f}; M.SubsurfaceOpacity = 0.5f;
	FDevice F; bool Wrapper=false;
	F.ShadowCasters = true;
	F.Sky = Sky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableLegacy(F,Context,C,Wrapper),F.Error);
	FLight Light = Lamp(0);
	Light.Direction = {0,0,-1};
	Light.Intensity = 2.0f;
	Light.Color = {0.25f,0.5f,0.75f};
	F.Sources = {Light};
	Wrapper = true;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	const auto SurfaceA = F.Surface.Pixels;
	const auto TermsA = F.Value.Terms;
	const auto PixelsA = F.Value.Pixels;
	const auto ShadowTermsA = F.Value.ShadowTerms;
	const auto ShadowPixelsA = F.Value.ShadowPixels;
	const auto IrradianceA = F.Environment.Irradiance;
	const auto IndirectPixelsA = F.Environment.Pixels;
	Wrapper = false;
	MAHO_TEST_REQUIRE_MSG(Context,F.Run(Initial()),F.Error);
	MAHO_TEST_CHECK(Context,F.Surface.Pixels==SurfaceA && F.Value.Terms==TermsA &&
		F.Value.Pixels==PixelsA && F.Value.ShadowTerms==ShadowTermsA &&
		F.Value.ShadowPixels==ShadowPixelsA && F.Environment.Irradiance==IrradianceA &&
		F.Environment.Pixels==IndirectPixelsA);
	const double White[3] = {0.25*2.0,0.5*2.0,0.75*2.0};
	const double Upper[3] = {0.75*2.0,0.25*2.0,0.5*2.0};
	const double Lower[3] = {0.1,0.2,0.3};
	for (U32 I=0; I<Area; ++I)
	{
		const auto* T = F.Value.Terms.data()+8*I;
		const auto* P = F.Value.Pixels.data()+4*I;
		const auto* S = F.Surface.Pixels.data()+8*I;
		const auto* E = F.Environment.Irradiance.data()+4*I;
		const auto* Q = F.Environment.Pixels.data()+4*I;
		const U32 Flags = S[6]&47u;
		MAHO_TEST_CHECK(Context,T[3]==Flags && T[7]==1u && !T[4] && !T[5] && !T[6]);
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const double SkyIrradiance = (Upper[Channel]+Lower[Channel])*KPi/2.0;
			MAHO_TEST_CHECK(Context,NearD(ReadF32(T[Channel]),White[Channel]) &&
				NearD(ReadF32(P[Channel]),White[Channel]) &&
				NearD(ReadF32(E[Channel]),SkyIrradiance) &&
				NearD(ReadF32(Q[Channel]),White[Channel]+SkyIrradiance));
		}
		MAHO_TEST_CHECK(Context,P[3]==Flags && E[3]==Flags && Q[3]==P[3]);
	}
	F.Close(Context);
}

// ---------------------------------------------------------------------------
// sRGB albedo texture modulated by a non-white BaseColor factor
// ---------------------------------------------------------------------------
void AlbedoTextureModulation(Test::FCaseContext& Context)
{
	FSkySource Sky{1,true,{0.5f,0.6f,0.7f},{0.1f,0.15f,0.2f},1.5f};
	FCatalog C = BaseCatalog();
	FMaterial& M = C.Materials[0];
	M.BaseColor = {0.8f,0.6f,0.4f,1.0f};
	M.Roughness = 0.6f; M.Metallic = 0.0f; M.Specular = 0.5f;
	M.Textures[0] = {0u,LayerAlbedo,Generation};
	FDevice F; FMaterialState MS;
	F.Sky = Sky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableMaterial(F,MS,Context,C,true,Sheet()),F.Error);
	FLight Light = Lamp(0);
	Light.Direction = {0,0,-1};
	Light.Intensity = 1.0f;
	F.Sources = {Light};
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,0),F.Error);
	MAHO_TEST_CHECK(Context,MS.Result.Covered==Area && MS.Result.Background==0 &&
		MS.Result.NormalMapped==0 && MS.Result.OrmSampled==0 &&
		MS.Result.EmissiveLit==0 && MS.Result.FoliagePixels==0 &&
		MS.Result.ClearCoatPixels==0 && MS.Result.RoleSamples[0]==Area &&
		MS.Result.TextureSamples==Area && MS.Result.TextureMisses==0);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	double LeftRed=0,LeftBlue=0,RightRed=0,RightBlue=0;
	U32 Left=0,Right=0;
	for (U32 Y=0; Y<Eye.Height; ++Y)
		for (U32 X=0; X<Eye.Width; ++X)
		{
			const U32 I = Y*Eye.Width+X;
			const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*I);
			const double U = (static_cast<double>(X)+0.5)/static_cast<double>(Eye.Width);
			const double V = (static_cast<double>(Y)+0.5)/static_cast<double>(Eye.Height);
			const FTexSample T = SampleLayer(MS.Texels[LayerAlbedo],U,V,true);
			const DV3 Expected = Sat(D3(0.8*T.R,0.6*T.G,0.4*T.B));
			MAHO_TEST_CHECK(Context,NearD(D.Base.X,Expected.X,0.01,0.004) &&
				NearD(D.Base.Y,Expected.Y,0.01,0.004) && NearD(D.Base.Z,Expected.Z,0.01,0.004));
			MAHO_TEST_CHECK(Context,NearD(D.Roughness,0.6,1.e-3,1.e-4) &&
				NearD(D.Metallic,0.0,0.0,1.e-4) && NearD(D.MaterialAO,1.0,0.0,1.e-4) &&
				D.Model==0u && (D.Flags&1u)!=0u && (D.Flags&2u)!=0u &&
				(D.Flags&8u)==0u && (D.Flags&16u)==0u && (D.Flags&32u)==0u &&
				(D.Flags&64u)==0u && (D.Flags&128u)==0u && (D.Flags&256u)!=0u);
			if (X<8) { LeftRed+=D.Base.X; LeftBlue+=D.Base.Z; ++Left; }
			else if (X>8) { RightRed+=D.Base.X; RightBlue+=D.Base.Z; ++Right; }
		}
	MAHO_TEST_REQUIRE(Context,Left>0 && Right>0);
	MAHO_TEST_CHECK(Context,LeftRed/Left>2.0*(RightRed/Right) &&
		RightBlue/Right>2.0*(LeftBlue/Left));
	CloseMaterial(F,MS,Context);
}

// ---------------------------------------------------------------------------
// Tangent-space normal map decoded through the real authored TBN
// ---------------------------------------------------------------------------
void NormalMapPerturbation(Test::FCaseContext& Context)
{
	FSkySource Sky{1};
	FCatalog C = BaseCatalog();
	FMaterial Flat;
	Flat.BaseColor = {0.8f,0.8f,0.8f,1.0f};
	Flat.Roughness = 0.5f; Flat.Metallic = 0.0f; Flat.Specular = 0.5f;
	Flat.Textures[1] = {0u,LayerNormalFlat,Generation};
	C.Materials[0] = Flat;
	FMaterial Tilt = Flat;
	Tilt.Textures[1] = {0u,LayerNormalTilt,Generation};
	C.Materials[1] = Tilt;
	FDevice F; FMaterialState MS;
	F.Sky = Sky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableMaterial(F,MS,Context,C,true,TangentSheet()),F.Error);
	FLight Light = Lamp(0);
	Light.Direction = {-1,0,-1};
	Light.Intensity = 2.0f;
	Light.Color = {1.0f,0.9f,0.8f};
	F.Sources = {Light};
	std::vector<DV3> FlatNormals, TiltNormals;
	std::vector<U32> FlatPixels, TiltPixels;
	const auto CheckRun = [&](const std::array<std::byte,8*8*4>& Layer,std::vector<DV3>& Normals,
		std::vector<U32>& Pixels)
	{
		MAHO_TEST_CHECK(Context,F.Surface.WithTangent==Area && MS.Result.NormalMapped==Area &&
			MS.Result.RoleSamples[1]==Area && MS.Result.Covered==Area);
		CheckFrameOracle(Context,F,MS,&Light,Sky);
		Normals.resize(Area);
		Pixels = F.Value.Pixels;
		const double Tx = static_cast<double>(std::to_integer<unsigned>(Layer[0]))/255.0;
		const double Ty = static_cast<double>(std::to_integer<unsigned>(Layer[1]))/255.0;
		DV3 TN{Tx*2.0-1.0,Ty*2.0-1.0,0.0};
		TN.Z = std::sqrt((std::max)(1.0-Dot(TN,TN),0.0));
		const DV3 Expected = Normalize(D3(TN.X,TN.Y,TN.Z));
		for (U32 I=0; I<Area; ++I)
		{
			const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*I);
			MAHO_TEST_CHECK(Context,std::abs(std::sqrt(Dot(D.Normal,D.Normal))-1.0)<1.e-3);
			MAHO_TEST_CHECK(Context,NearD(D.Normal.X,Expected.X,0.01,0.004) &&
				NearD(D.Normal.Y,Expected.Y,0.01,0.004) &&
				NearD(D.Normal.Z,Expected.Z,0.01,0.004));
			MAHO_TEST_CHECK(Context,(D.Flags&8u)!=0u && (D.Flags&1u)!=0u && D.Model==0u);
			Normals[I] = D.Normal;
		}
	};
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,0),F.Error);
	CheckRun(MS.Texels[LayerNormalFlat],FlatNormals,FlatPixels);
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,1),F.Error);
	CheckRun(MS.Texels[LayerNormalTilt],TiltNormals,TiltPixels);
	double FlatLum=0, TiltLum=0;
	for (U32 I=0; I<Area; ++I)
	{
		MAHO_TEST_CHECK(Context,FlatNormals[I].X<0.1 && TiltNormals[I].X>0.6 &&
			TiltNormals[I].X>FlatNormals[I].X+0.5);
		const double FlatY = 0.2126*ReadF32(FlatPixels[4*I])+0.7152*ReadF32(FlatPixels[4*I+1])+
			0.0722*ReadF32(FlatPixels[4*I+2]);
		const double TiltY = 0.2126*ReadF32(TiltPixels[4*I])+0.7152*ReadF32(TiltPixels[4*I+1])+
			0.0722*ReadF32(TiltPixels[4*I+2]);
		FlatLum += FlatY;
		TiltLum += TiltY;
	}
	MAHO_TEST_CHECK(Context,TiltLum>1.2*FlatLum);
	CloseMaterial(F,MS,Context);
}

// ---------------------------------------------------------------------------
// Metallic / roughness, Kulla-Conty energy conservation and ORM sampling
// ---------------------------------------------------------------------------
void MetallicRoughnessEnergyConservation(Test::FCaseContext& Context)
{
	FSkySource Sky{1,true,{0.5f,0.55f,0.6f},{0.08f,0.1f,0.12f},1.0f};
	FCatalog C = BaseCatalog();
	FMaterial Dielectric;
	Dielectric.BaseColor = {0.8f,0.6f,0.4f,1.0f};
	Dielectric.Specular = 0.5f; Dielectric.Metallic = 0.0f; Dielectric.Roughness = 0.2f;
	C.Materials[0] = Dielectric;
	Dielectric.Roughness = 0.8f;
	C.Materials[1] = Dielectric;
	FMaterial Conductor;
	Conductor.BaseColor = {0.9f,0.4f,0.2f,1.0f};
	Conductor.Specular = 0.5f; Conductor.Metallic = 1.0f; Conductor.Roughness = 0.15f;
	C.Materials[2] = Conductor;
	Conductor.Roughness = 0.85f;
	C.Materials[3] = Conductor;
	FMaterial OrmMetal = C.Materials[0];
	OrmMetal.Roughness = 0.2f; OrmMetal.Metallic = 0.0f;
	OrmMetal.Textures[2] = {0u,LayerOrm,Generation};
	C.Materials[4] = OrmMetal;
	FMaterial OrmDielectric;
	OrmDielectric.BaseColor = {0.8f,0.6f,0.4f,1.0f};
	OrmDielectric.Roughness = 0.9f; OrmDielectric.Metallic = 1.0f; OrmDielectric.Specular = 0.5f;
	OrmDielectric.Textures[2] = {0u,LayerOrmDielectric,Generation};
	C.Materials[5] = OrmDielectric;
	FMaterial White;
	White.BaseColor = {1.0f,1.0f,1.0f,1.0f};
	White.Roughness = 0.85f; White.Metallic = 1.0f; White.Specular = 0.5f;
	const U32 WhiteIndex = AddMaterial(C,White);
	FDevice F; FMaterialState MS;
	F.Sky = Sky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableMaterial(F,MS,Context,C,true,Sheet()),F.Error);
	FLight Light = Lamp(0);
	Light.Direction = {0,0,-1};
	Light.Intensity = 1.0f;
	F.Sources = {Light};
	const U32 CenterPixel = Area/2;
	const auto RunBinding = [&](U32 Binding,bool bEnergy)
	{
		MS.Desc.EnergyConservation = bEnergy;
		return RunMaterialBinding(F,MS,Binding);
	};
	// Dielectric roughness pair.
	for (const U32 Binding : {0u,1u})
	{
		MAHO_TEST_REQUIRE_MSG(Context,RunBinding(Binding,true),F.Error);
		CheckFrameOracle(Context,F,MS,&Light,Sky);
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		const double ExpectedRoughness = Binding==0u ? 0.2 : 0.8;
		MAHO_TEST_CHECK(Context,NearD(D.Roughness,ExpectedRoughness,2.e-3,3.e-3) &&
			NearD(D.Metallic,0.0,0.0,1.e-4) && (D.Flags&1u)!=0u);
	}
	// Conductor low roughness: diffuse must be zero and specular must carry BaseColor.
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(2,true),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,NearD(D.Metallic,1.0,0.0,1.e-4) &&
			NearD(D.Roughness,0.15,2.e-3,3.e-3));
		const DV3 Point{ReadF32(F.Surface.Pixels[8*CenterPixel]),ReadF32(F.Surface.Pixels[8*CenterPixel+1]),
			ReadF32(F.Surface.Pixels[8*CenterPixel+2])};
		const DV3 V = Normalize(Point*-1.0);
		const DV3 L = LightAxis(Light)*-1.0;
		const DV3 N = Normalize(D.Normal);
		const FLighting Wrong = DefaultLitBxDF(N,V,L,D.Base,0.0,D.Specular,D.Roughness,true);
		const DV3 WrongTerm = Mul(Wrong.Diffuse+Wrong.Specular,LightRadiance(Light));
		const double Gpu = ReadF32(F.Value.Pixels[4*CenterPixel]);
		MAHO_TEST_CHECK(Context,std::abs(Gpu-WrongTerm.X)>1.e-2);
		const double Scale = (std::max)(Gpu,1.e-6);
		MAHO_TEST_CHECK(Context,ReadF32(F.Value.Pixels[4*CenterPixel+1])/Scale>0.2 &&
			ReadF32(F.Value.Pixels[4*CenterPixel+2])/Scale>0.1);
	}
	// Low roughness specular peak must dominate the high roughness peak.
	double LowPeak=0;
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,NearD(D.Roughness,0.15,2.e-3,3.e-3));
		for (U32 I=0; I<Area; ++I)
			LowPeak = (std::max)(LowPeak,3.0*ReadF32(F.Value.Pixels[4*I])+0.0);
	}
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(3,true),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	double HighPeak=0;
	for (U32 I=0; I<Area; ++I)
		HighPeak = (std::max)(HighPeak,3.0*ReadF32(F.Value.Pixels[4*I])+0.0);
	MAHO_TEST_REQUIRE(Context,HighPeak>0.0);
	MAHO_TEST_CHECK(Context,LowPeak>10.0*HighPeak);
	const auto OnPixels = F.Value.Pixels;
	const auto OnIrradiance = F.Environment.Irradiance;
	const DMaterial OnMaterial = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(3,false),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	{
		const DMaterial OffMaterial = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,(OnMaterial.Flags&256u)!=0u && (OffMaterial.Flags&256u)==0u &&
			OnMaterial.Flags==(OffMaterial.Flags|256u));
		FVec2 E = EvaluateMaterialEnvBrdfApprox(static_cast<float>(OnMaterial.Roughness),1.0f);
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const double On = ReadF32(OnPixels[4*CenterPixel+Channel]);
			const double Off = ReadF32(F.Value.Pixels[4*CenterPixel+Channel]);
			const float SpecChannel = static_cast<float>(Channel==0 ? OnMaterial.Base.X :
				(Channel==1 ? OnMaterial.Base.Y : OnMaterial.Base.Z));
			const double W = EvaluateMaterialMultiScatterCompensation(SpecChannel,E.X);
			MAHO_TEST_REQUIRE(Context,Off>1.e-6);
			MAHO_TEST_CHECK(Context,On>Off && NearD(On/Off,W,2.e-3,2.e-5));
			const double OnIndirect = ReadF32(OnIrradiance[4*CenterPixel+Channel]);
			const double OffIndirect = ReadF32(F.Environment.Irradiance[4*CenterPixel+Channel]);
			MAHO_TEST_CHECK(Context,OnIndirect>OffIndirect);
		}
	}
	// White-metal furnace closes: W * E.x == 1.
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(WhiteIndex,true),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	const auto WhiteOn = F.Value.Pixels;
	const DMaterial WhiteMat = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(WhiteIndex,false),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	{
		FVec2 E = EvaluateMaterialEnvBrdfApprox(static_cast<float>(WhiteMat.Roughness),1.0f);
		const double W = EvaluateMaterialMultiScatterCompensation(1.0f,E.X);
		const double Furnace = EvaluateMaterialWhiteFurnaceEnergy(1.0f,1.0f,
			static_cast<float>(WhiteMat.Roughness),1.0f);
		MAHO_TEST_CHECK(Context,std::abs(Furnace-1.0)<2.e-3);
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const double On = ReadF32(WhiteOn[4*CenterPixel+Channel]);
			const double Off = ReadF32(F.Value.Pixels[4*CenterPixel+Channel]);
			MAHO_TEST_REQUIRE(Context,Off>1.e-6);
			MAHO_TEST_CHECK(Context,On>Off && NearD(On/Off,W,2.e-3,2.e-5));
		}
	}
	// ORM texture overrides scalar roughness, metallic and AO.
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(4,true),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,MS.Result.OrmSampled==Area &&
			MS.Result.RoleSamples[2]==Area && (D.Flags&16u)!=0u);
		MAHO_TEST_CHECK(Context,NearD(D.MaterialAO,128.0/255.0,2.e-3,3.e-3) &&
			NearD(D.Roughness,204.0/255.0,2.e-3,3.e-3) &&
			NearD(D.Metallic,1.0,0.0,1.e-4));
	}
	// ORM AO uses AOMultiBounce (>= AO) in the indirect light.
	MAHO_TEST_REQUIRE_MSG(Context,RunBinding(5,true),F.Error);
	CheckFrameOracle(Context,F,MS,&Light,Sky);
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,NearD(D.MaterialAO,64.0/255.0,2.e-3,3.e-3) &&
			NearD(D.Roughness,128.0/255.0,2.e-3,3.e-3) &&
			NearD(D.Metallic,0.0,0.0,1.e-4) && (D.Flags&16u)!=0u);
		const DV3 N = Normalize(D.Normal);
		const DV3 Upper = D3(static_cast<double>(Sky.Color.X),static_cast<double>(Sky.Color.Y),
			static_cast<double>(Sky.Color.Z))*static_cast<double>(Sky.Intensity);
		const DV3 Lower = D3(static_cast<double>(Sky.Lower.X),static_cast<double>(Sky.Lower.Y),
			static_cast<double>(Sky.Lower.Z));
		const DV3 SkyIrr = MaterialIrradiance(N,Upper,Lower);
		const DV3 DiffuseColor = ComputeDiffuseColor(D.Base,D.Metallic);
		const DV3 AOBounce = AOMultiBounce(D.Base,D.MaterialAO);
		const DV3 Boosted = Mul(Mul(SkyIrr*(1.0/KPi),DiffuseColor),AOBounce);
		const DV3 Plain = Mul(Mul(SkyIrr*(1.0/KPi),DiffuseColor),
			D3(D.MaterialAO,D.MaterialAO,D.MaterialAO));
		for (U32 Channel=0; Channel<3; ++Channel)
		{
			const double AOValue = Channel==0 ? AOBounce.X : (Channel==1 ? AOBounce.Y : AOBounce.Z);
			const double GPU = ReadF32(F.Environment.Irradiance[4*CenterPixel+Channel]);
			MAHO_TEST_CHECK(Context,std::isfinite(GPU) && GPU>=0.0 && AOValue>=D.MaterialAO &&
				(Channel==0 ? Boosted.X : (Channel==1 ? Boosted.Y : Boosted.Z))>
					(Channel==0 ? Plain.X : (Channel==1 ? Plain.Y : Plain.Z)) &&
				GPU>=(Channel==0 ? Plain.X : (Channel==1 ? Plain.Y : Plain.Z))-1.e-5);
		}
	}
	CloseMaterial(F,MS,Context);
}

// ---------------------------------------------------------------------------
// Emissive scalar/texture output and the Unlit shading model
// ---------------------------------------------------------------------------
void EmissiveAndUnlit(Test::FCaseContext& Context)
{
	FSkySource ZeroSky{1};
	FCatalog C = BaseCatalog();
	FMaterial Emissive;
	Emissive.BaseColor = {1.0f,1.0f,1.0f,1.0f};
	Emissive.Roughness = 0.6f; Emissive.Metallic = 0.0f; Emissive.Specular = 0.5f;
	Emissive.Emissive = {2.0f,0.5f,0.25f}; Emissive.EmissiveIntensity = 2.0f;
	Emissive.Textures[3] = {0u,LayerEmissive,Generation};
	Emissive.Textures[6] = {0u,LayerAo,Generation};
	C.Materials[0] = Emissive;
	FMaterial Unlit;
	Unlit.BaseColor = {0.5f,0.5f,0.5f,1.0f};
	Unlit.Roughness = 0.6f; Unlit.Metallic = 0.0f; Unlit.Specular = 0.5f;
	Unlit.Emissive = {1.0f,0.5f,0.25f}; Unlit.EmissiveIntensity = 2.0f;
	Unlit.ShadingModelType = 5u;
	Unlit.Textures[6] = {0u,LayerAo,Generation};
	C.Materials[1] = Unlit;
	FDevice F; FMaterialState MS;
	F.Sky = ZeroSky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableMaterial(F,MS,Context,C,true,Sheet()),F.Error);
	F.Sources.clear();
	MS.Desc.MaxEmissiveValue = 512.0f;
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,0),F.Error);
	MAHO_TEST_CHECK(Context,MS.Result.EmissiveLit==Area &&
		MS.Result.RoleSamples[3]==Area && MS.Result.RoleSamples[6]==Area &&
		MS.Result.NormalMapped==0 && MS.Result.OrmSampled==0);
	CheckFrameOracle(Context,F,MS,nullptr,ZeroSky);
	for (U32 Y=0; Y<Eye.Height; ++Y)
		for (U32 X=0; X<Eye.Width; ++X)
		{
			const U32 I = Y*Eye.Width+X;
			const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*I);
			const double U = (static_cast<double>(X)+0.5)/static_cast<double>(Eye.Width);
			const double V = (static_cast<double>(Y)+0.5)/static_cast<double>(Eye.Height);
			const FTexSample T = SampleLayer(MS.Texels[LayerEmissive],U,V,false);
			const DV3 Expected = D3((std::min)(2.0*2.0*T.R,512.0),(std::min)(0.5*2.0*T.G,512.0),
				(std::min)(0.25*2.0*T.B,512.0));
			MAHO_TEST_CHECK(Context,NearD(D.Emissive.X,Expected.X,0.01,0.002) &&
				NearD(D.Emissive.Y,Expected.Y,0.01,0.002) &&
				NearD(D.Emissive.Z,Expected.Z,0.01,0.002));
			MAHO_TEST_CHECK(Context,(D.Flags&32u)!=0u && (D.Flags&1u)!=0u &&
				NearD(D.MaterialAO,64.0/255.0,2.e-3,3.e-3));
			const U32* Q = F.Environment.Pixels.data()+4*I;
			for (U32 Channel=0; Channel<3; ++Channel)
				MAHO_TEST_CHECK(Context,Q[Channel]==std::bit_cast<U32>(
					static_cast<float>(Channel==0 ? D.Emissive.X :
						(Channel==1 ? D.Emissive.Y : D.Emissive.Z))));
		}
	// MaxEmissiveValue clamps the linear HDR emissive.
	MS.Desc.MaxEmissiveValue = 0.5f;
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,0),F.Error);
	CheckFrameOracle(Context,F,MS,nullptr,ZeroSky);
	bool Clamped = false;
	for (U32 I=0; I<Area; ++I)
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*I);
		const U32* Q = F.Environment.Pixels.data()+4*I;
		MAHO_TEST_CHECK(Context,D.Emissive.X<=0.5001 && D.Emissive.Y<=0.5001 &&
			D.Emissive.Z<=0.5001);
		Clamped = Clamped || D.Emissive.X>=0.4999 || D.Emissive.Y>=0.4999;
		MAHO_TEST_CHECK(Context,Q[0]==std::bit_cast<U32>(static_cast<float>(D.Emissive.X)) &&
			Q[1]==std::bit_cast<U32>(static_cast<float>(D.Emissive.Y)) &&
			Q[2]==std::bit_cast<U32>(static_cast<float>(D.Emissive.Z)));
	}
	MAHO_TEST_CHECK(Context,Clamped);
	// Unlit: strong light and a bright sky must not leak into the result.
	FSkySource BrightSky{2,true,{5.0f,4.0f,3.0f},{0.5f,0.5f,0.5f},2.0f};
	*F.Sky = BrightSky;
	FLight Strong = Lamp(0);
	Strong.Direction = {0,0,-1};
	Strong.Intensity = 10.0f;
	Strong.Color = {1.0f,1.0f,1.0f};
	F.Sources = {Strong};
	MS.Desc.MaxEmissiveValue = 512.0f;
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,1),F.Error);
	CheckFrameOracle(Context,F,MS,&Strong,BrightSky);
	MAHO_TEST_CHECK(Context,MS.Result.EmissiveLit==Area &&
		MS.Result.RoleSamples[6]==Area && MS.Result.RoleSamples[3]==0);
	MAHO_TEST_CHECK(Context,F.Value.Lit==0 && F.Environment.IndirectLit==0 &&
		F.Environment.DirectLit==0 && F.Environment.CombinedLit==Area);
	for (U32 I=0; I<Area; ++I)
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*I);
		MAHO_TEST_CHECK(Context,D.Model==5u && (D.Flags&128u)!=0u && (D.Flags&1u)!=0u);
		const U32* P = F.Value.Pixels.data()+4*I;
		const U32* E = F.Environment.Irradiance.data()+4*I;
		const U32* Q = F.Environment.Pixels.data()+4*I;
		MAHO_TEST_CHECK(Context,!P[0] && !P[1] && !P[2] && !E[0] && !E[1] && !E[2]);
		MAHO_TEST_CHECK(Context,Q[0]==std::bit_cast<U32>(static_cast<float>(D.Emissive.X)) &&
			Q[1]==std::bit_cast<U32>(static_cast<float>(D.Emissive.Y)) &&
			Q[2]==std::bit_cast<U32>(static_cast<float>(D.Emissive.Z)));
		MAHO_TEST_CHECK(Context,NearD(D.Emissive.X,2.0,0.0,1.e-3) &&
			NearD(D.Emissive.Y,1.0,0.0,1.e-3) && NearD(D.Emissive.Z,0.5,0.0,1.e-3));
	}
	CloseMaterial(F,MS,Context);
}

// ---------------------------------------------------------------------------
// SubsurfaceFoliage back transmission and ClearCoat layering
// ---------------------------------------------------------------------------
void TwoSidedFoliageAndClearCoat(Test::FCaseContext& Context)
{
	FSkySource ZeroSky{1};
	FCatalog C = BaseCatalog();
	FMaterial Foliage;
	Foliage.BaseColor = {0.5f,0.2f,0.1f,1.0f};
	Foliage.Roughness = 0.7f; Foliage.Metallic = 0.0f; Foliage.Specular = 0.5f;
	Foliage.TwoSided = true; Foliage.ShadingModelType = 2u;
	Foliage.SubsurfaceColor = {0.25f,0.5f,0.75f};
	Foliage.SubsurfaceOpacity = 0.5f;
	C.Materials[0] = Foliage;
	FMaterial DefaultLit;
	DefaultLit.BaseColor = {0.5f,0.2f,0.1f,1.0f};
	DefaultLit.Roughness = 0.7f; DefaultLit.Metallic = 0.0f; DefaultLit.Specular = 0.5f;
	C.Materials[1] = DefaultLit;
	FMaterial Coat;
	Coat.BaseColor = {0.2f,0.15f,0.1f,1.0f};
	Coat.Roughness = 0.8f; Coat.Metallic = 0.0f; Coat.Specular = 0.5f;
	Coat.ClearCoat = 1.0f; Coat.ClearCoatRoughness = 0.05f;
	C.Materials[2] = Coat;
	FMaterial Baseline = Coat;
	Baseline.ClearCoat = 0.0f;
	C.Materials[3] = Baseline;
	FDevice F; FMaterialState MS;
	F.Sky = ZeroSky;
	MAHO_TEST_REQUIRE_MSG(Context,EnableMaterial(F,MS,Context,C,false,Sheet()),F.Error);
	FLight Back = Lamp(0);
	Back.Direction = {0,0,1};
	Back.Intensity = 3.0f;
	Back.Color = {1.0f,0.8f,0.6f};
	F.Sources = {Back};
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,0),F.Error);
	MAHO_TEST_CHECK(Context,MS.Result.FoliagePixels==Area &&
		MS.Result.ClearCoatPixels==0);
	CheckFrameOracle(Context,F,MS,&Back,ZeroSky);
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*(Area/2));
		MAHO_TEST_CHECK(Context,D.Model==2u && (D.Flags&4u)!=0u &&
			NearD(D.Custom0,0.5,1.e-3,1.e-3) &&
			NearD(D.Custom1,0.25,1.e-3,1.e-3) &&
			NearD(D.Custom2,0.5,1.e-3,1.e-3) && NearD(D.Custom3,0.75,1.e-3,1.e-3));
		MAHO_TEST_CHECK(Context,ReadF32(F.Value.Pixels[4*(Area/2)])>0.15);
		MAHO_TEST_CHECK(Context,F.Value.Terms[8*(Area/2)+7]==1u);
	}
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,1),F.Error);
	CheckFrameOracle(Context,F,MS,&Back,ZeroSky);
	MAHO_TEST_CHECK(Context,F.Value.Lit==0);
	for (U32 I=0; I<Area; ++I)
		MAHO_TEST_CHECK(Context,!F.Value.Pixels[4*I] && !F.Value.Pixels[4*I+1] &&
			!F.Value.Pixels[4*I+2] && !F.Value.Terms[8*I+7]);
	// ClearCoat: a sharp top-layer peak at the mirror half angle.
	FLight Front = Lamp(0);
	Front.Direction = {0,0,-1};
	Front.Intensity = 1.0f;
	F.Sources = {Front};
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,2),F.Error);
	CheckFrameOracle(Context,F,MS,&Front,ZeroSky);
	const U32 CenterPixel = Area/2;
	double CoatY{};
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,MS.Result.ClearCoatPixels==Area &&
			(D.Flags&64u)!=0u && NearD(D.Custom0,1.0,0.0,1.e-3) &&
			NearD(D.Custom1,0.05,0.02,1.e-3));
		CoatY = 0.2126*ReadF32(F.Value.Pixels[4*CenterPixel])+
			0.7152*ReadF32(F.Value.Pixels[4*CenterPixel+1])+
			0.0722*ReadF32(F.Value.Pixels[4*CenterPixel+2]);
		// The coat's Fresnel attenuation is strictly below one.
		const DV3 N = Normalize(D.Normal);
		const DV3 Point{ReadF32(F.Surface.Pixels[8*CenterPixel]),ReadF32(F.Surface.Pixels[8*CenterPixel+1]),
			ReadF32(F.Surface.Pixels[8*CenterPixel+2])};
		const DV3 V = Normalize(Point*-1.0);
		FBxDFContext Ctx = MakeContext(N,V,LightAxis(Front)*-1.0);
		Ctx.NoV = Sat(std::abs(Ctx.NoV)+1.e-5);
		const FEnergyTerms CoatEnergy = SpecEnergy((std::max)(D.Custom1,0.02),Ctx.NoV,
			D3(0.04,0.04,0.04),true);
		const double FresnelCoeff = CoatEnergy.Preservation*CoatEnergy.Preservation;
		MAHO_TEST_CHECK(Context,FresnelCoeff>0.5 && FresnelCoeff<0.999);
	}
	MAHO_TEST_REQUIRE_MSG(Context,RunMaterialBinding(F,MS,3),F.Error);
	CheckFrameOracle(Context,F,MS,&Front,ZeroSky);
	{
		const DMaterial D = DecodeMaterial(MS.Result.GBuffer.data()+8*CenterPixel);
		MAHO_TEST_CHECK(Context,MS.Result.ClearCoatPixels==0 &&
			(D.Flags&64u)==0u && NearD(D.Custom0,0.0,0.0,1.e-4));
		const double BaseY = 0.2126*ReadF32(F.Value.Pixels[4*CenterPixel])+
			0.7152*ReadF32(F.Value.Pixels[4*CenterPixel+1])+
			0.0722*ReadF32(F.Value.Pixels[4*CenterPixel+2]);
		MAHO_TEST_CHECK(Context,CoatY>2.0*BaseY && BaseY>0.0);
	}
	CloseMaterial(F,MS,Context);
}
} // namespace

MAHO_TEST_CASE("GpuScenePbrMaterial.LegacyByteIdentical",LegacyByteIdentical)
MAHO_TEST_CASE("GpuScenePbrMaterial.AlbedoTextureModulation",AlbedoTextureModulation)
MAHO_TEST_CASE("GpuScenePbrMaterial.NormalMapPerturbation",NormalMapPerturbation)
MAHO_TEST_CASE("GpuScenePbrMaterial.MetallicRoughnessEnergyConservation",MetallicRoughnessEnergyConservation)
MAHO_TEST_CASE("GpuScenePbrMaterial.EmissiveAndUnlit",EmissiveAndUnlit)
MAHO_TEST_CASE("GpuScenePbrMaterial.TwoSidedFoliageAndClearCoat",TwoSidedFoliageAndClearCoat)
