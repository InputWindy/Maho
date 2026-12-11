/// @file
/// @brief The GPU-Driven **builtin pipeline's stage contract**: the fixed stage sequence, the value that
///        one stage hands to the next (`FGPUDrivenFramePayload`), and the hook interface a consumer
///        specializes per stage.
///
/// Why this header exists separately from `IGPUDriven.h`: the service header stays GPU-type free (it only
/// speaks about meshes / instances / counters), while a hook necessarily names RHI handles. Keeping them
/// apart means a consumer that only publishes instances never pulls `<RHI/IRHI.h>` in, and a consumer that
/// implements a stage hook does — the same split the engine already uses between mechanism headers.
///
/// The model is the HARDWARE RAY-TRACING PIPELINE (`VK_KHR_ray_tracing_pipeline`), not a bag of RDG passes:
///   - the TRAVERSAL is fixed (in RT: the hardware; here: the engine's own frustum / HZB walk),
///   - the per-stage SLOTS are fixed (RayGen / Intersect / AnyHit / ClosestHit / Miss;
///     here: Gather / Prepare / Cull / Classify / Args / Draw / Post),
///   - what a consumer supplies is a **hook per slot** (in RT: an SBT entry), plus the payload that flows
///     between slots (in RT: `RayPayload`).
///
/// @warning A hook MUST NOT introduce CPU↔GPU synchronization: no `ReadbackBuffer`, no `WaitIdle`, no
///          blocking upload. The payload hands out GPU handles and GPU-side counters only; anything the CPU
///          must observe goes through the `Post` stage's delayed counter history. The stage machine asserts
///          this in `MAHO_DO_CHECK` builds (`bInHook`), because a single sync inside a hook turns the whole
///          pipeline back into a CPU-driven one with extra steps.
#pragma once

#include <Core/Module/ServiceRegistry.h>
// The `EGPUDrivenShadingModelType` / `EGPUDrivenBlendModeType` ordinals the material descriptor
// carries (APPENDED at the end of `FGPUDrivenMaterialDesc`). Pure values only, so this stays a
// header-only include with no link dependency -- `IGPUDriven.h` was already the value ABI.
#include <GPUDriven/IGPUDriven.h>
#include <RHI/IRHI.h>
// The engine's multi-stream vertex ABI (`FMeshGeometry` + `IVertexFactory`). Header-only: this header
// declares the pool-geometry snapshot and the factory swap, and NOTHING here links `Render.lib` (see
// `Plugins/Rendering/GPUDriven/CMakeLists.txt`: `Render.Interfaces` is an INTERFACE target).
#include <Render/VertexFactory.h>

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>
#include <type_traits>

namespace Maho
{

// Forward-declared on purpose: a hook only ever receives these by reference, so this header does not pull
// `<Render/IRender.h>` (and its whole frame-graph surface) into every consumer of the stage contract.
class IRenderService;
class IRDGBuilder;

/// @brief The builtin pipeline's execution stages, in the ONLY legal order.
///
/// The ordinal is the execution order (a frozen `std::uint8_t`, like every other engine enum a script or a
/// tool may read), so the stage machine never sorts: `Gather` runs before `Prepare`, `Cull` before `Args`,
/// and a hook is inserted into its own slot. `Count` is the sentinel and is never a legal hook stage.
enum class EGPUDrivenStageType : std::uint8_t
{
	/// @brief Publish this frame's instances and mesh ranges (the "RayGen" of the pipeline).
	Gather = 0,
	/// @brief Engine-owned: dirty uploads, pool growth, HZB build chain, per-frame constants.
	Prepare = 1,
	/// @brief Engine-owned traversal (frustum / HZB). Hooks may only ADD predicates or REJECT instances.
	Cull = 2,
	/// @brief Bucket the visible set (opaque / alpha / per-PSO) for state-sorted submission.
	Classify = 3,
	/// @brief Engine-owned: compress the visible set into indirect draw arguments.
	Args = 4,
	/// @brief The consumer's shading (the "ClosestHit" of the pipeline).
	Draw = 5,
	/// @brief Engine-owned statistics / timing; the only stage allowed to touch the CPU (delayed).
	Post = 6,
	Count = 7,
};

/// @brief Number of real stages (`Count` excluded).
inline constexpr std::size_t KGPUDrivenStageCount = static_cast<std::size_t>(EGPUDrivenStageType::Count);

/// @brief How many hooks one stage may hold (a predicate list: extra tests, not a replacement).
///
/// `Cull` needs several independent predicates (LOD bias, gameplay visibility, material culling), and `Draw`
/// can be split per bucket, so four slots per stage are the practical ceiling; the stage machine rejects a
/// fifth at REGISTRATION time instead of silently dropping it at frame time.
inline constexpr std::size_t KGPUDrivenMaxHooksPerStage = 4;

/// @brief Human-readable stage name (`"Cull"`, ...); `"Unknown"` for an out-of-range ordinal.
[[nodiscard]] constexpr const char* ToString(EGPUDrivenStageType Stage) noexcept
{
	switch (Stage)
	{
	case EGPUDrivenStageType::Gather:   return "Gather";
	case EGPUDrivenStageType::Prepare:  return "Prepare";
	case EGPUDrivenStageType::Cull:     return "Cull";
	case EGPUDrivenStageType::Classify: return "Classify";
	case EGPUDrivenStageType::Args:     return "Args";
	case EGPUDrivenStageType::Draw:     return "Draw";
	case EGPUDrivenStageType::Post:     return "Post";
	default:                            return "Unknown";
	}
}

/// @brief `true` when `Stage` is a real stage a hook may claim (`Count` and beyond are not).
[[nodiscard]] constexpr bool IsValidStage(EGPUDrivenStageType Stage) noexcept
{
	return static_cast<std::uint8_t>(Stage) < static_cast<std::uint8_t>(EGPUDrivenStageType::Count);
}

/// @brief Everything one stage hands to the next: GPU handles + counts, NEVER a CPU pointer.
///
/// The layout is the ABI between stages, so it is a plain value: every member is 8 bytes or a scalar, and a
/// stale handle is detectable (`IsValid`) rather than dangling. A field is `{}` until the stage that owns it
/// has run — `VisibleCount` is invalid in `Prepare`, `Commands` is invalid before `Args`.
struct FGPUDrivenFramePayload
{
	/// @brief Instance table written by `Gather` / `Prepare` (112 B per instance).
	FRHIBufferHandle Instances{};

	/// @brief Mesh range table (80 B per range: the pool window + the Cluster-LOD payload), owned by the pool.
	FRHIBufferHandle MeshRanges{};

	/// @brief Dense list of VISIBLE instance indices, written by `Cull`.
	FRHIBufferHandle VisibleList{};

	/// @brief One `uint32` holding the visible count, written by `Cull`.
	FRHIBufferHandle VisibleCount{};

	/// @brief Indirect draw arguments, written by `Args` (20 B per command).
	FRHIBufferHandle Commands{};

	/// @brief Per-bucket `[firstCommand, count]` pairs, written by `Classify` (8 B per bucket).
	FRHIBufferHandle Buckets{};

	/// @brief The ring slot this frame is recording into.
	std::size_t Slot = 0;

	/// @brief The monotonic frame number (matches `FTaskSystem::Frame()`).
	std::uint64_t Frame = 0;

