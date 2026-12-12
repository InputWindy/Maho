/// @file
/// @brief One-way immutable snapshot channel from the game world (`World.dll`) to the renderer
///        (`Render.dll` / `SceneRenderer.dll`): `FRenderPrimitive` / `FRenderCamera` /
///        `FRenderSceneSnapshot` + the `ISceneMirror` service interface.
/// @note This replaces the legacy mutable `PrimitiveRegistry` + multicast delegates. The producer
///       builds a brand-new snapshot every frame and publishes it by `shared_ptr<const T>`; the
///       consumer only ever reads an immutable value, so no locking or `Delegate` is needed.
/// @warning The snapshot's control block and `std::vector` storage live in the publishing module's
///          heap. Every consumer MUST drop its `shared_ptr` BEFORE that module is unloaded (the
///          `FModuleManager` uninstall cascade does exactly that when consumers depend on it).
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Core/Task/Access.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief One drawable primitive, already fully baked on the game side (POD, memcpy-friendly).
struct FRenderPrimitive
{
	/// @brief World-space model matrix (64 bytes), precomputed by `World` — the renderer never walks ECS.
	FMat4 ObjectMatrix = FMat4::Identity();

	/// @brief Linear RGBA base colour.
	FVec4 BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief Built-in mesh id (`0` = Cube, mapped to a renderer-side built-in mesh).
	std::uint32_t MeshId = 0;

	/// @brief Source `FEntity::Index` for debugging / picking (0 is a legal index).
	std::uint32_t EntityIndex = 0;

	/// @brief Feature-defined flags (e.g. `bVisible` derived masks).
	std::uint32_t Flags = 0;

	/// @brief Optional 2D albedo map (invalid == "use the 1x1 white fallback texture").
	/// @note A value handle, not a pointer: the primitive stays trivially copyable and safe to publish
	///       through the immutable snapshot channel of a DIFFERENT module.
	FRHITextureHandle AlbedoTexture{};

	/// @brief Explicit trailing padding: keeps the pre-3A struct a clean 104 bytes (a multiple of 8).
	std::uint32_t Padding = 0;

	// ── Stage 3 / 3A: the PHYSICAL PBR surface channels (APPENDED, every default is the old surface) ──
	//
	// The renderer receives the WHOLE surface, not just its tint: a UE-imported wall that carries a normal
	// map and an ORM map shades differently on every texel, and a bridge that dropped those two turned it
	// into flat plastic. Everything here is a plain value (an 8-byte handle, a float, a `FVec4`), so the
	// primitive stays `trivially copyable` and the snapshot keeps crossing the DLL boundary as bytes.

	/// @brief Optional tangent-space normal map (invalid == the interpolated geometric normal).
	FRHITextureHandle NormalTexture{};

	/// @brief Optional ORM map (`R` = AO, `G` = roughness, `B` = metalness; the UE packing).
	FRHITextureHandle OrmTexture{};

	/// @brief Scalar roughness (multiplied by the ORM map's `G` channel when one is bound).
	float Roughness = 0.6f;

	/// @brief Scalar metalness (multiplied by the ORM map's `B` channel when one is bound).
	float Metallic = 0.0f;

