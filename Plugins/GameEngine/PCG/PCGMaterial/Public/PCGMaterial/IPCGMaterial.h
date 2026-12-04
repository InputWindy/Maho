/// @file
/// @brief Pure interface for the GPU COMPUTE PROCEDURAL MATERIAL mechanism (`IPCGMaterialService`):
///        thirty-five procedural surface kernels (the twenty-seven hard-surface ones — asphalt,
///        concrete, brick, epoxy, paint, hazard, hull, galvanised steel, brushed metal, rust, diamond
///        plate, corrugated iron, chain-link, gunmetal, polymer, carbon, fabric, armour, wood, plastic,
///        tarp, cardboard, rope, tyre, glass, water — plus the eight M4-A fantasy natural / ancient
///        architecture ones: lush grass, mossy rock, cliff stone, ancient bark, cobble stone, roof
///        shingle, fantasy sand, snow drift) registered as thirty-seven texture SETS (two are
///        seed/parameter aliases of another kernel), all baked on the GPU into a complete PBR texture
///        triple — `Albedo` + `ORM` + `Normal`, each with a full mip chain — plus the sixty NAMED PBR
///        presets the game composes with (`asphalt`, `paint_red`, `steel_galv`, `fantasy_grass`,
///        `mossy_cliff`, `castle_masonry`, `alpine_snow`, ...).
///
/// Design red lines this header encodes (each one is a build-level guarantee, not a convention):
///   - **ZERO app assumption.** The header never mentions a level, a weapon, a mesh or an entity: it
///     returns GPU texture handles and linear colour values, and `PCGMaterial.dll` installs in a CLI /
///     headless process exactly like it does inside the game.
///   - **ZERO project dependency.** No header, type or target under `Projects/DefaultGame/` is reachable
///     from this plugin: its `.dll` import table may only name `MahoCore.dll`, the CRT and `KERNEL32.dll`.
///   - **Every category is a `Type`** (`EPCGMaterialTintType`, `EPCGMaterialBakeType`), never a `Kind`,
///     and every enum is a frozen `std::uint8_t` order because a script binding packs the ordinal.
///   - **sRGB formats are NEVER used for the bake targets.** Vulkan forbids a `VK_IMAGE_USAGE_STORAGE_BIT`
///     image whose format is an sRGB format, and a procedural bake WANTS a storage image. Every target
///     is therefore `ERHIFormat::R8G8B8A8_UNorm` with `Sampled | Storage | TransferSrc | TransferDst`,
///     and the colour space is carried by the ENCODING below instead of by the format.
///
/// ── Texel encodings (authoritative; a consumer must not guess) ───────────────────────────────────
///
/// **`Albedo` — `R8G8B8A8_UNorm`, sRGB-GAMMA-ENCODED RGB + LINEAR alpha.**
///   - `rgb` = `pow(clamp(linearColor, 0, 1), 1/2.2)`. A shading path must decode with
///     `pow(rgb, 2.2)`; a path that samples it as if it were linear will look washed out, which is the
///     failure mode this paragraph exists to prevent. (sRGB storage was chosen over linear because an
///     8-bit linear albedo bands badly in the dark end — the exact reason a texture pipeline usually
///     stores albedo in sRGB.)
///   - `a`   = LINEAR coverage in `[0, 1]` (`255` = opaque). It carries the paint / decal coverage that
///     `EPCGMaterialTintType::PaintOverlay` needs and the chain-link cutout, and it is never gamma-encoded.
///
/// **`Orm` — `R8G8B8A8_UNorm`, strictly LINEAR.**
///   - `r` = ambient occlusion, `g` = roughness, `b` = metalness, `a` = `1`.
///
/// **`Normal` — `R8G8B8A8_UNorm`, strictly LINEAR.**
///   - Tangent-space normal encoded as `n * 0.5 + 0.5` (the +Z hemisphere; `b ~= 255` is a flat surface),
///     derived by a periodic Sobel filter over the 16-bit height field, so the texture tiles 100%
///     seamlessly (the filter wraps with `(coord + size) % size` — never a clamped edge).
///
/// `MipLevels` of every target is `floor(log2(Resolution)) + 1`, generated on the GPU from mip 0 with
/// `IRHICommandList::GenerateMipmaps` / `IRHI::GenerateTextureMipmaps`.
#pragma once

#include <Core/Module/ServiceRegistry.h>
#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

/// @brief How a NAMED PRESET combines its linear `BaseColor` with the baked procedural texture set.
///
/// The four recipes are the four the reference material library uses, and they are a property of the
/// preset (not of the set): the same `paint` set becomes `paint_red` (overlay) or `paint_white`
/// (overlay with a different colour), while `asphalt` is a plain multiply.
enum class EPCGMaterialTintType : std::uint8_t
{
	/// @brief `albedo.rgb *= baseColor.rgb` — asphalt, concrete, brick, wood, rust, ...
	Multiply = 0,

