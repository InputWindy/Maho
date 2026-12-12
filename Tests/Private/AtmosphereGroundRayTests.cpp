/// @file
/// @brief `Atmosphere.GroundRayRadiance` -- the sky-view LUT's LOWER HEMISPHERE is the planet, not a void.
///
/// WHY THIS CASE EXISTS (defect S1 of Round 9B): `KSkyViewBody.glsl` marched a ray, and a ray that ended on
/// the ground ended there -- the accumulated aerial perspective of a few hundred metres of air, i.e.
/// 1e-4..1e-3 of the sun's illuminance. Under an authored exposure window that is BELOW ONE 8-BIT STEP
/// (DuskMarket locks `minEv100 == maxEv100 == 7.15`), so every pixel the level's geometry did not reach
/// rendered as pure `(0,0,0)`: measured on `V01_Final` at 1368x632, `cam_closeup` had 577800 of its
/// 675792 below-horizon pixels at exactly black and `cam_stall_closeup` showed a hard black band between
/// the plaza and the sky. It is a UNIT/MISSING-TERM defect, not a colour one, which is why no authored
/// field could express it.
///
/// WHAT IS GRADED, AND WHY EACH PART IS A REAL REGRESSION GATE
///   1. The kernel LITERAL that is compiled (`Shaders/KSkyViewBody.glsl.h`): it must carry the ground
///      bounce (`KAtmosphereSkyViewGroundBounceToken` = UE's `GroundAlbedo / PI` term,
///      `Engine/Shaders/Private/SkyAtmosphere.usf:766-777`) and it must add it BEFORE the sun-illuminance
///      multiply -- the bounce is a transfer PER UNIT sun illuminance, so a kernel that added it after the
///      multiply would light the planet with a squared sun. Text gates, like
///      `Atmosphere.SunIlluminanceScaling`'s, because the literal is the only device-free witness of what
///      the GPU actually runs.
///   2. RADIOMETRY, through the CPU mirror (`AtmosphereEvaluateSkyRadianceCpu`, which now carries the same
///      ground bounce): a downward direction is **> 0** under a lit sun (the defect is exactly "zero"),
///      and it stays **<= the lit ground's own ceiling** `albedoLuminance / PI * sunIlluminance` (the
///      defect's mirror image, a horizon that glows brighter than the surface it hands over to).
///   3. The bounce is the GROUND and not a fudge: the CPU reference is linear in the ground albedo and
///      reduces to a small in-scatter term at albedo 0, so the visible brightness of the lower hemisphere
///      is measurably the planet's bounce.
///   4. The two INDEPENDENCES the fix must have: it is a closed form of the ray, so it may not depend on
///      the camera's pose (yaw invariance + an altitude sweep that must never collapse to zero) nor on the
///      resolution (the LUT bake reads no viewport quantity at all, and its only `imageSize` use is the
///      invocation bounds check -- the radiance is a function of DIRECTION, which is what makes it valid at
///      640x360 and 1368x632 alike).
#include "TestFramework.h"

#include "Shaders/KSkyPassFragmentBody.glsl.h"
#include "Shaders/KSkyViewBody.glsl.h"

#include <Atmosphere/IAtmosphere.h>

#include <cmath>
#include <string>
#include <string_view>

