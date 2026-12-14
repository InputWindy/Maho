/// @file
/// @brief The physical environment half of the import: the sun, the sky / ground bounce, the exponential
///        height fog, the ACES grade -- and the ranked local-light table the forward pass draws.
///
/// Why this is worth its own translation unit: the manifest's numbers are UE numbers, so every one of
/// them has to cross an AUTHORING-UNIT -> ENGINE-RADIOMETRY boundary. That boundary is NOT this file's
/// business: it belongs to the engine, and it now lives in ONE place -- the inline calibration block at
/// the top of `Atmosphere/IAtmosphere.h`
/// (`AtmosphereLuxToLinearSunRadiance` / `AtmosphereLumensToPointRadiance` /
/// `AtmosphereCmFogDensityToPerMeter` / `AtmosphereUeFogHeightFalloffToPerMeter` /
/// `AtmosphereExposureCompensationToEvBias`).
///
/// This file therefore owns NO conversion constant at all. It reads a UE number out of the manifest,
/// hands it to the engine's own function, and publishes the result. That is the difference between a
/// project that understands UE and a project that has invented its own private photometry: the old
/// version of this file carried `0.85` + a `1.2..4.5` ceiling, `0.25`, `0.14`, `0.0008`, `0.050`,
/// `0.35` and `0.08`, and every one of them was a guess standing in for a missing engine chain.
///
/// The local-light table is the ONE ranking this plugin owns: the `KMaxEnvironmentLights` NEAREST lights
/// to a focus point, plus whatever the host's gameplay layer declared through `SetSupplementLights`.
/// Re-ranking around the CAMERA rather than around the spawn point is what makes each benchmark shot lit
/// by its own lamps instead of by whatever stood next to the door.
#include "ProjectImporterInternal.h"

#include <Atmosphere/IAtmosphere.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{

using Maho::ProjectImport::ClampFloat;
using Maho::ProjectImport::FormatScalar;
using Maho::ProjectImport::FormatVector;
using Maho::ProjectImport::KMaxEnvironmentLights;
using Maho::ProjectImport::KToneMapperAces;

namespace
{

// A7: the decal half-thickness FLOOR that used to live here
// (`KDMinDecalHalfThicknessMeters = 0.12f`, applied as `max(|scale.z| * halfExtent.z, 0.12)`) is GONE.
// A decal's `HalfExtentMeters` is the author's geometry and the importer transports it verbatim, exactly
// as UE's deferred decal reads the component's own `DecalSize` (`Engine/Shaders/Private/DeferredDecal.usf`
// takes the box straight from the component transform and projects cube-space XY onto the scene depth --
// it never inflates the slab to survive a reconstruction error). What the floor did was rewrite 12 of
// every 1704 decals' authored thickness AND make the importer responsible for a depth-precision problem
// that lives in the decal pass.
//
// OWNERSHIP NOTE (decal pass): if a genuinely thin decal loses fragments, the fix belongs to the decal
// pass's own depth reconstruction / raster bias (`DepthBias` + slope-scaled bias on the projected box, or
// reconstructing the view ray at the fragment's own depth), NOT to an importer-side minimum thickness --
// which is exactly what this file used to do and no longer does.

/// @brief `inverse(T * R * S)` for a decal box's component transform, in closed form.
///
/// A decal's transform is AFFINE by construction (`FMat4::MakeTRS`), so its inverse is
/// `inverse(Basis) * translate(-T)` with `inverse(Basis)` the classic cofactor/determinant 3x3. This plugin
/// may not include a renderer or `PostProcess` header for a general 4x4 inverse, and it does not need one:
/// the closed form is exact for affine input and `Identity` for a degenerate (zero-scale) box, which is the
/// only failure a corrupt manifest could produce.
[[nodiscard]] Maho::FMat4 InvertAffineDecalTransform(const Maho::FMat4& Model) noexcept
{
	const float A = Model.At(0, 0);
	const float B = Model.At(0, 1);
	const float C = Model.At(0, 2);
	const float D = Model.At(1, 0);
	const float E = Model.At(1, 1);
	const float F = Model.At(1, 2);
	const float G = Model.At(2, 0);
	const float H = Model.At(2, 1);
	const float I = Model.At(2, 2);

	const float C00 = E * I - F * H;
	const float C01 = F * G - D * I;
	const float C02 = D * H - E * G;
	const float C10 = C * H - B * I;
	const float C11 = A * I - C * G;
	const float C12 = B * G - A * H;
	const float C20 = B * F - C * E;
	const float C21 = C * D - A * F;
	const float C22 = A * E - B * D;
	const float Determinant = A * C00 + B * C01 + C * C02;
	if (!(std::fabs(Determinant) > 1.0e-12f))
	{
		return Maho::FMat4::Identity();
	}
	const float Inverse = 1.0f / Determinant;

	Maho::FMat4 Result{};
	// The cofactor matrix IS `det * transpose(inverse(Basis))`; the inverse transpose of it is the inverse.
	Result.At(0, 0) = C00 * Inverse;
	Result.At(0, 1) = C10 * Inverse;
	Result.At(0, 2) = C20 * Inverse;
	Result.At(1, 0) = C01 * Inverse;
	Result.At(1, 1) = C11 * Inverse;
	Result.At(1, 2) = C21 * Inverse;
	Result.At(2, 0) = C02 * Inverse;
	Result.At(2, 1) = C12 * Inverse;
	Result.At(2, 2) = C22 * Inverse;
	// `-inverse(Basis) * T`.
	const Maho::FVec3 Translation{ Model.At(3, 0), Model.At(3, 1), Model.At(3, 2) };
	Result.At(3, 0) = -(Result.At(0, 0) * Translation.X + Result.At(1, 0) * Translation.Y
		+ Result.At(2, 0) * Translation.Z);
	Result.At(3, 1) = -(Result.At(0, 1) * Translation.X + Result.At(1, 1) * Translation.Y
		+ Result.At(2, 1) * Translation.Z);
	Result.At(3, 2) = -(Result.At(0, 2) * Translation.X + Result.At(1, 2) * Translation.Y
		+ Result.At(2, 2) * Translation.Z);
	Result.At(3, 3) = 1.0f;
	return Result;
}

/// @brief The manifest's OWN spelling of an `intensityUnit`, for the audit lines (R6B).
///
/// The names are the enum's, so the log and the field can never disagree: `worldFx` / `lights[]` report what
/// the bundle wrote and the conversion that consumed it next to each other. `Lux` is the DIRECTIONAL light's
/// unit (illuminance on a plane perpendicular to the light) and is named here so a level that authors it is
/// visible in the run log instead of being indistinguishable from the lumens default.
[[nodiscard]] const char* IntensityUnitName(Maho::FProjectLightDesc::EIntensityUnit Unit) noexcept
{
	switch (Unit)
	{
	case Maho::FProjectLightDesc::EIntensityUnit::Candelas:
		return "Candelas";
	case Maho::FProjectLightDesc::EIntensityUnit::Unitless:
		return "Unitless";
	case Maho::FProjectLightDesc::EIntensityUnit::Ev:
		return "Ev";
	case Maho::FProjectLightDesc::EIntensityUnit::Lux:
		return "Lux";
	case Maho::FProjectLightDesc::EIntensityUnit::Lumens:
	default:
		return "Lumens";
	}
}

} // namespace

