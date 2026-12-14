/// @file
/// @brief The standard (game-side) ECS components, deliberately OUTSIDE `ECS.dll`.
///
/// `ECS.dll` is a 100% generic Unity-DOTS-style archetype ECS: it knows no business component at
/// all, only trivially copyable POD types identified process-wide by `Maho::TypeToken<T>()`. Every
/// concrete component therefore lives here, in a pure header-only plugin, so that:
///   - `ECS.dll` can be linked against nothing but `Log.Interfaces`;
///   - a game / sample can register its own components without touching `ECS.dll`;
///   - `SceneMirror.dll` (the Game -> Render bridge) can include these component headers while still
///     importing no plugin DLL (it links only the header-only interface targets).
///
/// The vocabulary is FROZEN at six types, one owner each:
///   - `FTransformComponent`  authored LOCAL placement (position / Euler radians / scale);
///   - `FVelocityComponent`   authored linear / angular velocity;
///   - `FNameComponent`       the human-readable identity a project assigns to an entity;
///   - `FMeshRenderComponent` what a drawable instance is made of (mesh + PBR surface + slots);
///   - `FCameraComponent`     the optical parameters of a camera entity;
///   - `FLightComponent`      the authored data of a light entity.
///
/// @note Zero-byte tag components are first-class: any empty trivially copyable struct (e.g.
///       `struct FDisabledTag {};`) is a valid component and occupies no column bytes at all.
#pragma once

#include <Asset/IAsset.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>
#include <type_traits>

namespace Maho
{

/// @brief Renderer-side built-in mesh ids (zero asset dependencies for the samples).
/// @note The order is FROZEN: `Render`'s built-in mesh table (`BuiltinMeshes.cpp`) uploads
///       `0 = Cube`, `1 = Plane`, `2 = Sphere` in exactly this order.
enum class EBuiltinMesh : std::uint32_t
{
	Cube   = 0,
	Plane  = 1,
	Sphere = 2,
};

/// @brief Local transform (position / Euler rotation in radians / scale).
struct FTransformComponent
{
	FVec3 Position      = { 0.0f, 0.0f, 0.0f };
	FVec3 RotationEuler = { 0.0f, 0.0f, 0.0f }; // radians, XYZ
	FVec3 Scale         = { 1.0f, 1.0f, 1.0f };
};

/// @brief Linear / angular velocity in world units per second and radians per second.
struct FVelocityComponent
{
	FVec3 LinearVelocity  = { 0.0f, 0.0f, 0.0f };
	FVec3 AngularVelocity = { 0.0f, 0.0f, 0.0f };
};

/// @brief The human-readable identity of an entity ("PlayerSpawn_02", "Door_MainHall_A").
///
/// A NAME is not an identity: `FEntityGuid` (`WorldPartition/WorldPartitionTypes.h`) is the stable
/// 128-bit identity and `FEntity` is the runtime handle. This component is the editor / script facing
/// label, which is why it is authored data that no system in this plugin ever fabricates -- a system
/// that spawns an entity either gives it a name it was told or leaves the component off.
///
/// `Chars` is a fixed `char[64]` instead of a `std::string` because a component must stay a chunk
/// column (a `std::string` would make the whole archetype non-trivially-copyable and break `memcpy`
/// column moves). It is always NUL-terminated: `SetComponentName` refuses an over-long name instead of
/// truncating it, so a reader never sees a silently cut label.
struct FNameComponent
{
	/// @brief Longest name a component can carry, excluding the terminator.
	static constexpr std::size_t KMaxNameLength = 63;

	/// @brief The name, NUL-terminated (`""` == unnamed, which is the same as having no component).
	char Chars[KMaxNameLength + 1] = {};
};

/// @brief Stores `Text` into `Name`; refuses (and leaves `Name` untouched) when it does not fit.
/// @return `true` when the whole name was stored and is now NUL-terminated.
/// @note The refusal is the point: a truncated identity label is a debugging hazard ("two entities
///       called `Door_MainHall_`"), so the caller is told to shorten it instead.
[[nodiscard]] inline bool SetComponentName(FNameComponent& Name, std::string_view Text) noexcept
{
	if (Text.size() > FNameComponent::KMaxNameLength)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Text.size(); ++Index)
	{
		Name.Chars[Index] = Text[Index];
	}
	for (std::size_t Index = Text.size(); Index <= FNameComponent::KMaxNameLength; ++Index)
	{
		Name.Chars[Index] = '\0';
	}
	return true;
}

