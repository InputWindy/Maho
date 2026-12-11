/// @file
/// @brief The standard (game-side) ECS components, deliberately OUTSIDE `World.dll`.
///
/// `World.dll` is a 100% generic Unity-DOTS-style archetype ECS: it knows no business component at
/// all, only trivially copyable POD types identified process-wide by `Maho::TypeToken<T>()`. Every
/// concrete component therefore lives here, in a pure header-only plugin, so that:
///   - `World.dll` can be linked against nothing but `Log.Interfaces`;
///   - a game / sample can register its own components without touching `World.dll`;
///   - `SceneMirror.dll` (the Game -> Render bridge) can include these component headers while still
///     importing no plugin DLL (it links only the header-only interface targets).
///
/// @note Zero-byte tag components are first-class: any empty trivially copyable struct (e.g.
///       `struct FDisabledTag {};`) is a valid component and occupies no column bytes at all.
#pragma once

#include <Asset/IAsset.h>
#include <Math/IMath.h>
#include <Physics/IPhysics.h>
#include <RHI/IRHI.h>

#include <array>
#include <cstddef>
#include <cstdint>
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
	// A DCC import produces an `SM_*.masset` per `aiMesh`, so one drawable object routinely carries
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
	/// @note RUNTIME handle: never serialized (marked `bTransient`), exactly like `AlbedoTexture`. A future
	///       `NormalAssetGuid` would be the persistent identity behind it.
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
	// The ordinals are plain `std::uint32_t`, not the `GPUDriven` enum: this component lives in a
	// header-only plugin that `World.dll` / `SceneMirror.dll` also include, and it must not depend on a
	// render plugin's header. The ONE boundary that turns them into the enum (`SceneRendererModule.cpp`)
	// carries a `static_assert` proving the numbers still agree.

	/// @brief The shading model the 3A HDR pipeline dispatches on.
	///
	/// Gap #1 / 1.1 aligned this ordinal with `Maho::EShadingModelType` (the `Plugins/Rendering/Material` authority) and
	/// therefore with `EGPUDrivenShadingModelType`:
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
	// A converted UE level's lamps, signs and screens carry their brightness in an emissive TEXTURE, and 42
	// of this project's 62 emissive materials author `emissiveFactor == [0,0,0]` -- every bit of their light
	// is in the map. Without this channel the importer could only publish the (zero) factor, which is why
	// 1828 of the level's 8717 instances rendered black.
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
	/// `0xFF` is the MahoStudio default and the important half of the field: a material that wants a vertex
	/// tint says so, and one that does not says nothing and gets its authored albedo untouched. Pushed onto
	/// `FGPUDrivenMaterialDesc::VertexTintSlot`, whose derived GPU bit (`Flags` bit 6) is what the fragment
	/// stage tests.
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

static_assert(std::is_trivially_copyable_v<FTransformComponent>
		&& std::is_trivially_copyable_v<FVelocityComponent>
		&& std::is_trivially_copyable_v<FMeshRenderComponent>
		&& std::is_trivially_copyable_v<FCameraComponent>,
	"Standard ECS components must stay trivially copyable (chunk memcpy / SoA columns)");

/// @brief The multi-material slot array is the one aggregate member: it must stay POD too, or the
///        whole component would lose its chunk-column property (and the `.mscene` Guid-array codec path).
static_assert(std::is_trivially_copyable_v<decltype(FMeshRenderComponent::MaterialSlotGuids)>
		&& std::is_trivially_copyable_v<FAssetGuid>,
	"FMeshRenderComponent::MaterialSlotGuids must stay a fixed POD array of 16-byte guids");

// ════════════════════════════════════════════════════════════════════════════════════════════════
// P0 character pipeline / Wave B2a: the SKELETAL instance components (APPENDED)
// ════════════════════════════════════════════════════════════════════════════════════════════════
//
// Three components, one owner each:
//   - `FSkeletalMeshComponent`    the AUTHORING data of one bone-driven instance (which skeleton, which
//                                 mesh, which clip, how to play it); plus the two fields the runtime
//                                 writes back so a renderer can tell "does this frame already have a
//                                 new pose" without asking the runtime again.
//   - `FAttachmentComponent`      "hang this entity off that entity, or off a named bone socket of it".
//                                 NO such component == a world root.
//   - `FWorldTransformComponent`  the resolved world matrix of THIS frame. Written by the bridge that
//                                 resolves the hierarchy (`ISkeletalWorldBridge::Tick`), read by
//                                 SceneMirror / any render submission. A separate component (instead of
//                                 rewriting `FTransformComponent`) because a LOCAL transform and a
//                                 WORLD transform are two different values: overwriting the authoring
//                                 one would feed the next frame's hierarchy the previous frame's output
//                                 and turn any parent chain into a one-frame lag per level.
//
// All three are plain POD values (the ECS chunk-column requirement): fixed-size arrays, no owning
// pointer, no allocator, no virtual, no ctor/dtor. The `static_assert`s below sit next to each type
// precisely so the property cannot be lost by a later field.
//
// Contract source: `docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §9.1 (field names / order / semantics are
// the frozen contract of Wave B2a).