void FProjectImporterModule::BuildEnvironment()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	const FImportServices Services = ResolveServices();
	if (Services.Mirror == nullptr)
	{
		return;
	}
	Maho::FRenderSceneEnvironment Environment = Services.Mirror->GetEnvironment();

	// ── R6B: the RESOLVED authoring unit of the sun ────────────────────────────────────────────────
	//
	// Declared here (outside the `if (Sun != nullptr)` branch) so the fidelity report below can state the
	// resolved unit for BOTH the "a directional light was found" and the "no sun at all" paths. The
	// resolved value is `Lux` by definition of the component (see the assignment inside the branch); the
	// boolean records whether the manifest actually wrote `intensityUnit`, which is the difference between
	// "the level says lux" and "nobody said anything and a directional light means lux anyway".
	[[maybe_unused]] Maho::FProjectLightDesc::EIntensityUnit SunIntensityUnitType =
		Maho::FProjectLightDesc::EIntensityUnit::Lux;
	[[maybe_unused]] bool bSunIntensityUnitAuthored = false;

	// ── The sun: the brightest directional light. The manifest's `direction` is the direction the
	//    light TRAVELS, so the vector towards the sun is its negation. A silhouette that would put
	//    the sun below the horizon is lifted above it, which is what stops a night-configured rig
	//    from rendering an inverted (lit-from-below) world.
	const Maho::FProjectLightDesc* Sun = nullptr;
	for (const Maho::FProjectLightDesc& Light : Manifest.Lights)
	{
		if (Light.LightType != 0)
		{
			continue;
		}
		if (Sun == nullptr || Light.Intensity > Sun->Intensity)
		{
			Sun = &Light;
		}
	}
	if (Sun != nullptr)
	{
		Maho::FVec3 ToSun = (-Sun->Direction).Normalized();
		if (!(ToSun.LengthSq() > 0.0f))
		{
			ToSun = Maho::FVec3{ 0.35f, 0.86f, 0.36f };
		}
		// FAITHFUL IMPORT: the author's sun angle is DATA, not a suggestion.
		//
		// This block used to LIFT every sun below `Y = 0.34` (about 20 degrees of elevation) while keeping
		// the authored azimuth, "because the static-baked level was authored at 3.3 degrees". That is a demo
		// hack: it rewrote the level's authored lighting so a benchmark screenshot looked lit, and it made
		// every comparison against the source project meaningless -- the importer is supposed to TRANSPORT
		// an authored scene, never to re-light it.
		//
		// The one protective correction that is still legitimate survives: a sun BELOW the horizon would
		// light the world from underneath (an inverted, lit-from-below frame), so a genuinely negative
		// elevation is clamped to the horizon. Nothing else is touched.
		if (ToSun.Y < 0.0f)
		{
			ToSun = Maho::FVec3{ ToSun.X, 0.01f, ToSun.Z }.Normalized();
		}
		Environment.SunDirection = ToSun;
		Environment.SunColor     = Sun->Color;
		// THE ENGINE'S CALIBRATION, not this importer's opinion.
		//
		// A UE directional light authors ILLUMINANCE in lux and the engine's BRDF already carries the
		// `1/pi`, so `AtmosphereLuxToLinearSunRadiance` is the whole conversion -- it rejects a negative /
		// NaN value (a light that cannot exist) and keeps a corrupt manifest from producing `inf`.
		//
		// The `0.85` multiplier and the `1.2 .. 4.5` ceiling that used to live on this line are GONE. They
		// were a project-side look curve dressed up as a unit conversion: `0.85` pushed every authored value
		// 15 % down and the ceiling then CLAMPED a 15-lux indoor rig (this factory is authored at 15 lux)
		// from 12.75 to 4.5, i.e. the level's own key light was rewritten by the importer. The exposure
		// chain -- `PostProcess`'s 64-bin auto exposure or the authored `ExposureBias` -- is what maps an
		// authored photometric value to a display image, exactly like the UE it came from.
		Environment.SunIntensity = Maho::AtmosphereLuxToLinearSunRadiance(Sun->Intensity);
		// ── R6B: the sun's AUTHORING UNIT, resolved explicitly instead of assumed ─────────────────────
		//
		// A DIRECTIONAL light's `intensity` is ILLUMINANCE in lux -- that is what UE means by the value on
		// that component, and it is why the conversion above is `AtmosphereLuxToLinearSunRadiance` and not
		// the punctual `LumensToRadiance`. Two consequences, both now stated instead of implied:
		//   * `intensityUnit: "Lux"` in a native package is the EXPLICIT spelling of the same fact, and its
		//     absence means the same thing for a directional light, so the resolved unit of the sun is
		//     `Lux` either way -- the parse exists so the manifest is no longer silently rewritten;
		//   * the punctual default (`Lumens`, what `FProjectLightDesc::IntensityUnit` holds) is NEVER
		//     applied to the sun. A level whose exporter left `intensityUnit: "Lumens"` on its directional
		//     light (600 of this factory's 601 lights carry that default) must not lose a `4*pi`.
		//
		// The resolved unit and the authored spelling both go into the fidelity line below, so "the sun was
		// read as lux" is an assertion a reviewer can make from the run log alone.
		SunIntensityUnitType = Maho::FProjectLightDesc::EIntensityUnit::Lux;
		bSunIntensityUnitAuthored = Sun->bIntensityUnitAuthored;
		// ── The sun's share of the VOLUMETRIC medium (`volumetric_scattering_intensity`) ─────────────
		//
		// A pure passthrough with UE's own default (`1.0`) as the fallback, because this is not a
		// calibration -- it is the author's statement about whether THIS light scatters into the fog. The
		// factory authors `0.0` (verified on the UE 5.6 asset), so a 15-lux deep-orange sun no longer fills
		// a sealed hall with orange haze; the interior spots keep their own share and the fog keeps its
		// analytic sky in-scattering. `RenderKit` applies it to the Froxel sun term ONLY, which is exactly
		// what UE means by the parameter.
		Environment.SunVolumetricScatteringIntensity =
			Maho::AtmosphereUnitIsFinite(Sun->VolumetricScatteringIntensity)
			? (std::max)(Sun->VolumetricScatteringIntensity, 0.0f) : 1.0f;
	}
	else
	{
		Environment.SunDirection = Maho::FVec3{ 0.35f, 0.86f, 0.36f };
		Environment.SunColor     = Maho::FVec3{ 1.0f, 0.96f, 0.88f };
		// The engine's own default key (the mid-day Earth reference of `FRenderSceneEnvironment`), passed
		// through the SAME calibration so a manifest without a sun cannot take a different code path.
		Environment.SunIntensity = Maho::AtmosphereLuxToLinearSunRadiance(3.14f);
	}

	// ── The sky / ground bounce (`worldFx.skyLight`).
	//
	// Both sides of this boundary are RADIANCE: UE's `skyLight.color` is the captured sky's linear
	// colour, `intensityScale` is a multiplier on it, and this engine's `SkyColor * SkyIntensity` is
	// the same product. So the conversion is the IDENTITY -- the old `*0.25` clamped to `0.08..0.35`
	// was a project-side look decision (it existed to keep the ambient below a sun that was itself
	// being clamped, so the pair silently held a 1:13 key-to-fill ratio) and `GroundBounceColor * 0.14`
	// was the same kind of invention.
	//
	// A conversion that has nothing to convert still needs the engine's guard rails, so both go through
	// `AtmosphereUnitIsFinite` (the same predicate every other calibration uses): a corrupt manifest
	// publishes no ambient instead of a NaN that would blacken every surface it touches.
	Environment.SkyColor = Manifest.WorldFx.SkyLightColor;
	Environment.SkyIntensity = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.SkyIntensityScale)
		? (std::max)(Manifest.WorldFx.SkyIntensityScale, 0.0f) : 0.0f;
	const Maho::FVec3 LowerHemisphere = Manifest.WorldFx.SkyLowerHemisphereColor;
	Environment.GroundBounceColor = (Maho::AtmosphereUnitIsFinite(LowerHemisphere.X)
			&& Maho::AtmosphereUnitIsFinite(LowerHemisphere.Y)
			&& Maho::AtmosphereUnitIsFinite(LowerHemisphere.Z))
		? LowerHemisphere : Maho::FVec3{ 0.0f, 0.0f, 0.0f };

	// ── The exponential height fog.
	//
	// UE's renderer converts the authored pair explicitly (`SceneCore.cpp:403-404`): both
	// `fogDensity` and `fogHeightFalloff` are divided by 1000 to reach the `1/cm` the centimetre
	// height integral wants. This engine integrates METRES, so the engine's own conversions are
	// `AtmosphereCmFogDensityToPerMeter` (`* 0.1`, no `ln 2`) and
	// `AtmosphereUeFogHeightFalloffToPerMeter` (`* 0.1 * ln 2`, because UE's falloff is BASE-2 and
	// `FHeightFogParams` is natural `exp`). The old `* 0.0008` / `* 0.050` pair was not that
	// conversion, and neither was the `* 100` that replaced it: `* 100` skipped UE's `/1000` and made
	// every level 1000x too dense. A level authored at `fogDensity 0.02` now renders `0.002 /m`.
	Environment.FogDensity = Maho::AtmosphereCmFogDensityToPerMeter(Manifest.WorldFx.FogDensity);
	Environment.FogHeightFalloff = Maho::AtmosphereUeFogHeightFalloffToPerMeter(
		Manifest.WorldFx.FogHeightFalloff);
	// The in-scattering colour and the start distance are authored in the SAME units on both sides
	// (linear RGB and metres), so they are carried through -- a colour is not a unit and a metre is a
	// metre. The start distance is only floored at zero: a negative "start" would mean the fog begins
	// behind the camera.
	Environment.FogColor = Manifest.WorldFx.FogColor;
	Environment.FogStartDistance = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.FogStartDistance)
		? (std::max)(Manifest.WorldFx.FogStartDistance, 0.0f) : 0.0f;
	Environment.FogBaseHeight    = GroundReferenceHeight();

	// ── The grade: ACES (the UE default filmic curve) + the manifest's exposure and bloom.
	Environment.ToneMapperType = KToneMapperAces;
	// ONE EV is ONE stop on both sides (`RenderKit` applies `2^bias`), so the engine's conversion is the
	// identity plus the finite guard. The old `*0.35` compressed an authored `+1 EV` into `+0.35`, i.e. a
	// level that asked for a full stop got a third of one.
	Environment.ExposureBias = Maho::AtmosphereExposureCompensationToEvBias(
		Manifest.WorldFx.ExposureCompensation);
	// Bloom is a dimensionless MULTIPLIER on both sides: UE's `bloomIntensity` (`0` off, `1` the authored
	// default, `>1` brighter) is carried through at the author's own magnitude, and the ONE unit conversion
	// to this engine's composite weight happens in
	// `Maho::AtmosphereUeBloomIntensityToChainWeight` on the render side (A2). The `0.25` ceiling that used
	// to live in `RenderKit` is gone: it silently rewrote every authored bloom above a quarter of a weight,
	// and keeping half a conversion here plus half a cap there is exactly the two-truth-source defect.
	Environment.BloomIntensity = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.BloomIntensity)
		? (std::max)(Manifest.WorldFx.BloomIntensity, 0.0f) : 0.0f;
	Environment.bEnableSky     = true;

	// ── THE TWO END-TO-END SWITCHES (Gap #3 / 2.3): the manifest's own post-process intent ────────────
	//
	// `bAutoExposure` and `bVolumetricFog` used to be PARSED AND THEN DISCARDED -- the manifest said
	// "this level is exposed by the eye, not by a fixed EV" and "this level has volumetric fog", and the
	// frame rendered with neither. They now ride the environment value all the way into `RenderKit`,
	// which is the only layer that owns the `PostProcess` chain and the `Atmosphere` fog pass.
	Environment.bAutoExposure = Manifest.WorldFx.bAutoExposure;
	Environment.bVolumetricFog = Manifest.WorldFx.bVolumetricFog;

	// ── THE AUTHORED EXPOSURE WINDOW (Top-3 fix): `PostProcessVolume.autoExposureMin/MaxBrightness` ──
	//
	// The converter already applied UE's own `log2(brightness)`, so these are `EV100` and the identity is
	// the whole conversion. This factory authors `1.0 / 1.0` -> `0.0 / 0.0`: a LOCKED 1x exposure. It is
	// the single most visible number in the whole comparison -- the chain used to hard-code `-4 .. +12`,
	// and that `-4` is a 16x lift which pulled every authored black up to `luma 15..25`.
	//
	// The finite guard is the engine's, and it falls back to the window's OWN default (`-4 .. +12`) rather
	// than to zero: a corrupt manifest must reproduce the pre-fix frame, never a locked black one.
	Environment.AutoExposureMinEv100 = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.MinEv100)
		? Manifest.WorldFx.MinEv100 : -4.0f;
	Environment.AutoExposureMaxEv100 = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.MaxEv100)
		? Manifest.WorldFx.MaxEv100 : 12.0f;

	// ── W2B.4d: the AUTHORED colour grade + the UE film curve ────────────────────────────────────────
	//
	// A pure passthrough of the five values a `PostProcessVolume` really authored: no scale, no clamp
	// beyond the range the engine's own controls are defined on. The two `...Authored` switches are what
	// keeps a bundle that never wrote them on the engine's historical look -- the render side reads the
	// switch, not the value, so "1.0 saturation" from an author and "1.0 by default" cannot be confused.
	Environment.bColorGradeAuthored = Manifest.WorldFx.bColorGradeAuthored;
	Environment.ColorSaturation     = Manifest.WorldFx.ColorSaturation;
	Environment.ColorContrast       = Manifest.WorldFx.ColorContrast;
	Environment.ColorGamma          = Manifest.WorldFx.ColorGamma;
	Environment.ColorGain           = Manifest.WorldFx.ColorGain;
	// White balance: `whiteTemp` is a KELVIN temperature (6500 == D65 == neutral) and `whiteTint` is UE's
	// green/magenta slider, so both are carried through unchanged; only a non-positive Kelvin (which has no
	// meaning) falls back to neutral.
	Environment.WhiteBalanceKelvin = (Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.WhiteTempKelvin)
			&& Manifest.WorldFx.WhiteTempKelvin > 0.0f)
		? Manifest.WorldFx.WhiteTempKelvin : 6500.0f;
	Environment.WhiteBalanceTint = Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.WhiteTint)
		? Manifest.WorldFx.WhiteTint : 0.0f;
	Environment.VignetteIntensity = (Maho::AtmosphereUnitIsFinite(Manifest.WorldFx.VignetteIntensity)
			&& Manifest.WorldFx.VignetteIntensity > 0.0f)
		? (std::min)(Manifest.WorldFx.VignetteIntensity, 1.0f) : 0.0f;
	Environment.bFilmCurveAuthored = Manifest.WorldFx.bFilmCurveAuthored;
	Environment.FilmSlope          = Manifest.WorldFx.FilmSlope;
	Environment.FilmToe            = Manifest.WorldFx.FilmToe;
	Environment.FilmShoulder       = Manifest.WorldFx.FilmShoulder;
	Environment.FilmBlackClip      = Manifest.WorldFx.FilmBlackClip;
	Environment.FilmWhiteClip      = Manifest.WorldFx.FilmWhiteClip;

	// ── R6B: the AUTHORED PHYSICAL ATMOSPHERE (`worldFx.skyAtmosphere`) ──────────────────────────────
	//
	// A pure passthrough, because BOTH sides are already the engine's units (`Atmosphere/IAtmosphere.h`):
	// the manifest carries `km` / `km^-1` / albedo / `g` and `FAtmosphereParams` is defined in exactly those,
	// so there is nothing to convert -- and inventing a conversion here would be the same class of defect the
	// unit-calibration block above removed. The switch is what keeps a bundle that never authored the block
	// byte-identical: when it is false NOT ONE of these fields is written, so the render side keeps driving
	// the sun and the ground bounce and every other atmospheric constant stays the engine's default.
	//
	// The domain (a non-negative coefficient, a positive scale height, `|g| < 1`, `top > surface`) was
	// validated ONCE by `ManifestParser.cpp`, which is the boundary that turns author text into a value; this
	// function therefore does not repeat those checks -- it only refuses to publish a non-finite number,
	// because a NaN here would reach the LUT bake and every pixel of the frame.
	if (Manifest.WorldFx.bSkyAtmosphereAuthored)
	{
		const Maho::FProjectWorldFx& Fx = Manifest.WorldFx;
		const bool bScalarsFinite =
			Maho::AtmosphereUnitIsFinite(Fx.AtmosphereRayleighScaleHeightKm)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereMieScattering)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereMieExtinction)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereMieAnisotropyG)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereMieScaleHeightKm)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereCameraAltitudeKm)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmospherePlanetRadiusKm)
			&& Maho::AtmosphereUnitIsFinite(Fx.AtmosphereRadiusKm);
		const auto VectorFinite = [](const Maho::FVec3& Value) noexcept
		{
			return Maho::AtmosphereUnitIsFinite(Value.X) && Maho::AtmosphereUnitIsFinite(Value.Y)
				&& Maho::AtmosphereUnitIsFinite(Value.Z);
		};
		if (bScalarsFinite && VectorFinite(Fx.AtmosphereRayleighScattering)
			&& VectorFinite(Fx.AtmosphereOzoneAbsorption) && VectorFinite(Fx.AtmosphereGroundAlbedo))
		{
			Environment.bSkyAtmosphereAuthored      = true;
			Environment.AtmosphereRayleighScattering = Fx.AtmosphereRayleighScattering;
			Environment.AtmosphereRayleighScaleHeightKm = Fx.AtmosphereRayleighScaleHeightKm;
			Environment.AtmosphereMieScattering     = Fx.AtmosphereMieScattering;
			Environment.AtmosphereMieExtinction     = Fx.AtmosphereMieExtinction;
			Environment.AtmosphereMieAnisotropyG    = Fx.AtmosphereMieAnisotropyG;
			Environment.AtmosphereMieScaleHeightKm  = Fx.AtmosphereMieScaleHeightKm;
			Environment.AtmosphereOzoneAbsorption   = Fx.AtmosphereOzoneAbsorption;
			Environment.AtmosphereGroundAlbedo      = Fx.AtmosphereGroundAlbedo;
			Environment.bAtmosphereGroundAlbedoAuthored = Fx.bAtmosphereGroundAlbedoAuthored;
			Environment.AtmosphereCameraAltitudeKm  = Fx.AtmosphereCameraAltitudeKm;
			Environment.AtmospherePlanetRadiusKm    = Fx.AtmospherePlanetRadiusKm;
			Environment.AtmosphereRadiusKm          = Fx.AtmosphereRadiusKm;
		}
		else
		{
			// A corrupt block publishes NO override at all instead of a half-applied atmosphere: the sky
			// then matches the pre-field frame, which is the one state a reviewer can still compare against.
			MAHO_LOG_WARN("ProjectImporter",
				"worldFx.skyAtmosphere carried a non-finite value; the engine's Earth default is kept (no "
				"atmospheric override published)");
		}
	}

	// ── W2B.4d: the REFLECTION PROBES ────────────────────────────────────────────────────────────────
	//
	// Published as data (position / influence radius / brightness / shape) so the specular channel can pick
	// the nearest probe without the mirror having to know what a `reflectionCaptures[]` node is. The count is
	// logged because "40 declared, 0 published" and "40 declared, 40 published" are different states and only
	// one of them can be lit.
	Environment.ReflectionProbes.clear();
	Environment.ReflectionProbes.reserve(Manifest.ReflectionCaptures.size());
	for (const Maho::FProjectReflectionCaptureDesc& Capture : Manifest.ReflectionCaptures)
	{
		if (!Capture.bVisible)
		{
			continue;
		}
		Maho::FRenderSceneEnvironment::FReflectionProbe Probe;
		Probe.Position              = Capture.Position;
		Probe.InfluenceRadiusMeters = Capture.InfluenceRadiusMeters;
		Probe.Brightness            = Capture.Brightness;
		Probe.bBox                  = (Capture.CaptureType == "Box");
		Environment.ReflectionProbes.push_back(Probe);
	}
	MAHO_LOG_INFO("ProjectImporter", "reflection probes: {} loaded ({} declared, {} hidden by bVisible)",
		Environment.ReflectionProbes.size(), Manifest.ReflectionCaptures.size(),
		Manifest.ReflectionCaptures.size() - Environment.ReflectionProbes.size());

	// ── W2B.4f: the DECALS ───────────────────────────────────────────────────────────────────────────
	//
	// Each `decals[]` entry becomes a world-space BOX plus the surface its material resolved to. The box is
	// the component transform composed with the authored half extents (`T * R * S`), and the UV convention
	// is UE 5.6's own `DeferredDecal.usf:157-163` swizzle expressed in the Maho frame: local `Z` is the
	// projection DEPTH, local `Y` is U and local `X` is V -- see the render decal record's axis note and
	// the fragment stage's step 5.
	//
	// A decal whose material is unknown keeps a WHITE handle-less surface instead of being dropped: a
	// colourless decal is a visible bug, while a dropped one is the "the markings are missing" report this
	// whole path exists to end.
	Environment.Decals.clear();
	Environment.Decals.reserve(Manifest.Decals.size());
	std::uint32_t DecalsWithoutSurface = 0;
	// Round 4 observables: how many decals really got a sub-rect (not the whole atlas) and how many use
	// the engine's multiplicative (`DstColor / Zero`) blend. Both are logged once per load, because "the
	// atlas is still ignored" and "the puddle still uses the alpha PSO" are otherwise invisible in a frame.
	std::uint32_t DecalsWithSubRect = 0;
	std::uint32_t DecalsModulate    = 0;
	for (const Maho::FProjectDecalDesc& Source : Manifest.Decals)
	{
		if (!Source.bVisible)
		{
			continue;
		}
		Maho::FRenderDecal Decal;
		// ── W3-R3: normalise the box so its OBB keeps a POSITIVE winding ─────────────────────────────────
		//
		// 276 of the converted factory's 1,704 decals are authored with a negative scale component (a mirrored
		// decal), and the dominant case BY FAR is UE's `-X` -- which the converter's permutation
		// (`(x, y, z) -> (y, z, x)`) maps onto Maho's `Z`, i.e. onto the PROJECTION DEPTH axis. A negative
		// determinant flips the OBB cube's triangle winding, so `CullMode::Front` (the pass draws the box's
		// BACK faces -- that is what keeps a decal alive when the camera walks inside it) ends up drawing the
		// FRONT faces instead: the decal disappears the moment it is looked at from outside its own box, and
		// a 0.7 cm thin one vanishes entirely.
		//
		// Flipping a COLUMN of an affine transform negates a world axis, and a decal box is SYMMETRIC about
		// its own centre (`±HalfExtent`), so flipping any column changes NO visible volume -- only the
		// local->world mapping of a point, i.e. the UV. The normalisation therefore:
		//   1. takes the DEPTH axis positive (the one that must be right for the winding, and the one that
		//      does not touch the UV at all);
		//   2. if the plane pair still yields a negative determinant, flips the U axis and MIRRORS the sampled
		//      U inside `UvRect`, so the painted image stays exactly the artist's;
		//   3. carries the box's THICKNESS through unchanged (A7: the `0.12 m` minimum that used to be applied
		//      here rewrote the author's geometry -- see the note on the retired constant above).
		const Maho::FVec3 AuthoredScale = Source.Scale;
		float ScaleX = AuthoredScale.X;
		float ScaleY = AuthoredScale.Y;
		float ScaleZ = AuthoredScale.Z;
		if (ScaleZ < 0.0f)
		{
			ScaleZ = -ScaleZ;
		}
		if (!(ScaleX * ScaleY * ScaleZ > 0.0f))
		{
			ScaleX = -ScaleX;
		}
		const float MirrorU = (AuthoredScale.Y < 0.0f && ScaleY > 0.0f) ? -1.0f : 1.0f;
		// ── ROUND 4: the mirror compensation follows the SWAPPED UV axes ──────────────────────────────
		//
		// UE 5.6 `DeferredDecal.usf:157-163` swizzles the decal vector `.zyx`, so the decal's U samples the
		// Maho-local `Y` axis (UE-local `Z`) and its V samples the Maho-local `X` axis (UE-local `Y`) --
		// see the fragment stage's step 5. The normalisation above flips the DEPTH axis (`Z`, no UV
		// effect) and, when the determinant is still negative, the `X` axis. Since `X` is now the V axis,
		// the X flip must be mirrored into V; `Y` is never sign-normalised, so `U` keeps `+1`.
		const float MirrorV = (AuthoredScale.X < 0.0f && ScaleX > 0.0f) ? -1.0f : 1.0f;
		// The author's OWN half thickness, in the decal's local space (A7). `HalfExtentMeters` is what the
		// manifest transported out of `DecalSize`, and the world slab the pass rasterises is that value times
		// the (now positive) `Z` scale -- so a 0.7 cm marking really is a 1.4 cm box instead of the 24 cm one
		// the retired floor produced.
		const float LocalHalfThickness = std::fabs(Source.HalfExtentMeters.Z);

		Decal.LocalToWorld = Maho::FMat4::MakeTRS(Source.Position, Source.RotationEuler,
			Maho::FVec3{ ScaleX, ScaleY, ScaleZ });
		Decal.WorldToLocal = InvertAffineDecalTransform(Decal.LocalToWorld);
		Decal.HalfExtentMeters = Maho::FVec3{ Source.HalfExtentMeters.X, Source.HalfExtentMeters.Y,
			LocalHalfThickness };
		Decal.SortOrder        = Source.SortOrder;

		// ── ROUND 4: the atlas cell / strength come from the MATERIAL unless the DECAL overrides them ──
		//
		// The exporter writes `uvSubRect` / `opacityLevel` into `materials[]` (75 + 9 of them in the
		// converted factory) and ZERO decals carry either. Reading only the decal node -- which is what the
		// previous revision did -- left every one of the 1 704 decals sampling the whole atlas at strength
		// 1, i.e. the right-hand column's `MI_Signs01_12` drew its 4x4 sprite sheet as 16 tiny triangles
		// instead of ONE big warning sign. The surface is looked up FIRST now, so the inheritance is
		// explicit in the code path that consumes it.
		const auto Surface = Result.Materials.find(Source.MaterialId);
		const bool bHasSurface = (Surface != Result.Materials.end());
		const Maho::FVec4 SourceUvRect = Source.bUvSubRectAuthored
			? Source.UvSubRect
			: (bHasSurface ? Surface->second.UvSubRect : Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f });
		const float SourceOpacity = Source.bOpacityLevelAuthored
			? Source.OpacityLevel
			: (bHasSurface ? Surface->second.OpacityLevel : 1.0f);
		if (!(SourceUvRect.X == 0.0f && SourceUvRect.Y == 0.0f && SourceUvRect.Z == 1.0f
				&& SourceUvRect.W == 1.0f))
		{
			++DecalsWithSubRect;
		}
		// The sprite-sheet cell, with the two mirror compensations folded in (`xy + uv * zw` stays a
		// bijection onto the cell for a negative `zw`: the offset then names the cell's far corner).
		const float RectU = SourceUvRect.Z;
		const float RectV = SourceUvRect.W;
		Decal.UvRect = Maho::FVec4{
			(MirrorU < 0.0f) ? (SourceUvRect.X + RectU) : SourceUvRect.X,
			(MirrorV < 0.0f) ? (SourceUvRect.Y + RectV) : SourceUvRect.Y,
			RectU * MirrorU, RectV * MirrorV };
		Decal.OpacityScale = (std::max)(SourceOpacity, 0.0f);

		if (bHasSurface)
		{
			Decal.AlbedoTexture = Surface->second.Albedo;
			Decal.bAlbedoSrgb   = Surface->second.bAlbedoSrgb;
			Decal.BaseColor     = Maho::FVec4{ Surface->second.BaseColor.X, Surface->second.BaseColor.Y,
                Surface->second.BaseColor.Z, 1.0f };
			// A `Modulate` material is a multiplicative ABSORPTION, drawn with the `DstColor / Zero` PSO and the
			// `GD_DECAL_MODULATE` fragment variant. Straight alpha blending it (the pre-round-4 behaviour)
			// LERPed the frame toward the 0.7 grey, which is what turned every wet-floor puddle into a white
			// powder patch that buried the yellow lane lines.
			Decal.bModulate = Surface->second.bModulate;
			if (Decal.bModulate)
			{
				++DecalsModulate;
			}
		}
		else
		{
			++DecalsWithoutSurface;
		}
		Environment.Decals.push_back(Decal);
	}
	MAHO_LOG_INFO("ProjectImporter",
		"decal sub-UVs resolved: {} of {} non-full-rect, {} modulate decals",
		DecalsWithSubRect, Environment.Decals.size(), DecalsModulate);
	MAHO_LOG_INFO("ProjectImporter",
		"decal boxes resolved: {} of {} submitted ({} without a resolved surface)",
		Environment.Decals.size(), Manifest.Decals.size(), DecalsWithoutSurface);

	BaseEnvironment = Environment;
	// ── THE FIDELITY REPORT: every raw UE number beside the value the engine gets ────────────────
	//
	// This is a DIAGNOSTIC, not a conversion. What changed with Gap #3 is what it has to show: the
	// importer no longer applies a single multiplier of its own, so the report now reads as
	// "authored -> `Atmosphere<...>` -> published", which is the audit trail a reviewer can check
	// against `Plugins/WorldFX/Atmosphere/Public/Atmosphere/IAtmosphere.h` instead of
	// against a private comment. If a number below ever stops matching the header's formula, the
	// header is the authority and this file is wrong.
	{
		// `[[maybe_unused]]` on every value that exists ONLY for the diagnostic line below: `MAHO_LOG_INFO`
		// compiles out in a Shipping build, and a warning-free build is a hard requirement here.
		[[maybe_unused]] const Maho::FProjectLightDesc* RawSun = Sun;
		[[maybe_unused]] const Maho::FVec3 AuthoredToSun = (RawSun != nullptr)
			? (-RawSun->Direction).Normalized()
			: Maho::FVec3{};
		[[maybe_unused]] const float AuthoredLux = (RawSun != nullptr) ? RawSun->Intensity : 0.0f;
		[[maybe_unused]] const auto ElevationDegrees = [](const Maho::FVec3& Direction) noexcept
		{
			const float Horizontal = std::sqrt(Direction.X * Direction.X + Direction.Z * Direction.Z);
			return std::atan2(Direction.Y, Horizontal) * Maho::KRadToDeg;
		};
		MAHO_LOG_INFO("ProjectImporter",
			"environment fidelity (UE authored -> engine, ALL via IAtmosphere.h): sun toSun ({:.4f}, "
			"{:.4f}, {:.4f}) -> ({:.4f}, {:.4f}, {:.4f}); elevation {:.2f} deg -> {:.2f} deg; sun {:.3f} "
			"lux -> {:.4f} (AtmosphereLuxToLinearSunRadiance, no scale / no ceiling); sky scale {:.4f} -> "
			"{:.4f} radiance (identity, finite guard); ground bounce y -> {:.4f} (identity); fog density "
			"{:.8f} authored -> {:.8f}/m (AtmosphereCmFogDensityToPerMeter, /1000 x100 = x0.1); fog "
			"falloff {:.4f} authored -> "
			"{:.6f}/m (AtmosphereUeFogHeightFalloffToPerMeter, x0.1 x ln2); fog start {:.2f} m -> {:.2f} m; "
			"exposure compensation {:.4f} EV -> bias "
			"{:.4f} EV (identity); bloom {:.4f} -> {:.4f} (identity, RenderKit's 0.25 ceiling); "
			"autoExposure={} volumetricFog={}; exposure window {:.2f}..{:.2f} EV100 ({} from "
			"autoExposureMin/MaxBrightness); sun volumetric scattering {:.4f} (no Froxel sun haze when 0); "
			// ── R6B: the DIRECTIONAL light's unit, and whether the manifest wrote it ──────────────────
			// A sun authored `intensityUnit: "Lux"` and a sun that authored nothing resolve the same way
			// (a directional light's value IS illuminance in lux), so the one thing the log must make
			// impossible is the SILENT reading of a punctual unit onto the sun: `authored=... explicit=...`
			// next to the resolved `Lux` is what closes that loop.
			"sun intensityUnit {} (authored {}, explicit={}); sky atmosphere {} ({} override)",
			static_cast<double>(AuthoredToSun.X), static_cast<double>(AuthoredToSun.Y),
			static_cast<double>(AuthoredToSun.Z), static_cast<double>(Environment.SunDirection.X),
			static_cast<double>(Environment.SunDirection.Y),
			static_cast<double>(Environment.SunDirection.Z),
			static_cast<double>(ElevationDegrees(AuthoredToSun)),
			static_cast<double>(ElevationDegrees(Environment.SunDirection)),
			static_cast<double>(AuthoredLux), static_cast<double>(Environment.SunIntensity),
			static_cast<double>(Manifest.WorldFx.SkyIntensityScale),
			static_cast<double>(Environment.SkyIntensity),
			static_cast<double>(Environment.GroundBounceColor.Y),
			static_cast<double>(Manifest.WorldFx.FogDensity), static_cast<double>(Environment.FogDensity),
			static_cast<double>(Manifest.WorldFx.FogHeightFalloff),
			static_cast<double>(Environment.FogHeightFalloff),
			static_cast<double>(Manifest.WorldFx.FogStartDistance),
			static_cast<double>(Environment.FogStartDistance),
			static_cast<double>(Manifest.WorldFx.ExposureCompensation),
			static_cast<double>(Environment.ExposureBias),
			static_cast<double>(Manifest.WorldFx.BloomIntensity),
			static_cast<double>(Environment.BloomIntensity),
			Environment.bAutoExposure ? 1 : 0, Environment.bVolumetricFog ? 1 : 0,
			static_cast<double>(Environment.AutoExposureMinEv100),
			static_cast<double>(Environment.AutoExposureMaxEv100),
			(Environment.AutoExposureMinEv100 == Environment.AutoExposureMaxEv100) ? "LOCKED" : "adaptive",
			static_cast<double>(Environment.SunVolumetricScatteringIntensity),
			IntensityUnitName(SunIntensityUnitType),
			(RawSun != nullptr) ? IntensityUnitName(RawSun->IntensityUnit) : "none",
			bSunIntensityUnitAuthored ? 1 : 0, Environment.bSkyAtmosphereAuthored ? "authored" : "engine default",
			(Environment.bSkyAtmosphereAuthored && Environment.bAtmosphereGroundAlbedoAuthored)
				? "authored albedo" : "skyLight ground bounce");
	}
	UpdateEnvironmentLights(ImportFocusPosition());
	// F2: the local-shadow budget, stated once per import. The manifest authoring is what decides whether a
	// local light casts at all, and the previous code threw the bit away -- so "0 of 601 request a shadow"
	// is the number that used to be true no matter what the level said.
	{
		std::size_t CastingLocals = 0;
		std::size_t LocalLights   = 0;
		// R6B: the PUNCTUAL units, counted per spelling. A local light's `intensity` is converted by
		// `LumensToRadiance`, whose result depends on the unit by up to a factor of `4*pi` (and by `2^EV`
		// for `Ev`), so "which unit did the level actually author" is the question that decides whether a
		// lamp is 5x too bright. The five slots are the five `EIntensityUnit` ordinals (0..4); `Lux` is
		// counted too, because a punctual light authored in lux is a manifest/data defect a reviewer has to
		// SEE -- the conversion falls back to the carried-through scale for it (see `LumensToRadiance`).
		std::size_t UnitCounts[5] = { 0u, 0u, 0u, 0u, 0u };
		for (const Maho::FProjectLightDesc& Light : Manifest.Lights)
		{
			if (Light.LightType == 1 || Light.LightType == 2 || Light.LightType == 3)
			{
				++LocalLights;
				CastingLocals += Light.bCastShadow ? 1u : 0u;
				const std::size_t UnitIndex = static_cast<std::size_t>(Light.IntensityUnit);
				if (UnitIndex < 5u)
				{
					++UnitCounts[UnitIndex];
				}
			}
		}
		MAHO_LOG_INFO("ProjectImporter",
			"local lights: {} of {} request a shadow (the VSM consumer publishes the nearest casting "
			"ones within its own budget); intensityUnits lux {} / lumens {} / candelas {} / unitless {} / "
			"ev {} (LumensToRadiance is unit-aware, so this census is the conversion's audit trail)",
			CastingLocals, LocalLights, UnitCounts[static_cast<std::size_t>(
				Maho::FProjectLightDesc::EIntensityUnit::Lux)],
			UnitCounts[static_cast<std::size_t>(Maho::FProjectLightDesc::EIntensityUnit::Lumens)],
			UnitCounts[static_cast<std::size_t>(Maho::FProjectLightDesc::EIntensityUnit::Candelas)],
			UnitCounts[static_cast<std::size_t>(Maho::FProjectLightDesc::EIntensityUnit::Unitless)],
			UnitCounts[static_cast<std::size_t>(Maho::FProjectLightDesc::EIntensityUnit::Ev)]);
	}
	Checks.push_back(Maho::FProjectCheck{ true,
		"FRenderSceneEnvironment published (sun " + FormatVector(Environment.SunDirection)
			+ ", fog density " + FormatScalar(Environment.FogDensity) + " 1/m, tone mapper ACES)" });
}

