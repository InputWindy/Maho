/// @file
/// @brief `Atmosphere.SunIlluminanceScaling` -- the physical sky's ONE radiometric contract:
///        `sky radiance = transfer * sun illuminance`.
///
/// WHY THIS CASE EXISTS (defect D3): `KSkyViewBody.glsl` accumulated a TRANSFER -- radiance per unit of
/// incoming sun illuminance -- and stored it as if it were a radiance. Every LUT of the plugin is
/// normalised that way on purpose (`KMultiScatteringBody` bakes `Psi` against a unit sun, exactly like UE's
/// `OneIlluminance` at `Engine/Shaders/Private/SkyAtmosphere.usf:1165`), so the factor belongs to the
/// kernel that turns the transfer into radiance. Without it the sky's brightness did not depend on the sun
/// at all: harmless-looking at the demo sun (3.14), and 3..24/255 of pure black in a world authored in
/// physical lux -- and no amount of authoring the sun, the sky colour or the exposure could fix it, which
/// is what made it take a full round to find.
///
/// WHAT IS GRADED, AND WHY EACH PART IS A REAL REGRESSION GATE
///   1. `AtmosphereScaleSkyRadianceBySunIlluminance` -- the contract itself: zero illuminance yields
///      EXACTLY zero (a sky cannot be lit by a sun that is not there), it is linear in the illuminance,
///      per channel, and an inverted/non-finite sun contributes nothing.
///   2. `AtmosphereEvaluateSkyRadianceCpu` -- the CPU mirror of the kernel's first-order term, so the
///      physical SHAPE can be graded with no device: at a 10 deg dusk sun the zenith is blue (B > G > R)
///      and the horizon towards the sun is warm (R > B), and the radiance stays in the physical magnitude
///      band of the illuminance (not zero, not an order of magnitude too bright).
///   3. The kernel LITERAL that is compiled (`Shaders/KSkyViewBody.glsl.h`) -- the actual bytes that go to
///      the shader compiler must carry the multiplication, and the value stored must be the ACCUMULATED
///      transfer, so the factor cannot be applied to a discarded copy. Deleting the multiply from the
///      shader therefore fails this case (and, independently, the plugin's own
///      `static_assert` in `AtmosphereShaders.h` -- this case keeps the gate even if that one is moved).
#include "TestFramework.h"

#include "Shaders/KMultiScatteringBody.glsl.h"
#include "Shaders/KSkyViewBody.glsl.h"

#include <Atmosphere/IAtmosphere.h>

#include <cmath>
#include <limits>
#include <string>
#include <string_view>

namespace
{

using namespace ::Maho;

constexpr float KTolerance = 1.0e-6f;

[[nodiscard]] bool NearlyEqual(float Left, float Right, float Tolerance = KTolerance) noexcept
{
	const float Scale = (std::max)(1.0f, (std::max)(std::fabs(Left), std::fabs(Right)));
	return std::fabs(Left - Right) <= Tolerance * Scale;
}

[[nodiscard]] bool NearlyEqual(const FVec3& Left, const FVec3& Right,
	float Tolerance = KTolerance) noexcept
{
	return NearlyEqual(Left.X, Right.X, Tolerance) && NearlyEqual(Left.Y, Right.Y, Tolerance)
		&& NearlyEqual(Left.Z, Right.Z, Tolerance);
}

[[nodiscard]] bool IsFinite(const FVec3& Value) noexcept
{
	return std::isfinite(Value.X) && std::isfinite(Value.Y) && std::isfinite(Value.Z);
}

[[nodiscard]] bool IsZero(const FVec3& Value) noexcept
{
	return Value.X == 0.0f && Value.Y == 0.0f && Value.Z == 0.0f;
}

[[nodiscard]] std::string Describe(const FVec3& Value)
{
	return "{" + std::to_string(Value.X) + ", " + std::to_string(Value.Y) + ", " + std::to_string(Value.Z)
		+ "}";
}

/// @brief Rec.709 luminance -- the one reduction every other "how bright is this" question uses.
[[nodiscard]] float Luminance(const FVec3& Value) noexcept
{
	return 0.2126f * Value.X + 0.7152f * Value.Y + 0.0722f * Value.Z;
}

/// @brief The physical dusk the assertions are written against: a sun 10 deg above the horizon.
///
/// A *state*, not a picture: `FAtmosphereParams` is the same struct the service bakes its LUTs from, the
/// illuminance is a plausible clear-sky late-dusk value, and the colour is the sun's own (slightly warm)
/// spectrum. Nothing here is tuned to any scene, camera or resolution.
[[nodiscard]] FAtmosphereParams MakeDuskParams() noexcept
{
	FAtmosphereParams Params{};
	constexpr float  KDuskElevationRad = 10.0f * 0.01745329251994329577f;
	Params.SunDirection   = FVec3{ std::cos(KDuskElevationRad), std::sin(KDuskElevationRad), 0.0f };
	Params.SunIlluminance = FVec3{ 500.0f, 480.0f, 440.0f };
	return Params;
}

} // namespace

