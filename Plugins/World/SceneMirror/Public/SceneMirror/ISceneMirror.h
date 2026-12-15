/// @file A scoped ECS read phase shared by all CPU consumers of a rendered frame.
#pragma once

#include <Components/StandardComponents.h>
#include <Core/Module/ServiceRegistry.h>
#include <ECS/IECS.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace Maho
{

/// A material may carry opacity entirely in its texture. Instance fading
/// independently selects blending, even for an otherwise opaque surface.
[[nodiscard]] inline bool IsBlendedMesh(const FMeshRenderComponent& Mesh) noexcept
{
	constexpr std::uint32_t Translucent = 2, Additive = 3, PremultipliedAlpha = 4;
	constexpr float AlphaBlendThreshold = 0.999f;
	return Mesh.BlendModeType == Translucent || Mesh.BlendModeType == Additive
		|| Mesh.BlendModeType == PremultipliedAlpha || Mesh.BaseColor.W < AlphaBlendThreshold;
}

/// @brief Camera pose + optical parameters for one frame.
/// @note There is deliberately NO `Aspect` field: aspect ratio belongs to the render target and is
///       computed by the renderer from the current RT extent (editor viewports may be any shape).
struct FRenderCamera
{
	/// @brief Right-handed view matrix (world -> view), precomputed via `FMat4::LookAt`.
	FMat4 ViewMatrix = FMat4::Identity();

	/// @brief World-space eye position (renderer uses it for specular / distance work).
	FVec3 Position = FVec3{ 0.0f, 0.0f, 5.0f };

	/// @brief Vertical field of view in radians.
	float FovYRadians = 60.0f * KDegToRad;

	/// @brief Near clip distance.
	float NearZ = 0.1f;

	/// @brief Far clip distance.
	float FarZ = 500.0f;
};

static_assert(std::is_trivially_copyable_v<FRenderCamera>, "FRenderCamera must be POD");

/// @brief One LOCAL light of the scene (a point or a spot), as the render bridge publishes it.
///
/// Pure values: a world position, a linear radiance, a radius and the cone. It is deliberately NOT a
/// `GPUDriven::FClusteredLightGpu`: this header must stay free of any `GPUDriven` type, so the render side
/// packs these into that record at the boundary (one conversion, one place, and a `static_assert` there).
struct FRenderSceneLight
{
	/// @brief World-space position (metres).
	FVec3 Position{ 0.0f, 0.0f, 0.0f };

	/// @brief Linear RGB radiance ALREADY including the light's intensity (HDR, not a display colour).
	FVec3 Color{ 1.0f, 1.0f, 1.0f };

	/// @brief Unit vector the light TRAVELS along (the spot axis; ignored for a point light).
	FVec3 Direction{ 0.0f, -1.0f, 0.0f };

	/// @brief Influence radius in metres (`<= 0` means "no radial falloff", i.e. a directional light).
	float Radius = 10.0f;

	/// @brief The radius of the light's EMITTING shape in metres (`0` = a mathematical point light).
	///
	/// This is UE 5.6's `ULightComponent::SourceRadius`
	/// (`Engine/Source/Runtime/Engine/Classes/Components/PointLightComponent.h:38-44`, published to the shader
	/// as `FLightShaderParameters::SourceRadius`): a lamp is a small SPHERE, not a point, so the inverse-square
	/// denominator the shading uses is `d^2 + SourceRadius^2` -- `Engine/Shaders/Private/
	/// DeferredLightingCommon.ush:512` writes the point case as `1 / (DistanceSqr + 1)`, whose `+1` is that
	/// very term in UE's CENTIMETRE units (a 1 cm sentinel that keeps a point light finite, not a fixture
	/// size), and the capsule form is `GetCapsule` / `IntegrateLight` at `:313-322` / `:415-422`.
	///
	/// The value is the AUTHOR's, carried verbatim from the manifest's `sourceRadiusMeters`. The default `0`
	/// is UE's own component default and means exactly "a true point light": the engine adds NOTHING of its
	/// own here (no floor, no default luminaire), because an engine-side radius is a lighting model the level
	/// never asked for.
	float SourceRadius = 0.0f;

	/// @brief `0` = point, `1` = spot (the `EClusteredLightType` values a spot/point map onto).
	std::uint32_t Type = 0;

	/// @brief Cosine of the spot's OUTER cone half-angle (`0.7071` = 45 degrees). Ignored for a point light.
	float CosOuterCone = 0.7071068f;

	/// @brief Cosine of the spot's INNER cone half-angle (`1.0` = a hard-edged cone).
	float CosInnerCone = 1.0f;

	/// @brief `true` when this light is meant to cast a shadow (a hint for a shadowed-light pass).
	bool bCastShadow = false;
};

static_assert(std::is_trivially_copyable_v<FRenderSceneLight>, "FRenderSceneLight must be POD");

/// @brief One DECAL the level wants projected onto whatever geometry is behind it (W2B.4f).
///
/// Pure values and no render-plugin type: the game side owns WHERE the decal is and WHAT it looks like, and
/// the render side (`GPUDriven`) owns how a depth-projected box is composited. The box arrives as two
/// matrices rather than as a position / rotation / size trio because that is exactly what the pass consumes
/// and it keeps the axis convention in ONE place (see `FGPUDrivenDecalDesc`'s note).
struct FRenderDecal
{
	/// @brief The box's world -> local matrix (`Local = WorldToLocal * World`).
	FMat4 WorldToLocal = FMat4::Identity();

	/// @brief The box's local -> world matrix (the OBB the pass rasterises).
	FMat4 LocalToWorld = FMat4::Identity();

	/// @brief The box's half extents in its OWN frame: `z` = the projection half DEPTH, `(x, y)` = the plane.
	///
	/// The decal's U samples the local `Y` axis and its V the local `X` axis (UE 5.6's `.zyx` swizzle; see
	/// `FGPUDrivenDecalDesc`), so the plane is `(x, y)` and `z` is the projection axis.
	FVec3 HalfExtentMeters{ 0.5f, 0.5f, 0.5f };

	/// @brief The decal's RGBA albedo (alpha = opacity); invalid == a flat `BaseColor` decal.
	FRHITextureHandle AlbedoTexture{};

	/// @brief Linear RGBA tint multiplied into the sampled albedo.
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Blending order (`SortOrder` ascending is the DRAW order).
	std::int32_t SortOrder = 0;

	/// @brief `true` when `AlbedoTexture` is a hardware `R8G8B8A8_SRGB` image.
	bool bAlbedoSrgb = true;

	/// @brief The sprite-sheet cell of the decal's atlas (`xy` = offset, `zw` = scale).
	///
	/// `{0, 0, 1, 1}` is "this material samples the whole image", which is what every non-atlas decal keeps.
	/// A negative `z` / `w` is a MIRROR: the importer normalises each box so its OBB winding stays positive
	/// (a `det < 0` decal box would be back-face culled away) and compensates the flipped plane axis here, so
	/// the painted image is exactly the one the artist authored.
	FVec4 UvRect{ 0.0f, 0.0f, 1.0f, 1.0f };

	/// @brief The authored `OpacityLevel` strength multiplier (`1.0` = as authored).
	float OpacityScale = 1.0f;

	/// @brief `true` when this decal is UE `BLEND_Modulate` (multiplicative absorption, not compositing).
	///
	/// `M_DecalMap_Puddles` authors `Color = 0.7` under `BLEND_Modulate`: the meaning is "multiply the
	/// wet floor by 0.7", not "blend a 70 % grey card over it". The render side draws these decals in a
	/// separate group with the `DstColor / Zero` PSO and the `GD_DECAL_MODULATE` fragment variant.
	bool bModulate = false;
};

static_assert(std::is_trivially_copyable_v<FRenderDecal>,
	"decal records must remain trivially copyable");


/// @brief The PHYSICAL scene environment: the sun, the sky, the ground bounce, the fog and the grade.
///
/// The service owns the environment arrays. Frames borrow this value during their read phase.
/// The defaults describe a mid-day sky in engine units.
///
/// @note The post-process fields (`ExposureBias`, `BloomIntensity`, `ToneMapperType`) are the SAME
///       semantics as `PostProcess::FPostProcessParams`; this struct is the game's DESIRE, and the render
///       side translates it. Keeping the desire here (and not a `PostProcess` type) is what lets the CPU
///       half of the engine stay free of the render plugin.
struct FRenderSceneEnvironment
{
	// ── The directional sun ──────────────────────────────────────────────────────────────────────

	/// @brief Unit vector TOWARDS the sun (e.g. `{0.35, 0.86, 0.36}` for a late-morning key light).
	FVec3 SunDirection{ 0.35f, 0.86f, 0.36f };

	/// @brief Linear RGB sun colour.
	FVec3 SunColor{ 1.0f, 0.96f, 0.88f };

	/// @brief Radiance multiplier on `SunColor` (`3.14` = a bright overcast-breaking key).
	float SunIntensity = 3.14f;

	// ── The physical sky / ground bounce ────────────────────────────────────────────────────────

	/// @brief Linear RGB radiance of the sky hemisphere.
	FVec3 SkyColor{ 0.55f, 0.72f, 0.95f };

	/// @brief Radiance multiplier on `SkyColor`.
	float SkyIntensity = 0.55f;

	/// @brief Linear RGB radiance bounced off the ground.
	FVec3 GroundBounceColor{ 0.22f, 0.20f, 0.18f };

	// ── The exponential height fog (world units: METRES) ────────────────────────────────────────

	/// @brief Linear RGB of the fog's ambient inscattering.
	FVec3 FogColor{ 0.50f, 0.54f, 0.56f };

	/// @brief Sea-level density (1/metre). `0` disables the fog entirely.
	float FogDensity = 0.0f;

	/// @brief Density e-folding rate (1/metre).
	float FogHeightFalloff = 0.2f;

	/// @brief No fog inside this camera distance (metres).
	float FogStartDistance = 20.0f;

	/// @brief World height (metres) at which the density equals `FogDensity`.
	float FogBaseHeight = 0.0f;

	// ── The camera / grade (the game's DESIRE; the render side translates it) ───────────────────

	/// @brief Exposure compensation in EV stops (`0` = neutral, `+1` = twice as bright).
	float ExposureBias = 0.0f;

	/// @brief UE's `bloomIntensity`: a MULTIPLIER on the bloom contribution (`0` off, `1` the authored
	///        default, `>1` brighter). The default is UE 5.6's own (`0.675`,
	///        `Engine/Source/Runtime/Engine/Private/Scene.cpp:422`), NOT this chain's composite weight:
	///        the render side applies the ONE unit conversion
	///        (`AtmosphereUeBloomIntensityToChainWeight`), so this field never carries a half-converted
	///        value and no consumer is allowed to re-cap it.
	float BloomIntensity = 0.675f;

	/// @brief Tone curve selector: `0` = AgX, `1` = ACES-fitted, `2` = extended Reinhard.
	std::uint32_t ToneMapperType = 1;

	/// @brief `true` when the renderer should render a PHYSICAL sky backdrop behind the geometry.
	bool bEnableSky = true;

	/// @brief `true` when the exposure should be driven by the 64-bin histogram (eye adaptation).
	bool bAutoExposure = false;

	/// @brief `true` when the volumetric (Froxel) fog should be rendered and composited into the scene.
	bool bVolumetricFog = false;

	// ── The Top-3 visual fix: the AUTHORED exposure WINDOW and the sun's volumetric share ────────────
	//
	// Both are pure passthroughs of numbers a UE level actually authored, and both used to be replaced by
	// an engine-side opinion -- which is why the converted factory rendered as a grey, over-exposed
	// daylight plant instead of the near-black night shift of the reference frame.
	//
	//   * `PostProcessVolume.autoExposureMinBrightness` / `autoExposureMaxBrightness` are UE's exposure
	//     WINDOW expressed as a brightness ratio, i.e. `EV100 = log2(brightness)`. This factory authors
	//     `1.0 / 1.0`, so `EV100 = 0 .. 0`: the frame is LOCKED at a 1x exposure, exactly as the source
	//     project looks. The chain used to hard-code `-4 .. +12`, whose `-4` is a 16x lift -- it dragged
	//     every authored black up to `luma 15..25` and turned a 15-lux night interior into an overcast
	//     afternoon. `Min == Max` is the documented "locked" form and needs no extra flag.
	//   * `DirectionalLightComponent.volumetricScatteringIntensity` is the directional light's own share
	//     of the FROXEL medium. This factory authors `0.0`: the sun contributes NO volumetric
	//     in-scattering, so a 15-lux deep-orange sun must not fill the volume with orange haze. It is a
	//     multiplier on the sun's fog term ONLY -- the sky, the local lights and the direct sun term are
	//     untouched, which is what keeps the parameter physically what UE means by it.
	//
	// The DEFAULTS are the pre-fix behaviour of each mechanism (`-4 .. +12` and `1.0`), so a manifest
	// that never authors them renders byte-identically.
	float AutoExposureMinEv100 = -4.0f;

	/// @brief Upper bound of the engine's automatic exposure, in `EV100` (`exposure = 2^-EV100`).
	float AutoExposureMaxEv100 = 12.0f;

	/// @brief Multiplier on the sun's VOLUMETRIC (Froxel) in-scattering (`1.0` = the pre-fix behaviour).
	float SunVolumetricScatteringIntensity = 1.0f;

	// ── W2B.4d: the AUTHORED colour grade + UE film curve (APPENDED, every default == "no grade") ────
	//
	// A UE `PostProcessVolume` owns the whole image, not just its exposure: the white balance, the vignette,
	// the per-channel saturation / contrast / gamma / gain and the ACES film curve (the toe / shoulder /
	// black-clip segments of `TonemapCommon.ush`'s `FilmToneMap`). The importer parsed exactly two of those
	// fields and dropped the rest, which is why a converted level rendered with a hard black clip and a warm
	// cast whatever its volume authored.
	//
	// These are APPENDED after the sun's volumetric share and BEFORE the local-light vector, and every one
	// of them defaults to the NEUTRAL value, with `bColorGradeAuthored` / `bFilmCurveAuthored` as the
	// switches. A scene that never authors them therefore produces the exact image it always produced -- the
	// render side only leaves its historical look when the manifest really asked it to.
	bool  bColorGradeAuthored     = false;
	FVec3 ColorSaturation{ 1.0f, 1.0f, 1.0f };
	FVec3 ColorContrast{ 1.0f, 1.0f, 1.0f };
	FVec3 ColorGamma{ 1.0f, 1.0f, 1.0f };
	FVec3 ColorGain{ 1.0f, 1.0f, 1.0f };
	float WhiteBalanceKelvin      = 6500.0f;
	float WhiteBalanceTint        = 0.0f;
	float VignetteIntensity       = 0.0f;
	bool  bFilmCurveAuthored      = false;
	float FilmSlope               = 0.88f;
	float FilmToe                 = 0.55f;
	float FilmShoulder            = 0.26f;
	float FilmBlackClip           = 0.0f;
	float FilmWhiteClip           = 0.04f;

	/// @brief The reflection probes the level declared (`reflectionCaptures[]`), for the specular channel.
	///
	/// The render side reads
	/// the NEAREST probe to pick an interior reflection's brightness and radius; the full cubemap bake
	/// consumes the same list without a format change.
	struct FReflectionProbe
	{
		FVec3 Position{ 0.0f, 0.0f, 0.0f };
		float InfluenceRadiusMeters = 0.0f;
		float Brightness            = 1.0f;
		bool  bBox                  = false;
	};
	std::vector<FReflectionProbe> ReflectionProbes;

	/// @brief The level's decals (`decals[]`), already resolved to world-space boxes + surface handles.
	///
	/// The scene read phase borrows these records from the environment without a per-frame copy.
	std::vector<FRenderDecal> Decals;

	// ── The local lights ───────────────────────────────────────────────────────────────────────

	/// @brief This frame's point / spot lights (empty == none, which is the common daylight case).
	std::vector<FRenderSceneLight> Lights;

	// ── R6B: the AUTHORED PHYSICAL ATMOSPHERE ─────────────────
	//
	// `FAtmosphereParams` (`Atmosphere/IAtmosphere.h:674`) is a full physical model of a planet's
	// atmosphere -- Rayleigh + Mie + ozone, each with a coefficient, a scale height and (for Mie) a
	// scattering lobe -- and until these fields existed a scene could drive exactly THREE of its inputs
	// (the sun direction, the sun illuminance and the ground albedo). Every other constant stayed the
	// engine's Earth default, so a project that authored a thin alien atmosphere, a polluted one or a
	// different planet radius rendered with Earth's sky, and no layer of the pipeline could say otherwise.
	//
	// They are APPENDED AFTER `Lights`, so not one previously-declared field moves. The DEFAULTS are
	// `FAtmosphereParams`' own Earth values and `bSkyAtmosphereAuthored` is the switch, so a producer that
	// never writes them publishes the historical environment value-for-value and the render side keeps
	// driving the two inputs it always drove. Units are the engine header's units, verbatim: `km` for
	// lengths and altitudes, `km^-1` for the volume coefficients, an albedo in `0..1`, and a dimensionless
	// Henyey-Greenstein `g`. Nothing here is converted on either side of the boundary.

	/// @brief `true` when the scene really authored a `worldFx.skyAtmosphere` block.
	bool bSkyAtmosphereAuthored = false;

	/// @brief Rayleigh volume scattering per channel (`km^-1`) at sea level.
	FVec3 AtmosphereRayleighScattering{ 5.802e-3f, 13.558e-3f, 33.1e-3f };

	/// @brief Rayleigh density e-folding altitude (`km`).
	float AtmosphereRayleighScaleHeightKm = 8.0f;

	/// @brief Mie (aerosol) volume scattering coefficient (`km^-1`, grey).
	float AtmosphereMieScattering = 3.996e-3f;

	/// @brief Mie volume extinction coefficient (`km^-1`, grey; `>= AtmosphereMieScattering`).
	float AtmosphereMieExtinction = 4.40e-3f;

	/// @brief Henyey-Greenstein anisotropy of the aerosol lobe (`0.8` = a strong forward glow).
	float AtmosphereMieAnisotropyG = 0.8f;

	/// @brief Mie density e-folding altitude (`km`).
	float AtmosphereMieScaleHeightKm = 1.2f;

	/// @brief Ozone absorption per channel (`km^-1`) at the layer's peak.
	FVec3 AtmosphereOzoneAbsorption{ 0.650e-3f, 1.881e-3f, 0.085e-3f };

	/// @brief Diffuse albedo of the ground the multiple-scattering estimate bounces off.
	FVec3 AtmosphereGroundAlbedo{ 0.18f, 0.22f, 0.28f };

	/// @brief `true` when the authored `AtmosphereGroundAlbedo` owns the ground term.
	///
	/// When it is `false` the ground bounce keeps its historical source (`GroundBounceColor`, i.e. the
	/// project's `skyLight.lowerHemisphereColor`), which is what every scene that never authored an albedo
	/// must keep rendering; when it is `true` the authored albedo is the one the multi-scattering LUT
	/// reduces to `Geometry.w`, and the two are never averaged or mixed.
	bool bAtmosphereGroundAlbedoAuthored = false;

	/// @brief Camera altitude above the ground (`km`) the sky LUTs are baked for.
	float AtmosphereCameraAltitudeKm = 0.2f;

	/// @brief Planet radius (`km`).
	float AtmospherePlanetRadiusKm = 6360.0f;

	/// @brief Top-of-atmosphere radius (`km`); must exceed `AtmospherePlanetRadiusKm`.
	float AtmosphereRadiusKm = 6460.0f;
};

/// Rows are aligned across these three columns. Meshes include hidden rows.
struct FRenderProxyChunk
{
	std::span<const FEntity> Entities;
	std::span<const FTransformComponent> Transforms;
	std::span<const FMeshRenderComponent> Meshes;
};

/// All addresses are borrowed for the current FRenderSceneRead only.
struct FRenderSceneView
{
	std::uint64_t FrameNumber{};
	FRenderCamera Camera{};
	const FRenderSceneEnvironment* Environment{}; // Always non-null while active.
	std::span<const FRenderProxyChunk> Chunks;
};

class ISceneMirror
{
public:
	virtual ~ISceneMirror() = default;

	/// Valid only between host admission and the join of every CPU reader.
	/// Outside a read phase this returns nullptr. Never retain the pointer.
	[[nodiscard]] virtual const FRenderSceneView* GetActiveScene() const noexcept = 0;

	/// A write during a read phase takes effect when the phase ends.
	virtual void SetEnvironment(const FRenderSceneEnvironment& Environment) = 0;

	/// Non-frame callers get their own copy, allocated in their own module.
	[[nodiscard]] FRenderSceneEnvironment GetEnvironment() const
	{
		FRenderSceneEnvironment Result;
		CopyEnvironment(Result, [](FRenderSceneEnvironment& Out, const FRenderSceneEnvironment& Source)
		{
			Out = Source;
		});
		return Result;
	}

protected:
	using FCopyEnvironment = void (*)(FRenderSceneEnvironment&, const FRenderSceneEnvironment&);

private:
	friend class FRenderSceneRead;

	virtual void CopyEnvironment(FRenderSceneEnvironment& Out, FCopyEnvironment Copy) const = 0;
	[[nodiscard]] virtual bool BeginRead(std::uint64_t FrameNumber) = 0;
	virtual void EndRead() noexcept = 0;
};

/// The host opens one phase after successful simulation and before scheduling
/// any render work. Keep the registry, its structure and its columns stable,
/// and join all CPU consumers before releasing this guard or unloading services.
class [[nodiscard]] FRenderSceneRead
{
public:
	FRenderSceneRead(ISceneMirror& Service, std::uint64_t FrameNumber)
		: Mirror(Service.BeginRead(FrameNumber) ? &Service : nullptr)
	{
	}

	FRenderSceneRead(const FRenderSceneRead&) = delete;
	FRenderSceneRead& operator=(const FRenderSceneRead&) = delete;

	~FRenderSceneRead()
	{
		if (Mirror) { Mirror->EndRead(); }
	}

	explicit operator bool() const noexcept { return Mirror != nullptr; }

private:
	ISceneMirror* Mirror;
};

[[nodiscard]] inline ISceneMirror* GetSceneMirror() noexcept
{
	return GetService<ISceneMirror>();
}

} // namespace Maho