	/// @brief `rgb` = linear emission, `a` = intensity.
	FVec4 EmissiveColor{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `true` when this primitive is a shadow caster (the cascade passes read it as a hint).
	bool bCastShadow = true;

	/// @brief `true` when this primitive is TWO-SIDED (the fragment stage flips its normal on a back face).
	///
	/// Gap #1 / 1.2 pure passthrough of `FMeshRenderComponent::bTwoSided`; the renderer owns the
	/// interpretation (`false` == the pre-fix single-sided shading, byte for byte).
	bool bTwoSided = false;

	/// @brief `true` when `AlbedoTexture` is a hardware `R8G8B8A8_SRGB` image (Gap #1 / 1.2).
	///
	/// Pure passthrough of `FMeshRenderComponent::bAlbedoSrgb`: the renderer skips its own `pow(2.2)` decode
	/// for a texture the SAMPLER already decoded. `false` (the default) keeps the historical decode exactly,
	/// so a primitive published by a caller that never sets it renders byte-identically.
	bool bAlbedoSrgb = false;

	/// @brief `true` when `EmissiveTexture` is a hardware `R8G8B8A8_SRGB` image (Gap #1 / 1.2).
	bool bEmissiveSrgb = false;

	/// @brief The packed `IMaterialService` instance identity this primitive shades through (Gap #1 / 1.3).
	///
	/// `PackMaterialInstanceId(Index, Generation)` of the `.mmatinst` the importer registered, carried straight
	/// through from `FMeshRenderComponent::PrimaryMaterialInstanceId`. `0` means "no engine material instance"
	/// (every pre-existing spawn site), which is what keeps the GPUDriven-only path byte-identical.
	///
	/// Declared LAST and as a 4-byte word on purpose: the three `bool`s above it occupy exactly three bytes, so
	/// this field lands on the struct's natural 4-byte boundary and fills the tail EXACTLY -- no trailing
	/// padding, which matters because `SceneRendererModule.cpp` `memcmp`s two primitives as its frame-to-frame
	/// change detector and an indeterminate padding byte would make every frame look "changed".
	std::uint32_t PrimaryMaterialInstanceId = 0;

	// LAYOUT NOTE (why the three flags live HERE and not at the end of the struct): `bCastShadow` above is a
	// `bool` and `ShadingModelType` below is a `std::uint32_t`, so this position already held exactly THREE
	// padding bytes. Consuming them keeps `sizeof(FRenderPrimitive)` and every other member's offset
	// unchanged -- which is load-bearing, because `SceneRendererModule.cpp` compares two primitives with
	// `memcmp` as its per-frame change detector and `FRenderPrimitive` is constructed default-initialised
	// (its padding bytes are INDETERMINATE, so a trailing flag would make every frame look "changed").

	// ── Stage 3 / 3A-2: the SHADING MODEL + BLEND MODE surface (APPENDED, defaults == the old surface) ──
	//
	// A converted UE level's 453 materials are five shading models, three blend modes and 453 different
	// dark-side tints. Carrying the WHOLE surface across the bridge (rather than collapsing every
	// non-physical model onto one unlit fallback) is what lets the fragment stage dispatch five genuinely
	// different shading models instead of painting every building with the same formula.
	//
	// The ordinals are plain `std::uint32_t` on purpose: this header must stay free of any `GPUDriven`
	// type, so it publishes the number and `SceneRendererModule.cpp` asserts (once, at the boundary) that
	// the number still means `EGPUDrivenShadingModelType` / `EGPUDrivenBlendModeType`.

	/// @brief `0 = DefaultLit, 1 = StylizedToon, 2 = SubsurfaceFoliage, 3 = WaterOptical, 4 = TranslucentGlass,
	///        5 = Unlit, 6 = CustomLighting` (mirrors `Maho::EShadingModelType`).
	std::uint32_t ShadingModelType = 0u;

	/// @brief `0 = Opaque, 1 = Masked (alpha clip), 2 = Translucent, 3 = Additive, 4 = PremultipliedAlpha`.
	std::uint32_t BlendModeType = 0u;

	/// @brief The alpha-test threshold a `Masked` surface compares the albedo alpha against (UE's 0.333).
	float AlphaCutoff = 0.333f;

	/// @brief Linear RGB the shadowed / unlit side of a STYLISED surface is tinted with.
	FVec3 ShadowTint = FVec3{ 0.32f, 0.36f, 0.46f };

	/// @brief Multiplier on the sun's radiance for the LIT side of a stylised surface.
	float DirectLightScale = 1.0f;

	/// @brief How much of the direct term survives inside a CSM shadow (the stylised lift).
	float ShadowDirectLightScale = 0.35f;

	/// @brief Width of the banded `NdotL` transition (`1` = the shipped stylised ramp).
	float ToonRampHardness = 1.0f;

	/// @brief UV scale applied to every surface sample of the 3A branch (the UE tiling parameters).
	FVec2 UvTiling = FVec2{ 1.0f, 1.0f };

	// ── Stage 3 / 3A-3: the EMISSIVE MAP (APPENDED, invalid == the pre-3A-3 factor-only surface) ──
	//
	// Pure passthrough of `FMeshRenderComponent::EmissiveTexture`: the renderer owns the interpretation
	// (invalid == "emit `EmissiveColor.rgb * EmissiveColor.w` and sample nothing"), exactly like the albedo /
	// normal / ORM handles above. A plain 8-byte value, so `FRenderPrimitive` stays trivially copyable and
	// the snapshot keeps crossing the DLL boundary as bytes.
	FRHITextureHandle EmissiveTexture{};

	// ── Wave B2b-2: "this primitive is a SKINNED instance" (APPENDED, `0/0` == the old surface) ──────
	//
	// A skinned primitive is not a mesh id plus a matrix: the geometry it draws lives in the renderer as a
	// DYNAMIC mesh window that the CPU producer rewrites every frame
	// (`ISkeletalRuntime::EvaluateSkinnedVertices` -> `IGPUDrivenService::UpdateMeshVertices`), so what the
	// world has to publish is the IDENTITY of the runtime instance, not a `MeshId`. The pair is carried
	// verbatim and NOT packed into 16+16, because the runtime's generation is a full 32-bit value and a
	// truncated generation could alias a recycled instance -- which would draw another character's pose.
	//
	// There is deliberately NO "is skinned" flag in `Flags`: a non-zero `SkinnedInstanceIndex` IS the
	// marker, so the renderer has exactly one truth to test (§11.1).

	/// @brief Which skeletal runtime instance this primitive draws (`Index`/`Generation`, both 0 == none).
	std::uint32_t SkinnedInstanceIndex      = 0;

	/// @brief The generation of `SkinnedInstanceIndex` (a recycled slot bumps it, so a stale pair is inert).
	std::uint32_t SkinnedInstanceGeneration = 0;

	/// @brief Explicit trailing padding: the struct's natural size would be 212 (a multiple of 4 only).
	///
	/// §11.1 requires `sizeof(FRenderPrimitive) % 8 == 0`, and an EXPLICIT named member is what makes the
	/// 4 tail bytes a deterministically ZERO value instead of compiler padding. That matters for the one
	/// consumer that `memcmp`s two primitives as its frame-to-frame change detector
	/// (`SceneRendererModule.cpp` -> `PublishInstances`): indeterminate padding there would make every
	/// frame look "changed" and defeat the incremental path.
	std::uint32_t TrailingPadding = 0;

	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the TOON RAMP LUT (APPENDED) ──────────────
	//
	// Pure passthrough of `FMeshRenderComponent`'s four slot fields, exactly like the surface handles
	// above: `AuxSlot{i}` is PHYSICAL data bound at `location = 3 + i`, and what it MEANS is the material's
	// declaration. The renderer owns the interpretation; this header stays free of any `GPUDriven` type.
	//
	// The append order is LOAD-BEARING for the `memcmp` change detector: `TrailingPadding` ends on an 8-byte
	// boundary, so an 8-byte handle goes first, then the four 1-byte fields, then an EXPLICIT 4-byte zero
	// pad. That keeps `sizeof(FRenderPrimitive) % 8 == 0` with NO compiler-inserted padding anywhere -- an
	// indeterminate byte would make every frame look "changed".

	/// @brief Optional STYLISED TOON ramp LUT (invalid == keep the analytic `smoothstep` banding).
	FRHITextureHandle RampTexture{};

	/// @brief `true` when `RampTexture` is a hardware `R8G8B8A8_SRGB` image.
	bool bRampSrgb = false;

	/// @brief The generic slot whose `.rgb` multiplies the albedo, or `0xFF` for none.
	std::uint8_t VertexTintSlot = 0xFFu;

	/// @brief The generic slot that carries this surface's tangent (`0` == `AuxSlot0`), or `0xFF`.
	std::uint8_t TangentSlot = 0u;

	/// @brief The generic slot that carries the baked smooth outline normal, or `0xFF`.
	std::uint8_t OutlineNormalSlot = 0xFFu;

	/// @brief Explicit trailing padding: keeps the size a multiple of 8 with no compiler padding.
	std::uint32_t AuxTrailingPadding = 0;
};

static_assert(std::is_trivially_copyable_v<FRenderPrimitive>, "FRenderPrimitive must be POD");

// Wave B2b-2 layout discipline (§11.1). The two appended fields changed NOTHING that already existed:
// every pre-B2b-2 member keeps its offset, and the struct only grew at the END -- which is load-bearing,
// because `SceneRendererModule.cpp` `memcmp`s two primitives as its per-frame change detector.
static_assert(sizeof(FRenderPrimitive) % 8u == 0u,
	"FRenderPrimitive must stay a multiple of 8 bytes: the snapshot crosses the DLL boundary as bytes and "
	"the renderer's change detector compares whole records");
static_assert(offsetof(FRenderPrimitive, SkinnedInstanceIndex) % 4u == 0u,
	"SkinnedInstanceIndex must stay 4-byte aligned (it is a plain uint32 tail field)");
static_assert(offsetof(FRenderPrimitive, SkinnedInstanceGeneration)
		== offsetof(FRenderPrimitive, SkinnedInstanceIndex) + sizeof(std::uint32_t),
	"the (Index, Generation) pair must stay ADJACENT and in that order: the renderer reads it as one "
	"identify-the-instance key");
static_assert(offsetof(FRenderPrimitive, TrailingPadding)
		== offsetof(FRenderPrimitive, SkinnedInstanceGeneration) + sizeof(std::uint32_t),
	"TrailingPadding must remain the LAST of the pre-E3 fields: the E3 aux block was APPENDED after it");
// ── The APPENDED aux block: no compiler padding anywhere, so `memcmp` stays a valid change detector ──
static_assert(offsetof(FRenderPrimitive, RampTexture) == offsetof(FRenderPrimitive, TrailingPadding) + 4u
		&& offsetof(FRenderPrimitive, RampTexture) % 8u == 0u,
	"RampTexture must directly follow the old tail AND stay 8-byte aligned: the four appended 1-byte "
	"fields after it would otherwise be preceded by indeterminate padding");
static_assert(offsetof(FRenderPrimitive, bRampSrgb) == offsetof(FRenderPrimitive, RampTexture) + 8u
		&& offsetof(FRenderPrimitive, VertexTintSlot) == offsetof(FRenderPrimitive, bRampSrgb) + 1u
		&& offsetof(FRenderPrimitive, TangentSlot) == offsetof(FRenderPrimitive, VertexTintSlot) + 1u
		&& offsetof(FRenderPrimitive, OutlineNormalSlot) == offsetof(FRenderPrimitive, TangentSlot) + 1u,
	"the four appended 1-byte fields must be ADJACENT and in that order");
static_assert(offsetof(FRenderPrimitive, AuxTrailingPadding)
		== offsetof(FRenderPrimitive, OutlineNormalSlot) + 1u
		&& offsetof(FRenderPrimitive, AuxTrailingPadding) % 4u == 0u,
	"AuxTrailingPadding must directly follow the four 1-byte fields: it is the explicit zero that keeps "
	"`sizeof(FRenderPrimitive) % 8 == 0` without a compiler-inserted byte");
static_assert(sizeof(FRenderPrimitive) % 8u == 0u,
	"the appended aux block must keep the struct a multiple of 8 bytes (one whole record is memcmp'd)");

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
	"the decal record crosses the snapshot boundary as bytes: it must stay a POD");