	/// @brief How many instances `Gather` published (the cull dispatch's upper bound).
	std::uint32_t InstanceCount = 0;

	/// @brief How many mesh ranges the pool holds (the validity bound for `Instances[i].MeshRange`).
	std::uint32_t MeshRangeCount = 0;

	/// @brief How many buckets `Classify` produced (`0` before it runs).
	std::uint32_t BucketCount = 0;
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenFramePayload>,
	"the stage payload is passed by const reference and memcpy'd by nobody: it must stay a plain value");

/// @brief One consumer-supplied stage specialization (the "SBT entry" of this pipeline).
///
/// Registration rules the stage machine enforces at `RegisterHook` time (never at frame time):
///   - `GetStageType()` must be a REAL stage (`IsValidStage`), and `Count` is rejected;
///   - `GetName()` must be non-empty and UNIQUE across the whole table (a diagnostic needs one owner);
///   - a stage may hold at most `KGPUDrivenMaxHooksPerStage` hooks;
///   - a hook registered while a frame is being recorded is rejected (the table is frame-static).
///
/// `Cull` hooks may only ADD a test or REJECT an instance — they cannot replace the traversal, reorder it,
/// or write the payload's engine-owned buffers. That restriction is what keeps the pipeline's barriers and
/// indirect arguments correct without the consumer having to know about them (the same reason an RT pipeline
/// does not let you replace traversal).
class IGPUDrivenStageHook
{
public:
	virtual ~IGPUDrivenStageHook() = default;

	/// @brief Which slot this hook occupies.
	[[nodiscard]] virtual EGPUDrivenStageType GetStageType() const noexcept = 0;

	/// @brief A stable, human-readable, TABLE-UNIQUE name (`"RenderKit.OpaqueDraw"`).
	[[nodiscard]] virtual std::string_view GetName() const noexcept = 0;

	/// @brief One-time GPU/PSO creation for this stage (called once, after the renderer is up).
	virtual bool OnStageResources(IRenderService& Render, IRHI& RHI) = 0;

	/// @brief Releases whatever `OnStageResources` created (idempotent, safe after a failed init).
	virtual void OnStageRelease(IRHI& RHI) = 0;

	/// @brief Records this stage's extra work inside the frame graph.
	///
	/// @param RDG     The frame's builder: add ONE pass per call (the stage machine nests it under the
	///                stage's own pass so the trace reads `GPUDriven.<Stage>.<Hook>`).
	/// @param Payload What the previous stages produced. Read-only: the hook must not write an engine-owned
	///                buffer (the stage machine hands out the writes itself).
	/// @warning Called on the frame thread during setup. No GPU sync, no blocking upload, no allocation of a
	///          per-frame GPU object that the stage machine cannot see.
	virtual void OnStageRecord(IRDGBuilder& RDG, const FGPUDrivenFramePayload& Payload) = 0;
};

/// @brief Why a `RegisterHook` call was rejected (so a caller can log the exact reason).
enum class EGPUDrivenHookResult : std::uint8_t
{
	Accepted          = 0,
	InvalidStage      = 1, ///< `Count` (or an ordinal beyond it) is not a hook slot.
	EmptyName         = 2, ///< `GetName()` answered empty.
	DuplicateName     = 3, ///< another hook already owns that name.
	StageFull         = 4, ///< the stage already holds `KGPUDrivenMaxHooksPerStage` hooks.
	RegistryNotReady  = 5, ///< the service is not installed / initialized yet.
	NotRegistered     = 6, ///< `UnregisterHook` on a hook that is not in the table.
};

/// @brief The stage-hook registry (implemented by `GPUDriven.dll`, resolved anonymously).
///
/// A separate service from `IGPUDrivenService` on purpose: publishing instances must not force a consumer to
/// pull `<RHI/IRHI.h>` in, and a hook author must not be able to drive the pipeline's lifetime.
class IGPUDrivenStageRegistry
{
public:
	virtual ~IGPUDrivenStageRegistry() = default;

	[[nodiscard]] virtual bool IsRegistryReady() const noexcept = 0;

	/// @brief Inserts `Hook` into its stage's slot list. The table is frame-static, so this is a setup-time call.
	[[nodiscard]] virtual EGPUDrivenHookResult RegisterHook(IGPUDrivenStageHook& Hook) = 0;

	/// @brief Removes `Hook` (it is never destroyed here — the registering module owns it and MUST remove it
	///        before unloading, because its vtable lives in that module).
	[[nodiscard]] virtual EGPUDrivenHookResult UnregisterHook(IGPUDrivenStageHook& Hook) = 0;

	/// @brief How many hooks a stage holds right now.
	[[nodiscard]] virtual std::size_t GetHookCount(EGPUDrivenStageType Stage) const noexcept = 0;

	/// @brief Name of the `Index`-th hook of `Stage` (`""` when out of range) — for logs / tools.
	[[nodiscard]] virtual std::string_view GetHookName(EGPUDrivenStageType Stage,
		std::size_t Index) const noexcept = 0;

	/// @brief `true` once a hook occupies `Stage` (a `Draw` hook is optional: the builtin minimal draw runs).
	[[nodiscard]] virtual bool HasHook(EGPUDrivenStageType Stage) const noexcept = 0;
};

/// @brief The `RegisterMaterial` failure sentinel (`>= 0` is a valid id).
inline constexpr std::uint32_t KGPUDrivenInvalidMaterialId = 0xFFFFFFFFu;

/// @brief One registered material: the surface parameters the fragment stage reads.
///
/// The GPU side is a 112 B SSBO record addressed by the instance's `MaterialId`. P2.1a carries the scalar
/// parameters (base colour / roughness / metalness / emission); P2.1b adds the BINDLESS albedo slot, which
/// the plugin resolves at registration time through `IRHI::RegisterBindlessTexture`; 3A-3 adds the FOURTH
/// map (the emissive one) in the record's APPENDED `EmissiveExtra` row.
///
/// @warning The albedo slot travels to the GPU as a `uint32`, NEVER as a `float`: `0xFFFFFFFFu` (the "no
///          texture" sentinel) is not representable in a 32-bit float, so storing it through a float
///          rounds it to 2^32 and the shader reads back `0` -- i.e. the first live texture of the table.
struct FGPUDrivenMaterialDesc
{
	/// @brief Linear RGBA base colour.
	FVec4 BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f };

	/// @brief `rgb` = linear emission, `a` = intensity (added to the lit colour).
	FVec4 Emissive{ 0.0f, 0.0f, 0.0f, 0.0f };

	/// @brief Roughness / metalness (carried for the shading model).
	float Roughness = 0.5f;
	float Metalness = 0.0f;

	/// @brief Optional albedo texture, sampled through the bindless Set 1 table (P2.1b).
	///
	/// An INVALID handle means "no texture": the material stays a flat `BaseColor` surface and the record
	/// carries the `KInvalidBindlessIndex` sentinel, which the fragment stage tests before sampling. The
	/// texture must outlive the material registration.
	FRHITextureHandle Albedo{};