// ── 1) The contract function itself ─────────────────────────────────────────────────────────────

void RunAtmosphereSunIlluminanceScaling(::Maho::Test::FCaseContext& Context)
{
	{
		// Zero illuminance is a legal authoring state ("there is no sun") and must produce EXACTLY zero,
		// not a small residue: a sky that glows with the sun switched off is the same defect in reverse.
		const FVec3 Transfer{ 0.37f, 0.71f, 1.13f };
		const FVec3 Radiance =
			AtmosphereScaleSkyRadianceBySunIlluminance(Transfer, FVec3{ 0.0f, 0.0f, 0.0f });
		MAHO_TEST_CHECK_MSG(Context, IsZero(Radiance),
			"a zero sun illuminance must yield a zero sky, got " + Describe(Radiance));
	}

	{
		// Linearity: doubling the sun doubles the sky, per channel. This is the property the missing factor
		// destroyed -- the sky was constant while the sun moved from 3.14 to 30,000.
		const FVec3 Transfer{ 0.25f, 0.5f, 1.0f };
		const FVec3 One = AtmosphereScaleSkyRadianceBySunIlluminance(Transfer, FVec3{ 1.0f, 2.0f, 4.0f });
		const FVec3 Two = AtmosphereScaleSkyRadianceBySunIlluminance(Transfer, FVec3{ 2.0f, 4.0f, 8.0f });
		MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Two, One * 2.0f),
			"the sky must be linear in the sun illuminance: 1x = " + Describe(One) + ", 2x = "
				+ Describe(Two));
		// …and it must stay a per-channel product, i.e. it may not collapse the sun's colour to a scalar.
		MAHO_TEST_CHECK_MSG(Context, One.X == 0.25f && One.Y == 1.0f && One.Z == 4.0f,
			"the sky must scale per channel, got " + Describe(One));
	}

	{
		// An inverted or broken sun is a broken manifest, not a dark one: the broken CHANNEL contributes
		// nothing rather than lighting the world from a negative (or NaN) source -- the rule every
		// calibration function here follows -- while the channels that ARE a valid illuminance keep
		// theirs (a red-only sun still scatters its red: zeroing the whole sky over one bad channel would
		// be its own invention).
		const FVec3 Transfer{ 1.0f, 1.0f, 1.0f };
		const FVec3 Negative =
			AtmosphereScaleSkyRadianceBySunIlluminance(Transfer, FVec3{ -1.0f, 2.0f, 3.0f });
		MAHO_TEST_CHECK_MSG(Context, Negative.X == 0.0f && Negative.Y == 2.0f && Negative.Z == 3.0f,
			"an inverted channel must contribute nothing and leave the valid ones alone, got "
				+ Describe(Negative));
		const FVec3 NotANumber =
			AtmosphereScaleSkyRadianceBySunIlluminance(Transfer, FVec3{ std::nanf(""), 2.0f, 3.0f });
		MAHO_TEST_CHECK_MSG(Context,
			NotANumber.X == 0.0f && NotANumber.Y == 2.0f && NotANumber.Z == 3.0f,
			"a NaN channel must contribute nothing and leave the valid ones alone, got "
				+ Describe(NotANumber));
		const FVec3 Infinite = AtmosphereScaleSkyRadianceBySunIlluminance(Transfer,
			FVec3{ std::numeric_limits<float>::infinity(), 2.0f, 3.0f });
		MAHO_TEST_CHECK_MSG(Context,
			Infinite.X == 0.0f && Infinite.Y == 2.0f && Infinite.Z == 3.0f,
			"an infinite channel must contribute nothing and leave the valid ones alone, got "
				+ Describe(Infinite));
	}

	// ── 2) The physical sky the contract produces ─────────────────────────────────────────────

	const FAtmosphereParams Dusk = MakeDuskParams();

	{
		// The CPU mirror must inherit the contract exactly: same zero, same linearity.
		FAtmosphereParams NoSun = Dusk;
		NoSun.SunIlluminance     = FVec3{ 0.0f, 0.0f, 0.0f };
		const FVec3 NoSunZenith = AtmosphereEvaluateSkyRadianceCpu(NoSun, FVec3{ 0.0f, 1.0f, 0.0f });
		MAHO_TEST_CHECK_MSG(Context, IsZero(NoSunZenith),
			"the CPU sky reference must be exactly zero under a zero sun, got " + Describe(NoSunZenith));

		const FVec3 Zenith  = AtmosphereEvaluateSkyRadianceCpu(Dusk, FVec3{ 0.0f, 1.0f, 0.0f });
		FAtmosphereParams Brighter = Dusk;
		Brighter.SunIlluminance    = Dusk.SunIlluminance * 7.0f;
		const FVec3 ZenithBrighter =
			AtmosphereEvaluateSkyRadianceCpu(Brighter, FVec3{ 0.0f, 1.0f, 0.0f });
		MAHO_TEST_REQUIRE_MSG(Context, IsFinite(Zenith) && !IsZero(Zenith),
			"the dusk zenith must be a real, non-zero radiance, got " + Describe(Zenith));
		MAHO_TEST_CHECK_MSG(Context, NearlyEqual(ZenithBrighter, Zenith * 7.0f, 1.0e-4f),
			"a 7x brighter sun must give a 7x brighter sky: 1x = " + Describe(Zenith) + ", 7x = "
				+ Describe(ZenithBrighter));
	}

	{
		// THE PHYSICAL SHAPE, at a 10 deg dusk sun: the zenith is BLUE (Rayleigh's lambda^-4 leaves the long
		// wavelengths behind on the way down) and the horizon towards the sun is WARM (that light has
		// crossed the most air, so the blue has been scattered out of it) -- the exact teal-over-amber
		// twilight a physical sky exists to provide instead of a hand-authored gradient.
		const FVec3 Zenith = AtmosphereEvaluateSkyRadianceCpu(Dusk, FVec3{ 0.0f, 1.0f, 0.0f });
		MAHO_TEST_REQUIRE_MSG(Context, IsFinite(Zenith) && Zenith.Z > 0.0f,
			"the dusk zenith must be a finite, positive radiance, got " + Describe(Zenith));
		MAHO_TEST_CHECK_MSG(Context, Zenith.Z > Zenith.Y && Zenith.Y > Zenith.X,
			"the dusk zenith must be BLUE (B > G > R), got " + Describe(Zenith));

		const FVec3 ToSun   = Dusk.SunDirection.Normalized();
		const FVec3 Horizon = FVec3{ ToSun.X, 0.0f, ToSun.Z }.Normalized();
		const FVec3 HorSun  = AtmosphereEvaluateSkyRadianceCpu(Dusk, Horizon);
		MAHO_TEST_REQUIRE_MSG(Context, IsFinite(HorSun) && HorSun.X > 0.0f,
			"the dusk horizon towards the sun must be a finite, positive radiance, got " + Describe(HorSun));
		MAHO_TEST_CHECK_MSG(Context, HorSun.X > HorSun.Z,
			"the dusk horizon TOWARDS the sun must be WARM (R > B), got " + Describe(HorSun));

		// Radiometric magnitude: the sky is a few percent of the sun's illuminance, never zero and never
		// brighter than the sun itself. A generous factor-of-500 window is enough to catch a radiance that
		// lost its unit (D3: the transfer ~0.05 was 3..24/255 black) or gained one (a raw lux value).
		const float IlluminanceLuma = Luminance(Dusk.SunIlluminance);
		const float ZenithLuma      = Luminance(Zenith);
		MAHO_TEST_CHECK_MSG(Context,
			ZenithLuma > 1.0e-4f * IlluminanceLuma && ZenithLuma < 5.0e-2f * IlluminanceLuma,
			"the dusk zenith radiance must sit in the physical band of the sun illuminance (1e-4..5e-2 of "
			"it), got " + std::to_string(ZenithLuma) + " against " + std::to_string(IlluminanceLuma));
	}

	{
		// The same sky at noon: the zenith is still blue, and BRIGHTER than at dusk -- a sky cannot be
		// darker with the sun overhead than with it near the horizon.
		FAtmosphereParams Noon = Dusk;
		Noon.SunDirection      = FVec3{ 0.0f, 1.0f, 0.0f };
		const FVec3 NoonZenith = AtmosphereEvaluateSkyRadianceCpu(Noon, FVec3{ 0.0f, 1.0f, 0.0f });
		const FVec3 DuskZenith = AtmosphereEvaluateSkyRadianceCpu(Dusk, FVec3{ 0.0f, 1.0f, 0.0f });
		MAHO_TEST_CHECK_MSG(Context, NoonZenith.Z > NoonZenith.X,
			"the noon zenith must be blue (B > R), got " + Describe(NoonZenith));
		MAHO_TEST_CHECK_MSG(Context, Luminance(NoonZenith) > Luminance(DuskZenith),
			"the noon zenith must be brighter than the dusk zenith: noon " + Describe(NoonZenith)
				+ ", dusk " + Describe(DuskZenith));
	}

	// ── 3) The kernel that is actually compiled carries the factor ────────────────────────────

	{
		const std::string_view Kernel = KSkyViewBody;
		MAHO_TEST_REQUIRE_MSG(Context, !Kernel.empty(), "the SkyViewLUT kernel literal is empty");

		// The factor, spelled exactly as the contract names it.
		MAHO_TEST_CHECK_MSG(Context,
			Kernel.find(KAtmosphereSkyRadianceSunIlluminanceToken) != std::string_view::npos,
			"`KSkyViewBody` must multiply the accumulated transfer by `"
				+ std::string(KAtmosphereSkyRadianceSunIlluminanceToken)
				+ "`: it writes a TRANSFER (radiance per unit sun illuminance) into the sky-view LUT, so a "
				  "kernel without this factor renders a sky that ignores the sun (D3)");

		// …and the value it stores is the accumulated transfer, so the factor cannot have been applied to a
		// copy that is then thrown away (which would keep a text search green and the picture black).
		MAHO_TEST_CHECK_MSG(Context,
			Kernel.find("imageStore(uSkyViewLut, Texel, vec4(max(Accumulated") != std::string_view::npos,
			"`KSkyViewBody` must store the ACCUMULATED transfer (the value the illuminance multiplies)");

		// The CPU mirror and the kernel must agree that the sky is a linear function of the sun: if either
		// side ever grows a second, saturating scale, this is where it shows up.
		const FAtmosphereParams Sun  = MakeDuskParams();
		const FVec3             Unit = FVec3{ 1.0f, 1.0f, 1.0f };
		const FVec3 Direct = AtmosphereScaleSkyRadianceBySunIlluminance(Unit, Sun.SunIlluminance);
		MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Direct, Sun.SunIlluminance),
			"a unit transfer must return the illuminance itself (the factor is applied ONCE, never twice)");
	}

	// ── 4) The MULTIPLE-SCATTERING bake carries the isotropic phase (D3b) ─────────────────────────
	//
	// The second defect D3 turned up: `KMultiScatteringBody` integrated the first-order in-scatter WITHOUT
	// the isotropic phase `1/(4*pi)` (UE bakes this LUT with `MieRayPhase = false`, i.e. `uniformPhase =
	// 1/(4*pi)`, `Engine/Shaders/Private/SkyAtmosphere.usf:531,626-628`) and then divided by `1 - f_ms`
	// with `f_ms` clamped at 0.9. Both errors multiplied out to a multiple-scattering term ~100x too
	// bright, which is what saturated the demo's sky to pure white. The bake must therefore (a) apply
	// `KATM_ISOTROPIC_PHASE` and (b) sum the geometric series with UE's `r = integral(T * sigma_s ds)`
	// instead of a radiance ratio.
	{
		const std::string_view Bake = KMultiScatteringBody;
		MAHO_TEST_REQUIRE_MSG(Context, !Bake.empty(), "the MultiScatteringLUT kernel literal is empty");
		MAHO_TEST_CHECK_MSG(Context, Bake.find("KATM_ISOTROPIC_PHASE") != std::string_view::npos,
			"`KMultiScatteringBody` must apply `KATM_ISOTROPIC_PHASE` (1/(4*pi)): without it the LUT is "
			"4*pi too bright and the sky clips to white");
		MAHO_TEST_CHECK_MSG(Context, Bake.find("MultiScatAs1") != std::string_view::npos,
			"the multi-scattering series' ratio must be `r = integral(T * sigma_s ds)` (UE's "
			"`Result.MultiScatAs1`), not a ratio of two radiances clamped at 0.9");
		MAHO_TEST_CHECK_MSG(Context, Bake.find("1.0 + MultiScatAs1") != std::string_view::npos,
			"the multiple-scattering estimate must unroll UE's 5-term geometric series "
			"(`SkyAtmosphere.usf:1252-1254`)");
	}
}

MAHO_TEST_CASE("Atmosphere.SunIlluminanceScaling", RunAtmosphereSunIlluminanceScaling)