/// @brief The PHYSICAL scene environment: the sun, the sky, the ground bounce, the fog and the grade.
///
/// This is the value the game side owns and the render side consumes, and it is a pure POD so the whole
/// struct crosses the snapshot boundary as bytes. The DEFAULTS are a plausible mid-day Earth scene at the
/// engine's physical units, which is what makes `GetEnvironment()` answer something renderable before a
/// single field has ever been written -- a renderer that reads it therefore never divides by zero or shades
/// from a black sun.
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

	// ── Gap #3 / 2.3: the two post-process AUTHORING switches (APPENDED at the end of the POD) ─────
	//
	// They are appended AFTER `bEnableSky` and BEFORE the `Lights` vector, i.e. they never move a
	// previously-declared field, and `false` is the documented "the scene never asked" state -- which is
	// exactly the pre-Gap-#3 behaviour of both mechanisms (`PostProcess` came up in manual exposure and
	// the `Atmosphere` fog pass was never recorded), so an already-compiled producer keeps the image it
	// always produced.
	//
	// Why they belong on the environment at all: the manifest that authors a UE level says BOTH
	// ("this level is exposed by the eye, not by a fixed EV" and "this level has volumetric fog"), and
	// until these two fields existed the importer parsed them and threw them away. The renderer is the
	// only layer that owns the `PostProcess` chain and the `Atmosphere` fog pass, so the desire has to
	// travel to it as DATA.
	//
	// PADDING NOTE: `bEnableSky` is a `bool` and this struct's last member before these flags was a
	// `bool` too, so the pair is placed here as two `bool`s and the compiler is free to pack them into
	// the bytes that used to be tail padding. Nothing in this engine `memcmp`s the environment (it is
	// copied BY VALUE through `GetEnvironment` / `SetEnvironment`), so a padding change is harmless --
	// unlike `FRenderPrimitive`, whose comment above explains why IT cannot take a trailing flag.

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
	/// Pure values, so the environment stays a POD-with-a-vector exactly like `Lights`. The render side reads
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
	/// It lives on the ENVIRONMENT and not on the per-frame snapshot on purpose: a level's decals are static
	/// author data published once with the rest of the environment, so a per-frame snapshot would copy 1704
	/// records (300 KB) every frame for nothing. The render side consumes it through
	/// `IGPUDrivenService::SetDecals` with its own change detector.
	std::vector<FRenderDecal> Decals;

	// ── The local lights ───────────────────────────────────────────────────────────────────────

	/// @brief This frame's point / spot lights (empty == none, which is the common daylight case).
	std::vector<FRenderSceneLight> Lights;

	// ── R6B: the AUTHORED PHYSICAL ATMOSPHERE (APPENDED at the very end of the POD) ─────────────────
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