	/// @brief Optional TANGENT-SPACE normal map (Stage 3 / 3A PBR), sampled through the same bindless table.
	///
	/// An INVALID handle (the default) means "shade from the interpolated geometric normal", which is exactly
	/// what every pre-existing material did. When it IS valid the physical (`bLinearOutput`) fragment branch
	/// reconstructs the tangent frame per pixel (from the screen-space derivatives of the world position and
	/// UV0, so a mesh WITHOUT a tangent stream still gets a correct frame), decodes `2*x-1` and perturbs the
	/// world normal before the BRDF. The legacy encoded branch never reads it, so an existing scene is
	/// unaffected even if a caller starts publishing normal maps.
	/// @note The plugin resolves this handle to its OWN bindless slot at registration time; the caller keeps
	///       ownership and must keep the texture alive for as long as the material id is used.
	FRHITextureHandle NormalTexture{};

	/// @brief Optional ORM / RoughnessMetallic map (`R` = AO, `G` = roughness, `B` = metalness).
	///
	/// An INVALID handle (the default) means "use the scalar `Roughness` / `Metalness` fields above", i.e. the
	/// pre-3A behaviour. When it IS valid the physical branch multiplies the scalar values by the sampled
	/// channels (`Roughness * G`, `Metalness * B`) and uses `R` as an ambient-occlusion factor on the indirect
	/// term -- the Unreal ORM packing, so an imported UE material feeds straight in with no channel swizzle.
	FRHITextureHandle OrmTexture{};

	/// @brief Sampler paired with `Albedo` / `NormalTexture` / `OrmTexture` / `EmissiveTexture` at
	///        `RegisterBindlessTexture` time.
	///
	/// ONE sampler for all four on purpose: an albedo / normal / ORM / emissive set of one surface is always
	/// sampled with the same filter and wrap policy, and four per-texture samplers would spend four of the
	/// eight Set 0 sampled slots to express nothing.
	ERHISamplerType Sampler = ERHISamplerType::LinearRepeat;

	/// @brief Diagnostic name (`"Concrete"`); never a lookup key.
	std::string_view DebugName;

	// ── Stage 3 / 3A-2: the SHADING MODEL + BLEND MODE surface (APPENDED) ─────────────────────────
	//
	// Every field below is APPENDED with a SAFE default that reproduces the pre-existing material
	// EXACTLY: `DefaultLit` + `Opaque` + the documented `ShadowTint` the shader used to hard-code.
	// A caller that never sets them (every existing sample, every existing test) therefore keeps the
	// byte-identical record it always uploaded -- the 112 B `FGPUDrivenMaterialGpu` simply carries two
	// more `vec4`s of DEFAULT values.
	//
	// Why this lives on the DESCRIPTOR and not in `BaseColor`: a UE level's 453 materials are 5
	// shading models, 3 blend modes and 453 different dark-side tints. A single unlit fallback
	// collapses them all onto one flat surface, which is exactly the "everything looks the same"
	// defect the 3A pipeline exists to fix.

	/// @brief Which of the SEVEN shading models the 3A HDR fragment stage dispatches on.
	///
	/// The ordinals mirror `Maho::EShadingModelType` 1:1 and are pinned by
	/// `Private/GPUDrivenMaterialBridge.h`.
	EGPUDrivenShadingModelType ShadingModelType = EGPUDrivenShadingModelType::DefaultLit;

	/// @brief How the albedo alpha is treated (the five `Maho::EMaterialBlendModeType` values).
	EGPUDrivenBlendModeType BlendModeType = EGPUDrivenBlendModeType::Opaque;

	/// @brief The alpha-test threshold `BlendModeType == Masked` compares the albedo alpha against.
	///
	/// `0.333` is UE's `OpacityMaskClipValue` default, so an imported masked material clips exactly
	/// where its own editor preview clipped it.
	float AlphaCutoff = 0.333f;

	/// @brief Linear RGB the SHADOWED / unlit side of a stylised surface is tinted with.
	///
	/// This is the single most visible per-material styling knob: a cool indigo roof, a warm-brown
	/// stone, a desaturated green thicket. It is applied ONLY in the `StylizedToon` /
	/// `SubsurfaceFoliage` branch, so the physical branch keeps its own physically-correct shadow.
	FVec3 ShadowTint{ 0.32f, 0.36f, 0.46f };

	/// @brief Multiplier on the sun's radiance for the LIT side of a stylised surface.
	float DirectLightScale = 1.0f;

	/// @brief How much of the direct term survives inside a CSM shadow (the stylised lift).
	float ShadowDirectLightScale = 0.35f;

	/// @brief Width of the banded `NdotL` transition (`1` = the shipped stylised ramp).
	///
	/// Carried on the CPU descriptor for completeness (the surface key includes it, so two materials
	/// that differ only in ramp hardness stay two distinct materials). The 96 B GPU record has no
	/// spare word for it, so the shipped fragment stage uses the documented fixed ramp width.
	float ToonRampHardness = 1.0f;

	/// @brief UV scale applied to the albedo / normal / ORM samples in the 3A branch.
	FVec2 UvTiling{ 1.0f, 1.0f };

	// ── Wave 2B / W2B.4: the PROGRAMMABLE RASTER surface (APPENDED) ──────────────────────────────
	//
	// Three appended fields, all defaulting to the pre-Wave-2B behaviour: `Opaque` (no branch at all),
	// `0.333` (UE's `OpacityMaskClipValue`) and a zero wind field. A caller that never touches them registers
	// a byte-identical material, and the instance word it produces carries no raster bit.

	/// @brief The material's programmable-raster bits (`EGPUDrivenRasterFlagsType`).
	///
	/// `MaskedAlphaClip` makes the rasteriser test the alpha mask per pixel and discard a texel below the
	/// threshold BEFORE writing a visibility record, which is what finally lets a masked material (foliage,
	/// grates, chain-link) use the virtual-geometry path instead of falling back to the forward pass.
	/// `WorldPositionOffset` makes the vertex carry its wind displacement, and inflates the cluster's cull
	/// bound by the field's analytic maximum.
	EGPUDrivenRasterFlagsType RasterFlags = EGPUDrivenRasterFlagsType::Opaque;

	/// @brief The threshold the `MaskedAlphaClip` branch compares the mask alpha against (0..1).
	///
	/// AUTHORITATIVE only when `RasterFlags` carries `MaskedAlphaClip`; otherwise the historical `AlphaCutoff`
	/// above is what the shader uses, so the two names cannot disagree on an existing material.
	float AlphaClipThreshold = 0.333f;

	/// @brief The analytic wind field of a `WorldPositionOffset` material (amplitude / frequency / direction).
	FGPUDrivenWpoParams WorldPositionOffset{};

	// ── 3A-3 / F3: the EMISSIVE MAP (APPENDED, invalid handle == the pre-F3 "factor only") ────────
	//
	// A UE level's lamps, signs and screens carry their brightness in an emissive TEXTURE, and 42 of this
	// project's 62 emissive materials author `emissiveFactor == [0,0,0]` -- i.e. all of the light lives in
	// the map. Registering that map here is what turns `Emissive.rgb` from "the emission" into "the emission
	// TINT" and `Emissive.a` into its intensity (`emissiveIntensity`).
	//
	// Semantics, chosen so that a caller who never sets it is unaffected:
	//   * INVALID handle (the default) -- the record's `Emissive` is used exactly as before (factor x
	//     intensity), `Flags` bit 2 stays clear and the fragment stage samples nothing;
	//   * VALID handle -- the map is sampled with the same UV / sampler as the albedo and multiplied by
	//     `Emissive.a`; `Emissive.rgb` tints it only when it is non-zero (a zero factor means "the map IS
	//     the colour", not "multiply the map by black").
	//
	// APPENDED at the END of the descriptor on purpose: every pre-existing field keeps its offset, so no
	// aggregate-initialising caller changes meaning. The texture must outlive the material registration.
	FRHITextureHandle EmissiveTexture{};

