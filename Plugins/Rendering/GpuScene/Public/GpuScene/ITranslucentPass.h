/// Sorted forward translucency and Single Layer Water.
///
/// UE 5.6 references (read-only corpus):
///   Engine/Source/Runtime/Renderer/Private/MeshDrawCommands.cpp:146-209   translucent sort key
///   Engine/Source/Runtime/Renderer/Public/MeshPassProcessor.h:1500-1502   key bit layout
///   Engine/Shaders/Private/SingleLayerWaterShading.ush:32-257            water optical model
///   Engine/Shaders/Private/HeightFogCommon.ush:190-199,213-386,469       height fog / over law
///   Engine/Shaders/Private/BasePassPixelShader.usf:2456-2468             fog coupling per blend mode
///   Engine/Source/Runtime/Renderer/Private/SingleLayerWaterRendering.cpp:1305-1311  0.55 px guard band
///
/// The interface is deliberately independent of Atmosphere / PostProcess: every
/// atmosphere input is a value (or an opaque RDG texture handle), so this plugin
/// never includes or links another plugin.
#pragma once

#include <GpuScene/IGpuScene.h>
#include <GpuScene/IVertexFactory.h>
#include <GpuScene/ILightScene.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace Maho::GpuScene
{
using U16 = std::uint16_t;
using S16 = std::int16_t;

/// Surface shading model. Named `Type` (R9).
enum class ETranslucentSurfaceType : U32
{
	Standard = 0,
	Water = 1,
};

/// The hardware blend recipe. Mirrors UE's EBlendMode for translucent
/// materials (`BasePassRendering.cpp:524-585`).
enum class ETranslucentBlendType : U32
{
	AlphaBlend = 0,        ///< SrcAlpha / InvSrcAlpha
	PremultipliedAlpha = 1,///< One / InvSrcAlpha (UE's default translucent state)
	Additive = 2,          ///< One / One
	Modulate = 3,          ///< DstColor / Zero
};

/// The distance metric used to build the 64-bit sort key.
enum class ETranslucentSortType : U32
{
	Distance = 0,  ///< |BoundsOrigin - ViewOrigin|
	AlongAxis = 1, ///< dot(BoundsOrigin - ViewOrigin, SortAxis)
	ProjectedZ = 2,///< ViewMatrix.TransformPosition(BoundsOrigin).Z
};

/// Single Layer Water optical parameters. Lengths are metres; coefficients are
/// 1/metre. Defaults follow UE 5.6's water reference material
/// (`SingleLayerWaterShading.ush:184-190`): extinction = scattering + absorption.
struct FTranslucentWaterParams
{
	float IndexOfRefraction = 1.333f;
	float RefractionStrength = 0.05f;
	FVec3 AbsorptionCoeff{ 0.45f, 0.12f, 0.06f };
	FVec3 ScatteringCoeff{ 0.05f, 0.14f, 0.18f };
	float Roughness = 0.08f;
	float SpecularF0 = 0.02f;
	/// UE's 30 cm shallow-water refraction fade (`SingleLayerWaterShading.ush:103`).
	float RefractionDepthFadeMeters = 0.30f;
	/// `ColorScaleBehindWater` (`SingleLayerWaterShading.ush:257`).
	float UnderwaterColorScale = 1.0f;
	bool bCameraUnderWater = false;
};

/// Decoupled analytic / volume fog inputs. `SunDirection` is the light travel
/// direction, the same convention as FTranslucentSceneInput; the directional
/// lobe points along `-SunDirection` (toward the sun), matching UE's
/// `InscatteringLightDirection`.
///
/// The two 3D handles are optional: when supplied they are sampled through the
/// graph (the caller declares the texture); when absent the analytic terms are
/// used (height fog / AerialPerspectiveColor). `FroxelZParams` and `ApZParams`
/// follow UE R34: `w = log2(depth * x + y) * z * invGridZ` folded into one vec4,
/// i.e. `.x/.y/.z` are UE's VolumeZParams and `.w` is `1 / GridDepth`.
struct FTranslucentFogParams
{
	bool bApplyHeightFog = false;
	bool bApplyAerialPerspective = false;
	bool bApplyVolumetricFog = false;

	// Exponential height fog. FogDensity is UE's `ExponentialFogParameters3.x`
	// (base-2), FogHeightFalloff is `ExponentialFogParameters.y`.
	float FogDensity = 0.02f;
	float FogHeightFalloff = 0.2f;
	float FogBaseHeight = 0.0f;
	FVec3 FogInscatteringColor{ 0.2f, 0.35f, 0.5f };
	FVec3 SunDirection{ 0.0f, -1.0f, 0.0f };
	FVec3 SunInscatteringColor{ 0.6f, 0.55f, 0.4f };
	float SunInscatteringExponent = 8.0f;
	float StartDistance = 0.0f;
	float MaxOpacity = 1.0f;
	float VolumetricFogMaxDistance = 0.0f;

	// Analytic aerial-perspective approximation.
	FVec3 AerialPerspectiveColor{ 0.25f, 0.4f, 0.6f };
	FVec3 AerialPerspectiveExtinction{ 0.0002f, 0.0002f, 0.0002f };
	float AerialPerspectiveDistanceScale = 1.0f;

	// Optional host-owned volumes, imported by the graph as read-only.
	FRDGTextureHandle VolumetricFogVolume{};
	FRDGTextureHandle AerialPerspectiveVolume{};
	FVec4 FroxelZParams{ 0.0f, 0.0f, 0.0f, 0.0f };
	FVec4 ApZParams{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// Appended for UE's analytic-vs-volume exclusion
	/// (`HeightFogCommon.ush:403-408`): the camera forward vector used by
	/// `VolumetricFogMaxDistance / max(dot(ray, viewForward), eps)`.
	FVec3 ViewForward{ 0.0f, 0.0f, -1.0f };
};

/// World-space translucent vertex. The default color is white so a caller that
/// only fills Position/Normal gets an untinted surface.
struct FTranslucentVertex
{
	FVec3 Position{};
	FVec3 Normal{ 0.0f, 0.0f, 1.0f };
	FVec2 Uv{};
	FVec4 Color{ 1.0f, 1.0f, 1.0f, 1.0f };
};

/// One submitted translucent surface. Geometry is a range in the shared index
/// array; indices address the shared vertex array. The CPU sorts items with the
/// UE 5.6 64-bit key and issues them water-first, back-to-front.
struct FTranslucentSurfaceItem
{
	U32 FirstIndex = 0;
	U32 IndexCount = 0;
	FVec3 BoundsOrigin{};
	S16 SortPriority = 0;
	U16 MeshId = 0;
	float SortDistanceOffset = 0.0f;
	ETranslucentSurfaceType SurfaceType = ETranslucentSurfaceType::Standard;
	ETranslucentBlendType BlendType = ETranslucentBlendType::PremultipliedAlpha;
	FVec3 BaseColor{ 1.0f, 1.0f, 1.0f };
	float Opacity = 0.5f;
	FVec3 Emissive{ 0.0f, 0.0f, 0.0f };
	float IndexOfRefraction = 1.0f;
	float RefractionStrength = 0.0f;
	float Roughness = 0.25f;
	float SpecularF0 = 0.04f;
	bool TwoSided = true;
	FTranslucentWaterParams Water{};
};

/// One frame's CPU translucent submission. `Vertices`/`Indices` stay alive for
/// the duration of Record; the pass uploads them to per-frame-slot persistent
/// buffers through the frame graph.
struct FTranslucentSceneInput
{
	std::span<const FTranslucentVertex> Vertices;
	std::span<const U32> Indices;
	std::span<const FTranslucentSurfaceItem> Items;
	FVec3 AmbientColor{ 0.15f, 0.18f, 0.22f };
	/// Direction the direct light TRAVELS (UE light axis); water uses -SunDirection.
	FVec3 SunDirection{ 0.0f, -1.0f, 0.0f };
	FVec3 SunColor{ 1.0f, 1.0f, 1.0f };
	float SunIntensity = 1.0f;
	FTranslucentFogParams Fog{};
	ETranslucentSortType SortType = ETranslucentSortType::Distance;
	FVec3 SortAxis{ 0.0f, 0.0f, -1.0f };
};

/// Resource budget handed to ITranslucentPass::Initialize. Zero capacities are
/// rejected. The default capacities are the engine's published contract; a
/// caller with a smaller scene passes smaller values.
struct FTranslucentPassConfig
{
	U32 MaxVertices = 65536;
	U32 MaxIndices = 196608;
	U32 MaxItems = 1024;
	bool bEnableRefraction = true;
	bool bEnableWater = true;
	bool bEnableFog = true;
};

/// CPU-visible statistics produced while recording one view. All counts are
/// known at Record time; no GPU readback is involved (R16).
struct FTranslucentPassResult
{
	U32 SortedItems{};
	U32 WaterCount{};
	U32 StandardCount{};
	U32 SkippedItems{};
	U32 DrawnItems{};
	U32 DrawnTriangles{};
	U32 CopyPasses{};
	U32 ForwardPasses{};
	bool bForwardRan{};
};

/// One recorded view. `OutColor` is the graph publication the caller supplied;
/// after Record it holds the sorted forward result.
struct FTranslucentPassFrame
{
	U32 View{};
	U32 Width{};
	U32 Height{};
	FRDGTextureHandle OutColor{};
	FTranslucentPassResult Result{};
};

/// One view's upper bound: five RDG buffer imports (vertex, index, item, frame
/// and the upload staging lane), four textures (the caller's OutColor plus the
/// colour/depth snapshots and the optional 3D fallback) and three passes (upload
/// copy, scene copy, forward). Disabled costs nothing.
[[nodiscard]] inline constexpr FRDGPlan TranslucentPlan(bool Enabled = true)
{
	return Enabled ? FRDGPlan{ 5, 4, 3 } : FRDGPlan{};
}

/// CPU sort key, bit-exact with UE's translucent 64-bit key
/// (`MeshDrawCommands.cpp:146-152,209`; `MeshPassProcessor.h:1500-1502`).
///
/// Layout: Priority high 16 bits, the bit-inverted-distance middle 32 bits,
/// MeshId low 16 bits. Ascending order is priority-major and, inside one
/// priority, far-to-near.
[[nodiscard]] inline constexpr U64 ComputeTranslucentSortKey(S16 Priority, float Distance, U16 MeshId) noexcept
{
	const U32 Bits = std::bit_cast<U32>(Distance);
	// BitInvertIfNegativeFloat: sign bit 1 flips every bit, otherwise sets bit 31.
	const U32 Mask = (Bits >> 31) != 0u ? 0xFFFFFFFFu : 0x80000000u;
	const U32 Reversed = ~(Bits ^ Mask);
	return (static_cast<U64>(static_cast<U16>(Priority)) << 48)
		| (static_cast<U64>(Reversed) << 16)
		| static_cast<U64>(MeshId);
}

/// One item's resolved sort position.
struct FTranslucentSortedItem
{
	U32 ItemIndex{};
	U64 SortKey{};
};

/// UE's translucent ordering: Single Layer Water before standard translucency,
/// each group ascending by the 64-bit SortKey (= back-to-front), with the
/// original submission order as the stable tie-break.
[[nodiscard]] inline std::vector<FTranslucentSortedItem> SortTranslucentItems(
	std::span<const FTranslucentSurfaceItem> Items, const FView& Camera,
	ETranslucentSortType SortType = ETranslucentSortType::Distance,
	const FVec3& SortAxis = FVec3{ 0.0f, 0.0f, -1.0f })
{
	std::vector<FTranslucentSortedItem> Result;
	Result.reserve(Items.size());
	FMat4 Rotation = FMat4::Identity();
	FMat4 Projection;
	const bool bRotation = SortType == ETranslucentSortType::ProjectedZ && Camera.Matrices(Rotation, Projection);
	for (std::size_t Index = 0; Index < Items.size(); ++Index)
	{
		const auto& Item = Items[Index];
		const FVec3 Delta = Item.BoundsOrigin - Camera.Position;
		float Distance = 0.0f;
		switch (SortType)
		{
		case ETranslucentSortType::AlongAxis:
			Distance = Delta.Dot(SortAxis);
			break;
		case ETranslucentSortType::ProjectedZ:
			if (bRotation)
			{
				const FVec4 View = Rotation * FVec4{ Delta.X, Delta.Y, Delta.Z, 1.0f };
				Distance = View.Z;
			}
			else
			{
				Distance = Delta.Z;
			}
			break;
		case ETranslucentSortType::Distance:
		default:
			Distance = Delta.Length();
			break;
		}
		Distance += Item.SortDistanceOffset;
		Result.push_back({ static_cast<U32>(Index),
			ComputeTranslucentSortKey(Item.SortPriority, Distance, Item.MeshId) });
	}
	std::stable_sort(Result.begin(), Result.end(),
		[&](const FTranslucentSortedItem& A, const FTranslucentSortedItem& B)
		{
			const bool AWater = Items[A.ItemIndex].SurfaceType == ETranslucentSurfaceType::Water;
			const bool BWater = Items[B.ItemIndex].SurfaceType == ETranslucentSurfaceType::Water;
			if (AWater != BWater) return AWater;
			return A.SortKey < B.SortKey;
		});
	return Result;
}

/// Beer-Lambert absorption and the analytic in-scattering factor
/// (`SingleLayerWaterShading.ush:184-190,234-239`):
///   Extinction = Scattering + Absorption
///   T          = exp(-Extinction * Depth)
///   InScatter  = saturate(Scattering * (1 - T) / max(Extinction, 1e-5))
inline void EvaluateWaterBeerLambert(float WaterDepth, const FTranslucentWaterParams& Water,
	FVec3& OutTransmittance, FVec3& OutInScatteringFactor) noexcept
{
	const float Depth = (std::max)(WaterDepth, 0.0f);
	const FVec3 Extinction = Water.AbsorptionCoeff + Water.ScatteringCoeff;
	OutTransmittance = FVec3{
		std::exp(-Extinction.X * Depth),
		std::exp(-Extinction.Y * Depth),
		std::exp(-Extinction.Z * Depth) };
	const auto ScatterTerm = [&](float Scattering, float Sigma, float Transmittance)
	{
		const float Safe = (std::max)(Sigma, 1.0e-5f);
		const float Value = Scattering * (1.0f - Transmittance) / Safe;
		return (std::min)((std::max)(Value, 0.0f), 1.0f);
	};
	OutInScatteringFactor = FVec3{
		ScatterTerm(Water.ScatteringCoeff.X, Extinction.X, OutTransmittance.X),
		ScatterTerm(Water.ScatteringCoeff.Y, Extinction.Y, OutTransmittance.Y),
		ScatterTerm(Water.ScatteringCoeff.Z, Extinction.Z, OutTransmittance.Z) };
}

/// A premultiplied fog layer: `Color` is already in-scattering, `Transmittance`
/// is the remaining energy (`Alpha` in UE's over law).
struct FTranslucentFogSample
{
	FVec3 Color{};
	float Transmittance = 1.0f;
};

/// Analytic exponential height fog, the Maho CPU mirror of the shader.
///
/// UE `CalculateLineIntegralShared` (`HeightFogCommon.ush:190-199`):
///   [1 - exp2(-Falloff)] / Falloff, with the Taylor guard around zero.
/// `StartDistance` (and the volumetric exclusion at `VolumetricFogMaxDistance`)
/// removes the near range. The returned layer already follows `over`.
[[nodiscard]] inline FTranslucentFogSample EvaluateTranslucentHeightFog(
	const FVec3& CameraPosition, const FVec3& WorldPosition, const FTranslucentFogParams& Fog) noexcept
{
	FTranslucentFogSample Sample;
	if (!Fog.bApplyHeightFog) return Sample;
	const FVec3 Delta = WorldPosition - CameraPosition;
	const float Distance = Delta.Length();
	if (!(Distance > 0.0f)) return Sample;
	const FVec3 Direction = Delta / Distance;
	float Start = (std::max)(Fog.StartDistance, 0.0f);
	if (Fog.bApplyVolumetricFog && Fog.VolumetricFogVolume.IsValid() && Fog.VolumetricFogMaxDistance > 0.0f)
	{
		const float CosView = Direction.Dot(Fog.ViewForward);
		const float InvCos = CosView > 1.0e-4f ? 1.0f / CosView : 0.0f;
		Start = (std::max)(Start, Fog.VolumetricFogMaxDistance * InvCos);
	}
	Start = (std::min)(Start, Distance);
	const float Segment = Distance - Start;
	if (!(Segment > 0.0f)) return Sample;
	const float Y0 = CameraPosition.Y + Direction.Y * Start - Fog.FogBaseHeight;
	const float Y1 = WorldPosition.Y - Fog.FogBaseHeight;
	const float DeltaY = Y1 - Y0;
	// `CalculateLineIntegralShared`: Falloff = FogHeightFalloff * RayDirectionZ.
	const float Falloff = (std::max)(-127.0f, Fog.FogHeightFalloff * DeltaY);
	constexpr float Ln2 = 0.693147180559945309f;
	float Shape;
	if (std::fabs(Falloff) < 1.0e-4f)
	{
		// Taylor expansion of (1 - 2^-x) / x around zero.
		Shape = Ln2 - 0.5f * Ln2 * Ln2 * Falloff;
	}
	else
	{
		Shape = (1.0f - std::exp2(-Falloff)) / Falloff;
	}
	// PreComputeFogOriginFactor: Density * 2^-Falloff * (originHeight - FogHeight).
	const float Exponent = (std::max)(-126.0f,
		(std::min)(126.0f, -Fog.FogHeightFalloff * Y0));
	const float OriginTerms = Fog.FogDensity * std::exp2(Exponent);
	float Optical = OriginTerms * Segment * Shape;
	if (!std::isfinite(Optical) || Optical < 0.0f) Optical = 0.0f;
	const float MaxOpacity = (std::min)((std::max)(Fog.MaxOpacity, 0.0f), 1.0f);
	const float MinOpacity = 1.0f - MaxOpacity;
	float Transmittance = std::exp2(-Optical);
	Transmittance = (std::min)((std::max)(Transmittance, MinOpacity), 1.0f);
	const FVec3 SunDirection = Fog.SunDirection.LengthSq() > 1.0e-12f
		? Fog.SunDirection.Normalized() : FVec3{ 0.0f, -1.0f, 0.0f };
	const float CosSun = (std::max)(Direction.Dot(-SunDirection), 0.0f);
	const float ExponentSun = (std::max)(Fog.SunInscatteringExponent, 0.0f);
	const float Directional = std::pow(CosSun, ExponentSun);
	const FVec3 Inscattering = Fog.FogInscatteringColor + Fog.SunInscatteringColor * Directional;
	Sample.Color = Inscattering * (1.0f - Transmittance);
	Sample.Transmittance = Transmittance;
	return Sample;
}

/// One lane per concurrent view. The pass owns its persistent per-frame-slot
/// vertex/index/item/uniform buffers and closes every RHI handle on Close.
class ITranslucentPass
{
public:
	virtual ~ITranslucentPass() = default;

	[[nodiscard]] virtual bool Initialize(const FTranslucentPassConfig& Config, std::string& Error) = 0;

	/// Copy SceneColorIn/SceneDepthIn into private snapshots (and the colour
	/// into OutColor), then draw the sorted items with a real Vulkan graphics
	/// forward pass. SceneColorIn must be rgba16f and SceneDepthIn r32f; OutColor
	/// must be rgba16f and distinct from both inputs. Records no per-frame
	/// blocking work (R16). Failure rejects the graph.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph, std::size_t Slot, const FView& Camera,
		FRDGTextureHandle SceneColorIn, FRDGTextureHandle SceneDepthIn, FRDGTextureHandle OutColor,
		const FTranslucentSceneInput& Input, FTranslucentPassFrame& Out, std::string& Error) = 0;

	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
