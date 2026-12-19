/// @file
/// @brief The project-side quality preset ladder: the ONE switch a host flips to opt into the full
///        cinematic chain (physical Bloom + UE 5.6 histogram auto-exposure + ACES filmic 32^3 LUT
///        grading + true low-resolution TSR super resolution + sky / froxel fog / GTAO / contact
///        shadows).
///
/// WHY a project-side preset instead of more engine knobs:
///   The engine mechanisms (`PostProcess`, `Atmosphere`, `GpuScene`) stay generic; "what a host calls
///   AAA" is a PROJECT decision. This header is the single place that decision is spelled out, so a
///   future preset (`High`, `Aaa`, ...) is one table change and never a second launcher branch.
///
/// BACKWARD COMPATIBILITY:
///   `EQualityPresetType::Default` is a pure no-op in every function below. A host that never passes
///   `--quality-preset` keeps the exact baseline parameters, budgets and pixels it had before this
///   header existed.
#pragma once

#include <PostProcess/IPostProcess.h>

#include <cstdint>
#include <optional>
#include <string_view>

namespace Maho
{
struct FSceneViewBudget;

/// @brief The project's quality ladder. Only `Default` and `Aaa` are wired today; `Type` (not `Kind`)
///        follows the repository's R9 naming rule.
enum class EQualityPresetType : std::uint32_t
{
	Default = 0,
	Aaa     = 1,
};

/// @brief Parse `default` / `aaa` (ASCII case-insensitive). Returns false for any other text and leaves
///        `Out` untouched, so a caller can treat a failed parse as a hard CLI error.
[[nodiscard]] bool ParseQualityPreset(std::string_view Text, EQualityPresetType& Out);

/// @brief The display name of a preset (for the runtime report).
[[nodiscard]] const char* QualityPresetName(EQualityPresetType Preset) noexcept;

/// @brief Resolve the TSR render scale for a preset.
///
/// `Default` resolves to `1.0` (no reconstruction) and `Aaa` to `0.67` when no explicit scale is
/// given. An explicit scale is honoured only inside `[KPostProcessTsrMinRenderScale,
/// KPostProcessTsrMaxRenderScale]`; the four canonical shipping ratios (`0.50`, `0.67`, `0.75`,
/// `1.00`) are snapped to their exact float values so `0.67f` and a parsed `"0.67"` cannot disagree
/// by one ULP and change the jitter prime. An explicit value outside the TSR window is ignored (the
/// preset default wins) -- CLI callers reject it before this point.
[[nodiscard]] float ResolveTsrRenderScale(EQualityPresetType Preset,
	std::optional<float> ExplicitScale);

/// @brief Apply a preset to a `FPostProcessParams`.
///
/// `Default` performs ZERO writes (100% byte-identical parameters). `Aaa` arms:
///   - energy-conserving physical Bloom (threshold `1.0`, knee `0.5`, intensity `0.04` = the scatter
///     fraction, `BloomScatter = 0.65`, exposure-aware threshold);
///   - UE 5.6 64-bin histogram auto-exposure with the exact eye-adaptation rates and EV100 window;
///   - UE 5.6 ACES filmic tone mapping with the 32^3 color-grading LUT and the authored film curve;
///   - TSR at `RenderScale` with FXAA off.
void ApplyQualityPresetToPostProcess(EQualityPresetType Preset, float RenderScale,
	FPostProcessParams& Params);

/// @brief Apply a preset to a `FSceneViewBudget`.
///
/// `Default` performs ZERO writes. `Aaa` turns on every pre-processing / lighting mechanism the
/// cinematic look needs (sky atmosphere + aerial perspective, froxel volumetric fog with temporal
/// reprojection, GTAO, contact shadows, TSR at `RenderScale` with the `PostProcessTsrJitterPhases`
/// jitter period) and publishes the complete AAA `FPostProcessParams` through the budget override so
/// `FRenderScenePipeline` uses it instead of its historical `MakeTaaParams` baseline.
void ApplyQualityPresetToSceneBudget(EQualityPresetType Preset, float RenderScale,
	FSceneViewBudget& Budget);
} // namespace Maho