/// @brief One skeletal mesh instance's AUTHORING data (the runtime owns the clock and the buffers; this
///        component only expresses intent), plus the two values the runtime writes back each frame.
///
/// Field note `BoneMatrixRevision` / `TimeSeconds`: they are RUNTIME outputs, never authoring inputs.
/// `BoneMatrixRevision` is the palette version of the pose this frame (the same idea as UE's
/// `CurrentBoneTransformRevisionNumber`, `SkinnedMeshComponent.cpp:4732-4773`), and it -- together with
/// `FWorldTransformComponent::FrameNumber` -- is the render side's ONLY way to know whether a
/// submission would re-upload the same palette. Neither field participates in the evaluation, so a
/// `.mscene` round trip that restores them stale is harmless.
struct FSkeletalMeshComponent
{
	/// @brief The skeleton asset this instance poses (`{}` == not bound yet: NO instance is created).
	FAssetGuid    SkeletonGuid{};
	/// @brief The mesh asset drawn with that pose (`{}` == "pose evaluation only", no drawable geometry).
	FAssetGuid    MeshGuid{};
	/// @brief The clip to play (`{}` == stop at the creation-time reference / bind pose).
	FAssetGuid    SequenceGuid{};
	/// @brief Clock multiplier (`0` freezes the clip without invalidating its pose).
	float         PlayRate     = 1.0f;
	/// @brief Whether the clip wraps at its end (`false` == hold the last frame).
	bool          bLooping     = true;
	/// @brief Freeze the clip. Implemented as an effective play rate of `0`, so the pose stays VALID
	///        (a paused character is still posed; a paused instance must not go stale).
	bool          bPaused      = false;
	/// @brief Render-layer visibility hint; this wave only carries it (SceneMirror is out of scope).
	bool          bVisible     = true;
	/// @brief runtime -> ECS: the palette revision of the pose currently readable for this entity.
	std::uint32_t BoneMatrixRevision = 0;
	/// @brief runtime -> ECS: the REAL clip time written back by the runtime, in seconds -- already folded
	///        back into `[0, LengthSeconds)` while looping (clamped at `LengthSeconds` when it does not),
	///        frozen together with the pose while the instance is paused.
	/// @note This is `ISkeletalRuntime`'s authoritative clock, copied verbatim from
	///       `FSkeletalInstanceView::TimeSeconds` -- NOT a private accumulator of the world bridge. A
	///       bridge-side `+= dt * PlayRate` is a different clock: it never folds at the clip length, it
	///       cannot see a seek, and it keeps counting through a clip change, so a save / renderer / debug
	///       overlay reading it would report a time that does not match what is playing.
	float         TimeSeconds  = 0.0f;
};

static_assert(std::is_trivially_copyable_v<FSkeletalMeshComponent>,
	"FSkeletalMeshComponent is an ECS chunk column: it must stay trivially copyable");
static_assert(std::is_standard_layout_v<FSkeletalMeshComponent>,
	"FSkeletalMeshComponent must stay standard layout (offset-stable chunk column)");
static_assert(sizeof(FSkeletalMeshComponent) == 64u,
	"FSkeletalMeshComponent: 3 guids (48) + PlayRate (4) + 3 bools (3) + 1 pad + revision (4) + time "
	"(4) == 64 bytes; a size change means a field was inserted or an alignment was lost");