/// @brief Reads the name back (`""` when the component is unnamed).
[[nodiscard]] inline std::string_view GetComponentName(const FNameComponent& Name) noexcept
{
	std::size_t Length = 0;
	while (Length <= FNameComponent::KMaxNameLength && Name.Chars[Length] != '\0')
	{
		++Length;
	}
	return std::string_view(Name.Chars, Length);
}

/// @brief Drawable mesh instance settings (the model matrix comes from `FTransformComponent`).
struct FMeshRenderComponent
{
	std::uint32_t MeshId    = static_cast<std::uint32_t>(EBuiltinMesh::Cube);
	FVec4         BaseColor = FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
	bool          bVisible  = true;

	/// @brief Optional 2D albedo map, sampled and multiplied into `BaseColor`.
	///
	/// An INVALID handle (the default) means "no texture": the renderer substitutes its 1x1 pure white
	/// texture, so `Base * 1 == Base` and every pre-Step-3.1 scene renders exactly as before. The handle
	/// is a plain 8-byte value, which is why this struct stays `trivially copyable` (a legal chunk column).
	/// @note This is a RUNTIME handle: it is never serialized (the reflect descriptor marks it
	///       `bTransient`). `AlbedoAssetGuid` is the PERSISTENT identity behind it, so a `.mscene`
	///       round trip re-resolves the GPU texture from the asset hub instead of storing a device value.
	FRHITextureHandle AlbedoTexture{};

	/// @brief The static-mesh asset this instance draws, by STABLE identity (`{}` == a built-in mesh).
	///
	/// `MeshId` is a GPU-pool index and therefore meaningless after a reload; the guid is what a saved
	/// scene carries. A loader resolves the guid through `IAssetService` + `IRenderKitService` and writes
	/// the resulting `MeshId` back, which is exactly the same path `SpawnPrefab` takes.
	/// @note 16 plain bytes, so the component stays `trivially copyable` (and a legal chunk column).
	FAssetGuid MeshAssetGuid{};

	/// @brief The texture asset behind `AlbedoTexture`, by STABLE identity (`{}` == no albedo map).
	FAssetGuid AlbedoAssetGuid{};

	// ── Stage 4: multi-SubMesh / multi-MaterialSlot binding (`Plugins/Rendering/Material` L2 identities) ──────
	//
	// A DCC import produces an `SM_*.masset` per sub-mesh, so one drawable object routinely carries
	// several sub-meshes, each with its OWN material. A single `AlbedoTexture` cannot express that, and
	// a single `MaterialGuid` would collapse the whole object onto one surface -- which is exactly the
	// "one class of object shares one hard-coded shader" limitation the material system exists to end.
	// The four fields below are APPENDED, so every existing field keeps its offset and every existing
	// `.mscene` keeps loading (the reflection codec matches fields by NAME and leaves an absent one at
	// its default value).

	/// @brief How many material slots one `FMeshRenderComponent` can bind (a frozen ABI constant).
	static constexpr std::uint32_t KMaxMaterialSlots = 4;

	/// @brief The PERSISTENT identity of the material instance bound to each slot (`{}` == unbound).
	///
	/// Slot `i` is fed to the renderer for sub-mesh `i`; a `.mmatinst` (or `.mmat`) guid is re-resolved
	/// through `IAssetService` on load, exactly like `MeshAssetGuid`. A fixed `std::array` (not a
	/// `std::vector`) is what keeps this component `trivially copyable` -- it stays a legal ECS chunk
	/// column with no constructor, no destructor and no allocation.
	/// @note The reflection table publishes it as a fixed-capacity `Array` of `Guid` elements, so the
	///       `Archive` codecs round-trip it without a `std::vector` member.
	std::array<FAssetGuid, KMaxMaterialSlots> MaterialSlotGuids{};