/// @brief Immutable per-frame scene snapshot.
struct FRenderSceneSnapshot
{
	/// @brief Absolute monotonic frame number this snapshot was produced for.
	std::uint64_t FrameNumber = 0;

	/// @brief The frame's primary camera.
	FRenderCamera Camera{};

	/// @brief Every visible primitive, in dense component-pool order.
	std::vector<FRenderPrimitive> Primitives;
};

/// @brief Declares the snapshot channel as an immutable handoff (skips Writer -> Reader edges).
template <>
struct TAccessOrdering<FRenderSceneSnapshot, void>
{
	static constexpr EAccessOrdering Value = EAccessOrdering::Snapshot;
};

/// @brief The Game -> Render snapshot channel (implemented by `World.dll`, read by any renderer).
class ISceneMirror
{
public:
	virtual ~ISceneMirror() = default;

	/// @brief Atomically publishes an immutable snapshot; ownership transfers as `shared_ptr<const>`.
	/// @note The snapshot must never be mutated after publication. Multiple frames may be in flight,
	///       so publication is serialized on the channel itself (WAW) and readers simply take the
	///       newest published value.
	virtual void PublishSnapshot(std::shared_ptr<const FRenderSceneSnapshot> Snapshot) = 0;

	/// @brief Thread-safe read of the newest published snapshot (`nullptr` when nothing was published).
	[[nodiscard]] virtual std::shared_ptr<const FRenderSceneSnapshot> AcquireLatestSnapshot() const noexcept = 0;

