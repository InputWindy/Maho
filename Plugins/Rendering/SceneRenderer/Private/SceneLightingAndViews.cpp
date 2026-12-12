/// @file
/// LIGHTING AND VIEWS translation unit of the `SceneRenderer` plugin.
///
/// It owns everything that turns a `FRenderSceneEnvironment` into the values the GPU-driven plugin shades
/// with: the clustered local lights, the deferred decals, the reflection-probe IBL bake, the VoxelSDF DFAO
/// channel, and the frame's whole VIEW set (the main HDR view plus the engine CSM's caster views), which is
/// what `PublishFrameToGPUDriven` publishes last.
///
/// The anonymous namespace between the light and probe bodies holds the DFAO / probe tuning constants and
/// the smoothstep they are expressed in -- they serve ONLY this TU, so they stay file-local instead of
/// joining the shared header.
#include "SceneRendererInternal.h"

using namespace Maho::SceneRendererInternal;

void FSceneRendererModule::PublishSceneLights(const Maho::FRenderSceneEnvironment& Environment)
{
	if (Driven == nullptr)
	{
		return;
	}

	// A `FRenderSceneLight` -> `FClusteredLightGpu` conversion. The record is 64 B of `float` rows plus four
	// `uint32` meta words, so the packing is done HERE (one place) instead of pushing a `GPUDriven` type into
	// the game-side mirror (which must stay render-agnostic).
	std::vector<Maho::FClusteredLightGpu> Lights;
	Lights.reserve(Environment.Lights.size());
	for (const Maho::FRenderSceneLight& Source : Environment.Lights)
	{
		const bool bSpot = (Source.Type == 1u);
		Maho::FClusteredLightGpu Light{};
		Light.WorldPositionInvRadius[0] = Source.Position.X;
		Light.WorldPositionInvRadius[1] = Source.Position.Y;
		Light.WorldPositionInvRadius[2] = Source.Position.Z;
		// `0` is "no radial falloff": the shader reads it as an infinite light instead of dividing by a zero
		// radius (which is exactly the NaN a light with radius 0 would otherwise produce).
		Light.WorldPositionInvRadius[3] = (Source.Radius > 0.0f) ? (1.0f / Source.Radius) : 0.0f;

		Light.ColorFalloff[0] = (std::max)(Source.Color.X, 0.0f);
		Light.ColorFalloff[1] = (std::max)(Source.Color.Y, 0.0f);
		Light.ColorFalloff[2] = (std::max)(Source.Color.Z, 0.0f);
		// `0` == physical inverse-square: the only falloff a 3A scene should ever ask for.
		Light.ColorFalloff[3] = 0.0f;

		const Maho::FVec3 Direction = Source.Direction.Normalized();
		Light.DirectionCosOuter[0] = Direction.X;
		Light.DirectionCosOuter[1] = Direction.Y;
		Light.DirectionCosOuter[2] = Direction.Z;
		Light.DirectionCosOuter[3] = bSpot ? (std::min)((std::max)(Source.CosOuterCone, -1.0f), 1.0f) : -1.0f;

		Light.Meta[0] = bSpot ? static_cast<std::uint32_t>(Maho::EClusteredLightType::Spot)
							  : static_cast<std::uint32_t>(Maho::EClusteredLightType::Point);
		Light.Meta[1] = Source.bCastShadow
			? static_cast<std::uint32_t>(Maho::EClusteredLightFlags::CastShadow)
			: static_cast<std::uint32_t>(Maho::EClusteredLightFlags::None);
		// The spot ramp is the bit-cast `1 / (cosInner - cosOuter)` the shading kernel also reads: a cone with
		// `inner == outer` would divide by zero, so the ramp falls back to a hard edge (`1 / epsilon`).
		const float Ramp = bSpot
			? (1.0f / (std::max)(Source.CosInnerCone - Source.CosOuterCone, 1.0e-3f))
			: 0.0f;
		float RampBits = Ramp;
		static_assert(sizeof(RampBits) == sizeof(Light.Meta[2]), "a float bit-cast is one 32-bit word");
		std::memcpy(&Light.Meta[2], &RampBits, sizeof(RampBits));
		// The AUTHOR's emitting radius (`ULightComponent::SourceRadius`), bit-cast into the record's free
		// scalar word: `0` is UE's component default and shades as a true point light (`1 / d^2`). Every
		// consumer -- the forward shader, the decal arm, MegaLights and the SurfaceCache gather -- reads this
		// same word, so none of them can substitute a luminaire size of its own.
		Light.SetSourceRadius(Source.SourceRadius);
		Lights.push_back(Light);
	}

	// Publish UNCONDITIONALLY (an empty span drops the lights): a scene whose last local light was destroyed
	// must stop being lit by it, and a "publish only when non-empty" rule would leave the ghost on screen.
	Driven->SetSceneLights(Lights);
	LastPublishedLights = std::move(Lights);
}