	// ── Gap #1 / 1.2: the sRGB TRANSFER + the TWO-SIDED surface (APPENDED, defaults == the old record) ──
	//
	// All three fields default to the PRE-GAP-#1 behaviour, so a caller that never touches them uploads a
	// byte-identical record: no `pow(2.2)` is skipped, no normal is flipped, no raster state changes.

	/// @brief `true` when `Albedo` is a HARDWARE `R8G8B8A8_SRGB` image (the kit already decoded it).
	///
	/// The fragment stage decodes an sRGB-encoded texture itself with `pow(rgb, 2.2)` -- which is CORRECT for
	/// a `R8G8B8A8_UNorm` upload and a DOUBLE GAMMA for a `R8G8B8A8_SRGB` one, because Vulkan's sRGB format
	/// decodes in the sampler. The two cases are indistinguishable from a bindless slot index, so the
	/// producer states which one it created; `false` (the default) keeps the historical decode byte for byte.
	/// @see `KMaterialFlagAlbedoSrgb`
	bool bAlbedoSrgb = false;

	/// @brief `true` when `EmissiveTexture` is a HARDWARE `R8G8B8A8_SRGB` image (same rule as above).
	/// @see `KMaterialFlagEmissiveSrgb`
	bool bEmissiveSrgb = false;

	/// @brief `true` for a two-sided surface: the fragment stage flips the world normal on a back face.
	///
	/// This is the SHADING half of "render both faces"; the RASTER half is the caller's pipeline
	/// (`ECullMode::None`). A thin surface (a leaf, a curtain, a chain-link fence) that is drawn from behind
	/// interpolates the FRONT face's normal, so `N.L` is negative and the fragment clamps to zero -- i.e. it
	/// renders as a black hole against the sky. `if (!gl_FrontFacing) N = -N;` is the standard answer and it
	/// is gated on this bit so a single-sided material keeps the exact shading it always had.
	/// @see `KMaterialFlagTwoSided`
	bool bTwoSided = false;

	// ── Gap #1 / 1.3: the REAL engine-material binding (APPENDED, all default to "unbound") ──────────────
	//
	// These three words are what make the `Plugins/Rendering/Material` bridge CONCRETE rather than a log line: they are
	// copied verbatim into the material record's `EmissiveExtra.yzw`, so the GPU record itself says which
	// engine material instance shades the surface. All three default to `0`, which is the documented
	// "no engine material bound" value, so every pre-existing caller uploads a byte-identical record.

	/// @brief The engine Material's 14-bit shading bin id (`IMaterialService::GetShadingBinId`), or `0`.
	///
	/// The token that ties a registered mesh range to a shading model in a *DIFFERENT* material system.
	std::uint32_t ShadingBinId = 0;

	/// @brief The engine Material instance's index inside the unified `MaterialParamSSBO`.
	///
	/// `0xFFFFFFFF` is the sentinel `IMaterialService::GetInstanceIndex` answers for a stale handle; it is
	/// normalised to `0` ("unbound") here, because `0xFFFFFFFF` is not a value this record's consumers may see.
	std::uint32_t MaterialInstanceIndex = 0;

	/// @brief The generation half of that instance's handle (`0` == unbound).
	///
	/// An instance index is RECYCLED by the material service, so an index alone can address a stranger's
	/// parameters after a destroy / create cycle. The generation is what makes the pair a real handle.
	std::uint32_t MaterialInstanceGeneration = 0;

	// ── Wave 2 / E3: the GENERIC VERTEX-SLOT bindings + the toon RAMP LUT (APPENDED) ───────────────
	//
	// A slot is PHYSICAL data (`AuxSlot0..3`, one `Float4` stream at `location = 3..6`); what it MEANS is
	// declared HERE, by the material that reads it. That inversion is the whole point of the layer: the
	// renderer no longer knows that `location = 5` "is a vertex colour", so a DCC pipeline that bakes
	// `[Curvature, AO, UpMask, Ground]` into `COLOR_0` stops dyeing every surface with its curvature.
	//
	// Every field below is APPENDED and defaults to the PRE-SLOT behaviour, so a caller that never sets
	// one registers a byte-identical record. `VertexTintSlot` in particular defaults to `2` -- `AuxSlot2`,
	// i.e. the historical `Color` / `location = 5` stream that the fragment stage has always multiplied
	// into `BaseLinear` -- which is what keeps every existing sample and unit test on exactly the pixels it
	// had. `ProjectImporter` states its OWN default (`0xFF`, "no tint") from the native manifest, so a
	// MahoStudio mesh never has a semantic mask multiplied into its albedo.

	/// @brief The generic slot whose `.rgb` multiplies the albedo, or `KGPUDrivenUnboundSlot` for NONE.
	///
	/// @see `KGPUDrivenMaterialFlagIgnoreVertexColor` -- the GPU record's derived bit, which is what the
	///      fragment stage actually tests (a shader cannot read a `std::uint8_t` descriptor field).
	std::uint8_t VertexTintSlot = 2u;

	/// @brief The generic slot that carries this surface's TANGENT, or `KGPUDrivenUnboundSlot` to build the
	///        tangent frame from the screen-space derivatives of the world position and `UV0`.
	///
	/// `0` is `AuxSlot0`, the `location = 3` stream, i.e. where `EVertexAttributeType::Tangent` has always
	/// been bound -- so a mesh registered through the legacy `Tangents` view keeps its authored basis.
	std::uint8_t TangentSlot = 0u;

	/// @brief The generic slot that carries the baked SMOOTH OUTLINE normal, or `KGPUDrivenUnboundSlot`.
	///
	/// `OutlinePass` consumes it (Cigolle 2014's smoothed normal, baked by the DCC's
	/// `op.vertex.bake_smooth_outline_normals`); the forward shading stage does not read it. Carried on the
	/// descriptor so the material table is the ONE statement of what every slot means for this surface.
	std::uint8_t OutlineNormalSlot = KGPUDrivenUnboundSlot;

	/// @brief Optional STYLISED TOON ramp LUT, sampled through the Set 1 bindless table (`RampSlot`).
	///
	/// An INVALID handle (the default) keeps the exact pre-ramp arm -- `smoothstep(-0.08, 0.22, NdotL)` x
	/// the CSM factor -- so every existing stylised material renders byte-identically. A VALID handle is
	/// claimed exactly like the four surface maps, and the `StylizedToon` arm then samples the LUT at
	/// `(clamp(NdotL * 0.5 + 0.5, 0.01, 0.99), 0.5)` and uses the sampled colour as its ramp, which is what
	/// makes two materials of the SAME shading model but different ramp LUTs shade differently.
	/// @note The texture must outlive the material registration, exactly like `Albedo`.
	FRHITextureHandle RampTexture{};