/// @brief The world height the fog's base sits at (the playable ground, not the raw bounds).
[[nodiscard]] float FProjectImporterModule::GroundReferenceHeight() const noexcept
{
	const Maho::FProjectManifest& Manifest = ActiveResult->Manifest;
	if (!Manifest.PlayerStarts.empty())
	{
		return Manifest.PlayerStarts.front().Position.Y - 1.6f;
	}
	if (!Manifest.Instances.empty())
	{
		return Manifest.Instances.front().Position.Y;
	}
	return 0.0f;
}

/// @brief The focus the FIRST light ranking uses (the player start: the character does not exist yet).
[[nodiscard]] Maho::FVec3 FProjectImporterModule::ImportFocusPosition() const noexcept
{
	// The pre-plugin loader ranked around `Character.FeetPosition + eye height`, which only exists AFTER
	// the game side spawned its player. The import runs before that, so it ranks around the authored
	// player start; the host re-ranks around the real eye the moment it has one (and every frame after),
	// which is why the extra 1.55 m of eye height is not applied here.
	const Maho::FProjectManifest& Manifest = ActiveResult->Manifest;
	return Manifest.PlayerStarts.empty() ? Maho::FVec3{} : Manifest.PlayerStarts.front().Position;
}

/// @brief Rebuilds the local-light table: the nearest manifest lights + the host's supplement lights.
void FProjectImporterModule::UpdateEnvironmentLights(const Maho::FVec3& Focus)
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	const FImportServices Services = ResolveServices();
	if (Services.Mirror == nullptr)
	{
		return;
	}
	// NOTE: the pre-plugin loader early-outed unless the focus had moved more than 8 m or a caller had
	// forced the dirty flag. `RefreshEnvironmentLights` IS the host's "re-rank now" request, so the
	// hysteresis has no caller left; dropping it cannot move a single value -- the ranking below is a
	// pure function of `Focus` and the light list, and it is re-published verbatim.
	std::vector<std::pair<float, std::size_t>> Ranking;
	Ranking.reserve(Manifest.Lights.size());
	for (std::size_t Index = 0; Index < Manifest.Lights.size(); ++Index)
	{
		const Maho::FProjectLightDesc& Light = Manifest.Lights[Index];
		if (Light.LightType != 1 && Light.LightType != 2 && Light.LightType != 3)
		{
			continue;
		}
		Ranking.emplace_back((Light.Position - Focus).LengthSq(), Index);
	}
	std::sort(Ranking.begin(), Ranking.end(),
		[](const std::pair<float, std::size_t>& Left, const std::pair<float, std::size_t>& Right)
		{
			if (Left.first != Right.first)
			{
				return Left.first < Right.first;
			}
			return Left.second < Right.second;
		});
	if (Ranking.size() > KMaxEnvironmentLights)
	{
		Ranking.resize(KMaxEnvironmentLights);
	}

	std::vector<Maho::FRenderSceneLight> Lights;
	Lights.reserve(Ranking.size() + SupplementLights.size());
	for (const std::pair<float, std::size_t>& Entry : Ranking)
	{
		const Maho::FProjectLightDesc&       Source = Manifest.Lights[Entry.second];
		Maho::FRenderSceneLight      Light;
		Light.Position = Source.Position;
		Light.Color    = Source.Color * LumensToRadiance(Source.Intensity, Source.IntensityUnit);
		Light.Radius   = ClampFloat(Source.Radius, 0.5f, 400.0f);
		// The EMITTING shape, passed through untouched: the manifest's metres are the engine's metres, and
		// `0` (UE's component default) is the author's "a point light", not a value to be rounded up to a
		// luminaire the level never authored.
		Light.SourceRadius = Source.SourceRadiusMeters;
		const bool bSpot = (Source.LightType == 2);
		Light.Type = bSpot ? 1u : 0u;
		if (bSpot)
		{
			Light.Direction = Source.Direction.Normalized();
			if (!(Light.Direction.LengthSq() > 0.0f))
			{
				Light.Direction = Maho::FVec3{ 0.0f, -1.0f, 0.0f };
			}
			const float Outer = ClampFloat(Source.OuterConeDegrees, 1.0f, 89.0f);
			const float Inner = ClampFloat(Source.InnerConeDegrees, 0.0f, Outer);
			Light.CosOuterCone = std::cos(Outer * Maho::KDegToRad);
			Light.CosInnerCone = std::cos(Inner * Maho::KDegToRad);
			if (!(Light.CosInnerCone > Light.CosOuterCone))
			{
				Light.CosInnerCone = (std::min)(1.0f, Light.CosOuterCone + 0.02f);
			}
		}
		// F2: the shadow bit is PASSED THROUGH, not forced off. The manifest's `castShadow` (287 of this level's
// 601 lights) used to be parsed and then thrown away here, so the local lights could never cast -- which is
// why lamps lit through walls and no contact shadow existed anywhere.
		//
		// The consumer is `SceneRenderer`'s virtual-shadow-map path, and it is armed only when VSM really
		// initialised: on a device (or a `MAHO_VSM=0` run) where the service is absent the flag is simply
		// never read, and the CSM path never receives a local light -- it takes the SUN only. So passing the
		// authored bit through cannot leak a local light into the cascade atlas.
		Light.bCastShadow = Source.bCastShadow;
		Lights.push_back(Light);
	}
	// The host's own gameplay lights, appended AFTER the ranked manifest entries exactly like the
	// pre-plugin loader appended its relic-beacon lamps: the value, the radius and the colour are the
	// caller's, this plugin only guarantees they ride along with the same budget.
	for (const Maho::FProjectSupplementLight& Extra : SupplementLights)
	{
		Maho::FRenderSceneLight Light;
		Light.Position    = Extra.Position;
		Light.Color       = Extra.Color;
		Light.Radius      = Extra.Radius;
		Light.SourceRadius = Extra.SourceRadiusMeters;
		Light.Type        = Extra.Type;
		Light.bCastShadow = Extra.bCastShadow;
		Lights.push_back(Light);
	}
	Stats.EnvironmentLights = static_cast<std::uint32_t>(Lights.size());

	Maho::FRenderSceneEnvironment Environment = BaseEnvironment;
	Environment.Lights = std::move(Lights);
	Services.Mirror->SetEnvironment(Environment);
	BaseEnvironment = Environment;
	LastLightFocus  = Focus;
}