void FSceneRendererModule::PublishDecals(const Maho::FRenderSceneEnvironment& Environment)
{
	if (Driven == nullptr)
	{
		return;
	}

	// ── W2B.4f: the level's decals -> `GPUDriven::SetDecals` ────────────────────────────────────────────
	//
	// The environment already carries the box (two matrices) and the surface (a bindless albedo handle plus
	// its tint), so this is a field-for-field copy -- no per-decal authoring knowledge lives on this side.
	//
	// The change detector is a BYTE comparison: a level's decals are static, and re-packing 1704 records
	// (300 KB) every frame would be pure waste. A size change, a handle change or a moved box all show up as
	// a different byte, so the guard can never miss a real edit; the steady-state cost is one `memcmp`.
	if (Environment.Decals.size() == LastPublishedDecals.size())
	{
		bool bSame = true;
		for (std::size_t Index = 0; Index < Environment.Decals.size(); ++Index)
		{
			if (std::memcmp(&Environment.Decals[Index], &LastPublishedDecals[Index],
					sizeof(Maho::FRenderDecal))
				!= 0)
			{
				bSame = false;
				break;
			}
		}
		if (bSame)
		{
			return;
		}
	}

	std::vector<Maho::FGPUDrivenDecalDesc> Decals;
	Decals.reserve(Environment.Decals.size());
	for (const Maho::FRenderDecal& Source : Environment.Decals)
	{
		Maho::FGPUDrivenDecalDesc Decal{};
		Decal.WorldToLocal     = Source.WorldToLocal;
		Decal.LocalToWorld     = Source.LocalToWorld;
		Decal.HalfExtentMeters = Source.HalfExtentMeters;
		Decal.AlbedoTexture    = Source.AlbedoTexture;
		Decal.BaseColor        = Source.BaseColor;
		Decal.SortOrder        = Source.SortOrder;
		Decal.bAlbedoSrgb      = Source.bAlbedoSrgb;
		// W3-R3: the sprite-sheet cell (`Length`/`Height`/`SelectX`/`SelectY` reduced to a rectangle by the
		// converter, with the box normalisation's mirror folded in) and the decal master's `OpacityLevel`.
		Decal.UvRect           = Source.UvRect;
		Decal.OpacityScale     = Source.OpacityScale;
		// Round 4: UE `BLEND_Modulate` (a multiplicative ABSORPTION). The GPUDriven pass sorts these into
		// their own group and draws them with the `DstColor / Zero` PSO + `GD_DECAL_MODULATE` variant.
		Decal.bModulate        = Source.bModulate;
		Decals.push_back(Decal);
	}

	// UNCONDITIONAL (an empty list drops the decals): a world that unloads must stop painting them, and an
	// empty publish is also what makes the plugin hand its bindless slots back.
	Driven->SetDecals(Decals);
	LastPublishedDecals = Environment.Decals;

	static_assert(sizeof(Maho::FRenderDecal) > 0u, "the mirror decal is a real record");
	MAHO_LOG_INFO("SceneRenderer", "Deferred decals armed: {} decals submitted", Decals.size());
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// W3-R3: the reflection-probe IBL + the VoxelSDF DFAO channels
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace
{

/// @brief The largest distance a DFAO cone may march, in metres.
///
/// This is a GLOBAL engine tuning value, not a level constant: it is the scale at which an interior needs
/// contact darkening (a wall corner, a pillar foot, the shadow under a machine) and it matches the range
/// UE's global distance field AO evaluates by default. The channel is opt-in, so a host that wants a
/// different range publishes its own `FGPUDrivenVoxelSdfAoDesc` -- this is only what `SceneRenderer` derives
/// from the mechanism's own configuration.
constexpr float KDfaOMaxDistanceMeters = 1.5f;

/// @brief Cones x steps the fragment cone trace runs by default.
///
/// UE's full configuration is 9 cones x 10 steps with 8-tap trilinear samples (720 fetches per pixel), which
/// no forward pixel budget survives. 6 x 6 with a single-tap nearest sample is 36 fetches and keeps the
/// directional shape (an ambient-occlusion estimate is low frequency by construction); the plan's contract
/// is "4..9 cones x 6..10 steps", and this sits inside it.
constexpr std::uint32_t KDfaOConeCount = 6u;
constexpr std::uint32_t KDfaOStepsPerCone = 6u;

/// @brief How much of the traced sky visibility replaces the `SunShadow` proxy (`1` == full replacement).
///
/// The DFAO's answer is GEOMETRIC (`"is the hemisphere free of the distance field"`); the sky light a
/// mid-corridor pixel really receives is partly multiple-bounce, which no distance field can see. Keeping
/// the proxy in the mix is what makes the trace a contact term instead of a global dimmer -- see
/// `PublishVoxelSdfAo` for the measured band it corrects.
constexpr float KDfaOStrength = 0.55f;

/// @brief The floor of the sky's visibility once the trace has run -- UE `SkyLightComponent::MinOcclusion`.
///
/// `0.0` would be the pre-rework behaviour (the trace can black the sky out completely). It is NOT zero
/// here because a roofed interior's surfaces always receive the sky's own multiple-bounce share, and this
/// floor is exactly that share: it is also what keeps a `Metalness == 1` part on the shaded side of the
/// aisle from reflecting nothing at all once the cone trace has described its surroundings as "closed".
constexpr float KDfaOMinSkyVisibility = 0.42f;

/// @brief Hermite smoothstep clamped to `[0, 1]`.
[[nodiscard]] constexpr float SmoothStep01(float Value) noexcept
{
	const float X = (Value < 0.0f) ? 0.0f : ((Value > 1.0f) ? 1.0f : Value);
	return X * X * (3.0f - 2.0f * X);
}

// ── W3-R3-R1: the constants of the REFLECTION-PROBE radius-aware bake ─────────────────────────────────
//
// Every one of these is a MATERIAL / INSTRUMENT constant of the mechanism (a typical interior surface, the
// reference radius an unbounded capture is integrated over), never a property of a particular level: the
// level supplies the lamps, the captures, their radii and each lamp's own emitting radius (read off the light
// record, never quoted here), and nothing below names a factory colour, a room size or a lamp position.

/// @brief The diffuse albedo of a typical industrial interior surface (bare concrete / painted steel).
///
/// A `ReflectionCapture` records the radiance of the SURFACES its sphere encloses, so the bake needs the
/// reflectivity that turns the lamps' irradiance into that radiance: `L_out = rho / pi * E` for a Lambertian
/// surface (`rho / pi` IS the `1/4pi`-normalised statement once the cosine-weighted hemisphere is folded in).
/// `0.35` is the middle of the 0.25 .. 0.45 band an unpainted/painted plant reads at, and it is deliberately
/// a single number: the probe is a LOW-FREQUENCY estimate and pretending to know each wall's albedo would
/// only add noise to it.
constexpr float KProbeInteriorAlbedo = 0.35f;

/// @brief The capture radius a probe with `InfluenceRadiusMeters <= 0` is integrated over, metres.
///
/// The desc's `<= 0` is the mechanism's spelling for "unbounded"; a finite reference radius keeps the
/// arithmetic meaningful instead of dividing a whole level by zero, and 30 m is the room scale a sphere
/// capture is authored at in UE (this level's 40 captures are 7.4 .. 89.5 m).
constexpr float KProbeUnboundedCaptureRadiusMeters = 30.0f;

/// @brief The reach a local light with `1/radius == 0` (an unbounded emitter) is integrated over, metres.
constexpr float KProbeUnboundedLightRadiusMeters = 60.0f;

/// @brief How much of the SKY the interior surfaces under a probe really receive, as a fraction.
///
/// A capture inside a roofed hall does not see the sky directly, yet its walls do receive the sky light
/// that enters through the roof trusses, the window band and the open doors, and bounce onwards -- which is
/// the low-frequency ambient a `ReflectionCapture` exists to record. `0.12` is the interior transmittance of
/// an industrial envelope with a ~10 % glazed/vented envelope area, applied to the level's OWN published
/// `SkyLight` radiance so a day/night or weather change moves the probe with the sky (never a baked colour).
constexpr float KProbeInteriorSkyTransmission = 0.12f;

/// @brief A sanity ceiling on each baked band, in linear radiance.
///
/// Not a look: a band is a RADIANCE, and no interior surface reflects more than a few tens of units in this
/// engine's calibration. The clamp only exists so a pathological level (a thousand coincident lamps) can
/// never turn a chrome part into a white card; at 24 it is far above anything the physics produces.
constexpr float KProbeMaxBandRadiance = 24.0f;

} // namespace

void FSceneRendererModule::PublishReflectionProbes(const Maho::FRenderSceneEnvironment& Environment)
{
	if (Driven == nullptr)
	{
		return;
	}
	// The bake is O(probes x lights) with no allocation churn: 40 probes against a 601-lamp level is 24 000
	// attenuation evaluations, which is a fraction of a millisecond -- cheaper than tracking a dirty flag
	// that could go stale when the sun moves or a lamp is switched.
	std::vector<Maho::FGPUDrivenReflectionProbeDesc> Probes;
	Probes.reserve(Environment.ReflectionProbes.size());
	// `[[maybe_unused]]`: `MAHO_LOG_INFO` compiles out in a Shipping build, so this counter exists only for
	// the one diagnostic line below and must not warn when it does not.
	[[maybe_unused]] std::uint32_t BakedLights = 0;
	[[maybe_unused]] float BakedRadiancePeak = 0.0f;
	for (const Maho::FRenderSceneEnvironment::FReflectionProbe& Source : Environment.ReflectionProbes)
	{
		Maho::FGPUDrivenReflectionProbeDesc Probe{};
		Probe.Position              = Source.Position;
		Probe.InfluenceRadiusMeters = Source.InfluenceRadiusMeters;
		Probe.Brightness            = Source.Brightness;
		Probe.CaptureType           = Source.bBox ? 1u : 0u;
		Probe.BoxTransitionDistanceMeters = 0.0f;
		Probe.bEnabled              = true;

		// ── THE BAKE: what the level's own DISCRETE lights put at this probe ─────────────────────────────
		//
		// W3-R3-R1: THE PROBE IS A SPHERE, NOT A POINT. The round-3 revision tested the distance from the
		// probe's CENTRE to the light against the LIGHT's own attenuation sphere, and additionally gated a
		// spot on the angle between the spot's axis and the direction to that centre. Both are point
		// samplings of a sphere capture, and they compounded on this level: its 40 captures have radii of
		// 7.4 .. 89.5 m while its local lights have attenuation radii of 0.43 .. 23.2 m, so a capture
		// centre almost never falls inside a lamp's own small reach -- the production log reported
		// `43 probe/light pairs` for 40 probes, i.e. about ONE lamp per probe, and the truck cab
		// (`SK_Truck_Cockpit`, every slot `Metalness == 1`) stayed a black silhouette because its nearest
		// probe carried almost no radiance to reflect.
		//
		// A `ReflectionCapture` records the radiance of the surfaces INSIDE its sphere after they have been
		// lit (sky + lamps) and bounced. So the bake is:
		//
		//   1. PAIR: a lamp contributes whenever its reach OVERLAPS the capture sphere at all --
		//      `dist(L, P) < R_probe + R_light`, equivalently `dist(L, P) - R_probe < R_light`. The second
		//      form is what is evaluated (`SurfaceDistance`), because that is also the distance the lamp's
		//      own attenuation must be measured at: the surfaces a capture sphere encloses are at least
		//      `R_probe` closer to the lamp than its centre is.
		//   2. ENERGY: the mean irradiance those surfaces receive from this lamp is
		//      `E = I / (dist^2 + R_probe^2 + 1)` -- exact at both limits (a lamp at the sphere's
		//      centre averages `I / R_probe^2`, a distant lamp falls off as `I / dist^2`) and singular-free
		//      because `R_probe` is finite. The `+1` is UE's `Capsule.DistBiasSqr`
		//      (`Engine/Shaders/Private/DeferredLightingCommon.ush:320`), i.e. the same sentinel the shading
		//      kernels use, and the AUTHOR's emitter radius is deliberately NOT a term here: `+ R_source^2`
		//      would make the bake's energy depend on the fixture size the level authored, so a probe-lit
		//      interior could disagree with the directly shaded wall about the same lamp. The reflected
		//      radiance is `rho / pi * E`, summed over every lamp: irradiance really does add, so the sum IS
		//      the sphere's mean surface radiance.
		//   3. GEOMETRY: `Window` fades a lamp out as its reach barely touches the sphere, and `ConeSpill`
		//      keeps a spot whose cone does not point at the probe -- its light still lands on the floor or
		//      the wall it does point at, and THAT surface bounces into the capture. Dropping those lamps was
		//      half of the ~1-lamp-per-probe collapse.
		//   4. BANDS: the split uses the direction from the probe to the region the lamp lights (the lamp
		//      itself for a point light, the centre of its cone footprint for a spot), so a ceiling lamp
		//      feeds `BandUp` while a downlight onto the floor feeds `BandDown` / `BandHorizon` -- the same
		//      three-band shape the shader's analytic gradient uses, so the two compose without a seam.
		//
		// The sun (`Meta[0] == 0`) is deliberately NOT a probe source: its contribution is what the analytic
		// `SkyRadiance` / `GlintTerm` terms already evaluate per pixel, and baking it here as well would
		// double-count it.
		Maho::FVec3 BandUp{};
		Maho::FVec3 BandHorizon{};
		Maho::FVec3 BandDown{};
		std::uint32_t Contributing = 0;
		const float CaptureRadius = (Source.InfluenceRadiusMeters > 0.0f)
			? Source.InfluenceRadiusMeters : KProbeUnboundedCaptureRadiusMeters;
		const float CaptureRadiusSq = CaptureRadius * CaptureRadius;
		for (const Maho::FClusteredLightGpu& Light : LastPublishedLights)
		{
			const std::uint32_t LightType = Light.Meta[0];
			if (LightType > 2u)
			{
				continue; // 0 = directional (see above), anything else is a record the kernel skipped too
			}
			const Maho::FVec3 LightPosition{ Light.WorldPositionInvRadius[0], Light.WorldPositionInvRadius[1],
				Light.WorldPositionInvRadius[2] };
			const float InvRadius = Light.WorldPositionInvRadius[3];
			const Maho::FVec3 ToLight = LightPosition - Probe.Position;
			const float DistanceSq = ToLight.LengthSq();
			const float Distance = std::sqrt((std::max)(DistanceSq, 1.0e-6f));
			// `0` is the record's "no authored reach" (an infinite emitter): integrate it over a documented
			// reference radius instead of dividing by zero.
			const float LightRadius = (InvRadius > 0.0f) ? (1.0f / InvRadius)
														 : KProbeUnboundedLightRadiusMeters;
			// (1) The distance the lamp's attenuation is measured at: the NEAREST surface the capture sphere
			// encloses, never its centre. `0` means the lamp is inside the sphere.
			const float SurfaceDistance = (Distance > CaptureRadius) ? (Distance - CaptureRadius) : 0.0f;
			if (SurfaceDistance >= LightRadius)
			{
				continue; // the lamp's reach and the capture sphere do not overlap at all
			}
			// The partial-overlap window: `1` when the whole sphere is inside the lamp's reach, `0` when the
			// two spheres only touch. Smooth in between, so a probe never switches a lamp on and off.
			const float Window = SmoothStep01(1.0f - SurfaceDistance / (std::max)(LightRadius, 1.0e-3f));
			// (2) The mean irradiance over the sphere, singular-free: the probe's own CAPTURE radius bounds the
			// denominator (it is the INTEGRATOR's geometry -- the sphere the mean is taken over), and UE's
			// `Capsule.DistBiasSqr` (`Engine/Shaders/Private/DeferredLightingCommon.ush:320`, the `+1` of
			// `1/(d^2+1)` at `CapsuleLightIntegrate.ush:28`) rides beside it.
			//
			// The AUTHOR's emitter radius is NOT in this denominator any more. `+ SourceRadius^2` is the term
			// M3 removes: it makes a lamp's delivered energy a function of the fixture size the level
			// authored, and it made a probe-lit interior disagree with the directly shaded wall about the SAME
			// lamp (the shading kernels evaluate `1/(d^2+1)`). `R_probe^2` stays because it is not a fixture
			// size -- it is the radius of the sphere this irradiance is averaged over, which is what makes the
			// expression exact at both limits (a lamp at the sphere's centre averages `I / R_probe^2`) and
			// singular-free.
			float Attenuation = 1.0f
				/ (DistanceSq + CaptureRadiusSq + Maho::KClusteredLightCapsuleDistBiasSqr);
			if (InvRadius > 0.0f)
			{
				// The SAME `(1 - (d/r)^4)^2` window the shading applies, evaluated at the nearest surface so
				// the bake and a directly shaded wall agree about where a lamp's reach ends.
				const float Ratio = 1.0f - std::pow(SurfaceDistance * InvRadius, 4.0f);
				const float Clamped = (Ratio < 0.0f) ? 0.0f : ((Ratio > 1.0f) ? 1.0f : Ratio);
				Attenuation *= Clamped * Clamped;
			}
			if (!(Attenuation > 0.0f))
			{
				continue;
			}
			// The bounce energy: `rho / pi * E` per channel (`E` already folded into `Attenuation`).
			const float Bounce = KProbeInteriorAlbedo / 3.14159265358979323846f * Attenuation * Window;
			// The direction from the probe to the region this lamp lights -- the band split's input.
			Maho::FVec3 BounceDirection = ToLight * (1.0f / Distance);
			float       ConeSpill = 1.0f;
			if (LightType == 2u)
			{
				// A spot's cone may point away from the probe. Its flux still lands somewhere, and that
				// somewhere bounces: `ConeSpill` is the overlap between the cone and the cone the capture
				// sphere subtends from the lamp, with a documented multi-bounce floor. Without the floor a
				// downlight 3 m above a probe would contribute exactly nothing, which is the second half of
				// the "1 lamp per probe" defect.
				const Maho::FVec3 Axis{ Light.DirectionCosOuter[0], Light.DirectionCosOuter[1],
					Light.DirectionCosOuter[2] };
				const Maho::FVec3 AxisNormalised = Axis.Normalized();
				// The record stores the direction the light TRAVELS, so the emitted direction is `-Axis`.
				const Maho::FVec3 EmitDirection{ -AxisNormalised.X, -AxisNormalised.Y, -AxisNormalised.Z };
				const float CosSeparation = (std::max)(-1.0f, (std::min)(1.0f,
					EmitDirection.X * BounceDirection.X + EmitDirection.Y * BounceDirection.Y
						+ EmitDirection.Z * BounceDirection.Z));
				const float Separation   = std::acos(CosSeparation);
				const float ConeHalf     = std::acos((std::max)(-1.0f,
					(std::min)(1.0f, Light.DirectionCosOuter[3])));
				const float SphereHalf   = std::asin((std::max)(0.0f,
					(std::min)(1.0f, CaptureRadius / Distance)));
				const float OverlapSpan  = (std::max)(ConeHalf + SphereHalf, 1.0e-3f);
				const float Overlap      = (std::max)(0.0f,
					(std::min)(1.0f, (OverlapSpan - Separation) / OverlapSpan));
				ConeSpill = 0.12f + 0.88f * SmoothStep01(Overlap);
				// Aim the band split at the middle of the cone footprint rather than at the fixture: a
				// downlight's bounce arrives from the floor it points at, not from the ceiling can.
				const float Footprint = (std::min)(SurfaceDistance, LightRadius * 0.75f);
				const Maho::FVec3 Patch = LightPosition + EmitDirection * Footprint;
				const Maho::FVec3 ToPatch = Patch - Probe.Position;
				if (ToPatch.LengthSq() > 1.0e-6f)
				{
					BounceDirection = ToPatch.Normalized();
				}
			}
			const Maho::FVec3 Radiance{ Light.ColorFalloff[0] * Bounce * ConeSpill,
				Light.ColorFalloff[1] * Bounce * ConeSpill, Light.ColorFalloff[2] * Bounce * ConeSpill };
			if (Radiance.LengthSq() <= 0.0f)
			{
				continue;
			}
			// The band split: `+0.15 .. +0.75` elevation is fully UPPER, its mirror fully LOWER, and the
			// 30-degree band around the horizon takes the remainder.
			const float WeightUp      = SmoothStep01((BounceDirection.Y - 0.15f) / 0.6f);
			const float WeightDown    = SmoothStep01((-BounceDirection.Y - 0.15f) / 0.6f);
			const float WeightHorizon = (std::max)(1.0f - WeightUp - WeightDown, 0.0f);
			BandUp      += Radiance * WeightUp;
			BandHorizon += Radiance * WeightHorizon;
			BandDown    += Radiance * WeightDown;
			++Contributing;
		}
		// THE INDOOR LOW-FREQUENCY SKY. A capture inside a roofed hall records the sky light that entered
		// through the trusses / windows / doors and bounced off its surfaces, attenuated by the envelope's
		// own transmittance. It is added to the UPPER band because that is the hemisphere the sky occupies,
		// and it is the level's OWN published `SkyLight` -- a day/night or weather change moves the probe
		// with the sky instead of leaving a stale capture behind. Without it a probe that happens to have
		// no lamp inside its reach (a locker room, a stairwell, the far end of the corridor) still answers
		// ZERO, which is the black-chrome silhouette this channel exists to remove.
		const Maho::FVec3 InteriorSky = Environment.SkyColor
			* ((std::max)(Environment.SkyIntensity, 0.0f) * KProbeInteriorSkyTransmission);
		BandUp += InteriorSky;
		// The same envelope transmittance on the ground bounce keeps `BandDown` non-zero for a probe whose
		// only nearby lamp is a high ceiling fixture.
		BandDown += Environment.GroundBounceColor * KProbeInteriorSkyTransmission;
		const auto ClampBand = [](Maho::FVec3& Band)
		{
			Band.X = (std::max)(0.0f, (std::min)(Band.X, KProbeMaxBandRadiance));
			Band.Y = (std::max)(0.0f, (std::min)(Band.Y, KProbeMaxBandRadiance));
			Band.Z = (std::max)(0.0f, (std::min)(Band.Z, KProbeMaxBandRadiance));
		};
		ClampBand(BandUp);
		ClampBand(BandHorizon);
		ClampBand(BandDown);
		Probe.RadianceUp      = BandUp;
		Probe.RadianceHorizon = BandHorizon;
		Probe.RadianceDown    = BandDown;
		BakedLights += Contributing;
		BakedRadiancePeak = (std::max)(BakedRadiancePeak, (std::max)(BandUp.LengthSq(),
			(std::max)(BandHorizon.LengthSq(), BandDown.LengthSq())));
		Probes.push_back(Probe);
	}

	// UNCONDITIONAL (an empty list withdraws the channel): a world that unloads must stop reflecting its
	// own lamps, and the fragment stage then returns to its analytic gradient byte for byte.
	Driven->SetReflectionProbes(Probes);
	if (!bReflectionProbeBakeLogged && !Probes.empty())
	{
		bReflectionProbeBakeLogged = true;
		MAHO_LOG_INFO("SceneRenderer",
			"ReflectionProbes baked: {} probe(s) from {} published local light(s) ({} probe/light pairs, "
			"peak band radiance {:.3f}); each probe carries its own upper / horizon / lower band radiance "
			"integrated over its CAPTURE SPHERE (radius-aware pair test, rho/pi 1-bounce transport, indoor "
			"sky + ground transmittance; the sun is excluded because the shader evaluates it per pixel)",
			Probes.size(), LastPublishedLights.size(), BakedLights,
			static_cast<double>(std::sqrt(BakedRadiancePeak)));
	}
}

void FSceneRendererModule::PublishVoxelSdfAo()
{
	if (Driven == nullptr)
	{
		return;
	}
	Maho::FGPUDrivenVoxelSdfAoDesc Desc{};
	if (VoxelSdf == nullptr || !VoxelSdf->IsInitialized())
	{
		// A withdrawal: the fragment stage recompiles its pre-R3 sky proxy and no `sampler3D` is declared.
		Driven->SetVoxelSdfAo(Desc);
		return;
	}
	const Maho::FVoxelSdfConfig Config = VoxelSdf->GetConfig();
	for (std::uint32_t Index = 0; Index < Maho::KGPUDrivenVoxelSdfCascadeCount; ++Index)
	{
		Maho::FVoxelClipmapCascade Cascade{};
		if (!VoxelSdf->GetClipmapCascade(Index, Cascade))
		{
			continue;
		}
		Maho::FGPUDrivenVoxelSdfCascade& Out = Desc.Cascades[Index];
		Out.Origin        = Cascade.Origin;
		Out.VoxelSize     = Cascade.VoxelSize;
		// The WRAP ANCHOR, never the per-frame centre: addressing against the moving origin is the VX-02
		// defect where the field slides with the camera.
		Out.WrapAnchor    = Cascade.GetWrapAnchor();
		Out.Radius        = Cascade.Radius;
		Out.Resolution    = Config.ClipmapResolution;
		Out.ClipmapTexture = VoxelSdf->GetClipmapTexture(Index);
		Out.bValid        = Cascade.bClipmapValid && Out.ClipmapTexture.IsValid()
			&& (Cascade.VoxelSize > 0.0f);
	}
	Desc.MaxOcclusionDistanceMeters = KDfaOMaxDistanceMeters;
	// ── W3-R3-R1: the DFAO must stay a CONTACT term, not a global dimmer ─────────────────────────────
	//
	// `1.0` handed the whole sky term to the cone trace, and the trace answers a GEOMETRIC question: with
	// the 64 whole-object AABB occluders (walls, floor slab, roof, machine housings -- all of them solid in
	// the field) a mid-corridor pixel has almost nothing open inside the 1.5 m range, so `SkyVisibility`
	// collapsed and the corridor lost the sky's own multiple-bounce share. The frame measured 20-37 %
	// darker than the reference along the aisle (`Mid-Center dL -0.0756`, `Bot-Center dL -0.1206`).
	// `0.55` keeps the traced term dominant near a wall corner / pillar foot (where it is the only thing
	// that knows about the crease) and leaves the rest of the level its proxy's ambient.
	Desc.OcclusionStrength          = KDfaOStrength;
	// UE's `SkyLightComponent::MinOcclusion`, published as the FLOOR of the sky's visibility: a sealed
	// interior cannot occlude the sky completely, because its surfaces still receive the sky's
	// multiple-bounce share. See `GDVoxelSdfSkyVisibility`'s caller for the full argument.
	Desc.MinSkyVisibility           = KDfaOMinSkyVisibility;
	Desc.ConeCount                  = KDfaOConeCount;
	Desc.StepsPerCone               = KDfaOStepsPerCone;
	Desc.bEnabled                   = true;
	Driven->SetVoxelSdfAo(Desc);
	if (!bVoxelSdfAoPublishLogged && Desc.IsUsable())
	{
		bVoxelSdfAoPublishLogged = true;
		MAHO_LOG_INFO("SceneRenderer",
			"VoxelSDF DFAO published: {} sampleable cascade(s) (resolution {}), AO range {} m, {} cones x {} "
			"steps, strength {} (contact only), MinSkyVisibility {} (UE MinOcclusion floor); the fragment "
			"stage occludes its SKY term with the real distance field instead of the sun's cascade factor",
			Desc.Cascades[0].Resolution > 0u ? 4u : 0u, Config.ClipmapResolution,
			Desc.MaxOcclusionDistanceMeters, Desc.ConeCount, Desc.StepsPerCone,
			static_cast<double>(Desc.OcclusionStrength), static_cast<double>(Desc.MinSkyVisibility));
	}
}

void FSceneRendererModule::PublishViews(const Maho::FRenderSceneSnapshot& Snapshot)
{
	if (Driven == nullptr)
	{
		return;
	}

	// The aspect ratio belongs to the RENDER TARGET, and `RenderKit`'s `Setup` stage has already sized and
	// cleared it this frame (the `Setup` stage always runs before `Scene3D`), so its extent is this
	// frame's valid answer.
	const Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
	const Maho::FRHIExtent2D Extent = (Kit != nullptr) ? Kit->GetRenderExtent() : Maho::FRHIExtent2D{};
	const float Aspect = (Extent.Height == 0u)
		? 1.0f
		: static_cast<float>(Extent.Width) / static_cast<float>(Extent.Height);
	const Maho::FRenderCamera& Camera = Snapshot.Camera;

	const bool bHdr = (Kit != nullptr) && Kit->IsHdrPipelineEnabled();
	Maho::FRenderSceneEnvironment Environment{};
	if (Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror())
	{
		Environment = Mirror->GetEnvironment();
	}
	const Maho::FVec3 SunDirection = Environment.SunDirection.Normalized();
	const Maho::FVec3 ToSun = (SunDirection.LengthSq() > Maho::KMathEpsilonSq) ? SunDirection
																			 : Maho::FVec3{ 0.35f, 0.85f, 0.40f }.Normalized();

	// ── The MAIN view (always index 0) ────────────────────────────────────────────────────────────
	Maho::FGPUDrivenViewDesc MainView{};
	// `ResolveVsmMainViewToClip` is the ONE place this frame's jittered `ViewProj` is composed, so the
	// VSM page marker (which reprojects the depth through its inverse) cannot drift away from the matrix
	// the geometry is really rasterised with.
	MainView.ViewProj = ResolveVsmMainViewToClip(Camera, Extent, bHdr, Kit);
	// The six inward planes the cull kernel tests: publishing zeros would silently disable frustum
	// culling for every device (an all-zero plane admits everything).
	ExtractFrustumPlanes(MainView.ViewProj, MainView.FrustumPlanes);
	MainView.CameraPos = Camera.Position;
	MainView.LightDir  = ToSun;
	MainView.ColorTargetName = (Kit != nullptr) ? Kit->GetHdrColorTargetName() : Maho::KRTScene3DColor;
	MainView.DepthTargetName = Maho::KRTScene3DDepth;
	// KEEP THE PROJECT'S BACKPLATE: `RenderKit.SceneClearPass` (the `Setup` stage) already cleared both
	// targets with `KDefaultSceneClearColor` (the deep blue-grey game backdrop). Clearing again here would
	// replace it with opaque black and destroy the "scene over a known backdrop" property an agent's frame
	// capture relies on.
	MainView.bClearTargets = false;

	if (!bHdr)
	{
		// The pre-3A path, unchanged: ONE view, no shadows, no environment.
		Driven->SetView(MainView);
		return;
	}

	// ── The PHYSICAL contract of the main view ───────────────────────────────────────────────────
	//
	// This is the whole "3A switch" in one place: the SAME shader that writes an `R8G8B8A8_UNorm` LDR image
	// for the default pipeline now writes a PHYSICAL LINEAR HDR value, shaded by Cook-Torrance GGX with a
	// 9-tap PCF cascade shadow, a two-lobe sky/ground IBL, this frame's local point / spot lights and the
	// analytic exponential height fog. `RenderKit`'s HDR resolve then owns the single legal transfer function.
	// ── The CSM fit: ONE configuration, `Plugins/WorldFX/Atmosphere` owns it ──────────────
	//
	// `IAtmosphereService::ComputeCsmCascades` is the 4-cascade log-linear PSSM fit with light-space texel
	// snapping, and the engine's volumetric fog samples the SAME cascades -- so a private copy here is
	// exactly how the two drift apart. The service is probed anonymously: a process that never installed
	// `Atmosphere.dll` (a minimal no-atmosphere test) publishes `ShadowCascadeCount == 0` and stays
	// unshadowed rather than falling back to a second implementation of the math.
	//
	// R0: `AtmosphereDefaultCsmConfig` IS that one configuration, and it is what `RenderKit` fits the Froxel
	// fog's shadow term with (`RenderKitModule.cpp`, `BuildAtmosphereFrameDesc`). This side used to hand-roll
	// the same four numbers with `MaxShadowDistance = 240` where the fog used the engine's `400`, i.e. two
	// fits of the SAME camera that disagreed about where the last cascade ends -- the caster rasterised a
	// 240 m atlas while the fog projected every world point through a 400 m one, so it sampled the wrong
	// texel of the wrong cascade. A shadow-distance calibration belongs to the level (`FCsmConfig` in
	// `Projects/`), never to a second copy of the fit inside a consumer, so this file now derives NOTHING and
	// passes the engine's own config through.
	Maho::FCsmConfig CsmConfig = Maho::AtmosphereDefaultCsmConfig(Maho::KCsmCascadeResolution);

	std::uint32_t         CascadeCount = 0u;
	Maho::FCsmCascadeData Cascades[Maho::KCsmMaxCascades]{};
	if (Maho::IAtmosphereService* const Atmosphere = Maho::GetAtmosphere())
	{
		if (Atmosphere->ComputeCsmCascades(Camera.ViewMatrix, Camera.FovYRadians, Aspect, Camera.NearZ,
				Camera.FarZ, ToSun, CsmConfig,
				std::span<Maho::FCsmCascadeData>(Cascades, Maho::KCsmMaxCascades)))
		{
			CascadeCount = (std::min)(CsmConfig.CascadeCount, Maho::KCsmMaxCascades);
		}
	}

	MainView.bLinearOutput          = true;
	MainView.SunColor               = Environment.SunColor;
	MainView.SunIntensity           = Environment.SunIntensity;
	MainView.SkyColor               = Environment.SkyColor;
	MainView.SkyIntensity           = Environment.SkyIntensity;
	MainView.GroundBounceColor      = Environment.GroundBounceColor;
	MainView.FogColor               = Environment.FogColor;
	// ── Gap #3: ONE fog per frame ────────────────────────────────────────────────────────────────────
	//
	// `GPUDriven`'s `GDApplyHeightFog` is the ANALYTIC FALLBACK for a host that ships `RenderKit` without
	// the engine's `Atmosphere.dll`. When the physical mechanism owns the frame, `RenderKit` records
	// `Atmosphere.RenderFroxelVolume` + `Atmosphere.RecordApplyFog` over `Scene3DColorHdr`, and this pass
	// must contribute NOTHING or the air is composited twice (once per-surface in the forward shader and
	// once as a fullscreen pass) -- which reads as a doubled extinction and a milky, low-contrast frame.
	//
	// The test is the SAME predicate `RenderKit::IsAtmosphereFogActive` uses (the service is installed and
	// initialized AND the scene asked for fog), so the two layers cannot disagree about who owns it.
	const bool bAtmosphereOwnsFog = (Maho::GetAtmosphere() != nullptr)
		&& Maho::GetAtmosphere()->IsInitialized()
		&& (Environment.bVolumetricFog || (Environment.FogDensity > 0.0f));
	MainView.FogDensity             = bAtmosphereOwnsFog ? 0.0f : Environment.FogDensity;
	MainView.FogHeightFalloff       = Environment.FogHeightFalloff;
	MainView.FogStartDistance       = Environment.FogStartDistance;
	MainView.FogBaseHeight          = Environment.FogBaseHeight;
	MainView.bEnableClusteredLights = !Environment.Lights.empty();
	MainView.ShadowStrength         = KShadowStrength;
	MainView.ShadowAmbient          = KShadowAmbient;
	// ── ONE shadow mechanism per light: the VSM owns the sun when it is armed ───────────────────────
	//
	// The four cascade caster views and the atlas handle are published ONLY when the virtual shadow map is
	// not arming this frame. Co-publishing them was tried and is wrong for a reason that no amount of tuning
	// fixes: the consumer combined the two with `min()`, i.e. the union of two independently-rasterised
	// shadow maps, so every disagreement between the VSM's budgeted caster set and the cascade's
	// 100 %-of-geometry set became a hard-edged artefact decided by whichever map happened to be darker at
	// that pixel. UE 5.6 has exactly ONE sun shadow mechanism per light for the same reason -- the virtual
	// shadow map REPLACES the cascaded path (`VirtualShadowMapProjection*` is the projection of record once
	// the VSM is on), and a page the VSM never marked answers "lit" by design, not "ask the other map".
	//
	// The cost is real and accepted: the VSM rasterises a BUDGETED caster set (`KVsmMeshCasterBudget`), so a
	// caster outside that budget no longer shadows anything. That is a VSM quality statement; the fix belongs
	// in the budget / the page marking, never in a second map.
	//
	// Round 5 / U2: `bVsmEffectiveEnabled` is THIS frame's state, not the previous frame's. It is written by
	// `UpdateVirtualShadowMapState`, which runs before this build at both of its call sites (this feature's
	// `SetupPasses`, and the `Gather` hook that leads into this function), so the single-track decision and
	// the view it applies to always belong to the same frame.
	const bool bPublishCsmAtlas = !bVsmEffectiveEnabled;
	MainView.ShadowAtlas = (bPublishCsmAtlas && Kit != nullptr) ? Kit->GetCsmAtlasTexture(0)
		: Maho::FRHITextureHandle{};
	// …and the atlas' TARGET NAME, so the geometry pass is a first-class frame-graph consumer of the
	// cascades instead of a raw-handle sampler: the plugin imports the same named target the four
	// depth-only cascade views write into, which is what makes it record the
	// `DepthStencilAttachment -> ShaderRead` barrier and the read-after-write edge between them.
	// Withdrawn together with the handle: a name without a handle (or the reverse) would make the plugin
	// import a target nobody wrote this frame.
	MainView.ShadowAtlasTargetName = (bPublishCsmAtlas && Kit != nullptr) ? Kit->GetCsmAtlasTargetName()
																		 : std::string_view{};
	MainView.ShadowCascadeCount = MainView.ShadowAtlas.IsValid()
		? (std::min)(CascadeCount, Maho::KCsmCascadeCount)
		: 0u;
	// ── Gap #4 / 4.3: the THIN normal + roughness auxiliary ───────────────────────────────────────────
	//
	// Publishing it on the view is what lets `GPUDriven`'s own resolve (`GPUDriven.EmitThinNormalRoughness`)
	// arm itself the moment a view names the target -- and it is where a VISIBILITY-BUFFER host gets its
	// G-buffer from. This engine's forward path does not use that helper (the auxiliary pass it records
	// needs a visibility buffer); the image is produced by this feature's own
	// `SceneRenderer.ThinNormalRoughness` pass instead, and the handle is the SAME one, so both producers agree
	// on the format, the extent and the encoding by construction.
	//
	// @note RING SLOTS: a named target is ring-buffered, so `GetNormalRoughnessTexture(0)` names SLOT 0. That
	//       is exactly what `FGPUDrivenViewDesc::ThinNormalRoughnessTarget` has always meant (the doc says
	//       the resolve imports it as an EXTERNAL texture, i.e. `Slot 0` is the caller's own choice), and it
	//       is safe here because the forward draw never records that auxiliary pass. A consumer that DOES
	//       resolve it (the visibility-buffer path) imports the handle it was given, so this field must stay
	//       a slot-0 handle or that host would sample another slot's image -- the `VUID-vkCmdDraw-None-09600`
	//       layout mismatch this feature had to fix for its own reflection tracer.
	MainView.ThinNormalRoughnessTarget = (Kit != nullptr) ? Kit->GetNormalRoughnessTexture(0)
														  : Maho::FRHITextureHandle{};
	MainView.ThinNormalRoughnessFormat = Maho::KNormalRoughnessFormat;
	for (std::uint32_t Index = 0; Index < Maho::KCsmCascadeCount; ++Index)
	{
		MainView.ShadowViewProj[Index] = (Index < CascadeCount) ? Cascades[Index].LightViewProj
															   : Maho::FMat4::Identity();
		// `x` = the cascade's far VIEW distance: the receiver picks the FIRST cascade with `d <= Splits[c].x`,
		// exactly the ladder `AtmosphereSelectCascade` walks. `SplitNearFar.y` is that far distance, and it
		// comes straight from the engine's fit so the fog and the materials agree on the same ladder.
		MainView.ShadowSplits[Index] = Maho::FVec4{ (Index < CascadeCount) ? Cascades[Index].SplitNearFar.Y
																		  : 0.0f,
			0.0f, 0.0f, 0.0f };
	}

	// ── The cascade CASTER views (`1 .. N`) ─────────────────────────────────────────────────────
	//
	// Each one rasterises the SAME instance set from the light into ONE `1024 x 1024` quadrant of the
	// `2048 x 2048` atlas. `bDepthOnly` + `bStandardDepthCompare` + `bDepthBias` is the exact triple a
	// classic orthographic shadow pass needs, and `bClearTargets = false` is what keeps the three quadrants
	// already drawn this frame (RenderKit cleared the whole atlas ONCE).
	std::array<Maho::FGPUDrivenViewDesc, 5> Views{};
	Views[0] = MainView;
	std::uint32_t ViewCount = 1;
	for (std::uint32_t Cascade = 0; Cascade < MainView.ShadowCascadeCount; ++Cascade)
	{
		Maho::FGPUDrivenViewDesc& View = Views[ViewCount++];
		View.bDepthOnly            = true;
		View.bStandardDepthCompare = true;
		View.bDepthBias            = true;
		View.bClearTargets         = false;
		View.bOrthographic         = true;
		View.ViewProj              = Cascades[Cascade].LightViewProj;
		ExtractFrustumPlanes(View.ViewProj, View.FrustumPlanes);
		View.CameraPos       = Camera.Position;
		View.LightDir        = ToSun;
		View.DepthTargetName = Maho::KRTScene3DCsmAtlas;
		// The quadrant this cascade owns: `tile = (c % 2, c / 2)`, the SAME tiling the material shader's
		// `(Tile + Local) * 0.5` and `Atmosphere`'s `AtmosphereShadowAtlasUv` assume.
		View.ViewportX      = (Cascade % 2u) * Maho::KCsmCascadeResolution;
		View.ViewportY      = (Cascade / 2u) * Maho::KCsmCascadeResolution;
		View.ViewportWidth  = Maho::KCsmCascadeResolution;
		View.ViewportHeight = Maho::KCsmCascadeResolution;
	}
	(void)Driven->SetViews(std::span<const Maho::FGPUDrivenViewDesc>(Views.data(), ViewCount));

	if (!bHdrHandoffLogged)
	{
		bHdrHandoffLogged = true;
		// ── NAME the sun's shadow mechanism, do not count only the CSM's cascades ───────────────────
		//
		// This line used to print `{} sun cascade(s)` and nothing else, so a `--load-world` run read
		// "0 sun cascade(s)" -- which a reviewer (quite reasonably) recorded as "the sun casts no shadow".
		// It is the opposite: the VSM REPLACES the cascades (one mechanism per light, UE 5.6), so
		// `ShadowCascadeCount` is 0 BY DESIGN on that track while the 17-level directional clipmap
		// carries the sun. Both numbers are printed together and the mechanism is named, so the
		// single-track design can never again be mistaken for a missing shadow -- and the count that was
		// actually FITTED is printed too, which is what tells "withdrawn for the VSM" apart from
		// "the fit failed".
		MAHO_LOG_WARN("SceneRenderer",
			"3A HDR pipeline armed: {} view(s), sunShadow={} ({} published of {} fitted CSM cascade(s){}), "
			"{} local light(s)",
			ViewCount, bVsmEffectiveEnabled ? "VSM" : "CSM", MainView.ShadowCascadeCount, CascadeCount,
			bVsmEffectiveEnabled ? "; the directional clipmap owns the sun" : "", Environment.Lights.size());
	}
}

void FSceneRendererModule::PublishFrameToGPUDriven(std::size_t FrameSlot)
{
	if (!bResourcesReady || Driven == nullptr)
	{
		return;
	}
	Maho::ISceneMirror* const Mirror = Maho::GetSceneMirror();
	if (Mirror == nullptr)
	{
		return;
	}
	// Immutable snapshot handoff: an atomic `shared_ptr<const T>` publish, so no lock and no tearing.
	// The gather runs on the frame thread, inside `GPUDriven`'s own setup, so this is the NEWEST snapshot.
	const std::shared_ptr<const Maho::FRenderSceneSnapshot> Snapshot = Mirror->AcquireLatestSnapshot();
	if (!Snapshot)
	{
		return;
	}
	if (!PublishInstances(*Snapshot, FrameSlot))
	{
		return;
	}
	// Stage 3: the local lights are published BEFORE the views, because the view's draw variant is armed from
	// `ClusteredLightCount` -- a light published after the view would first be shaded on the NEXT frame.
	if (Maho::IRenderKitService* const Kit = Maho::GetRenderKit();
		Kit != nullptr && Kit->IsHdrPipelineEnabled())
	{
		const Maho::FRenderSceneEnvironment Environment = Mirror->GetEnvironment();
		PublishSceneLights(Environment);
		// W2B.4f: the level's decals reach `GPUDriven` through the SAME environment value the lights do, and
		// before the frame's passes are recorded -- so a decal published this frame is composited this frame.
		PublishDecals(Environment);
	}
	PublishViews(*Snapshot);
}