	/// @brief `true` when `RampTexture` is a HARDWARE `R8G8B8A8_SRGB` image (the usual upload).
	///
	/// The same DOUBLE GAMMA rule the albedo / emissive maps get: an sRGB-format image is decoded by the
	/// sampler, so the shader must not apply `pow(2.2)` on top of it. `false` (the default) keeps the
	/// historical decode, i.e. a `..._UNorm` ramp is decoded by the shader itself.
	/// @see `KGPUDrivenMaterialFlagRampSrgb`
	bool bRampSrgb = false;
};

// ── The DERIVED policy bits the GPU record carries ────────────────────────────────────────────────
//
// These live here, next to the descriptor fields that produce them, because the descriptor is the public
// ABI: a producer states `VertexTintSlot`, and the bit below is the one thing the fragment stage can
// actually test. `Private/GPUDrivenInternal.h` aliases them as `KMaterialFlagIgnoreVertexColor` /
// `KMaterialFlagRampSrgb` so the record side keeps one name and no literal is ever written twice.

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 6: the fragment stage must IGNORE the vertex-colour varying.
///
/// Set exactly when `VertexTintSlot == KGPUDrivenUnboundSlot`. It is a POLICY bit and carries no slot, so
/// it rides in the existing `Flags` word (`bits 0..5` are the four maps' presence and the two sRGB
/// transfers, bit 5 the two-sided flip): no new field, no new binding, and a caller that never sets
/// `VertexTintSlot` keeps bit 6 clear, i.e. byte-identical shading.
inline constexpr std::uint32_t KGPUDrivenMaterialFlagIgnoreVertexColor = 64u;

/// @brief `FGPUDrivenMaterialGpu::Flags` bit 7: the RAMP LUT is a HARDWARE `R8G8B8A8_SRGB` image.
inline constexpr std::uint32_t KGPUDrivenMaterialFlagRampSrgb = 128u;

/// @brief `true` when a material with this binding must NOT multiply the vertex-colour varying in.
[[nodiscard]] constexpr bool IsGpuDrivenVertexTintUnbound(std::uint8_t VertexTintSlot) noexcept
{
	return VertexTintSlot == KGPUDrivenUnboundSlot;
}

/// @brief `true` when `Slot` is a real generic slot index (`0..KGPUDrivenMaxAuxSlots-1`).
[[nodiscard]] constexpr bool IsGpuDrivenAuxSlotBound(std::uint8_t Slot) noexcept
{
	return Slot != KGPUDrivenUnboundSlot && static_cast<std::uint32_t>(Slot) < KGPUDrivenMaxAuxSlots;
}

// THE cross-header pin: this is the ONE translation-unit-visible place where the pool's slot count
// (`<GPUDriven/IGPUDriven.h>`) and the vertex ABI's (`<Render/VertexFactory.h>`) meet, so it is the place
// that proves they are the same four slots at `location = 3..6`.
static_assert(KGPUDrivenMaxAuxSlots == KMaxAuxVertexSlots,
	"the pool's auxiliary slot count must equal the engine's `KMaxAuxVertexSlots`: `AuxSlot{i}` is bound at "
	"`GetAuxSlotLocation(i) == 3 + i`, so a different count would bind a location no shader declares");
static_assert(GetAuxSlotLocation(0u) == 3u && GetAuxSlotLocation(KGPUDrivenMaxAuxSlots - 1u) == 6u,
	"`AuxSlot0..3` must map onto `location = 3..6`: 3 is the historical tangent and 5 the historical "
	"colour, which is what keeps every pre-slot shader working unchanged");

/// @brief Packs the three slot bindings into the GPU record's `AuxExtra.y` word.
///
/// `[0..3]` = `TangentSlot`, `[4..7]` = `VertexTintSlot > 3 ? 4 : VertexTintSlot`,
/// `[8..11]` = `OutlineNormalSlot > 3 ? 4 : OutlineNormalSlot`, `[12..31]` reserved `0`.
///
/// The 3-bit fields encode "unbound" as `4` because `0xFF` does not fit; a consumer must read
/// `>= 4` as unbound. That is deliberate: it keeps the whole binding statement inside one `uint32`, so the
/// record needs no second word, and the authoritative per-slot values stay on the CPU descriptor.
[[nodiscard]] constexpr std::uint32_t PackGpuDrivenSlotBindings(std::uint8_t TangentSlot,
	std::uint8_t VertexTintSlot, std::uint8_t OutlineNormalSlot) noexcept
{
	const auto Narrow = [](std::uint8_t Slot) -> std::uint32_t
	{
		return IsGpuDrivenAuxSlotBound(Slot) ? static_cast<std::uint32_t>(Slot)
											: static_cast<std::uint32_t>(KGPUDrivenMaxAuxSlots);
	};
	return (Narrow(TangentSlot) & 0x7u)
		| ((Narrow(VertexTintSlot) & 0x7u) << 3u)
		| ((Narrow(OutlineNormalSlot) & 0x7u) << 6u);
}

/// @brief The material table (implemented by `GPUDriven.dll`, resolved anonymously).
class IGPUDrivenMaterialRegistry
{
public:
	virtual ~IGPUDrivenMaterialRegistry() = default;

	/// @brief Registers a material and returns its DENSE `MaterialId` (0 is the built-in default).
	/// @return `MaterialId >= 0`, or `KGPUDrivenInvalidMaterialId` when the table cannot grow.
	[[nodiscard]] virtual std::uint32_t RegisterMaterial(const FGPUDrivenMaterialDesc& Desc) = 0;

	/// @brief Releases a material id (safe to call twice); the record stays readable until reused.
	///
	/// The bindless albedo slot this material owned is released with it (`UnregisterBindlessTexture`), so a
	/// register / unregister cycle leaves the Set 1 table exactly as it found it.
	virtual void UnregisterMaterial(std::uint32_t MaterialId) = 0;

	/// @brief How many materials are live right now.
	[[nodiscard]] virtual std::size_t GetMaterialCount() const noexcept = 0;

	/// @brief `true` when the device really samples the bindless albedo table (HighEnd).
	///
	/// `false` on a `Desktop` device, where the Set 1 descriptor-indexing table does not exist: a material
	/// registered there keeps its `BaseColor` and simply carries no albedo slot, so a caller can branch on
	/// this instead of guessing from the feature level.
	[[nodiscard]] virtual bool IsBindlessMaterialsSupported() const noexcept = 0;
};

/// @brief The mega pool as a standard engine `FMeshGeometry`, plus the vertex-binding policy in effect.
///
/// Why this is a SEPARATE service from `IGPUDrivenService`: the geometry snapshot and the factory are
/// render-side concepts (`<Render/VertexFactory.h>`), while the instance / range ABI stays GPU-type free.
/// A consumer that only publishes instances must not be forced to pull the vertex pipeline in.
///
/// The three calls are the whole contract of Part B's "the layout is DATA, the binding policy is an
/// INTERFACE" claim:
///   - `GetPoolGeometry()` answers what the GPU actually holds RIGHT NOW: one SoA stream per live
///     attribute (Position / Normal / UV0 always, Tangent / Color once a registered mesh carried them),
///     the shared index buffer and the counts. A depth prepass and the opaque pass receive the SAME value
///     and derive two different pipeline layouts from it.
///   - `GetActiveVertexFactory()` answers HOW those streams are bound. The built-in
///     `FGPUDrivenVertexFactory` binds `Position` only for `PositionOnly` and
///     Position + Normal + UV0 (+ Tangent / Color when present) for `Default`.
///   - `SetVertexFactory()` replaces that policy (`nullptr` restores the built-in one), so a project can
///     plug in a skinning / instancing / packed factory without this plugin changing.
///
/// @warning The factory is DYNAMIC state owned by the caller: `SetVertexFactory` stores the raw pointer
///          and never destroys it, so the registering module must call `SetVertexFactory(nullptr)` before
///          it unloads (its vtable lives in that module) -- the same contract `IVertexFactory` documents.
class IGPUDrivenVertexFactoryAccess
{
public:
	virtual ~IGPUDrivenVertexFactoryAccess() = default;