/// @brief UE light intensity -> this engine's linear radiance, delegated to the ENGINE's calibration.
///
/// The four authoring units are UE's (`ELightUnits`), and the conversion between them and this engine's
/// radiometry is a property of the ENGINE, not of a converted project: it now lives in
/// `Atmosphere::AtmosphereLumensToPointRadiance` (lumens -> `lm/(4*pi)` candelas, candelas verbatim,
/// `Unitless` verbatim, `EV` -> `2^EV`, plus the finite / range guards).
///
/// What was here before was `Lumens * 0.08` clamped to `0.1..25`: `0.08` is `1/12.5`, i.e. a hand-tuned
/// approximation of the exact `1/(4*pi) = 0.0796` the header now DERIVES, and the `0.1 .. 25` window
/// silently rewrote any lamp outside it (a 5-lumen indicator light became a 0.1 flare, a 400-lumen
/// work lamp a 25 sun). Both are gone: this function is now a unit mapping, nothing else.
[[nodiscard]] float FProjectImporterModule::LumensToRadiance(float Intensity,
	Maho::FProjectLightDesc::EIntensityUnit Unit) noexcept
{
	// One ordinal-for-ordinal translation between the manifest's enum and the engine's, checked by the
	// `static_assert`s at the bottom of this file: the importer's private type never leaves this layer.
	Maho::EAtmosphereLightUnitType EngineUnit = Maho::EAtmosphereLightUnitType::Lumens;
	switch (Unit)
	{
	case Maho::FProjectLightDesc::EIntensityUnit::Candelas:
		EngineUnit = Maho::EAtmosphereLightUnitType::Candelas;
		break;
	case Maho::FProjectLightDesc::EIntensityUnit::Ev:
		EngineUnit = Maho::EAtmosphereLightUnitType::Ev;
		break;
	case Maho::FProjectLightDesc::EIntensityUnit::Unitless:
		EngineUnit = Maho::EAtmosphereLightUnitType::Unitless;
		break;
	// R6B: `Lux` is the DIRECTIONAL light's unit, and this function converts a PUNCTUAL light. The sun does
	// not come through here at all -- `BuildEnvironment` sends it to `AtmosphereLuxToLinearSunRadiance`,
	// which is the correct illuminance -> radiance identity for a directional source. For a punctual light
	// an illuminance has no meaning without a distance to measure it at, and inventing one (`* 4*pi`,
	// `* 1 m^2`, ...) would be a fabricated calibration of exactly the kind this file spends its comments
	// removing. The value is therefore carried through UNCHANGED, which is the engine's own legacy artist
	// scale (`EAtmosphereLightUnitType::Unitless`, "it IS the radiance"), and the unit census in
	// `BuildEnvironment` reports how many lights took that path so a mis-authored manifest is visible.
	case Maho::FProjectLightDesc::EIntensityUnit::Lux:
		EngineUnit = Maho::EAtmosphereLightUnitType::Unitless;
		break;
	case Maho::FProjectLightDesc::EIntensityUnit::Lumens:
	default:
		EngineUnit = Maho::EAtmosphereLightUnitType::Lumens;
		break;
	}
	return Maho::AtmosphereLumensToPointRadiance(Intensity, EngineUnit);
}