	/// @brief `albedo.rgb = baked.rgb + baseColor.rgb * baked.a` — paint, gunmetal, armour, hull, ...
	///
	/// The baked RGB is the OVERLAY (primer, bare metal, grime) and the baked ALPHA is the paint
	/// coverage, so the tint colour only appears where the paint survived.
	PaintOverlay = 1,

	/// @brief Luminance-preserving painted-concrete mix (see `IMPLEMENTATION.md` for the exact curve).
	ConcreteTint = 2,

	/// @brief `albedo *= baked` on ALL FOUR channels — glass, chain-link alpha cut-out, ...
	AlphaMask = 3,
};

/// @brief Which baked target a pending request addresses (`Set` = procedural set, `Preset` = named one).
enum class EPCGMaterialBakeType : std::uint8_t
{
	Set    = 0,
	Preset = 1,
};

/// @brief One baked procedural texture set: the three GPU textures plus its sampling metadata.
///
/// A set is owned by `PCGMaterial.dll` (it creates the textures and releases them in `Shutdown()` /
/// `ReleaseAllBakedTextures()`); the caller only stores the handles. A handle stays valid until one of
/// those two calls, and `bBaked == false` means the textures have not been written yet (`Albedo` /
/// `Orm` / `Normal` are then either invalid or still undefined in content).
struct FPCGMaterialSet
{
	std::string       Name;          ///< e.g. "asphalt", "concrete", "paint", "gunmetal", ...
	FRHITextureHandle Albedo{};      ///< RGBA8_UNorm, sRGB-gamma-encoded RGB + linear alpha (see above)
	FRHITextureHandle Orm{};         ///< RGBA8_UNorm linear: R = AO, G = Roughness, B = Metalness
	FRHITextureHandle Normal{};      ///< RGBA8_UNorm linear: tangent-space normal from the Sobel pass
	std::uint32_t     Resolution = 0;///< Square edge length of mip 0 (256 / 512 / 1024, ...)
	FVec2             TileMeters{ 1.0f, 1.0f }; ///< Physical size one UV tile covers, in metres
	bool              bBaked = false;///< `true` once the GPU bake has been recorded and submitted
};

/// @brief One NAMED PBR preset: a procedural set plus everything that makes it a distinct material.
struct FPCGMaterialPreset
{
	std::string          Name;       ///< e.g. "paint_red", "steel_galv", "asphalt", ...
	std::string          SetName;    ///< underlying procedural texture set ("paint", "galv", ...)
	EPCGMaterialTintType TintType = EPCGMaterialTintType::Multiply;
	FVec4                BaseColor{ 1.0f, 1.0f, 1.0f, 1.0f }; ///< LINEAR RGBA (sRGB 8-bit decoded)
	float                RoughnessScale = 1.0f;
	float                MetalnessScale = 1.0f;
	float                NormalScale    = 1.0f;
	FVec4                WetParams{ 0.42f, 0.38f, 0.50f, 0.0f }; ///< darken, roughMul, sideWet, bead
	FVec4                MacroParams{ 0.14f, 0.10f, 0.80f, 0.20f }; ///< albAmp, roughAmp, freq, grime
	bool                 bTransparent   = false;
	bool                 bAlphaCut      = false;
	bool                 bDoubleSided   = false;
};

/// @brief The GPU procedural-material service (`PCGMaterial.dll`, resolved anonymously).
///
/// Threading contract: `Initialize` / `Shutdown` / every `Bake*` / `ReleaseAllBakedTextures` are
/// FRAME-THREAD calls (they create and destroy GPU objects). The pure queries (`GetSetCount`,
/// `GetPreset`, `GetMaterialSet`, `ListPresetNames`, `IsInitialized`, `GetBakedSetCount`) are safe from
/// any thread and never block, and `RequestBake*` only appends to a mutex-guarded queue.
class IPCGMaterialService
{
public:
	virtual ~IPCGMaterialService() = default;

	/// @brief Prepares the compute-pipeline cache and the preset tables, and registers the `Setup`-stage
	///        render feature that drains the pending bake queue inside the frame graph.
	///
	/// @param BaseResolution Square edge length of mip 0 for every later bake (`256` / `512` / `1024`;
	///        clamped into `[128, 2048]` and snapped to a multiple of 8). Every target gets
	///        `floor(log2(Resolution)) + 1` mip levels. `128` is the floor on purpose: below it the
	///        finest procedural structures pass the Nyquist limit of the tile and alias into noise.
	/// @return `false` when `IRHI` is unavailable / not initialized, when `IRenderService` is missing (the
	///         GLSL -> SPIR-V bridge lives there — this plugin links no shader compiler of its own), or
	///         when a shader/pipeline could not be built. Nothing is left half-initialized on failure.
	/// @note With `IRenderService` present but NOT yet initialized the call fails on purpose: the compute
	///       pipeline cache belongs to the renderer, so the renderer must be up first.
	virtual bool Initialize(std::uint32_t BaseResolution = 512) = 0;