	/// @brief How many leading slots are actually bound (`0..KMaxMaterialSlots`).
	std::uint32_t MaterialSlotCount = 0;

	/// @brief The RUN-TIME packed identity of the primary bound instance: `(Generation << 16) | Index`.
	///
	/// `FMaterialInstanceHandle` is an 8-byte `{index, generation}` pair; packing it into one `uint32`
	/// keeps the component POD and makes "which instance owns this object" a single column read for the
	/// render bridge. `0` means "no instance bound" (a generation of `0` is the invalid sentinel, so a
	/// real handle never packs to `0`). This is a RUNTIME value and is marked transient in reflection.
	std::uint32_t PrimaryMaterialInstanceId = 0;

	// ── Stage 3 / 3A: the PHYSICAL PBR surface channels (APPENDED) ─────────────────────────────────
	//
	// A single `AlbedoTexture` cannot describe a UE-imported material: a real level's walls carry a normal
	// map, an ORM (occlusion / roughness / metalness) map and a scalar roughness / metalness pair, and a
	// renderer that receives only albedo has to invent every one of them -- which is exactly the "plastic
	// white film" look the 3A pipeline exists to end.
	//
	// Every field below is APPENDED, has a SAFE default (an invalid handle == "use the geometric normal" /
	// "use the scalar values") and is a plain value, so:
	//   - the component stays `trivially copyable` and therefore a legal ECS chunk column;
	//   - an existing `.mscene` keeps loading: the reflection codec matches fields by NAME and leaves an
	//     absent one at its default;
	//   - a host that never fills them renders EXACTLY what it rendered before (the defaults reproduce the
	//     pre-3A surface: white albedo, no normal map, roughness 0.6, dielectric, no emission).

	/// @brief Optional tangent-space normal map (invalid == shade from the interpolated geometric normal).
	/// @note RUNTIME handle: never serialized (marked `bTransient`), exactly like `AlbedoTexture`. The
	///       persistent identity behind it is `NormalAssetGuid`.
	FRHITextureHandle NormalTexture{};

	/// @brief Optional ORM map (`R` = ambient occlusion, `G` = roughness, `B` = metalness; the UE packing).
	FRHITextureHandle OrmTexture{};

	/// @brief Scalar roughness (`0` = mirror, `1` = fully diffuse). Multiplied by the ORM map's `G` channel.
	float Roughness = 0.6f;

	/// @brief Scalar metalness (`0` = dielectric, `1` = metal). Multiplied by the ORM map's `B` channel.
	float Metallic = 0.0f;

