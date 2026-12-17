/// Same-graph directional virtual shadow maps. See docs/RENDER_VIRTUAL_SHADOW_MAP.md.
#pragma once

#include <GpuScene/IGpuScene.h>

namespace Maho::GpuScene
{
inline constexpr U32 KVsmVersion = 1;
inline constexpr U32 KVsmHeaderWords = 64;
inline constexpr U32 KVsmLevels = 32;
inline constexpr U32 KVsmLevelWords = 16;
inline constexpr U32 KVsmPageSize = 128;
inline constexpr U32 KVsmPagesPerAxis = 128;
inline constexpr U32 KVsmPageWords = KVsmPageSize*KVsmPageSize;
inline constexpr U32 KVsmTableBase = KVsmHeaderWords+KVsmLevels*KVsmLevelWords;
inline constexpr U32 KVsmTableEnd = KVsmTableBase+KVsmLevels*KVsmPagesPerAxis*KVsmPagesPerAxis;
inline constexpr U32 KVsmTaskWords = 5;

enum class EVsmFilterType : U32
{
	Point = 0, // UE SampleVirtualShadowMapDirectional (RayCount == 0 single-tap fallback)
	Smrt = 1, // UE TraceDirectional + SMRTRayCast (default)
};

/// Zero-initialization leaves the original geometry visibility producer
/// selected. Clusters bounds the complete caster cut, including offscreen work.
/// The SMRT defaults mirror UE 5.6 r.Shadow.Virtual.SMRT.*Directional and
/// UDirectionalLightComponent::LightSourceAngle.
struct FVsmBudget
{
	U32 Pages{}, Clusters{};
	float ResolutionLodBias{}; // additive to the projection scale, lower requests finer pages
	float NormalBias = 0.5f; // UE r.Shadow.Virtual.NormalBias; 0 disables the receiver offset
	EVsmFilterType FilterType = EVsmFilterType::Smrt;
	U32 SmrtRayCount = 7; // RayCountDirectional, [1,64]
	U32 SmrtSamplesPerRay = 8; // SamplesPerRayDirectional, [1,64]
	float SmrtRayLengthScale = 1.5f; // RayLengthScaleDirectional, finite and > 0
	float SmrtExtrapolateMaxSlope = 5.0f; // ExtrapolateMaxSlopeDirectional in centimetres per t, finite and >= 0
	float SmrtTexelDitherScale = 2.0f; // TexelDitherScaleDirectional, finite and >= 0
	float SmrtSourceAngleDegrees = 0.5357f; // full sun angle, [0,60]; SourceRadius = sin(half angle)

	[[nodiscard]] constexpr U64 MetaWords() const { return KVsmTableEnd+U64(KVsmTaskWords)*Clusters; }
	[[nodiscard]] constexpr U64 DepthWords() const { return U64(KVsmPageWords)*Pages; }
	[[nodiscard]] constexpr U64 CaptureBytes(bool Inspect) const
	{
		return Pages ? 4*(Inspect ? KVsmTableEnd+DepthWords() : KVsmHeaderWords) : 0;
	}
	[[nodiscard]] bool operator==(const FVsmBudget&) const noexcept = default;
};

/// Owned by FDirectFrame. Access within this graph and this view only.
/// Meta is the report, projection levels, page table and compacted tasks.
/// Depth is a contiguous array of physical pages, Arguments a dispatch command.
struct FVsmFrame
{
	FVsmBudget Budget;
	FRDGBufferHandle Meta, Depth, Arguments;
	[[nodiscard]] bool operator==(const FVsmFrame&) const noexcept = default;
};

struct FVsmReport
{
	// Version, fault, physical and cluster capacities, light slot + 1,
	// active levels, requested/allocated pages, casters, tasks, faces,
	// writes, masks/rejections, VT samples/requests, coarse/unserved.
	std::array<U32,KVsmHeaderWords> Header{};
	// Inspection only. Meta includes the header through the last table
	// entry. Only initialized physical pages [0, Header[7]) are returned.
	std::vector<U32> Meta, Depth;
};
} // namespace Maho::GpuScene