	/// @brief Releases every baked texture, the pooled height maps and the compute pipelines.
	/// @note Safe to call twice, and safe to call when `Initialize` failed.
	virtual void Shutdown() = 0;

	[[nodiscard]] virtual bool IsInitialized() const noexcept = 0;

	/// @brief Number of registered procedural SETS (37: one per kernel, plus the two aliases).
	[[nodiscard]] virtual std::size_t GetSetCount() const noexcept = 0;

	/// @brief Number of registered NAMED PRESETS (60).
	[[nodiscard]] virtual std::size_t GetPresetCount() const noexcept = 0;

	/// @brief Copies one preset's description (`false` + untouched `OutPreset` when unknown).
	[[nodiscard]] virtual bool GetPreset(std::string_view PresetName,
		FPCGMaterialPreset& OutPreset) const = 0;

	/// @brief Every preset name, in registration order (stable; used by tooling / a material browser).
	[[nodiscard]] virtual std::vector<std::string> ListPresetNames() const = 0;

	/// @brief Copies one set's handles / metadata (`false` when the set is unknown).
	/// @note A SET that has never been baked reports `bBaked == false` and INVALID texture handles.
	[[nodiscard]] virtual bool GetMaterialSet(std::string_view SetName,
		FPCGMaterialSet& OutSet) const = 0;

	/// @brief Queues `SetName` for a GPU bake at the next `Setup`-stage frame (O(1) when already baked).
	/// @return `false` for an unknown set, an uninitialized service, or a failed texture allocation.
	virtual bool RequestBakeSet(std::string_view SetName) = 0;

	/// @brief Queues `PresetName` for a GPU bake at the next `Setup`-stage frame.
	virtual bool RequestBakePreset(std::string_view PresetName) = 0;

	/// @brief Records the whole bake sequence (material dispatch -> Sobel -> mip chain) into a caller's
	///        command list, WITHOUT submitting and WITHOUT waiting.
	///
	/// This is the escape hatch for a tool that owns its own submit (an offline texture cooker), and the
	/// exact body the `Setup`-stage render feature records inside the frame graph. The list must already
	/// be `Begin()`-ed, and the caller owns the resulting state: every texture is left in `ShaderRead`
	/// with its full mip chain generated.
	/// @param CommandList An open command list owned by the caller.
	/// @param SetName     A registered procedural set name.
	virtual bool RecordBakeCommands(IRHICommandList& CommandList, std::string_view SetName) = 0;

	/// @brief Bakes ONE set synchronously, OUTSIDE the frame loop, and returns ready GPU handles.
	///
	/// Contract: `BeginFrameSlot(0)` -> `AcquireCommandList(0, 0)` -> record -> `SubmitFrameAndPresent(0)`
	/// -> `WaitIdle()`. It therefore takes over ring slot 0 for one submission, so it must be called at a
	/// frame boundary — never from inside a `BuildFrame` pass or a worker thread.
	/// @param OutSet Optional; filled with the baked handles on success.
	virtual bool BakeSetImmediate(std::string_view SetName, FPCGMaterialSet* OutSet = nullptr) = 0;

	/// @brief Bakes ONE named preset synchronously (its tint is baked into the albedo). Same contract.
	virtual bool BakePresetImmediate(std::string_view PresetName, FPCGMaterialSet* OutSet = nullptr) = 0;

	/// @brief Bakes every queued request synchronously and returns how many succeeded.
	virtual std::size_t FlushPendingBakesImmediate() = 0;

	/// @brief Number of targets (sets + presets) holding baked pixels right now.
	[[nodiscard]] virtual std::size_t GetBakedSetCount() const noexcept = 0;

	/// @brief Destroys every baked texture and the pooled height maps (VRAM release / resolution switch).
	/// @note The compute pipelines and the preset tables survive; the next `Bake*` recreates the textures.
	virtual void ReleaseAllBakedTextures() = 0;
};

/// @brief Anonymous cross-DLL lookup of the procedural-material service (`nullptr` when absent).
[[nodiscard]] inline IPCGMaterialService* GetPCGMaterialService() noexcept
{
	return GetService<IPCGMaterialService>();
}

static_assert(!std::is_polymorphic_v<FPCGMaterialPreset> && !std::is_polymorphic_v<FPCGMaterialSet>,
	"FPCGMaterialPreset / FPCGMaterialSet must stay vtable-free values: a project copies them into its "
	"own material table, so no virtual function may ever appear in this ABI");
static_assert(std::is_default_constructible_v<FPCGMaterialPreset>
		&& std::is_default_constructible_v<FPCGMaterialSet>,
	"Both material values must stay default-constructible (a table entry starts from the defaults)");

} // namespace Maho