/// @brief "Hang this entity on a parent entity, or on a named bone socket of it."
///
/// No `FAttachmentComponent` at all == this entity is a world root. With one:
///   - `SocketName` empty  -> the parent's world times `MakeTRS(Relative*)` (a rigid attachment);
///   - `SocketName` non-empty -> the parent's BONE SOCKET world times `MakeTRS(Relative*)`.
///
/// `SocketName` is a fixed `char[32]` instead of a `std::string` because a component must stay POD
/// (a chunk column). It must be NUL-terminated: a writer that stores 32 or more bytes has a bug, and
/// the resolver then uses the first 31 bytes as the name AND records one diagnostic -- it never
/// silently truncates and it never reads past the field.
struct FAttachmentComponent
{
	/// @brief Parent entity SLOT (`0` is only meaningful together with a non-zero generation).
	std::uint32_t ParentIndex      = 0;
	/// @brief Parent entity GENERATION (`0` == "no parent": the entity is a world root and the resolver
	///        records a diagnostic, because a component that exists but names no parent is a bug in the
	///        writer -- an entity that has no parent should not carry the component at all).
	std::uint32_t ParentGeneration = 0;
	/// @brief Socket (bone attachment point) name; `""` == attach to the parent entity's origin.
	char          SocketName[32] = {};
	/// @brief Parent-relative TRS, applied AFTER the parent's frame (entity world, or socket world).
	FVec3         RelativePosition{ 0.0f, 0.0f, 0.0f };
	FQuat         RelativeRotation{ 0.0f, 0.0f, 0.0f, 1.0f };
	FVec3         RelativeScale   { 1.0f, 1.0f, 1.0f };
};

static_assert(std::is_trivially_copyable_v<FAttachmentComponent>,
	"FAttachmentComponent is an ECS chunk column: it must stay trivially copyable");
static_assert(std::is_standard_layout_v<FAttachmentComponent>,
	"FAttachmentComponent must stay standard layout (offset-stable chunk column)");
static_assert(sizeof(FAttachmentComponent) == 80u,
	"FAttachmentComponent: 2 u32 (8) + char[32] (32) + FVec3 (12) + FQuat (16) + FVec3 (12) == 80 "
	"bytes, no padding");
static_assert(sizeof(FAttachmentComponent::SocketName) == 32u,
	"the socket name is a frozen 32-byte field (see the NUL-termination rule above)");

/// @brief The world matrix THIS frame resolved for an entity (system-written, render-read).
///
/// `FrameNumber` is the resolver's own monotone frame counter (it only advances on a frame that really
/// resolved the hierarchy), so a consumer can reject a stale value instead of drawing an old pose at a
/// new place. A refused attach still writes here: the entity keeps its authored world root, and the
/// counters in `FSkeletalWorldStats` are what says the attach was refused.
struct FWorldTransformComponent
{
	/// @brief World matrix (column-vector convention: `M * v`, `At(3, r)` is the translation).
	FMat4         World       = FMat4::Identity();
	/// @brief The resolver frame that produced `World` (0 == never written).
	std::uint64_t FrameNumber = 0;
};

static_assert(std::is_trivially_copyable_v<FWorldTransformComponent>,
	"FWorldTransformComponent is an ECS chunk column: it must stay trivially copyable");
static_assert(std::is_standard_layout_v<FWorldTransformComponent>,
	"FWorldTransformComponent must stay standard layout (offset-stable chunk column)");
static_assert(sizeof(FWorldTransformComponent) == 72u,
	"FWorldTransformComponent: FMat4 (64) + u64 frame (8) == 72 bytes, no padding");