	/// @brief The current mega pool assembled into the engine's standard multi-stream geometry value.
	/// @note A pure snapshot: the handles are 8-byte values, so the result stays valid until the pool
	///       grows (which re-creates the buffers). Query it at setup time, never mid-pass.
	[[nodiscard]] virtual FMeshGeometry GetPoolGeometry() const noexcept = 0;

	/// @brief The factory every draw and every derived pipeline layout goes through (never `nullptr`).
	[[nodiscard]] virtual const IVertexFactory* GetActiveVertexFactory() const noexcept = 0;

	/// @brief Installs a custom factory. `nullptr` switches back to the built-in `FGPUDrivenVertexFactory`.
	///
	/// The next frame derives its pipeline layouts from the new policy (the PSO cache is keyed by the
	/// factory's type token, so switching never reuses another factory's layout).
	virtual void SetVertexFactory(const IVertexFactory* CustomFactory) = 0;
};

/// @brief Anonymous cross-DLL lookup of the pool-geometry / vertex-factory access surface.
[[nodiscard]] inline IGPUDrivenVertexFactoryAccess* GetGPUDrivenVertexFactoryAccess() noexcept
{
	return GetService<IGPUDrivenVertexFactoryAccess>();
}

/// @brief Read-only access to the Visibility Buffer and to the exact pool buffers a shader needs to resolve
///        it (implemented by `GPUDriven.dll`, resolved anonymously).
///
/// Why this is a SEPARATE, GPU-handle-only interface: the visibility buffer is only useful if a module that
/// does NOT depend on `GPUDriven` can shade it. Pass 2 of the built-in pipeline (`GPUDriven.VisResolve`) is
/// one consumer; a project's deferred / PBR / virtual-texture pass is another. Handing out the texture and
/// the six read-only pool buffers is the whole contract, so such a consumer links the header-only
/// `GPUDriven.Interfaces` target, resolves this service at run time, and never names a `GPUDriven` type.
///
/// Every handle is a plain 8-byte RHI value and stays valid until the pool grows or the module shuts down
/// (both are frame-boundary events), so a consumer must QUERY it per frame rather than cache it forever.
///
/// @note `GPUDriven` itself still knows zero about any shading module: this header names no VT / deferred /
///       game symbol, and the visibility texture is created and destroyed by `GPUDriven` alone.
class IGPUDrivenVisibilityAccess
{
public:
	virtual ~IGPUDrivenVisibilityAccess() = default;

	/// @brief The current frame's `R32G32_UInt` Visibility Buffer for `ViewIndex` (invalid when the view is
	///        not drawing with `bUseVisibilityBuffer` or the device cannot support the mode).
	///
	/// Encoding: `r = InstanceId + 1` (`0` = no geometry: sky / background), `g = (MeshRangeId << 16) |
	/// (gl_PrimitiveID & 0xFFFF)`. A consumer that only wants coverage tests `r != 0`.
	[[nodiscard]] virtual FRHITextureHandle GetVisibilityTexture(std::uint32_t ViewIndex = 0)
		const noexcept = 0;

	/// @brief The quantized object-space position pool (`FGPUDrivenQuantizedPosition`, 8 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolPositionBuffer() const noexcept = 0;

	/// @brief The octahedral unit-normal pool (`FGPUDrivenQuantizedNormal`, 4 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolNormalBuffer() const noexcept = 0;

	/// @brief The packed `UNORM16` x2 UV0 pool (4 B per vertex).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolUV0Buffer() const noexcept = 0;

	/// @brief The shared 32-bit index pool (page / cluster windows are addressed by `FGPUDrivenMeshRangeGpu`).
	[[nodiscard]] virtual FRHIBufferHandle GetPoolIndexBuffer() const noexcept = 0;

	/// @brief The 80 B `FGPUDrivenMeshRangeGpu` table (per-cluster window + LOD errors + spheres).
	[[nodiscard]] virtual FRHIBufferHandle GetMeshRangeBuffer() const noexcept = 0;

	/// @brief One ring slot's 112 B `FGPUDrivenInstanceGpu` table (`Slot >= 16` answers an invalid handle).
	[[nodiscard]] virtual FRHIBufferHandle GetInstanceBuffer(std::size_t Slot) const noexcept = 0;