	// ── Stage 3 / 3A: the PHYSICAL scene environment (APPENDED to the interface) ─────────────────
	//
	// Appended at the very END on purpose: inserting a virtual anywhere above would shift the vtable slot of
	// every method declared after it, and an already-built consumer would dispatch into the wrong body.
	//
	// The environment is NOT part of the immutable snapshot: it changes on the game's own schedule (a sun
	// driven by a time-of-day system, a fog volume opened by a trigger) and it is a whole value, so a
	// mutex-guarded copy is both simpler and cheaper than rebuilding a snapshot for it. A reader gets a
	// coherent VALUE (never a torn struct), which is the property that matters.

	/// @brief Publishes the scene environment (a value COPY, so the caller keeps ownership of its vector).
	///
	/// Thread safe: a render thread may call `GetEnvironment()` while the game thread publishes.
	virtual void SetEnvironment(const FRenderSceneEnvironment& Environment) = 0;

	/// @brief Reads the current environment by value (`GetEnvironment()` on a fresh channel is the default
	///        mid-day scene, never an empty / zeroed struct).
	[[nodiscard]] virtual FRenderSceneEnvironment GetEnvironment() const = 0;
};

/// @brief Anonymous cross-DLL lookup of the scene mirror channel (`nullptr` when `World` is absent).
[[nodiscard]] inline ISceneMirror* GetSceneMirror() noexcept
{
	return GetService<ISceneMirror>();
}

} // namespace Maho