	/// @brief `rgb` = linear emission, `a` = intensity (added to the lit colour, so it survives tone mapping).
	FVec4 EmissiveColor{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief `true` when this instance is a shadow caster (a hint for the cascade passes).
	///
	/// Default `true` is the safe value: a caster that is not marked still shadows correctly, while a caster
	/// wrongly marked `false` would silently lose its shadow -- so the default must be the inclusive one.
	bool bCastShadow = true;

	/// @brief `true` when the surface is TWO-SIDED: the fragment stage flips its normal on a back face.
	///
	/// Gap #1 / 1.2 end-to-end passthrough of the manifest's `twoSided`. Without the flip a thin surface
	/// (a leaf card, a curtain, a chain-link fence) drawn from behind interpolates the FRONT normal, so
	/// `N.L` is negative, every lit term clamps to zero and the fragment renders as an unlit silhouette.
	bool bTwoSided = false;

	/// @brief `true` when `AlbedoTexture` is a hardware `R8G8B8A8_SRGB` image (Gap #1 / 1.2).
	///
	/// The importer uploads an Albedo / Emissive map as a HARDWARE `R8G8B8A8_SRGB` image whenever the bundle
	/// says the map is sRGB. Vulkan's sRGB format decodes in the SAMPLER, so the fragment stage must NOT
	/// decode it a second time -- `pow(rgb, 2.2)` on top of the hardware's decode is the classic DOUBLE GAMMA
	/// (washed-out mid-tones, crushed toe) that makes an imported level look nothing like its UE reference.
	/// The renderer cannot infer this from a texture handle, so the flag travels WITH the surface exactly like
	/// the handles do. `false` is the default and it keeps the historical decode byte for byte.
	bool bAlbedoSrgb = false;

	/// @brief `true` when `EmissiveTexture` is a hardware `R8G8B8A8_SRGB` image (Gap #1 / 1.2).
	bool bEmissiveSrgb = false;

	// LAYOUT NOTE (why the three flags live HERE): `bCastShadow` above is a `bool` and `ShadingModelType`
	// below is a `std::uint32_t`, so this position already held exactly THREE padding bytes. Consuming them
	// keeps `sizeof(FMeshRenderComponent)` and every other member's offset unchanged, so the ECS chunk layout,
	// the `trivially copyable` property and the reflection codec's field offsets are all untouched.

	// ── Stage 3 / 3A-2: the SHADING MODEL + BLEND MODE surface (APPENDED) ─────────────────────────
	//
	// Every field below is APPENDED with a default that reproduces the pre-3A-2 surface EXACTLY, so an
	// existing `.mscene` keeps loading (the codec matches fields by NAME and leaves an absent one at its
	// default) and an existing spawn site renders identically.
	//
	// The ordinals are plain `std::uint32_t`, not a render-plugin enum: this component lives in a
	// header-only plugin that the ECS / mirror / renderer all include, so it must not depend on a render
	// plugin's header. The ONE boundary that turns them into that enum (`SceneRendererModule.cpp`)
	// carries a `static_assert` proving the numbers still agree.

	/// @brief The shading model the 3A HDR pipeline dispatches on.
	///
	/// Gap #1 / 1.1 aligned this ordinal with `Maho::EShadingModelType` (the `Plugins/Rendering/Material`
	/// authority):
	/// `0 = DefaultLit` (physical GGX) / `1 = StylizedToon` (banded ramp + `ShadowTint`) /
	/// `2 = SubsurfaceFoliage` (wrap diffuse + back-lit transmission) / `3 = WaterOptical` (Fresnel over an
	/// absorbing body) / `4 = TranslucentGlass` (Fresnel refraction + a specular lobe) / `5 = Unlit` (emissive) /
	/// `6 = CustomLighting` (the shipped stage falls back to the physical arm).
	std::uint32_t ShadingModelType = 0u;

	/// @brief How the albedo alpha is treated: `0 = Opaque`, `1 = Masked` (alpha clip),
	///        `2 = Translucent`, `3 = Additive`, `4 = PremultipliedAlpha`.
	std::uint32_t BlendModeType = 0u;

	/// @brief The alpha-test threshold a `Masked` surface compares the albedo alpha against.
	float AlphaCutoff = 0.333f;

	/// @brief Linear RGB the shadowed / unlit side of a STYLISED surface is tinted with.
	///
	/// This is the per-material styling knob a UE `ShadowColor` vector parameter maps onto: a cool indigo
	/// roof, a warm brown stone, a desaturated green thicket. A physical (`DefaultLit`) surface ignores it.
	FVec3 ShadowTint = FVec3{ 0.32f, 0.36f, 0.46f };

	/// @brief Multiplier on the sun's radiance for the LIT side of a stylised surface.
	float DirectLightScale = 1.0f;

	/// @brief How much of the direct term survives inside a CSM shadow (the stylised lift).
	float ShadowDirectLightScale = 0.35f;

	/// @brief Width of the banded `NdotL` transition (`1` = the shipped stylised ramp).
	float ToonRampHardness = 1.0f;

	/// @brief UV scale applied to every surface sample of the 3A branch (a UE `Basecolor_Tilling` pair).
	FVec2 UvTiling = FVec2{ 1.0f, 1.0f };

	// ── Stage 3 / 3A-3: the EMISSIVE MAP (APPENDED, invalid == "emit `EmissiveColor` only") ────────
	//
	// A converted UE level's lamps, signs and screens carry their brightness in an emissive TEXTURE, and
	// most emissive materials author `emissiveFactor == [0,0,0]` -- every bit of their light is in the map.
	// Without this channel the importer could only publish the (zero) factor, which is why such instances
	// rendered black.
	//
	// The default is INVALID, so every existing spawn site and every `.mscene` keeps the pre-3A-3 surface:
	// `EmissiveColor.rgb * EmissiveColor.w` and no texture fetch. A plain 8-byte handle, so the component
	// stays `trivially copyable` and a legal chunk column.
	/// @note RUNTIME handle: never serialized (marked `bTransient`), exactly like `AlbedoTexture` /
	///       `NormalTexture` / `OrmTexture`.
	FRHITextureHandle EmissiveTexture{};

	// ── The PERSISTENT identities behind the three physical maps (APPENDED) ───────────────────────
	//
	// `AlbedoAssetGuid` above proved the pattern: a runtime `FRHITextureHandle` is meaningless after a
	// reload or in another process, so the ASSET identity is what a scene / a tool persists and what a
	// loader re-resolves into a live handle. The normal and ORM maps had a handle but no identity,
	// which meant nothing could ever bind them from outside the importer -- the previewer could only
	// show a flat albedo ball, and a spawned prefab silently dropped both maps the DCC had authored.
	//
	// Appending 16-byte guids keeps the component trivially copyable (still one legal chunk column) and
	// leaves every existing field at its old offset, so an existing `.mscene` keeps loading with the
	// maps unset (`{}` == "shade from the geometric normal / the scalar factors").
	FAssetGuid NormalAssetGuid{};

	FAssetGuid OrmAssetGuid{};

	FAssetGuid EmissiveAssetGuid{};

	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the TOON RAMP LUT (APPENDED) ─────────────────
	//
	// A generic auxiliary vertex slot (`AuxSlot0..3`, one `Float4` stream bound at `location = 3..6`) is
	// PHYSICAL data: what it MEANS is this material's declaration. Before the layer existed the fragment
	// stage multiplied `COLOR_0` into the albedo unconditionally, so a DCC pipeline that baked
	// `[Curvature, AO, UpMask, Ground]` into `COLOR_0` dyed every surface with its own curvature.
	//
	// Every field is APPENDED with the pre-slot default, so an existing `.mscene` loads unchanged (the
	// reflection codec matches by NAME and leaves an absent field at its default) and a spawn site that
	// never touches them renders exactly what it rendered before.

	/// @brief The generic slot whose `.rgb` multiplies the albedo, or `0xFF` for NONE (the default).
	///
	/// `0xFF` is the native default and the important half of the field: a material that wants a vertex
	/// tint says so, and one that does not says nothing and gets its authored albedo untouched. The render
	/// side turns it into its own derived flag, which is the ONE bit the fragment stage tests.
	std::uint8_t VertexTintSlot = 0xFFu;

	/// @brief The generic slot that carries this surface's TANGENT (`0` == `AuxSlot0`), or `0xFF` to build
	///        the tangent frame from screen-space derivatives of the world position and `UV0`.
	std::uint8_t TangentSlot = 0u;

	/// @brief The generic slot that carries the baked SMOOTH OUTLINE normal, or `0xFF` for none.
	std::uint8_t OutlineNormalSlot = 0xFFu;

	/// @brief `true` when `RampTexture` is a hardware `R8G8B8A8_SRGB` image.
	bool bRampSrgb = false;

	/// @brief Optional STYLISED TOON ramp LUT (invalid == keep the analytic `smoothstep` banding).
	/// @note RUNTIME handle: never serialized (marked `bTransient`), exactly like `AlbedoTexture`.
	FRHITextureHandle RampTexture{};
};

/// @brief Packs one `FMaterialInstanceHandle` into `FMeshRenderComponent::PrimaryMaterialInstanceId`.
/// @note Both fields are 16-bit-index / 16-bit-generation in practice, which is the same packing the
///       `Material` plugin's push-constant `InstanceId` uses; a value that would truncate is rejected
///       by the caller instead of silently aliasing another instance.
[[nodiscard]] constexpr std::uint32_t PackMaterialInstanceId(std::uint32_t Index,
	std::uint32_t Generation) noexcept
{
	return ((Generation & 0xFFFFu) << 16u) | (Index & 0xFFFFu);
}

/// @brief Camera parameters owned by the game side.
/// @note No `Aspect` field: aspect ratio is derived by the renderer from the target extent, so the same
///       camera works in a full window, a split viewport or an editor panel of any shape.
struct FCameraComponent
{
	FVec3 Target      = { 0.0f, 0.0f, 0.0f };
	FVec3 Up          = { 0.0f, 1.0f, 0.0f };
	float FovYRadians = 60.0f * KDegToRad;
	float NearZ       = 0.1f;
	float FarZ        = 500.0f;
	bool  bPrimary    = true;
};

/// @brief The authored data of ONE light entity (the ECS-side form of a level's lamp).
///
/// @note THE PUBLISHED VALUE IS NOT THIS STRUCT. The renderer reads `FRenderSceneEnvironment::Lights`
///       (through `ISceneMirror`), which is the ONE authority for what a frame is lit by; this component
///       is the authoring / project-side form, and the project system that owns lighting translates it
///       into that list on the frame it wants a light visible. Keeping the two apart is what stops the
///       environment from having two writers.
///
/// `Type` is a plain `std::uint32_t` with the frozen ordinal of the world document's light
/// classification: `0 = Directional`, `1 = Point`, `2 = Spot`, `3 = Rect`, `4 = Sky`. It is not an enum
/// here for the same reason `ShadingModelType` is not: this header is included by layers that must not
/// depend on the world-document layer.
struct FLightComponent
{
	/// @brief `0 = Directional`, `1 = Point`, `2 = Spot`, `3 = Rect`, `4 = Sky`.
	std::uint32_t Type = 1u;