	/// @brief The `uResolve.uParams.z` word the LAST published visibility-resolve pass received (NM-16a).
	///
	/// This is the real live mesh-range count, not the old hard-coded `4096`: the resolve rejects a
	/// visibility word whose `RangeId` is at or above it, so a regression can assert the value the GPU was
	/// actually told instead of testing the plugin's intent. `0` means no visibility-resolve frame has
	/// been published since the module came up.
	[[nodiscard]] virtual std::uint32_t GetLastResolveRangeCount(
		std::uint32_t ViewIndex = 0) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the Visibility Buffer access surface (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenVisibilityAccess* GetGPUDrivenVisibilityAccess() noexcept
{
	return GetService<IGPUDrivenVisibilityAccess>();
}

/// @brief A frame-boundary DEBUG probe for the HZB pyramid (implemented by `GPUDriven.dll`).
///
/// Separate from the production service on purpose: it BLOCKS (build + readback) and its only caller is the
/// regression that compares the GPU kernel against `Hzb::BuildPyramid`.
class IGPUDrivenHzbProbe
{
public:
	virtual ~IGPUDrivenHzbProbe() = default;

	/// @brief Downsamples `Source` (RGBA8, depth in R) into `LevelCount` levels and reads every one back.
	/// @param Source      Level-0 texture. RGBA8 -- never a depth format: `ReadbackTexture` only accepts
	///                    RGBA8, and exact readback is what makes the comparison against the CPU exact.
	/// @param LevelCount  How many levels to build (level 0 is the source itself, so `>= 2`).
	/// @param OutLevels   One tightly packed RGBA8 buffer per level, index == level (`OutLevels[0]` = source).
	virtual bool BuildAndRead(FRHITextureHandle Source, std::uint32_t SourceWidth,
		std::uint32_t SourceHeight, std::uint32_t LevelCount,
		std::vector<std::vector<std::byte>>& OutLevels) = 0;

	/// @brief Arms (or disarms) the depth test the cull pass runs against a hierarchical-Z texture.
	///
	/// @param HzbTexture A sampled RGBA8 texture whose R channel holds the occluder depth (level 0 is what
	///                   the cull fetches today; level selection lands with the two-phase loop).
	/// @param bEnabled   `false` disables the test entirely -- the regression uses this as the A/B switch
	///                   that must leave the visible set untouched.
	virtual void SetOcclusionSource(FRHITextureHandle HzbTexture, bool bEnabled) = 0;

	/// @brief Converts a depth attachment into the RGBA8 encoding the pyramid + cull consume, and reads it back.
	///
	/// This is the bridge that lets the cull use the REAL frame depth instead of a synthetic pyramid. It
	/// leaves the sampled depth in `ShaderRead` on return.
	/// @return `false` when the device cannot record the conversion or the readback fails.
	virtual bool ConvertDepthAndRead(FRHITextureHandle Depth, std::uint32_t Width,
		std::uint32_t Height, std::vector<std::byte>& OutRgba8) = 0;

	/// @brief The texture of the most recently built level (`Level == 0` is the source).
	///
	/// Exposed so a caller can ARM the cull with the REAL pyramid instead of a synthetic one -- the
	/// production path embeds the same build in the frame graph, and this accessor is what lets the
	/// regression drive it without a second implementation.
	[[nodiscard]] virtual bool GetBuiltLevel(std::uint32_t Level, FRHITextureHandle& OutTexture,
		std::uint32_t& OutWidth, std::uint32_t& OutHeight) const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the HZB debug probe (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenHzbProbe* GetGPUDrivenHzbProbe() noexcept
{
	return GetService<IGPUDrivenHzbProbe>();
}

// ── Wave 2B / W2B.4: the virtual-geometry closed loop's PROBE surface ────────────────────────────
//
// Why a probe and not only the frame-graph passes: the three mechanisms are exactly the sort of thing a
// regression has to drive with KNOWN inputs (a hand-authored vertex pool, a hand-authored bin image, a
// deliberately over-full cluster queue) and compare against the CPU twin in `<GPUDriven/ProgrammableRaster.h>`
// / `<GPUDriven/ClusterBatch.h>` / `<GPUDriven/ShadeBinning.h>`. A frame-graph pass reads whatever the frame
// happened to publish; this interface takes the caller's own buffers and records the SAME kernels on the
// caller's own command list, so a test can read every intermediate buffer back between two dispatches.
//
// The three entry points are delibarately NOT a second implementation: they bind the module's own pipelines
// (`GPUDriven.ProgrammableRaster`, `GPUDriven.ClusterBatch`, `GPUDriven.ShadingBinCount/-Reserve/-Scatter/
// -Validate`), so a bug fixed in the kernel is fixed in both paths at once.

/// @brief The programmable-raster probe's fixture (the caller owns every handle).
struct FGPUDrivenProgrammableRasterProbeDesc
{
	/// @brief `JobCount` records of 160 B (`FGPUDrivenProgrammableRasterJob`, `std430`).
	FRHIBufferHandle Jobs{};
	std::uint32_t    JobCount = 0;

	/// @brief The quantized vertex pool (`FGPUDrivenProgrammableVertex`, 16 B each).
	FRHIBufferHandle Vertices{};
	std::uint32_t    VertexCount = 0;

	/// @brief The shared 32-bit index pool.
	FRHIBufferHandle Indices{};
	std::uint32_t    IndexCount = 0;

	/// @brief `Width * Height` `uint64` records (`Storage | TransferDst`): the output visibility buffer.
	FRHIBufferHandle VisBuffer64{};

	/// @brief Eight `uint32` counters (`FGPUDrivenProgrammableRasterStats` order, see the header).
	FRHIBufferHandle Counters{};

	/// @brief OPTIONAL `R8_UNORM` alpha mask sampled by the masked branch (`{}` = every texel opaque).
	FRHITextureHandle AlphaMask{};

	/// @brief The view * projection the probe projects with (Reverse-Z).
	FMat4 ViewProj = FMat4::Identity();

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	/// @brief Clear the visibility buffer first (`true` is what a frame's first pass does).
	bool bClearVisBuffer = true;
};

/// @brief The cluster-batch probe's fixture (the caller owns every handle).
struct FGPUDrivenClusterBatchProbeDesc
{
	/// @brief `ClusterCount` records of 32 B: `{ x = cluster index, y = screen area (pixels), z = edge length,
	///        w = reserved }`.
	FRHIBufferHandle Clusters{};
	std::uint32_t    ClusterCount = 0;

	/// @brief The single bidirectional buffer: `ClusterBatchWordCount(Capacity)` `uint32` words.
	FRHIBufferHandle Batch{};

	/// @brief The slot capacity the queue was laid out with (the header holds the two cursors).
	std::uint32_t Capacity = 0;

	/// @brief OPTIONAL `Width * Height` `uint64` records to extract the SW depth from (`{}` = skip).
	FRHIBufferHandle VisBuffer64{};

	/// @brief OPTIONAL `R32_SFloat` storage target the extracted depth is written into (`{}` = skip).
	FRHITextureHandle SwDepth{};

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	/// @brief The HW/SW split threshold in PIXELS (a cluster whose projected edge is below it goes SW).
	float EdgeThresholdPixels = 1.0f;

	/// @brief Clear the header + every slot first (`true` is what a frame's first cull does).
	bool bClearBatch = true;
};

/// @brief The four-pass shading-binning probe's fixture (the caller owns every handle).
struct FGPUDrivenShadeBinningProbeDesc
{
	/// @brief `Width * Height` per-pixel bin ids (`0xFFFFFFFF` = no geometry).
	FRHIBufferHandle PixelBins{};

	/// @brief `BinCapacity * 8` `uint32` words (`FGPUDrivenShadeBinGpu`, 32 B per bin).
	FRHIBufferHandle Bins{};

	/// @brief `BinCapacity * 4` `uint32` words (`FGPUDrivenShadeBinArgs`, 16 B per bin).
	FRHIBufferHandle BinArgs{};

	/// @brief The compact element list (`Width * Height` `uint32` slots).
	FRHIBufferHandle CompactElements{};

	/// @brief The 12-word counter block (`EGPUDrivenShadeBinCounterType`).
	FRHIBufferHandle Counters{};

	std::uint32_t Width       = 0;
	std::uint32_t Height      = 0;
	std::uint32_t BinCapacity = 0;

	/// @brief Clear the counters / bins / arguments first (`true` = the frame's first pass).
	bool bClear = true;
};

/// @brief A frame-boundary DEBUG probe for the three W2B.4 mechanisms (implemented by `GPUDriven.dll`).
class IGPUDrivenVgClosedLoopProbe
{
public:
	virtual ~IGPUDrivenVgClosedLoopProbe() = default;

	/// @brief Records `GPUDriven.ProgrammableRaster` over the caller's fixture.
	///
	/// The kernel is the shipped one: WPO displacement (per vertex), masked alpha clip (per covered pixel,
	/// against `AlphaMask`), and the `atomicMax` visibility record. Nothing is stubbed and no CPU fallback
	/// exists: on a device without 64-bit storage atomics this answers `false`.
	[[nodiscard]] virtual bool RecordProgrammableRaster(IRHI& RHI, IRHICommandList& List,
		const FGPUDrivenProgrammableRasterProbeDesc& Desc) = 0;

	/// @brief Records `GPUDriven.ClusterBatch` (the bidirectional push + the collision trim + the optional
	///        SW depth extraction) over the caller's fixture.
	[[nodiscard]] virtual bool RecordClusterBatch(IRHI& RHI, IRHICommandList& List,
		const FGPUDrivenClusterBatchProbeDesc& Desc) = 0;

	/// @brief Records the FOUR passes `GPUDriven.ShadingBinCount` -> `-Reserve` -> `-Scatter` -> `-Validate`,
	///        with the buffer barriers between them, over the caller's fixture.
	[[nodiscard]] virtual bool RecordShadeBinning(IRHI& RHI, IRHICommandList& List,
		const FGPUDrivenShadeBinningProbeDesc& Desc) = 0;
};

/// @brief Anonymous cross-DLL lookup of the W2B.4 closed-loop probe (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenVgClosedLoopProbe* GetGPUDrivenVgClosedLoopProbe() noexcept
{
	return GetService<IGPUDrivenVgClosedLoopProbe>();
}

// ── Wave 3 / W3.2: the MegaLights stochastic sampler's PROBE surface ─────────────────────────────────
//
// Why a probe and not only a frame-graph pass: the sampler must be graded with KNOWN inputs (a hand-authored
// 1024-light table, a hand-authored shading plane) against the CPU kernels in `<GPUDriven/MegaLights.h>`, and
// the intermediate reservoirs must be readable between the two phases. A frame-graph pass shades whatever the
// frame happened to publish; this interface records the SAME kernels on the caller's own command list.
//
// The two entry points are deliberately NOT a second implementation: they bind the module's own pipelines
// (`GPUDriven.MegaLightsSample` / `.Reuse`), so a bug fixed in the kernel is fixed in both paths at once.

/// @brief The MegaLights probe's fixture (the caller owns every handle).
///
/// The shading geometry is a PIXEL-INDEXED plane (`Origin + StepU * x + StepV * y`, normal `Normal`), not a
/// G-buffer: the CPU twin in `MegaLights.h` walks the identical expression, so "the same point" is a
/// multiplication on both sides instead of a depth reconstruction that could disagree.
struct FGPUDrivenMegaLightsProbeDesc
{
	/// @brief `SceneLightCount` records of 64 B (`FClusteredLightGpu`, the clustered grid's own table).
	FRHIBufferHandle Lights{};
	std::uint32_t    SceneLightCount = 0;

	/// @brief `Width * Height` records of 32 B (`FMegaLightReservoir`): the pass's output.
	FRHIBufferHandle Reservoirs{};

	/// @brief PHASE 2 ONLY: the phase-1 reservoirs the merge reads (`{}` = reuse is refused).
	///
	/// A SEPARATE handle on purpose: phase 2 reads every neighbour's reservoir and writes its own, so binding
	/// one buffer to both ends is a read-after-write race inside a single dispatch. The caller points this at
	/// the buffer phase 1 wrote and at `Reservoirs` a different one (a ping-pong, the same discipline the
	/// streaming readback ring uses), and the two dispatches then need nothing but a buffer barrier.
	FRHIBufferHandle SourceReservoirs{};

	/// @brief `Width * Height` `vec4`s: `rgb` = the reconstructed radiance, `a` = its luminance.
	FRHIBufferHandle Radiance{};

	/// @brief `KMegaLightsCounterWords` `uint32`s (`EMegaLightsCounterType`).
	FRHIBufferHandle Counters{};

	/// @brief World position of pixel `(0, 0)`; `w` = the surface roughness.
	FVec4 PlaneOrigin{};

	/// @brief World offset of one `+X` pixel; `w` = the surface metalness.
	FVec4 PlaneStepU{};

	/// @brief World offset of one `+Y` pixel; `w` unused.
	FVec4 PlaneStepV{};

	/// @brief The plane's shading normal; `w` unused.
	FVec4 ShadingNormal{ 0.0f, 0.0f, 1.0f, 0.0f };

	/// @brief The camera position the view vector is derived from; `w` unused.
	FVec4 CameraPosition{ 0.0f, 0.0f, 5.0f, 0.0f };

	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;

	/// @brief The sampler's tuning (`CandidateCount` is the O(K) bound of the pass).
	FMegaLightsConfig Config{};

	/// @brief Clear the reservoirs / radiance / counters first (`true` = the pass owns the buffers).
	bool bClear = true;
};

/// @brief A frame-boundary DEBUG probe for the MegaLights sampler (implemented by `GPUDriven.dll`).
class IGPUDrivenMegaLightsProbe
{
public:
	virtual ~IGPUDrivenMegaLightsProbe() = default;

	/// @brief Records `GPUDriven.MegaLightsSample` (phase 1: candidates + reservoir selection).
	///
	/// The kernel is the shipped one: the deterministic integer sampler, the unified BRDF, the streaming CDF
	/// selection and the unbiased `W = (1 / p_hat) * (w_sum / M)` reconstruction. Nothing is stubbed and no CPU
	/// fallback exists: on a device that cannot create the pipeline this answers `false`.
	[[nodiscard]] virtual bool RecordMegaLightsSampling(IRHI& RHI, IRHICommandList& List,
		const FGPUDrivenMegaLightsProbeDesc& Desc) = 0;

	/// @brief Records `GPUDriven.MegaLightsReuse` (phase 2: the spatial-reuse merge).
	///
	/// Reads `Desc.SourceReservoirs` (the phase-1 output) and writes `Desc.Reservoirs`. The caller must have
	/// recorded phase 1 into the source and synchronised it (a buffer barrier or a fence) — with two distinct
	/// handles the module needs no internal staging copy and issues no implicit copy of its own.
	[[nodiscard]] virtual bool RecordMegaLightsReuse(IRHI& RHI, IRHICommandList& List,
		const FGPUDrivenMegaLightsProbeDesc& Desc) = 0;

	/// @brief Publishes the counter block the CALLER read back, so `GetMegaLightsStats` reports the device's
	///        numbers instead of the dispatch's assumptions.
	///
	/// This is the "never a re-derivation" rule made physical: `RecordMegaLightsSampling` can only say what it
	/// dispatched, while the kernel's own `atomicAdd`s are the only authority on how many candidates were
	/// really evaluated. A frame-boundary call; never mid-pass.
	/// @param Counters `KMegaLightsCounterWords` words in `EMegaLightsCounterType` order.
	virtual void PublishMegaLightsCounters(std::span<const std::uint32_t> Counters) = 0;
};

/// @brief Anonymous cross-DLL lookup of the MegaLights probe (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenMegaLightsProbe* GetGPUDrivenMegaLightsProbe() noexcept
{
	return GetService<IGPUDrivenMegaLightsProbe>();
}

/// @brief Anonymous cross-DLL lookup of the material registry (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenMaterialRegistry* GetGPUDrivenMaterialRegistry() noexcept
{
	return GetService<IGPUDrivenMaterialRegistry>();
}

/// @brief Anonymous cross-DLL lookup of the stage-hook registry (`nullptr` when not installed).
[[nodiscard]] inline IGPUDrivenStageRegistry* GetGPUDrivenStageRegistry() noexcept
{
	return GetService<IGPUDrivenStageRegistry>();
}

static_assert(sizeof(EGPUDrivenStageType) == 1, "EGPUDrivenStageType is a frozen std::uint8_t ordinal");
static_assert(static_cast<std::uint8_t>(EGPUDrivenStageType::Count) == 7,
	"the stage count is part of the ABI: appending a stage is a version change, reordering one is a bug");
static_assert(!std::is_polymorphic_v<FGPUDrivenFramePayload>,
	"the payload must stay vtable-free: it is copied by value into every stage call");

} // namespace Maho
