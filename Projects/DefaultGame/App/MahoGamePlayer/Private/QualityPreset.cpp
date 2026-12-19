#include "QualityPreset.h"

#include "RenderScenePipeline.h"

#include <algorithm>
#include <cmath>
#include <string_view>

namespace Maho
{
namespace
{
[[nodiscard]] bool EqualsAsciiCaseInsensitive(std::string_view A, std::string_view B) noexcept
{
	if (A.size() != B.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < A.size(); ++Index)
	{
		char Left  = A[Index];
		char Right = B[Index];
		if (Left >= 'A' && Left <= 'Z')
		{
			Left = static_cast<char>(Left - 'A' + 'a');
		}
		if (Right >= 'A' && Right <= 'Z')
		{
			Right = static_cast<char>(Right - 'A' + 'a');
		}
		if (Left != Right)
		{
			return false;
		}
	}
	return true;
}

[[nodiscard]] float ClampedRenderScale(float RenderScale) noexcept
{
	return (std::max)(KPostProcessTsrMinRenderScale,
		(std::min)(RenderScale, KPostProcessTsrMaxRenderScale));
}
} // namespace

bool ParseQualityPreset(std::string_view Text, EQualityPresetType& Out)
{
	if (EqualsAsciiCaseInsensitive(Text, "default"))
	{
		Out = EQualityPresetType::Default;
		return true;
	}
	if (EqualsAsciiCaseInsensitive(Text, "aaa"))
	{
		Out = EQualityPresetType::Aaa;
		return true;
	}
	return false;
}

const char* QualityPresetName(EQualityPresetType Preset) noexcept
{
	switch (Preset)
	{
	case EQualityPresetType::Default: return "default";
	case EQualityPresetType::Aaa: return "aaa";
	}
	return "default";
}

float ResolveTsrRenderScale(EQualityPresetType Preset, std::optional<float> ExplicitScale)
{
	if (ExplicitScale && std::isfinite(*ExplicitScale))
	{
		const float Scale = *ExplicitScale;
		if (Scale >= KPostProcessTsrMinRenderScale && Scale <= KPostProcessTsrMaxRenderScale)
		{
			// The four canonical ratios are snapped so a parsed `0.67` and the literal `0.67f` cannot
			// differ by a float rounding step and select a different jitter prime.
			static constexpr float KCanonical[] = { 0.50f, 0.67f, 0.75f, 1.00f };
			for (const float Candidate : KCanonical)
			{
				if (std::fabs(Scale - Candidate) <= 1.0e-4f)
				{
					return Candidate;
				}
			}
			return Scale;
		}
	}
	return (Preset == EQualityPresetType::Aaa) ? 0.67f : 1.0f;
}

void ApplyQualityPresetToPostProcess(EQualityPresetType Preset, float RenderScale,
	FPostProcessParams& Params)
{
	if (Preset != EQualityPresetType::Aaa)
	{
		return; // `Default` is a pure no-op: 100% byte-identical parameters.
	}
	const float Scale = ClampedRenderScale(RenderScale);

	// Energy-conserving physical Bloom (UE 5.6 Karis prefilter + progressive tent scatter).
	Params.bEnableBloom            = true;
	Params.bEnablePhysicalBloom    = true;
	Params.BloomThreshold          = 1.0f;
	Params.BloomKnee               = 0.5f;
	Params.BloomIntensity          = 0.04f;
	Params.BloomScatter            = 0.65f;
	Params.bBloomExposureThreshold = true;

	// UE 5.6 64-bin histogram auto-exposure with the exact asymmetric eye adaptation.
	Params.bAutoExposure               = true;
	Params.bUseUeEyeAdaptation         = true;
	Params.KeyValue                    = 0.18f;
	Params.LowPercent                  = 0.10f;
	Params.HighPercent                 = 0.95f;
	Params.AdaptSpeedUp                = 3.0f;
	Params.AdaptSpeedDown              = 1.5f;
	Params.EyeAdaptationStartDistance  = 1.5f;
	Params.MinEV100                    = -4.0f;
	Params.MaxEV100                    = 12.0f;

	// UE 5.6 ACES filmic tone mapping + the 32^3 color-grading LUT + the authored film curve.
	Params.bUseAcesColorGradingLut = true;
	Params.ToneMapper             = EToneMapperType::ACESFitted;
	Params.bEnableFilmCurve       = true;
	Params.FilmSlope              = 0.88f;
	Params.FilmToe                = 0.55f;
	Params.FilmShoulder           = 0.26f;
	Params.FilmBlackClip          = 0.0f;
	Params.FilmWhiteClip          = 0.04f;
	Params.BlueCorrection         = 0.6f;
	Params.ExpandGamut            = 1.0f;
	Params.ToneCurveAmount        = 1.0f;
	Params.DitherStrength         = 1.0f;

	// True low-resolution TSR. FXAA is switched off explicitly: a temporal resolve already owns AA.
	Params.AntiAliasingType = EAntiAliasingType::Tsr;
	Params.bEnableFxaa      = false;
	Params.Tsr.bEnabled     = true;
	Params.Tsr.RenderScale  = Scale;
}

void ApplyQualityPresetToSceneBudget(EQualityPresetType Preset, float RenderScale,
	FSceneViewBudget& Budget)
{
	if (Preset != EQualityPresetType::Aaa)
	{
		return; // `Default` is a pure no-op: every pre-existing budget field stays untouched.
	}
	const float Scale = ClampedRenderScale(RenderScale);

	// Physical sky with the aerial-perspective LUT and ApplyFog, plus the 3D Froxel fog volume and
	// its temporal reprojection. The pipeline runs the complete atmosphere compose path when either
	// switch is on, so setting both arms LUTs, AP, Froxel and ApplyFog in one step.
	Budget.SkyAtmosphere         = true;
	Budget.VolumetricFog         = true;
	Budget.VolumetricFogTemporal = true;
	Budget.FroxelFog.bEnable     = true;

	// Screen-space occlusion: GTAO + contact shadows (both part of the AAA lighting response).
	Budget.ScreenSpaceOcclusion.Gtao.Enabled           = true;
	Budget.ScreenSpaceOcclusion.ContactShadows.Enabled = true;

	// Wave 2M PBR MaterialGBuffer + Wave 2A real-time IBL / SSR / SSGI: the
	// material publication feeds the reflection material contract and the
	// SSR/SSGI composite folds into the exported HDR colour. Each default-off
	// mechanism is opted into only by this preset.
	Budget.PbrMaterial.Enabled                         = true;
	Budget.PbrMaterial.EnergyConservation              = true;
	Budget.AtmosphereIbl.bEnable                       = true;
	Budget.ScreenSpaceReflections.Ssr.Enabled          = true;
	Budget.ScreenSpaceReflections.Ssgi.Enabled         = true;

	// True low-resolution TSR at the resolved scale, with the UE 5.6 prime jitter period.
	Budget.TemporalAA       = true;
	Budget.TemporalAAType   = EAntiAliasingType::Tsr;
	Budget.RenderScale      = Scale;
	Budget.TaaJitterPhases  = PostProcessTsrJitterPhases(Scale);

	// The complete AAA post-process parameter block. `FRenderScenePipeline` takes this override
	// instead of its historical `MakeTaaParams` baseline when the preset names `Aaa`.
	Budget.bUseQualityPresetPostProcess = true;
	Budget.QualityPreset                = EQualityPresetType::Aaa;
	Budget.bUsePostProcessParamsOverride = true;
	Budget.PostProcessParamsOverride     = FPostProcessParams{};
	ApplyQualityPresetToPostProcess(EQualityPresetType::Aaa, Scale, Budget.PostProcessParamsOverride);
	// The pipeline synchronises these two from the budget anyway; writing them here keeps a caller
	// that only reads the budget's override consistent with the budget's own scale / AA mode.
	Budget.PostProcessParamsOverride.Tsr.RenderScale = Scale;
	Budget.PostProcessParamsOverride.AntiAliasingType = EAntiAliasingType::Tsr;
}
} // namespace Maho
