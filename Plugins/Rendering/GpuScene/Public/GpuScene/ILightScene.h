/// Incremental light table. See docs/ue_distill/RenderLightScene.md.
#pragma once

#include <GpuScene/IGpuScene.h>

namespace Maho::GpuScene
{
inline constexpr U32 KLightVersion = 1;
inline constexpr U32 KLightWords = 36;

/// Id is a nonzero stable key within the scene session. Direction is
/// the emission axis. Distances are metres and angles are half angles.
/// LightType: directional, point, spot, rect (point support), environment.
/// IntensityUnit: lumens, candelas, unitless, EV, lux. An omitted unit
/// retains the raw lumens ordinal. Directional intensity resolves as lux.
struct FLight
{
	U64 Id{};
	U32 LightType{}, IntensityUnit{};
	FVec3 Position{}, Direction{0,-1,0}, Color{1,1,1};
	float Intensity = 1, Radius{}, SourceRadiusMeters{}, InnerConeDegrees{}, OuterConeDegrees{};
	float VolumetricScatteringIntensity = 1;
	bool CastShadow{}, IntensityUnitAuthored{};
};

namespace Detail { struct FLightRecording; }

/// Table is read-only within this graph after Record. An inspection pass
/// changing its state must return it to ShaderRead in the same graph.
/// Only slots [0, HighWater) may be visited. Retired rows are all zero.
/// Each row has KLightWords 32-bit words, with U64 pairs low word first:
///   0 flags (live 1, cast shadow 2, unit authored 4, intensity resolved 8)
///   1 type, 2 raw unit, 3 effective unit, 4..5 id, 6..7 slot generation,
///   8..9 last changed revision, 10 version, 11 physical slot.
///   12..15 position and influence radius, 16..19 emission and source radius,
///   20..23 color and intensity, 24..26 inner/outer degrees and scattering,
///   27 outer cosine, 28..30 unit emission, 31 inner cosine, 32 resolved
///   intensity (non-photometric for unitless), 33..34 outer and inner sines, 35 reserved.
///   Words 12..34 are float bits. Environment, unsupported units and unrepresentable
///   conversions have no resolved intensity. Geometric tests ignore energy.
struct FLightFrame
{
	U64 Snapshot{}, Session{}, Revision{}, UploadedBytes{};
	U32 Capacity{}, HighWater{}, Live{}, Retiring{}, Reused{};
	FRDGBufferHandle Table;
	std::vector<FWrite> Writes;
	std::shared_ptr<const Detail::FLightRecording> Recording;
};

/// Table plus an optional change buffer and upload lane. First clear,
/// optional transfer and scatter, then publish in shader-readable state.
[[nodiscard]] inline constexpr FRDGPlan LightScenePlan(U32 Capacity)
{
	return Capacity ? FRDGPlan{3,0,4} : FRDGPlan{};
}

class ILightScene
{
public:
	virtual ~ILightScene() = default;

	/// A nonzero slot budget includes rows awaiting deletion completion.
	/// Use at least one slot even for an empty set.
	[[nodiscard]] virtual bool Initialize(U32 Capacity,std::string& Error) = 0;

	/// One complete set per scene graph. Absence removes the previous
	/// identity. The submission callback publishes changes only on success.
	/// Join the submit task before calling Record again. No data borrowed
	/// from Lights survives this call.
	[[nodiscard]] virtual bool Record(IRDGBuilder& Graph,std::size_t Slot,const FSceneFrame& Scene,
		std::span<const FLight> Lights,FLightFrame& Out,std::string& Error) = 0;
	[[nodiscard]] virtual bool Close() = 0;
};
} // namespace Maho::GpuScene