	/// @brief Linear RGB radiance of the emitter (NOT a display colour; tone mapping owns that).
	FVec3 Color = FVec3{ 1.0f, 1.0f, 1.0f };

	/// @brief Radiance multiplier on `Color` (`0` disables the light without destroying the entity).
	float Intensity = 1.0f;

	/// @brief Influence radius in metres (`<= 0` == no radial falloff, i.e. a directional light).
	float AttenuationRadiusMeters = 10.0f;

	/// @brief The EMITTING shape's radius in metres (`0` == a mathematical point light).
	///
	/// This is UE 5.6's `ULightComponent::SourceRadius`: a lamp is a small SPHERE, not a point, so the
	/// inverse-square denominator becomes `d^2 + SourceRadius^2`. The engine adds nothing of its own here
	/// -- an engine-side default radius would be a lighting model the level never asked for.
	float SourceRadiusMeters = 0.0f;

	/// @brief Spot / rect INNER cone half-angle in degrees (ignored by the other types).
	float InnerConeAngleDegrees = 0.0f;

	/// @brief Spot / rect OUTER cone half-angle in degrees (ignored by the other types).
	float OuterConeAngleDegrees = 45.0f;

	/// @brief `true` when this light is meant to cast a shadow (a hint for a shadowed-light pass).
	bool bCastShadow = true;
};

static_assert(std::is_trivially_copyable_v<FTransformComponent>
		&& std::is_trivially_copyable_v<FVelocityComponent>
		&& std::is_trivially_copyable_v<FNameComponent>
		&& std::is_trivially_copyable_v<FMeshRenderComponent>
		&& std::is_trivially_copyable_v<FCameraComponent>
		&& std::is_trivially_copyable_v<FLightComponent>,
	"Standard ECS components must stay trivially copyable (chunk memcpy / SoA columns)");

static_assert(std::is_standard_layout_v<FNameComponent> && std::is_standard_layout_v<FLightComponent>,
	"The standard components are offset-stable chunk columns: they must stay standard layout");

/// @brief The multi-material slot array is the one aggregate member: it must stay POD too, or the
///        whole component would lose its chunk-column property (and the `.mscene` Guid-array codec path).
static_assert(std::is_trivially_copyable_v<decltype(FMeshRenderComponent::MaterialSlotGuids)>
		&& std::is_trivially_copyable_v<FAssetGuid>,
	"FMeshRenderComponent::MaterialSlotGuids must stay a fixed POD array of 16-byte guids");

/// @brief The name is a fixed `char[64]`: a `std::string` here would make the component non-POD.
static_assert(sizeof(FNameComponent) == FNameComponent::KMaxNameLength + 1u,
	"FNameComponent is exactly its NUL-terminated buffer: no padding, no hidden member");

} // namespace Maho