// ════════════════════════════════════════════════════════════════════════════════════════════════════
// Wave C1 (§12.1): the capsule character root
// ════════════════════════════════════════════════════════════════════════════════════════════════════
//
// A character is THREE entities, not one (`docs/MAHO_P0_CHARACTER_PIPELINE_PLAN.md` §12.4 C1):
//   1. the ROOT below (`FTransformComponent` + `FCharacterControllerComponent`): the capsule. Its
//      `FTransformComponent::Position` IS the capsule's FEET position, i.e. the same space
//      `FCharacterMovementState::FeetPosition` lives in -- there is no second position to keep in sync;
//   2. a MESH child (`FSkeletalMeshComponent` + `FAttachmentComponent{Parent = root}`): the skinned
//      geometry, hung on the root by the bridge like any other rigid attachment (§9.5 / §11);
//   3. any number of PROP children (`FMeshRenderComponent` + `FAttachmentComponent{Parent = mesh,
//      SocketName = "<bone socket>"}`): a weapon, a helmet, a muzzle flash.
//
// Why the locomotion state is the PHYSICS types verbatim: `FCharacterMovementState` /
// `FCharacterMovementConfig` already ARE the value contract of `IPhysicsService::StepCharacterMovement`
// (`IPhysics.h` §"Wave B"), so re-declaring "radius / half height / velocity / on-ground" here would
// create a second authority for the same numbers and a conversion layer that can disagree with it.
//
// Round-tripping note: every field is plain data, so a `.mscene` may persist the whole struct,
// `State` included -- that is exactly what makes a saved character resume at the position, velocity and
// ground classification it had (`FCharacterMovementState` is documented as "POD; the controller is a
// pure function of it"). The one field a save must not resurrect is `bJumpRequested`: it is a ONE-SHOT
// input edge, not state, and the bridge clears it the frame it consumes it.
/// @brief A capsule character root. The entity's `FTransformComponent` IS its capsule position (feet).
struct FCharacterControllerComponent
{
	/// @brief The value state of the capsule (feet position / velocity / ground classification).
	FCharacterMovementState  State{};
	/// @brief The capsule tunables, used EXACTLY AS AUTHORED (`ValidateCharacterMovementConfig` rejects).
	FCharacterMovementConfig Config{};
	/// @brief World-space desired velocity in m/s, written by input / script. Only its horizontal part
	///        is consumed (`FCharacterMoveInput::WishHorizontalVelocity` is horizontal by contract, and
	///        the physics service zeroes `Y` itself); gravity owns the vertical axis.
	FVec3   DesiredVelocity{ 0, 0, 0 };
	/// @brief The upward speed (m/s) a jump request applies, and the ONE authority for it: the bridge
	///        copies this into the `FCharacterMovementConfig` it hands the physics service, so
	///        `Config.JumpSpeed` can never disagree with the character an ECS author tuned.
	float   JumpSpeed      = 4.5f;
	/// @brief A jump EDGE request (`true` for one frame): the bridge turns it into
	///        `FCharacterMoveInput::bJumpPressed` and CLEARS it, so a held flag cannot re-jump (§12.2).
	bool    bJumpRequested = false;
	/// @brief Capsule feet -> mesh origin, as a parent-relative offset (UE `BaseTranslationOffset` on
	///        `USkinnedMeshComponent`): an asset whose origin sits at the capsule CENTRE carries
	///        `(0, -CapsuleHalfHeight, 0)`, an asset authored feet-at-origin carries zero.
	/// @note AUTHORING data: the character-assembly step reads it to fill the mesh child's
	///       `FAttachmentComponent::RelativePosition` (the bridge then composes it as the child's world).
	///       The bridge itself never rewrites it -- an asset's pivot must not be inferred at run time.
	FVec3   MeshFootOffset{ 0, 0, 0 };
	/// @brief Runtime write-back (diagnostics / animation state): `1` == on the ground this frame.
	///        A `std::uint32_t` (not a `bool`) so the field counts as a real value a `.mscene` can carry
	///        and a test can compare without a trivially-copyable-padding discussion.
	std::uint32_t bOnGround = 0;
};

static_assert(std::is_trivially_copyable_v<FCharacterControllerComponent>,
	"FCharacterControllerComponent is an ECS chunk column: it must stay trivially copyable");
static_assert(std::is_standard_layout_v<FCharacterControllerComponent>,
	"FCharacterControllerComponent must stay standard layout (offset-stable chunk column)");
static_assert(std::is_trivially_copyable_v<FCharacterMovementState>,
	"the character state is embedded by value: it must stay a POD (IPhysics.h contract)");
static_assert(std::is_trivially_copyable_v<FCharacterMovementConfig>,
	"the character config is embedded by value: it must stay a POD (IPhysics.h contract)");
static_assert(sizeof(FCharacterControllerComponent) == 124u,
	"FCharacterControllerComponent: state (48) + config (40) + DesiredVelocity (12) + JumpSpeed (4) + "
	"bJumpRequested (1) + 3 pad + MeshFootOffset (12) + bOnGround (4) == 124 bytes; a size change means "
	"a field was inserted, removed or re-aligned");
static_assert(offsetof(FCharacterControllerComponent, JumpSpeed) == 100u,
	"the ordering of the component is the §12.1 contract: state, config, DesiredVelocity, JumpSpeed, "
	"bJumpRequested, MeshFootOffset, bOnGround");
static_assert(offsetof(FCharacterControllerComponent, bJumpRequested) == 104u,
	"bJumpRequested sits right after JumpSpeed and is followed by 3 bytes of padding");
static_assert(offsetof(FCharacterControllerComponent, MeshFootOffset) == 108u,
	"MeshFootOffset is a 4-byte-aligned FVec3 after the bool's padding");
static_assert(offsetof(FCharacterControllerComponent, bOnGround) == 120u,
	"bOnGround is the LAST field (a runtime write-back, never an authoring input)");

} // namespace Maho