namespace
{

using namespace ::Maho;

constexpr float KTolerance = 1.0e-6f;
constexpr float KPi        = 3.14159265358979323846f;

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

[[nodiscard]] bool IsPositive(const FVec3& Value) noexcept
{
	return Value.X > 0.0f && Value.Y > 0.0f && Value.Z > 0.0f;
}

[[nodiscard]] float Luminance(const FVec3& Value) noexcept
{
	return 0.2126f * Value.X + 0.7152f * Value.Y + 0.0722f * Value.Z;
}

[[nodiscard]] std::string Describe(const FVec3& Value)
{
	return "{" + std::to_string(Value.X) + ", " + std::to_string(Value.Y) + ", "
		+ std::to_string(Value.Z) + "} (luma " + std::to_string(Luminance(Value)) + ")";
}

/// @brief A sun `ElevationRad` above the horizon, in the `+X/+Y` plane -- the frame every LUT uses.
[[nodiscard]] FVec3 SunAt(float ElevationRad) noexcept
{
	return FVec3{ std::cos(ElevationRad), std::sin(ElevationRad), 0.0f };
}

/// @brief The world state the numeric assertions are written against: the plugin's own defaults (planet /
///        shell radii, densities, the 0.2 km camera altitude a host publishes without an authored one)
///        with a physical dusk sun.
///
/// A STATE, not a picture: nothing here is tuned to a scene, a camera or a resolution.
[[nodiscard]] FAtmosphereParams MakeDuskParams(float ElevationRad = 10.0f * 0.01745329251994329577f)
{
	FAtmosphereParams Params{};
	Params.SunDirection   = SunAt(ElevationRad);
	Params.SunIlluminance = FVec3{ 500.0f, 480.0f, 440.0f };
	return Params;
}

/// @brief Rotation about the planet's `+Y` axis: the ONE camera move the physics cannot see.
[[nodiscard]] FVec3 RotateY(const FVec3& Value, float Radians) noexcept
{
	const float Cos = std::cos(Radians);
	const float Sin = std::sin(Radians);
	return FVec3{ Value.X * Cos + Value.Z * Sin, Value.Y, -Value.X * Sin + Value.Z * Cos };
}

/// @brief The most a surface of `Albedo` can radiate under `SunIlluminance`: `albedo / PI * illuminance`,
///        per channel, i.e. `NdotL == 1` with a perfect transmittance to the sun.
[[nodiscard]] FVec3 LitGroundCeiling(const FVec3& Albedo, const FVec3& SunIlluminance) noexcept
{
	const float Weight = AtmosphereGroundAlbedoLuminance(Albedo) / KPi;
	return FVec3{ Weight * SunIlluminance.X, Weight * SunIlluminance.Y, Weight * SunIlluminance.Z };
}

/// @brief How many times `Needle` occurs in `Text` (a resolution gate reads the LUT bake's own uses).
[[nodiscard]] std::size_t CountOccurrences(std::string_view Text, std::string_view Needle) noexcept
{
	std::size_t Count = 0u;
	for (std::size_t At = Text.find(Needle); At != std::string_view::npos;
		At = Text.find(Needle, At + Needle.size()))
	{
		++Count;
	}
	return Count;
}

} // namespace