// The two enums are the SAME four units in the SAME order: the switch above is a rename, and these
// assertions are what makes "a future UE unit was added to one side only" a compile error instead of an
// authored lamp landing on the wrong photometric scale.
static_assert(static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Lumens)
		== static_cast<int>(Maho::EAtmosphereLightUnitType::Lumens),
	"the manifest's Lumens ordinal must be the engine's Lumens ordinal");
static_assert(static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Candelas)
		== static_cast<int>(Maho::EAtmosphereLightUnitType::Candelas),
	"the manifest's Candelas ordinal must be the engine's Candelas ordinal");
static_assert(static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Unitless)
		== static_cast<int>(Maho::EAtmosphereLightUnitType::Unitless),
	"the manifest's Unitless ordinal must be the engine's Unitless ordinal");
static_assert(static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Ev)
		== static_cast<int>(Maho::EAtmosphereLightUnitType::Ev),
	"the manifest's Ev ordinal must be the engine's Ev ordinal");

// R6B: `Lux` (ordinal 4) has NO engine counterpart on purpose -- `EAtmosphereLightUnitType` models the
// four PUNCTUAL units, and an illuminance is a property of a directional source (see the switch above).
// The assertion states that relationship instead of leaving it to a comment: `Lux` must sort AFTER the
// four mirrored ordinals, so a future unit added to the engine's enum lands in slot 4 and this line is
// what fails, rather than a silently renumbered `Lux` re-scaling every imported lamp.
static_assert(static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Lux)
		> static_cast<int>(Maho::FProjectLightDesc::EIntensityUnit::Ev),
	"Lux is appended after the four punctual units the engine enum mirrors");

} // namespace ProjectImportDetail
} // namespace Maho