void RunAtmosphereGroundRayRadiance(::Maho::Test::FCaseContext& Context)
{

	// ── 1) The kernel that is actually compiled carries the ground hemisphere ────────────────────
	{
		const std::string_view Kernel = KSkyViewBody;
		MAHO_TEST_REQUIRE_MSG(Context, !Kernel.empty(), "the SkyViewLUT kernel literal is empty");

		const std::size_t BounceAt    = Kernel.find(KAtmosphereSkyViewGroundBounceToken);
		const std::size_t IlluminanceAt = Kernel.find(KAtmosphereSkyRadianceSunIlluminanceToken);
		MAHO_TEST_REQUIRE_MSG(Context, IlluminanceAt != std::string_view::npos,
			"`KSkyViewBody` must still scale by `" + std::string(KAtmosphereSkyRadianceSunIlluminanceToken)
				+ "` (D3's contract): the ground hemisphere is an ADDITIONAL term, not a replacement");

		MAHO_TEST_CHECK_MSG(Context, BounceAt != std::string_view::npos,
			"`KSkyViewBody` must terminate a ground-hitting ray on the planet's own bounce (`"
				+ std::string(KAtmosphereSkyViewGroundBounceToken)
				+ "`): without it the LUT's lower hemisphere is the aerial perspective of a few hundred "
				  "metres of air, i.e. exactly (0,0,0) in 8 bits under any authored exposure window (S1)");
		MAHO_TEST_CHECK_MSG(Context, BounceAt < IlluminanceAt,
			"the ground bounce must be added BEFORE the sun-illuminance multiply: it is a transfer per "
			"unit sun illuminance like the march, so adding it afterwards lights the ground with the sun "
			"squared");

		// The bounce has to be conditioned on the ray really ending on the planet (`bHitGround`), not
		// applied to every direction -- an unconditional term would brighten the ZENITH with ground light.
		MAHO_TEST_CHECK_MSG(Context, Kernel.find("if (bHitGround)") != std::string_view::npos,
			"the ground bounce must be gated on `if (bHitGround)`: a sky that bounces the planet's albedo "
			"into the zenith is the same defect with the opposite sign");

		// The store itself is unchanged: the defence in depth for "the bounce is part of `Accumulated`".
		MAHO_TEST_CHECK_MSG(Context,
			Kernel.find("imageStore(uSkyViewLut, Texel, vec4(max(Accumulated") != std::string_view::npos,
			"`KSkyViewBody` must still store the ACCUMULATED transfer (the ground bounce is one more term "
			"of it, not a second write)");
	}

	// ── 2) Resolution independence: the LUT bake reads no viewport quantity at all ───────────────
	//
	// The sky LUT is indexed by DIRECTION, so the radiance a direction receives cannot depend on how many
	// pixels the frame has. Two facts make that checkable without a device: the bake's only resolution is
	// its OWN extent (one `imageSize`, used for the invocation bounds check), and the pass that samples it
	// goes through the SAME shared mapping the bake used (`AtmosphereSkyViewUv` /
	// `AtmosphereSkyViewDirection`, one snippet text for both sides).
	{
		const std::string_view Kernel = KSkyViewBody;
		const std::string_view Pass   = KSkyPassFragmentBody;
		MAHO_TEST_CHECK_MSG(Context, CountOccurrences(Kernel, "imageSize(") == 1u,
			"`KSkyViewBody` may consult `imageSize(` exactly ONCE (the invocation bounds check): a second "
			"use would make the radiance depend on the LUT extent instead of on the direction");
		MAHO_TEST_CHECK_MSG(Context, Kernel.find("uAtmosphere.uAtmosphereViewport") == std::string_view::npos,
			"the SkyViewLUT bake must not read the frame's viewport: its value is a function of the ray "
			"(so 640x360 and 1368x632 resolve the same sky)");
		MAHO_TEST_CHECK_MSG(Context, Kernel.find("AtmosphereSkyViewDirection(") != std::string_view::npos
				&& Pass.find("AtmosphereSkyViewUv(") != std::string_view::npos,
			"both halves must go through the SHARED mapping (`AtmosphereSkyViewDirection` in the bake, "
			"`AtmosphereSkyViewUv` in the pass): one text, so the lower hemisphere cannot be written at one "
			"set of direction and read at another");
	}

	// ── 3) A downward direction is a REAL radiance, and it is the ground's ──────────────────────
	const FAtmosphereParams Dusk    = MakeDuskParams();
	const FVec3             Down    = FVec3{ 0.0f, -1.0f, 0.0f };
	const FVec3             Ceiling = LitGroundCeiling(Dusk.GroundAlbedo, Dusk.SunIlluminance);

	{
		const FVec3 GroundRadiance = AtmosphereEvaluateSkyRadianceCpu(Dusk, Down);
		MAHO_TEST_REQUIRE_MSG(Context, IsFinite(GroundRadiance),
			"the downward sky-view radiance must be finite, got " + Describe(GroundRadiance));
		MAHO_TEST_CHECK_MSG(Context, IsPositive(GroundRadiance),
			"a downward direction must carry a POSITIVE radiance in every channel (the defect this case "
			"exists for was an exact zero), got " + Describe(GroundRadiance));

		// …and it may not outshine the surface it stands for. The air between the camera and the hit
		// point is a real, bounded addition on top of the bounce (`atmosphere * albedo/PI`, never more),
		// which is why the ceiling is compared with a small margin instead of exactly: the 200 m column
		// of a 0.2 km camera contributes < 1 % of it here.
		const bool bBelowCeiling = GroundRadiance.X <= Ceiling.X * 1.02f
			&& GroundRadiance.Y <= Ceiling.Y * 1.02f && GroundRadiance.Z <= Ceiling.Z * 1.02f;
		MAHO_TEST_CHECK_MSG(Context, bBelowCeiling,
			"a ground direction may not be brighter than the lit ground itself (albedo/PI * sun "
			"illuminance): radiance " + Describe(GroundRadiance) + " against ceiling " + Describe(Ceiling));

		// The whole frame of reference for "not too bright": the albedo's ceiling is a small fraction of
		// the sun, so a bounce that had lost its `/PI` or its albedo would show up here immediately.
		const float CeilingLuma = Luminance(Ceiling);
		const float RadianceLuma = Luminance(GroundRadiance);
		MAHO_TEST_CHECK_MSG(Context,
			RadianceLuma > 1.0e-3f * CeilingLuma && RadianceLuma < CeilingLuma,
			"the ground radiance must sit inside the lit-ground band, got " + std::to_string(RadianceLuma)
				+ " of a ceiling of " + std::to_string(CeilingLuma));
	}

	{
		// THE FALSIFIABLE HALF: "not exactly zero" alone would be satisfied by the aerial perspective that
		// was already there before this round (1e-4..1e-3 of the sun, i.e. 0.3 % of the lit ground). What
		// the fix has to deliver is the PLANET's radiance: at a 45 deg sun, straight down, the bounce is
		// roughly `T_sun * NdotL ~ 0.47` of the albedo ceiling, so a floor at 10 % of that ceiling
		// separates "the lower hemisphere is the ground" from "it is a few hundred metres of air".
		const FAtmosphereParams Noon          = MakeDuskParams(45.0f * 0.01745329251994329577f);
		const FVec3             NoonRadiance  = AtmosphereEvaluateSkyRadianceCpu(Noon, Down);
		const FVec3             NoonCeiling   = LitGroundCeiling(Noon.GroundAlbedo, Noon.SunIlluminance);
		const float             NoonRadianceLuma = Luminance(NoonRadiance);
		const float             NoonCeilingLuma  = Luminance(NoonCeiling);
		MAHO_TEST_CHECK_MSG(Context, NoonRadianceLuma > 0.10f * NoonCeilingLuma,
			"a ground direction under a 45 deg sun must carry a REAL fraction of the lit ground, not just "
			"the aerial perspective of the last few hundred metres: got "
				+ std::to_string(NoonRadianceLuma) + " of a ceiling of " + std::to_string(NoonCeilingLuma)
				+ " (the pre-S1 lower hemisphere sat at 0.3 % of it and quantised to black)");
	}

	{
		// The bounce is the ALBEDO's, not a constant: the CPU reference is linear in the ground albedo
		// (there is no multiple scattering in it, and the in-scatter does not read the albedo at all), so
		//   f(2a) - f(0) == 2 * (f(a) - f(0))
		// is the arithmetic identity that proves the term is the planet's bounce and nothing else.
		//
		// The 45 deg sun is on purpose: at a 10 deg dusk sun the lit ground is dim enough (NdotL == 0.17)
		// that the 200 m of air in front of it is a percent of it, which would muddy the "albedo 0 leaves
		// the in-scatter only" comparison this block makes. At 45 deg the air is < 1 % of the bounce.
		const FAtmosphereParams Study = MakeDuskParams(45.0f * 0.01745329251994329577f);
		FAtmosphereParams AlbedoZero   = Study;
		AlbedoZero.GroundAlbedo        = FVec3{ 0.0f, 0.0f, 0.0f };
		FAtmosphereParams AlbedoDouble = Study;
		AlbedoDouble.GroundAlbedo      = Study.GroundAlbedo * 2.0f;

		const FVec3 AtZero   = AtmosphereEvaluateSkyRadianceCpu(AlbedoZero, Down);
		const FVec3 AtOne    = AtmosphereEvaluateSkyRadianceCpu(Study, Down);
		const FVec3 AtDouble = AtmosphereEvaluateSkyRadianceCpu(AlbedoDouble, Down);

		MAHO_TEST_CHECK_MSG(Context, Luminance(AtZero) < 0.02f * Luminance(AtOne),
			"with a BLACK ground the downward radiance must collapse to the in-scatter only (it did that "
			"alone before S1): albedo 0 gives " + Describe(AtZero) + " against " + Describe(AtOne));
		MAHO_TEST_CHECK_MSG(Context,
			NearlyEqual(Luminance(AtDouble) - Luminance(AtZero),
				2.0f * (Luminance(AtOne) - Luminance(AtZero)), 1.0e-4f),
			"the ground bounce must be linear in the ground albedo: 2x albedo doubled the bounce, got "
				+ Describe(AtZero) + " / " + Describe(AtOne) + " / " + Describe(AtDouble));
	}

	{
		// The lit ground hands over CONTINUOUSLY to the sky: the same sun, seen by the camera directly
		// (NdotL) and along a downward ray (the bounce), differ by the air between them and nothing else.
		// A near-vertical ray sees ~sin(elevation) of the sun at the hit point, so a LOWER sun must never
		// be brighter there -- the monotonicity a horizon that is physically continuous has to show.
		const float Elevations[4] = { 3.0f * 0.01745329251994329577f, 15.0f * 0.01745329251994329577f,
			45.0f * 0.01745329251994329577f, 80.0f * 0.01745329251994329577f };
		float PreviousLuma = 0.0f;
		for (int Index = 0; Index < 4; ++Index)
		{
			const FVec3 Radiance =
				AtmosphereEvaluateSkyRadianceCpu(MakeDuskParams(Elevations[Index]), Down);
			MAHO_TEST_REQUIRE_MSG(Context, IsFinite(Radiance) && IsPositive(Radiance),
				"the downward radiance must stay finite and positive at every sun elevation, got "
					+ Describe(Radiance) + " at " + std::to_string(Elevations[Index]) + " rad");
			const float Luma = Luminance(Radiance);
			MAHO_TEST_CHECK_MSG(Context, Luma > PreviousLuma,
				"the ground direction must get BRIGHTER as the sun rises (it is the lit ground): "
				+ std::to_string(Luma) + " at " + std::to_string(Elevations[Index])
				+ " rad is not above " + std::to_string(PreviousLuma));
			PreviousLuma = Luma;
		}
	}

	// ── 4) Camera independence: a yaw move and an altitude move cannot change the physics ────────
	{
		// The atmosphere is rotationally symmetric about the planet's up axis, so rotating the camera AND
		// the sun by the same yaw is not a change of state at all. A term that had a world-space
		// assumption baked in (a +X ground normal, a screen-space direction) would break exactly here.
		const FVec3    Tilted     = FVec3{ 0.35f, -0.9f, 0.1f }.Normalized();
		const float    YawRadians = 40.0f * 0.01745329251994329577f;
		FAtmosphereParams Yawed   = Dusk;
		Yawed.SunDirection        = RotateY(Dusk.SunDirection, YawRadians);
		const FVec3 Base     = AtmosphereEvaluateSkyRadianceCpu(Dusk, Tilted);
		const FVec3 Rotated  = AtmosphereEvaluateSkyRadianceCpu(Yawed, RotateY(Tilted, YawRadians));
		MAHO_TEST_CHECK_MSG(Context, NearlyEqual(Base, Rotated, 1.0e-5f),
			"a yaw rotation of camera + sun must not move the ground radiance: " + Describe(Base)
				+ " against " + Describe(Rotated));
	}
	{
		// Any camera ALTITUDE is legal (0.01 .. 20 km), and none of them may collapse the lower hemisphere
		// back to zero -- that is the "arbitrary pose" half of the contract.
		const float Altitudes[4] = { 0.01f, 0.2f, 2.0f, 20.0f };
		for (int Index = 0; Index < 4; ++Index)
		{
			FAtmosphereParams High = Dusk;
			High.CameraAltitudeKm  = Altitudes[Index];
			const FVec3 Radiance = AtmosphereEvaluateSkyRadianceCpu(High, Down);
			MAHO_TEST_REQUIRE_MSG(Context, IsFinite(Radiance) && IsPositive(Radiance),
				"the downward radiance must be a real, positive radiance at every camera altitude, got "
					+ Describe(Radiance) + " at " + std::to_string(Altitudes[Index]) + " km");
			// The ceiling still holds: a camera 20 km up looks at the same planet.
			const FVec3 CeilingHere = LitGroundCeiling(High.GroundAlbedo, High.SunIlluminance);
			MAHO_TEST_CHECK_MSG(Context, Luminance(Radiance) <= 1.02f * Luminance(CeilingHere),
				"the ground direction may not outshine the lit ground at ANY camera altitude: "
					+ Describe(Radiance) + " against " + Describe(CeilingHere));
		}
	}
	{
		// A sun that is DOWN is a legal authoring state (a night), and then the ground is not lit: the
		// BOUNCE must be gone, not merely dimmer -- the same rule the sky's illuminance contract follows
		// ("a sun that is not there emits nothing"). The in-scatter of the twilight air above the terminator
		// is the only thing left, which is why the gate is "under 2 % of the lit ground", not "exactly 0".
		FAtmosphereParams Night = Dusk;
		Night.SunDirection      = FVec3{ 0.0f, -0.5f, 0.8660254f }.Normalized();
		const FVec3 NightRadiance = AtmosphereEvaluateSkyRadianceCpu(Night, Down);
		const FVec3 DayRadiance   = AtmosphereEvaluateSkyRadianceCpu(MakeDuskParams(
			45.0f * 0.01745329251994329577f), Down);
		MAHO_TEST_CHECK_MSG(Context, Luminance(NightRadiance) < 0.02f * Luminance(DayRadiance),
			"with the sun BELOW the ground's horizon the bounce must be gone (NdotL clamped at 0), got "
				+ Describe(NightRadiance) + " against a lit ground of " + Describe(DayRadiance));
		MAHO_TEST_CHECK_MSG(Context, NightRadiance.X >= 0.0f && NightRadiance.Y >= 0.0f
				&& NightRadiance.Z >= 0.0f,
			"a night ground direction may never carry a negative radiance, got " + Describe(NightRadiance));
	}
}

MAHO_TEST_CASE("Atmosphere.GroundRayRadiance", RunAtmosphereGroundRayRadiance)
