/// @file
/// @brief Backend-agnostic GPU abstraction (`IRHI`): value-semantic resource handles, formats, usage
///        bitmasks, dynamic-rendering attachment descriptions, a per-pass command list and the device
///        service interface.
/// @note This header contains ZERO `vulkan/vulkan.h`, zero `Windows.h` and zero third-party types: the
///       Vulkan 1.3 / VMA backend (`RHI.dll`, Step 2.2) is free to change without recompiling a single
///       consumer, and every GPU resource crossing a module boundary is a `{Index, Generation}` value
///       handle — never a raw pointer that another module could `delete`.
/// @note Handles are 8 bytes and generation-checked: a destroyed resource bumps its generation, so a
///       stale handle can be detected instead of aliasing a live object of a different generation.
#pragma once

#include <Core/Module/ServiceRegistry.h>

#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>
#include <type_traits>
#include <vector>

namespace Maho
{

// ── Value-semantic GPU handles ───────────────────────────────────────────────────────────────

/// @brief Strongly typed `{Index, Generation}` GPU handle (`Generation == 0` means invalid).
template <typename TTag>
struct TRHIHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; // 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept
	{
		return Generation != 0;
	}

	[[nodiscard]] constexpr bool operator==(const TRHIHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const TRHIHandle&) const noexcept = default;
};

struct FRHIBufferTag {};
struct FRHITextureTag {};
struct FRHIPipelineTag {};
struct FRHIComputePipelineTag {};
struct FRHICommandListTag {};

using FRHIBufferHandle      = TRHIHandle<FRHIBufferTag>;
using FRHITextureHandle     = TRHIHandle<FRHITextureTag>;
using FRHIPipelineHandle    = TRHIHandle<FRHIPipelineTag>;
using FRHICommandListHandle = TRHIHandle<FRHICommandListTag>;

/// @brief Handle of a COMPUTE pipeline (a separate type on purpose).
///
/// A compute pipeline is not interchangeable with a graphics pipeline in any way that matters at
/// recording time (`vkCmdBindPipeline` takes a bind point, the descriptor pool is drawn from the same
/// place, but a dispatch against a graphics PSO is a validation error). Making it a distinct 8-byte
/// handle turns "the wrong pipeline kind was bound" from a silent GPU fault into a compile error.
using FRHIComputePipelineHandle = TRHIHandle<FRHIComputePipelineTag>;

static_assert(sizeof(FRHIBufferHandle) == 8 && sizeof(FRHITextureHandle) == 8
		&& sizeof(FRHIPipelineHandle) == 8 && sizeof(FRHIComputePipelineHandle) == 8
		&& sizeof(FRHICommandListHandle) == 8,
	"RHI handles must stay 8-byte POD values (no cross-DLL owning pointers)");
static_assert(std::is_trivially_copyable_v<FRHIBufferHandle> && std::is_trivially_copyable_v<FRHITextureHandle>
	&& std::is_trivially_copyable_v<FRHIComputePipelineHandle>);

// ── Feature-level tiers, hardware capabilities and native interop ───────────────────────────

/// @brief Hardware rendering capability tier (UE `ERHIFeatureLevel` analogue).
///        Upper layers (RDG / render features) decide their pipeline from this tier; the backend
///        decides which Vulkan mechanism to use from it.
enum class ERHIFeatureLevel : std::uint8_t
{
	/// @brief Vulkan 1.3 Core baseline: Dynamic Rendering + Synchronization2 + MDI + DrawIndirectCount.
	Desktop = 0,

	/// @brief Vulkan 1.3 Core + high-end extensions: probes and reports Bindless /
	///        `descriptor_indexing` + BDA (+ optional RayTracing / MeshShader) on top of Desktop.
	HighEnd = 1,
};

/// @brief Human-readable feature-level name (`"Desktop"` / `"HighEnd"`).
[[nodiscard]] constexpr const char* ToString(ERHIFeatureLevel Level) noexcept
{
	switch (Level)
	{
	case ERHIFeatureLevel::Desktop: return "Desktop";
	case ERHIFeatureLevel::HighEnd: return "HighEnd";
	}
	return "Unknown";
}

/// @brief Effective device capabilities, resolved once at `IRHI::InitializeForPlatform` from the
///        real hardware probe and the `r.RHI.MaxFeatureLevel` ceiling.
struct FRHICapabilities
{
	ERHIFeatureLevel FeatureLevel         = ERHIFeatureLevel::Desktop;
	bool             bDynamicRendering     = false; // always true on the Vulkan 1.3 baseline
	bool             bSynchronization2     = false; // always true on the Vulkan 1.3 baseline
	bool             bBindless             = false; // descriptor_indexing (HighEnd probe)
	bool             bBufferDeviceAddress  = false; // BDA (HighEnd probe)
	bool             bRayTracing           = false; // acceleration_structure + ray_query/pipeline
	bool             bMeshShaders          = false; // VK_EXT_mesh_shader (HighEnd probe)
	/// @brief `shaderStorageImageExtendedFormats` is enabled on the device.
	///
	/// R32_SFloat is a MANDATORY storage-image format, but the narrow ones a post chain wants —
	/// R16_SFloat (half-resolution linear depth) and R16G16_SFloat (motion vectors) — are only legal as
	/// `STORAGE_IMAGE` with this feature. A compute pass that wants to WRITE one of those must check it;
	/// creating the texture as a sampled / attachment target stays legal either way.
	bool             bExtendedStorageImageFormats = false;
	/// @brief `multiDrawIndirect` + `drawIndirectFirstInstance` core features are enabled on the device.
	bool             bMultiDrawIndirect           = false;
	/// @brief `drawIndirectCount` (Vulkan 1.2 core) is enabled on the device (`DrawIndexedIndirectCount`).
	bool             bDrawIndirectCount           = false;
	/// @brief Maximum entries in the Set 1 global Bindless sampled-texture table (`0` when Bindless is off).
	std::uint32_t    MaxBindlessTextures          = 0;
	std::uint32_t    MaxPushConstantBytes         = 128;
	std::uint32_t    MaxTextureDimension2D        = 4096;

	// ── 64-bit atomic hardware anchors (Wave 0 / W0-1) ─────────────────────────────────────────
	//
	// Appended (never reordered) like every other capability: the software rasterizer + the VisBuffer64
	// bucket in Wave 3 want a 64-bit atomic counter per tile / per cluster bucket, and BOTH halves of that
	// decision belong to the hardware, not to the feature:
	//   - `shaderBufferInt64Atomics` is Vulkan 1.2 CORE, so it is probed on every device and enabled at
	//     `vkCreateDevice` when the hardware reports it;
	//   - `VK_EXT_shader_image_atomic_int64` is OPTIONAL, so it is probed through its own feature struct
	//     and stays `false` (with the extension simply not enabled) on a device that lacks it -- a feature
	//     must degrade to the 32-bit path, never silently produce garbage.
	// Both are `false` until `InitializeForPlatform` has resolved them.

	/// @brief `VkPhysicalDeviceShaderAtomicInt64Features::shaderBufferInt64Atomics` is enabled on the device.
	bool             bShaderBufferInt64Atomics = false;

	/// @brief `VK_EXT_shader_image_atomic_int64` is available AND `shaderImageInt64Atomics` is enabled.
	/// @note Never `true` unless `bShaderBufferInt64Atomics` is also `true`: the extension's own feature
	///       dependency requires the buffer half, so a consumer can test this bit alone.
	bool             bShaderImageInt64Atomics = false;

	// ── Wave 2C / W2C.3 anchors: hardware BC textures + a dedicated async-compute queue ─────────
	//
	// Appended (never reordered) like every other capability.

	/// @brief `VkPhysicalDeviceFeatures::textureCompressionBC` is supported AND enabled on the device.
	///
	/// `true` means the four BC formats in `ERHIFormat` can be created, uploaded and sampled natively
	/// (`VK_FORMAT_BC1_RGBA_UNORM_BLOCK` / `BC1_RGBA_SRGB_BLOCK` / `BC5_UNORM_BLOCK` /
	/// `BC7_UNORM_BLOCK`). It is `false` on a device that does not expose the feature — every desktop
	/// GPU shipped in the last decade exposes it, so a `false` here means "this cannot be the target of
	/// a compressed-texture path", never "compression is off by policy".
	bool             bTextureCompressionBC = false;

	/// @brief A COMPUTE-only queue family (no `VK_QUEUE_GRAPHICS_BIT`) was found and requested.
	///
	/// `IRHI::SubmitAsyncCompute` is legal on BOTH values of this bit: when it is `false` the backend
	/// submits the async command list on a compute-capable queue of the MAIN family (the documented
	/// graceful fallback), so a feature never needs a second code path. It only tells a scheduler
	/// whether the dispatch can genuinely overlap the graphics queue.
	bool             bHasDedicatedAsyncComputeQueue = false;
};

/// @brief Sentinel returned by `IRHI::RegisterBindlessTexture` when registration fails or Bindless is off.
inline constexpr std::uint32_t KInvalidBindlessIndex = 0xFFFFFFFFu;

/// @brief Size of the global Set 1 Bindless sampled-texture table on HighEnd devices.
inline constexpr std::uint32_t KMaxBindlessTextures = 4096;

/// @brief Opaque native handles for out-of-tree interop plugins (future DLSS / FSR / ImGui backend).
///        `void*` keeps `vulkan.h` out of every public header.
struct FRHINativeVulkanHandles
{
	void*         Instance                 = nullptr; // VkInstance
	void*         PhysicalDevice           = nullptr; // VkPhysicalDevice
	void*         Device                   = nullptr; // VkDevice
	void*         GraphicsQueue            = nullptr; // VkQueue
	std::uint32_t GraphicsQueueFamilyIndex = 0;
	std::uint32_t ApiVersion               = 0;
};

// ── Formats, usage bitmasks and render states ───────────────────────────────────────────────

enum class ERHIFormat : std::uint8_t
{
	Unknown = 0,
	R8G8B8A8_UNorm,
	R8G8B8A8_SRGB,
	B8G8R8A8_UNorm,
	B8G8R8A8_SRGB,
	R16G16B16A16_SFloat,
	D32_SFloat,
	D24_UNorm_S8_UInt,

	// ── Single/two-channel float & unorm formats for the modern post-processing chain ─────────
	//
	// Appended (never reordered) so the pre-existing enumerator values, and therefore every
	// serialized blob / cache key that carries one, keep exactly the meaning they had.
	R8_UNorm,      ///< one unorm channel: AO / mask / coverage (1 byte per pixel)
	R16_SFloat,    ///< half-resolution linear depth / SSAO (2 bytes per pixel)
	R32_SFloat,    ///< high-precision linear depth / exposure (4 bytes per pixel)
	R16G16_SFloat, ///< motion vectors / packed normal XY (4 bytes per pixel)

	// ── Unsigned integer colour formats for DATA textures ────────────────────────────────────
	//
	// Appended for exactly the same reason as the block above: every pre-existing enumerator keeps the
	// value it always had, so no serialized blob / pipeline cache key changes meaning.
	//
	// Neither format is a valid `CaptureRgba8` source and neither may be BLENDED (Vulkan forbids
	// blending on an integer attachment); they are the two carriers a data-driven pass needs:
	//   - `R32_UInt`    is the virtual-texture PAGE TABLE entry (`PhysTileX/Y | ResidentMip | Valid`)
	//                   and any other 32-bit packed index table;
	//   - `R32G32_UInt` is the Nanite-style VISIBILITY BUFFER: `r = InstanceId + 1` (`0` = sky / empty),
	//                   `g = (MeshRangeId << 16) | PrimitiveId`.
	// Both are MANDATORY storage-image formats on every Vulkan 1.1 device, so a compute shader can write
	// them and a `usampler2D` can fetch them back on BOTH device tracks.
	R32_UInt,      ///< one `uint32` channel: VT page table / packed index (4 bytes per pixel)
	R32G32_UInt,   ///< two `uint32` channels: visibility buffer `{InstanceId, PackedTri}` (8 bytes per pixel)

	// ── Hardware block-compressed (BCn) colour formats (Wave 2C / W2C.3) ───────────────────
	//
	// Appended for exactly the same reason as every block above: no pre-existing enumerator moves, so
	// no serialized blob / pipeline-cache key / shader permutation changes meaning.
	//
	// These are the four BC formats the virtual-texture physical pool (W2C.4) uploads DIRECTLY instead
	// of expanding the already-cooked bytes into RGBA8. Their addressing unit is a 4x4 TEXEL BLOCK, not
	// a pixel, which is the one fact a consumer must not get wrong:
	//
	// | format | Vulkan `VkFormat`               | bytes / 4x4 block | channels            |
	// |--------|---------------------------------|-------------------|---------------------|
	// | BC1    | `VK_FORMAT_BC1_RGBA_UNORM_BLOCK`| 8                 | RGB + 1-bit alpha   |
	// | BC1srgb| `VK_FORMAT_BC1_RGBA_SRGB_BLOCK` | 8                 | RGB + 1-bit alpha   |
	// | BC5    | `VK_FORMAT_BC5_UNORM_BLOCK`     | 16                | two-channel (nm XY) |
	// | BC7    | `VK_FORMAT_BC7_UNORM_BLOCK`     | 16                | RGBA, 8 modes       |
	//
	// The upload contract follows from that table and nowhere else: a `Width x Height` upload consumes
	// `ceil(Width / 4) * ceil(Height / 4) * BytesPerBlock` bytes, so a 136x136 BC1 texture is
	// `34 * 34 * 8 = 9,248` bytes — NOT `136 * 136 * 8`. The backend owns that arithmetic
	// (`GetFormatLinearSize` in the private layer) and REJECTS a span that is one byte short, so a
	// consumer notices a wrong size at upload time instead of sampling a corrupt texture.
	//
	// @note Legality is a DEVICE property, reported as `FRHICapabilities::bTextureCompressionBC`
	//       (`VkPhysicalDeviceFeatures::textureCompressionBC`). A consumer must test that bit before it
	//       creates one of these textures; the backend additionally rejects the creation when the
	//       feature is off rather than letting `vmaCreateImage` fail inside the driver.
	// @note Neither BC format is a valid `CaptureRgba8` source and neither may be a colour attachment:
	//       they are sampled / transfer formats, which is exactly what a resident compressed page is.
	BC1_UNorm,
	BC1_SRGB,
	BC5_UNorm,
	BC7_UNorm,
};

/// @brief Texture usage bitmask (`operator|` / `HasFlag` supported).
enum class ERHITextureUsage : std::uint32_t
{
	None                   = 0,
	ColorAttachment        = 1u << 0,
	DepthStencilAttachment = 1u << 1,
	Sampled                = 1u << 2,
	TransferSrc            = 1u << 3,
	TransferDst            = 1u << 4,

	/// @brief A SHADER-WRITABLE image (`VK_IMAGE_USAGE_STORAGE_BIT`, `layout = GENERAL` at use time).
	/// @note A storage image is bound through `BindStorageTexture` into one of the Set 0 storage-image
	///       slots (`binding = KStorageImageBindingBase + i`, i.e. 20..23 by default) and is transitioned
	///       with `TransitionTexture(..., ERHITextureState::StorageWrite)` before the dispatch.
	Storage                = 1u << 5,
};

[[nodiscard]] constexpr ERHITextureUsage operator|(ERHITextureUsage Lhs, ERHITextureUsage Rhs) noexcept
{
	return static_cast<ERHITextureUsage>(static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(ERHITextureUsage Value, ERHITextureUsage Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief Buffer usage bitmask (`operator|` / `HasFlag` supported).
enum class ERHIBufferUsage : std::uint32_t
{
	None        = 0,
	Vertex      = 1u << 0,
	Index       = 1u << 1,
	Uniform     = 1u << 2,
	Storage     = 1u << 3,
	TransferSrc = 1u << 4,
	TransferDst = 1u << 5,
	/// @brief Indirect draw / dispatch argument buffer (`VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT`).
	Indirect    = 1u << 6,
};

[[nodiscard]] constexpr ERHIBufferUsage operator|(ERHIBufferUsage Lhs, ERHIBufferUsage Rhs) noexcept
{
	return static_cast<ERHIBufferUsage>(static_cast<std::uint32_t>(Lhs) | static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr bool HasFlag(ERHIBufferUsage Value, ERHIBufferUsage Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0 && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief Where a resource lives / who may touch it.
enum class ERHIMemoryUsage : std::uint8_t
{
	GpuOnly = 0,
	CpuToGpu, // host-visible staging / per-slot dynamic upload ring
	GpuToCpu, // readback
};

/// @brief The built-in sampler states.
///
/// The backend owns exactly ONE shared sampler object per value (created with the device, destroyed
/// with it), so a consumer never creates or destroys a sampler: it names one of these and the recording
/// path binds the shared object. The set is deliberately tiny and CLOSED — a closed enum is what keeps
/// `vulkan.h` out of this header while still covering every mode a 2D-texture consumer needs.
///
/// @note The first four values are frozen (`0..3`): they are the state every pre-existing pipeline
///       already binds. The two anisotropic states were APPENDED so a trilinear-mipped ground / decal
///       / particle texture can request `maxAnisotropy = 8` without moving an old enumerator.
///       Anisotropy is a DEVICE FEATURE: when `samplerAnisotropy` is unavailable the backend silently
///       falls back to the matching isotropic state (`LinearRepeat` / `LinearClamp`), so a consumer may
///       request it unconditionally on both tiers.
enum class ERHISamplerType : std::uint8_t
{
	LinearRepeat      = 0, ///< bilinear min/mag + repeat addressing (tiling textures; the default)
	LinearClamp       = 1, ///< bilinear min/mag + clamp-to-edge (screen-space / atlas lookups)
	NearestRepeat     = 2, ///< point sampling + repeat (palette / data textures)
	NearestClamp      = 3, ///< point sampling + clamp-to-edge (exact texel fetches)
	LinearRepeatAniso = 4, ///< bilinear + anisotropic filtering (8x, capped by the device) + repeat
	LinearClampAniso  = 5, ///< bilinear + anisotropic filtering (8x, capped by the device) + clamp
};

/// @brief Texture state used by `IRHICommandList::TransitionTexture`.
enum class ERHITextureState : std::uint8_t
{
	Undefined = 0,
	ColorAttachment,
	DepthStencilAttachment,
	ShaderRead,
	TransferSrc,
	TransferDst,
	Present,

	/// @brief Shader READ + WRITE access in `VK_IMAGE_LAYOUT_GENERAL` (`ERHITextureUsage::Storage`).
	///
	/// This is the only state a storage image may be bound in: a compute shader that
	/// writes `imageStore(...)` needs GENERAL, and the barrier that reaches it must synchronize against
	/// `VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT` (the Synchronization2 spelling, exactly as
	/// every other state in the table).
	StorageWrite,
};

/// @brief Buffer state used by `IRHICommandList::BufferBarrier`.
///
/// Buffers have no layout, but they DO need a stage/access dependency: a compute shader that wrote an
/// SSBO must be synchronized against the `vkCmdCopyBuffer` that reads it, or the copy may observe stale
/// bytes on tile-based hardware. Every entry carries the Vulkan 1.3 Synchronization2
/// stage/access spelling, so `BufferBarrier` is a single unconditional call.
enum class ERHIBufferState : std::uint8_t
{
	Undefined        = 0,
	TransferDst      = 1,
	TransferSrc      = 2,
	ShaderRead       = 3,
	StorageReadWrite = 4,
	VertexInput      = 5,
	IndexInput       = 6,
	UniformRead      = 7,
	/// @brief Read by the indirect command processor (`VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT` / `INDIRECT_COMMAND_READ`).
	IndirectRead     = 8,
};

enum class ERHILoadOp : std::uint8_t
{
	Load = 0,
	Clear,
	DontCare,
};

enum class ERHIStoreOp : std::uint8_t
{
	Store = 0,
	DontCare,
};

enum class ERHICullMode : std::uint8_t
{
	None = 0,
	Back,
	Front,
};

enum class ERHIFrontFace : std::uint8_t
{
	CounterClockwise = 0,
	Clockwise,
};

enum class ERHICompareOp : std::uint8_t
{
	Always = 0,
	Less,
	LessOrEqual,
	Greater,
	GreaterOrEqual,
};

enum class ERHIVertexFormat : std::uint8_t
{
	Float2 = 0,
	Float3,
	Float4,
	UInt32,
	/// @brief Four `UNORM16` channels (8 B). A GPU-driven pool stores object-space positions as
	///        `(x, y, z, pad)` normalized into the mesh's own AABB, which keeps a 20 m mesh at sub-millimetre
	///        precision for a quarter of a `Float3` stream's bandwidth.
	UNorm16x4,
	/// @brief Two `SNORM16` channels (4 B) -- the canonical octahedral unit-normal encoding.
	SNorm16x2,
	/// @brief Two `UNORM16` channels (4 B) -- half-precision-equivalent UVs at full 16-bit uniformity.
	UNorm16x2,
	/// @brief Two IEEE-754 binary16 channels (4 B, `VK_FORMAT_R16G16_SFLOAT`).
	///
	/// APPENDED (its numeric value is new, so no existing pipeline / vertex layout changes). It exists for
	/// UVs that TILE: `UNorm16x2` can only express `[0, 1]`, so a floor whose UVs span `[-3.98, +4.46]`
	/// was clamped to the border texel and read back as a clamp-to-edge smear. A binary16 pair keeps the
	/// 4-byte stride (so a 16-byte visibility vertex stays 16 B) while carrying `[-65504, +65504]`.
	Half2,
};

/// @brief The color-blending recipe a graphics pipeline's single color attachment uses.
///
/// A closed enum on purpose: the four states an effects-heavy FPS actually needs (opaque geometry,
/// straight-alpha particles / UI, additive fire / muzzle flash / rain streaks, premultiplied smoke) are
/// a property of the MATERIAL, so they belong next to the pipeline description instead of being
/// re-derived by every feature from a pair of boolean flags.
///
/// @note `Opaque` is the default and keeps the pre-existing `One / Zero` behaviour, so a pipeline that
///       never sets `BlendMode` hashes and renders exactly as it did before this enum existed.
enum class ERHIBlendModeType : std::uint8_t
{
	Opaque             = 0, ///< One / Zero (blend disabled)
	AlphaBlend         = 1, ///< SrcAlpha / OneMinusSrcAlpha (alpha: One / OneMinusSrcAlpha)
	Additive           = 2, ///< One / One (emissive fire, muzzle flash, rain, streaks)
	PremultipliedAlpha = 3, ///< One / OneMinusSrcAlpha (premultiplied smoke / lit particles)
	/// @brief `DstColor / Zero` on colour (`Zero / One` on alpha): the hardware MULTIPLIES the frame.
	///
	/// This is UE's `BLEND_Modulate` (`EBlendMode::BLEND_Modulate`): the source is a per-channel
	/// ABSORPTION, not a colour to composite. A wet-floor puddle authored as `Color = 0.7` means "the
	/// floor under me is 30 % darker", never "paint 70 % white over the floor". Straight alpha blending
	/// cannot express that -- it lerps TOWARDS the source colour, so a `0.7` grey decal covered with a
	/// coverage mask BRIGHTENS a dark floor and turns every puddle into a white powder patch. The
	/// multiply recipe is the only one whose `Opacity = 0` is the identity (`dst * 1`) and whose
	/// `Opacity = 1` is the authored absorption (`dst * 0.7`), so the yellow lane lines below a puddle
	/// stay visible instead of being composited away.
	Modulate           = 4,
};

// ── Sizes / copy regions ────────────────────────────────────────────────────────────────────

struct FRHIExtent2D
{
	std::uint32_t Width  = 0;
	std::uint32_t Height = 0;
};

/// @brief 3D extent. `{1, 1, 1}` is the right default for a TEXTURE DESC (one texel, one layer).
struct FRHIExtent3D
{
	std::uint32_t Width  = 1;
	std::uint32_t Height = 1;
	std::uint32_t Depth  = 1;
};

struct FRHIOffset3D
{
	std::int32_t X = 0;
	std::int32_t Y = 0;
	std::int32_t Z = 0;
};

/// @brief Texture copy region.
/// @warning `Extent` MUST default to `{0, 0, 0}` — never inherit `FRHIExtent3D`'s `{1, 1, 1}` default!
///          `{0, 0, 0}` means "the whole mip extent"; inheriting `{1, 1, 1}` silently uploads ONE texel
///          (that bug produced a grey screen with every draw issued correctly and zero validation
///          errors, so the zero default is a hard interface requirement, not a style choice).
struct FRHITextureCopyRegion
{
	std::uint32_t MipLevel       = 0;
	std::uint32_t BaseArrayLayer = 0;
	std::uint32_t LayerCount     = 1;
	FRHIOffset3D  SrcOffset      = { 0, 0, 0 };
	FRHIOffset3D  DstOffset      = { 0, 0, 0 };
	FRHIExtent3D  Extent         = { 0, 0, 0 }; // 0,0,0 = whole mip extent
};

// ── Resource / pipeline descriptors ─────────────────────────────────────────────────────────

struct FRHIBufferDesc
{
	std::uint64_t    SizeBytes = 0;
	ERHIBufferUsage  Usage     = ERHIBufferUsage::None;
	ERHIMemoryUsage  Memory    = ERHIMemoryUsage::GpuOnly;
	std::string_view DebugName;
};

/// @brief The dimensionality of a texture the RHI creates natively.
///
/// A closed enum, and every value after `Texture2D` is APPENDED, so a 2D texture that never sets
/// `FRHITextureDesc::Dimension` keeps exactly the image, view and upload behaviour it always had.
enum class ERHITextureDimension : std::uint8_t
{
	Texture2D   = 0, ///< `VK_IMAGE_TYPE_2D`, one array layer (the historical default)
	Texture3D   = 1, ///< `VK_IMAGE_TYPE_3D`, `extent.depth = Desc.Depth`, `VK_IMAGE_VIEW_TYPE_3D`
	TextureCube = 2, ///< `VK_IMAGE_TYPE_2D` + CUBE_COMPATIBLE, 6 layers, `VK_IMAGE_VIEW_TYPE_CUBE`
};

struct FRHITextureDesc
{
	std::uint32_t      Width     = 1;
	std::uint32_t      Height    = 1;
	std::uint32_t      MipLevels = 1;
	ERHIFormat         Format    = ERHIFormat::R8G8B8A8_UNorm;
	ERHITextureUsage   Usage     = ERHITextureUsage::ColorAttachment;
	std::string_view   DebugName;

	/// @brief Depth of a 3D texture (`1` for every 2D / cube texture).
	///
	/// Appended with a default so the pre-existing 2D aggregates are untouched; a 3D upload resolves
	/// `max(1, Depth >> Mip)` for the `Extent.Depth == 0` ("whole mip") convention.
	std::uint32_t      Depth     = 1;

	/// @brief `Texture2D` / `Texture3D` / `TextureCube` — see `ERHITextureDimension`.
	///
	/// A cube texture must be square (`Width == Height`), `Depth == 1`, gets
	/// `VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT` and `arrayLayers = 6`; a 3D texture carries
	/// `extent.depth = Depth` and `arrayLayers = 1`.
	ERHITextureDimension Dimension = ERHITextureDimension::Texture2D;
};

struct FRHIVertexAttribute
{
	std::uint32_t    Location = 0;
	std::uint32_t    Binding  = 0;
	ERHIVertexFormat Format   = ERHIVertexFormat::Float3;
	std::uint32_t    Offset   = 0;
};

struct FRHIVertexBinding
{
	std::uint32_t Binding     = 0;
	std::uint32_t Stride      = 0;
	bool          bPerInstance = false;
};

/// @brief Number of Set 0 uniform-buffer slots (`binding = 0 .. KMaxUniformBindings - 1`).
///
/// All tiers share this single convention: a worker-local transient `VkDescriptorPool` allocates and
/// binds the set, so the upper layer never touches a descriptor-set / layout / pool triple. It exists
/// because a 3D draw's `ViewProj + Model + BaseColor + LightDir` exceeds the 128-byte push-constant
/// floor that Vulkan 1.3 Core hardware guarantees.
inline constexpr std::uint32_t KMaxUniformBindings = 4;

/// @brief Number of Set 0 sampled-texture slots (`binding = KMaxUniformBindings + 0 .. + 7`, i.e. 4..11).
///
/// ONE convention across every tier, exactly like `KMaxUniformBindings`: the sampled images live in the
/// SAME Set 0, immediately after the uniform slots, so a pass binds a single descriptor set and the
/// upper layer never has to know about set indices. `BindSampledTexture(Binding, ...)` takes the
/// `0 .. KMaxSampledTextureBindings - 1` slot index, NOT the raw GLSL binding.
/// @note Eight slots (not four) because a modern lit surface needs albedo + normal + ORM + emissive +
///       a shadow map + an SSAO / linear-depth pair + one spare, and the whole Set 0 table still fits
///       inside the Vulkan 1.3 guaranteed `maxPerStageDescriptorSamplers` floor of 16.
inline constexpr std::uint32_t KMaxSampledTextureBindings = 8;

/// @brief Number of Set 0 STORAGE-BUFFER slots (`binding = 12 .. 19`).
///
/// The four Set 0 groups are fixed and never overlap, so a shader's `layout(set = 0, binding = N)` is a
/// pure arithmetic function of the group and the slot index — no reflection, no per-pipeline manifest:
///
/// | group                | bindings | slot index range                   |
/// |----------------------|----------|------------------------------------|
/// | `UniformBuffer`      | 0 .. 3   | `0 .. KMaxUniformBindings-1`       |
/// | `CombinedImageSampler`| 4 .. 11 | `0 .. KMaxSampledTextureBindings-1`|
/// | `StorageBuffer`      | 12 .. 19 | `0 .. KMaxStorageBufferBindings-1` |
/// | `StorageImage`       | 20 .. 23 | `0 .. KMaxStorageImageBindings-1`  |
///
/// The whole table is 24 bindings, which stays inside the Vulkan 1.3 guaranteed per-stage floor
/// (`maxPerStageDescriptorStorageBuffers >= 8`) that both device tracks must honour, and leaves the
/// 16-sampler / 4-storage-image floors untouched (the `CombinedImageSampler` and `StorageImage` groups
/// did not grow; only the storage-buffer group did).
/// @note Eight storage-buffer slots (not four) because the clustered-forward lighting path must bind
///       instance table + mesh ranges + material table + light table + the froxel light grid + its
///       counters in ONE Set 0, which four slots cannot hold. Growing the group shifts every
///       storage-IMAGE binding from `16 .. 19` to `20 .. 23`; that migration is authoritative here and
///       no shader may hard-code the old numbers (`KStorageImageBindingBase + i` is the only spelling).
inline constexpr std::uint32_t KMaxStorageBufferBindings = 8;

/// @brief Number of Set 0 STORAGE-IMAGE slots (`binding = 20 .. 23`).
inline constexpr std::uint32_t KMaxStorageImageBindings = 4;

/// @brief First `binding` of the Set 0 storage-buffer group (`12`).
inline constexpr std::uint32_t KStorageBufferBindingBase =
	KMaxUniformBindings + KMaxSampledTextureBindings;

/// @brief First `binding` of the Set 0 storage-image group (`20`).
inline constexpr std::uint32_t KStorageImageBindingBase =
	KStorageBufferBindingBase + KMaxStorageBufferBindings;

/// @brief Highest Set 0 binding any pipeline may declare plus one (`24`), i.e. the layout is bounded.
inline constexpr std::uint32_t KSet0BindingCount =
	KStorageImageBindingBase + KMaxStorageImageBindings;

/// @brief First `binding` of the Set 0 storage-buffer group's SECOND half (`16`).
///
/// The clustered-forward path adds four slots without invalidating the historical `12 .. 15`
/// assignments (instance / mesh ranges / material / light table). Naming the extension base makes the
/// "which slot does the froxel grid own" question a compile-time fact instead of a comment.
inline constexpr std::uint32_t KStorageBufferExtensionBindingBase =
	KStorageBufferBindingBase + 4;

/// @brief Graphics pipeline description (no render-pass / framebuffer objects cross this boundary).
///
/// Depth-only pipelines are legal: `ColorFormat == Unknown && DepthFormat != Unknown` creates a
/// pipeline with NO color attachment (ShadowMap / DepthPrepass). `FragmentSpirv` may then be empty
/// (the depth-only case) or a real fragment stage whose outputs are simply discarded.
/// With both formats Unknown, the pixel shader writes storage resources in a single-sample
/// rendering area. Disable depth testing, writing, bias and blending. Callers check the
/// store/atomic features of each writing stage through GetRHIRasterCapabilities.
struct FRHIGraphicsPipelineDesc
{
	std::span<const std::uint32_t>          VertexSpirv;
	std::span<const std::uint32_t>          FragmentSpirv;
	std::span<const FRHIVertexBinding>      VertexBindings;
	std::span<const FRHIVertexAttribute>    VertexAttributes;
	ERHIFormat                              ColorFormat       = ERHIFormat::R8G8B8A8_UNorm;
	ERHIFormat                              DepthFormat       = ERHIFormat::D32_SFloat;
	std::uint32_t                           PushConstantBytes = 0; // up to 128 bytes (MVP + colour + light)
	std::uint32_t                           UniformBindingCount = 0; // Set 0 slots, 0 .. KMaxUniformBindings

	/// @brief Number of Set 0 sampled-texture slots this pipeline consumes (`0 .. KMaxSampledTextureBindings`).
	///
	/// The shader must declare them as `layout(set = 0, binding = KMaxUniformBindings + i) uniform
	/// sampler2D ...` for `i = 0 .. count - 1`; the backend builds (and caches) the matching Set 0
	/// descriptor-set layout from exactly this pair of counts.
	std::uint32_t                           SampledTextureBindingCount = 0;

	/// @brief Number of Set 0 STORAGE-BUFFER slots this pipeline consumes (`0 .. KMaxStorageBufferBindings`).
	///
	/// The shader declares them as `layout(set = 0, binding = KStorageBufferBindingBase + i) buffer ...`,
	/// so a graphics pass can read a skinning-matrix palette, an instanced transform table or a particle
	/// simulation buffer — the "SSBO in Graphics" capability. Before this field existed the graphics path
	/// hard-coded zero storage buffers and such a pipeline was unreachable.
	std::uint32_t                           StorageBufferBindingCount = 0;

	/// @brief The color-blending recipe (`Opaque` = the pre-existing `One / Zero` behaviour).
	///
	/// This is the authoritative field. `bAlphaBlend` below is kept ONLY as the backward-compatible
	/// spelling: when `BlendMode == Opaque && bAlphaBlend` the result is `AlphaBlend`, otherwise
	/// `BlendMode` wins (so a caller that sets both gets the explicit mode).
	ERHIBlendModeType                       BlendMode         = ERHIBlendModeType::Opaque;

	/// @brief Number of Set 0 STORAGE-IMAGE slots this pipeline consumes (`0 .. KMaxStorageImageBindings`).
	///
	/// Declared as `layout(set = 0, binding = KStorageImageBindingBase + i) uniform image2D ...`. A
	/// graphics pass may write a storage image just as a dispatch does.
	std::uint32_t                           StorageImageBindingCount = 0;

	/// @brief Standard alpha blending: colour `SrcAlpha / OneMinusSrcAlpha`, alpha `One / OneMinusSrcAlpha`.
	/// @note `false` (the default) keeps the opaque `One / Zero` state, so every pre-existing pipeline
	///       keeps both its behaviour and its cache hash. Superseded by `BlendMode`.
	bool                                    bAlphaBlend      = false;

	bool                                    bDepthTest        = true;
	bool                                    bDepthWrite       = true;
	/// @brief Reverse-Z default: `Greater` keeps the NEAR fragment, because near == 1.0 and far == 0.0.
	ERHICompareOp                           DepthCompareOp    = ERHICompareOp::Greater;
	ERHICullMode                            CullMode          = ERHICullMode::Back;
	ERHIFrontFace                           FrontFace         = ERHIFrontFace::CounterClockwise;

	/// @brief Enables the constant + slope-scaled depth bias (ShadowMap acne / decal Z-fighting).
	/// @note Only legal on a pipeline that owns a depth attachment; the backend folds the feature on/off
	///       with `bDepthBias` (a non-zero bias on a depth-less pipeline is ignored by Vulkan anyway).
	bool                                    bDepthBias        = false;
	float                                   DepthBiasConstant = 0.0f;
	float                                   DepthBiasSlope    = 0.0f;

	/// @brief Includes the global Set 1 Bindless sampled-texture table (`layout(set = 1, binding = 0)`).
	/// @note Only legal when `IRHI::GetCapabilities().bBindless` is true; rejected cleanly otherwise.
	bool                                    bUseBindlessSet1  = false;

	/// @brief The OPTIONAL multi-render-target tail: colour attachments 1..N of this pipeline (Gap #1 / 1.3).
	///
	/// `ColorFormat` above is attachment 0 and stays the primary colour target, so every existing single-target
	/// caller keeps its exact pipeline. This span adds the attachments AFTER it, in `location` order: a
	/// gbuffer pass that writes albedo / normal / roughness / emissive is `ColorFormat = R8G8B8A8_UNorm`
	/// plus three extra formats, and the fragment shader's `layout(location = 1..3) out` then really lands in
	/// them.
	///
	/// Semantics, all of which the backend enforces rather than guesses:
	///   * only legal when `ColorFormat != Unknown` (an extra attachment with no attachment 0 is not a shape a
	///     Vulkan dynamic-rendering pipeline can express);
	///   * at most `KMaxExtraColorAttachments` entries (the Vulkan floor is FOUR total colour attachments, and
	///     this engine's capture path is the reason the bound exists at all);
	///   * `ERHIFormat::Unknown` entries are REJECTED, never silently skipped: a caller that mis-sized its array
	///     would otherwise get a pipeline with fewer targets than its shader writes, which is a validation error
	///     at draw time instead of an error here.
	///
	/// The blend state of every extra attachment is the SAME recipe this descriptor asked for (or `Opaque`), and
	/// an integer format folds it to `blendEnable = VK_FALSE` exactly like attachment 0.
	std::span<const ERHIFormat>             ExtraColorFormats{};

	std::string_view                        DebugName;
};

/// @brief How many EXTRA colour attachments `FRHIGraphicsPipelineDesc::ExtraColorFormats` may carry (3).
///
/// Three, not "whatever the device allows": the four-target gbuffer shape is attachment 0 (sqrt(albedo) +
/// opacity) plus albedo / normal / emissive, and bounding it at the documented number is what lets the
/// backend use fixed-size arrays instead of heap-allocating per pipeline.
inline constexpr std::uint32_t KMaxExtraColorAttachments = 3u;

/// @brief Compute pipeline description (dispatch-only: no vertex input, no attachments, no blend state).
///
/// The four binding counts describe this pipeline's Set 0 shape with the SAME slot convention the
/// graphics path uses; the backend builds (and caches) the matching descriptor-set layout from exactly
/// these four numbers, so a compute shader and a graphics pass can share the layout of their common
/// subset instead of each carrying a private descriptor ABI.
struct FRHIComputePipelineDesc
{
	/// @brief SPIR-V words of a `GLSLCompute` stage, compiled for the CURRENT device's shader platform.
	///
	/// The target is decided by the device, not by this struct and not by the shader text: the producer
	/// resolves the platform from the live device tier and hands the matching module in here —
	/// `Vulkan11` -> SPIR-V 1.3, `Vulkan12` -> SPIR-V 1.5. The RHI consumes the module as given: a module
	/// the device's tier cannot consume is an invalid pipeline handle (see
	/// `GetOrCreateComputePipeline`), never a silent downgrade to another target.
	std::span<const std::uint32_t> ComputeSpirv;

	/// @brief Bytes of push-constant data the shader reads (`COMPUTE` stage range starting at offset 0).
	std::uint32_t                  PushConstantBytes = 0;

	// Set 0 slots this pipeline consumes; each count fills the group from its base binding upwards.
	//
	// The four groups are fixed and never overlap, and their bounds are a pure function of the
	// `KMax*` / `K*BindingBase` constants above (`KStorageBufferBindingBase == 12`,
	// `KStorageImageBindingBase == 20`). They are spelled here as those constants, never as literals:
	// growing the storage-buffer group from four to eight slots moved the storage-IMAGE group from
	// `16 .. 19` to `20 .. 23`, and a stale literal is exactly how that migration keeps reading as
	// "still 16" to the next person (this comment did say `12 .. 15` / `16 .. 19`).
	std::uint32_t                  UniformBindingCount        = 0; // binding 0  .. 3
	std::uint32_t                  SampledTextureBindingCount = 0; // binding 4  .. 11
	std::uint32_t                  StorageBufferBindingCount  = 0; // binding 12 .. 19 (`KStorageBufferBindingBase + i`)
	std::uint32_t                  StorageImageBindingCount   = 0; // binding 20 .. 23 (`KStorageImageBindingBase + i`)

	/// @brief Includes the global Set 1 Bindless sampled-texture table (`layout(set = 1, binding = 0)`).
	bool                           bUseBindlessSet1           = false;

	std::string_view               DebugName;
};

/// @brief Layout-compatible with `VkDrawIndexedIndirectCommand` (20 bytes) for GPU-driven draw lists.
struct FRHIDrawIndexedIndirectCommand
{
	std::uint32_t IndexCount    = 0;
	std::uint32_t InstanceCount = 0;
	std::uint32_t FirstIndex    = 0;
	std::int32_t  VertexOffset  = 0;
	std::uint32_t FirstInstance = 0;
};

/// @brief Layout-compatible with `VkDispatchIndirectCommand` (12 bytes) for GPU-driven compute dispatches.
struct FRHIDispatchIndirectCommand
{
	std::uint32_t GroupCountX = 0;
	std::uint32_t GroupCountY = 0;
	std::uint32_t GroupCountZ = 0;
};

static_assert(sizeof(FRHIDrawIndexedIndirectCommand) == 20 && sizeof(FRHIDispatchIndirectCommand) == 12,
	"Indirect command structs must match Vulkan ABI verbatim");

// ── Dynamic rendering attachments ───────────────────────────────────────────────────────────

/// Receipt for one accepted graphics queue batch, including fence-only submissions.
/// Zero Epoch means no GPU submission. Presentation never cancels a submitted batch.
enum class ERHIPresentStatus : std::uint8_t
{
	NotRequested, Skipped, Presented, Suboptimal, OutOfDate, Failed
};

struct FRHIFrameReceipt
{
	std::uint64_t DeviceGeneration = 0;
	std::uint64_t Epoch = 0;
	std::size_t Slot = 0;
	ERHIPresentStatus PresentStatus = ERHIPresentStatus::NotRequested;
};

struct FRHIClearColor
{
	float R = 0.0f;
	float G = 0.0f;
	float B = 0.0f;
	float A = 1.0f;
};

struct FRHIRenderingColorAttachment
{
	FRHITextureHandle Texture;
	ERHILoadOp        LoadOp     = ERHILoadOp::Load;
	ERHIStoreOp       StoreOp    = ERHIStoreOp::Store;
	FRHIClearColor    ClearValue{};
};

struct FRHIRenderingDepthAttachment
{
	FRHITextureHandle Texture;
	ERHILoadOp        LoadOp     = ERHILoadOp::Load;
	ERHIStoreOp       StoreOp    = ERHIStoreOp::Store;
	/// @brief Reverse-Z clear value: `0.0` is the FAR plane (and `1.0` the near plane).
	/// @note A pass that renders with a STANDARD `[0, 1]` projection (e.g. a `MakeOrtho` shadow map)
	///       must set `1.0f` here explicitly, exactly as it must keep `ERHICompareOp::Less`.
	float             ClearDepth = 0.0f;
};

struct FRHIRenderingInfo
{
	FRHIExtent2D                                RenderArea{};
	std::span<const FRHIRenderingColorAttachment> ColorAttachments;
	const FRHIRenderingDepthAttachment*         DepthAttachment = nullptr;
};

// ── Per-pass parallel command recording ─────────────────────────────────────────────────────

/// @brief One command list per pass; recorded lock-free on a `FWorkerPool` thread.
class IRHICommandList
{
public:
	virtual ~IRHICommandList() = default;

	[[nodiscard]] virtual FRHICommandListHandle GetHandle() const noexcept = 0;

	virtual void Begin() = 0;
	virtual void End()   = 0;

	virtual void TransitionTexture(FRHITextureHandle Texture, ERHITextureState OldState, ERHITextureState NewState) = 0;

	virtual void BeginRendering(const FRHIRenderingInfo& Info) = 0;
	virtual void EndRendering()                               = 0;

	virtual void SetViewport(float X, float Y, float Width, float Height,
		float MinDepth = 0.0f, float MaxDepth = 1.0f) = 0;
	virtual void SetScissor(std::int32_t X, std::int32_t Y, std::uint32_t Width, std::uint32_t Height) = 0;

	virtual void BindPipeline(FRHIPipelineHandle Pipeline) = 0;
	virtual void BindVertexBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer, std::uint64_t Offset = 0) = 0;
	virtual void BindIndexBuffer(FRHIBufferHandle Buffer, std::uint64_t Offset = 0, bool bIndex32 = true) = 0;

	/// @brief Binds the Set 0 uniform buffer at `Binding` (`Range == 0` = from `Offset` to the end).
	/// @note Every tier (Desktop / HighEnd) allocates and binds it from this recording
	///       worker's transient `VkDescriptorPool` with zero locks, effective for the following
	///       `Draw` / `DrawIndexed`; the next `BeginFrameSlot` resets the pool for reuse.
	virtual void BindUniformBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0, std::uint64_t Range = 0) = 0;

	/// @brief Binds a sampled 2D texture into the Set 0 slot `Binding` (`0 .. KMaxSampledTextureBindings-1`).
	///
	/// Maps to `layout(set = 0, binding = KMaxUniformBindings + Binding) uniform sampler2D` in the bound
	/// pipeline, using the backend's shared sampler object for `Sampler`.
	/// @note Same recording contract as `BindUniformBuffer`: the deferred descriptor write happens
	///       immediately before the next `Draw` / `DrawIndexed`, effective from that draw onwards.
	/// @note A texture bound to a slot the bound pipeline did not declare is ignored. Re-binding the same
	///       handle is legal but pointless, so the upper layer owns the "bind once, draw many" policy.
	virtual void BindSampledTexture(std::uint32_t Binding, FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;

	virtual void PushConstants(FRHIPipelineHandle Pipeline, std::uint32_t Offset, std::uint32_t SizeBytes,
		const void* Data) = 0;

	virtual void Draw(std::uint32_t VertexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstVertex = 0, std::uint32_t FirstInstance = 0) = 0;
	virtual void DrawIndexed(std::uint32_t IndexCount, std::uint32_t InstanceCount = 1,
		std::uint32_t FirstIndex = 0, std::int32_t VertexOffset = 0, std::uint32_t FirstInstance = 0) = 0;

	/// @brief GPU-driven indexed draw (`vkCmdDrawIndexedIndirect`).
	/// @param Stride Byte stride between consecutive `FRHIDrawIndexedIndirectCommand` entries (default 20).
	virtual void DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		std::uint32_t DrawCount, std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) = 0;

	/// @brief GPU-driven variable-count indexed draw (`vkCmdDrawIndexedIndirectCount`).
	/// @param CountBuffer Buffer holding one `uint32_t` draw count at `CountOffset` (must have `Indirect` usage).
	virtual void DrawIndexedIndirectCount(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		FRHIBufferHandle CountBuffer, std::uint64_t CountOffset, std::uint32_t MaxDrawCount,
		std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) = 0;

	// ── Compute ────────────────────────────────────────────────────────────────────────────

	/// @brief Binds a compute pipeline (`VK_PIPELINE_BIND_POINT_COMPUTE`) and resets the deferred Set 0
	///        bindings, exactly like `BindPipeline` does for the graphics bind point.
	virtual void BindComputePipeline(FRHIComputePipelineHandle Pipeline) = 0;

	/// @brief Binds a storage buffer into the Set 0 slot `Binding` (`0 .. KMaxStorageBufferBindings-1`).
	///
	/// Maps to `layout(set = 0, binding = KStorageBufferBindingBase + Binding) buffer` and works on BOTH
	/// bind points: a graphics pass may read/write an SSBO just as a compute dispatch does. `Range == 0`
	/// means "from `Offset` to the end of the buffer".
	/// @note Deferred, like every other Set 0 binding: the descriptor write happens immediately before
	///       the next `Draw` / `DrawIndexed` / `Dispatch`.
	virtual void BindStorageBuffer(std::uint32_t Binding, FRHIBufferHandle Buffer,
		std::uint64_t Offset = 0, std::uint64_t Range = 0) = 0;

	/// @brief Binds a storage IMAGE into the Set 0 slot `Binding` (`0 .. KMaxStorageImageBindings-1`).
	///
	/// Maps to `layout(set = 0, binding = KStorageImageBindingBase + Binding) uniform image2D`. The bound
	/// image must be in `ERHITextureState::StorageWrite` (`VK_IMAGE_LAYOUT_GENERAL`) for the dispatch, and
	/// the texture must have been created with `ERHITextureUsage::Storage`.
	///
	/// @note Equivalent to `BindStorageTextureMip(Binding, Texture, 0)`: a multi-mip storage texture binds
	///       its MIP 0 view, because Vulkan forbids a `STORAGE_IMAGE` descriptor from pointing at a view
	///       with `levelCount > 1`.
	virtual void BindStorageTexture(std::uint32_t Binding, FRHITextureHandle Texture) = 0;

	/// @brief Binds ONE MIP LEVEL of a storage image into the Set 0 slot `Binding`.
	///
	/// This is what a compute downsample / upsample / blur chain needs: the shader writes mip `MipLevel`
	/// while mip 0 (and every other level) stays sampleable through the texture's full-mip view. The
	/// backend creates and caches the single-level `VkImageView` when the texture is created, so the
	/// recording path stays lock-free.
	/// @param MipLevel `0 .. MipLevels-1`. Silently ignored (with a log line) when out of range.
	virtual void BindStorageTextureMip(std::uint32_t Binding, FRHITextureHandle Texture,
		std::uint32_t MipLevel) = 0;

	/// @brief `vkCmdPushConstants` for the COMPUTE stage only.
	virtual void PushComputeConstants(FRHIComputePipelineHandle Pipeline, std::uint32_t Offset,
		std::uint32_t SizeBytes, const void* Data) = 0;

	/// @brief Dispatches `GroupCountX * GroupCountY * GroupCountZ` workgroups (flushes Set 0 first).
	virtual void Dispatch(std::uint32_t GroupCountX, std::uint32_t GroupCountY = 1,
		std::uint32_t GroupCountZ = 1) = 0;

	/// @brief GPU-driven indirect compute dispatch (`vkCmdDispatchIndirect`).
	virtual void DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset = 0) = 0;

	// ── Explicit buffer synchronization / copies ───────────────────────────────────────────

	/// @brief Records one buffer stage/access dependency (`OldState -> NewState`).
	///
	/// Buffers carry no image layout, so the ONLY thing this records is the execution+memory dependency:
	/// Synchronization2 (`VkBufferMemoryBarrier2` + `vkCmdPipelineBarrier2`), always. One state table
	/// feeds it, so a compute write followed by a transfer read is correct with the same call.
	virtual void BufferBarrier(FRHIBufferHandle Buffer, ERHIBufferState OldState,
		ERHIBufferState NewState) = 0;

	/// @brief `vkCmdCopyBuffer(Src, Dst, 1, {SrcOffset, DstOffset, SizeBytes})`.
	/// @note The caller owns the barriers on both sides (`BufferBarrier`): a copy whose source was just
	///       written by a dispatch needs `StorageReadWrite -> TransferSrc` first.
	virtual void CopyBuffer(FRHIBufferHandle Src, FRHIBufferHandle Dst, std::uint64_t SizeBytes,
		std::uint64_t SrcOffset = 0, std::uint64_t DstOffset = 0) = 0;

	/// @brief `vkCmdFillBuffer(Dst, Offset, SizeBytes, Data)` — fills a 4-byte-aligned range with `Data`.
	/// @param SizeBytes `0` means `VK_WHOLE_SIZE` (from `Offset` to the end of `Dst`).
	/// @note Must be recorded OUTSIDE a render pass; `Dst` needs `TransferDst` usage and barrier.
	virtual void FillBuffer(FRHIBufferHandle Dst, std::uint64_t Offset, std::uint64_t SizeBytes,
		std::uint32_t Data) = 0;

	// ── Texture mip chain / blit ───────────────────────────────────────────────────────────

	/// @brief Generates mip levels `1 .. MipLevels-1` from mip 0 with a linear `vkCmdBlitImage` chain.
	///
	/// Per-level contract (the ONLY way this is correct): every barrier names exactly ONE mip level.
	/// `mip i-1` is `TRANSFER_SRC` when it is blitted and `TRANSFER_DST` before that, so a single
	/// `VK_REMAINING_MIP_LEVELS` transition would be a layout mismatch on the level that is read and
	/// written in the same step — the Validation Layer reports exactly that as an error, which is why
	/// this call records one `VkImageMemoryBarrier` per level instead of one per texture.
	///
	/// Sequence: `mip 0: CurrentState -> TransferDst` (skipped when already there),
	/// `mip 1..N-1: Undefined -> TransferDst`, then for `i = 1..N-1`:
	/// `i-1: TransferDst -> TransferSrc`, blit `i-1 -> i`, `i-1: TransferSrc -> FinalState`;
	/// finally `N-1: TransferDst -> FinalState`.
	///
	/// @param CurrentState The layout of MIP 0 on entry (mips `1..N-1` are treated as `Undefined`).
	/// @param FinalState   The layout EVERY mip is left in on return.
	/// @note The texture must have been created with `TransferSrc | TransferDst` and `MipLevels > 1`.
	///       A `MipLevels <= 1` texture only gets one `CurrentState -> FinalState` transition.
	/// @note Barriers are always Synchronization2 (`vkCmdPipelineBarrier2`).
	virtual void GenerateMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState = ERHITextureState::TransferDst,
		ERHITextureState FinalState   = ERHITextureState::ShaderRead) = 0;

	/// @brief Linearly (or point) blits the FULL mip 0 of `Src` into the FULL mip 0 of `Dst`.
	///
	/// Supports different extents (the filter does the scaling), which is what a half-resolution AO /
	/// linear-depth / bloom target needs. It records a bare `vkCmdBlitImage`: the caller owns the
	/// `TransferSrc` / `TransferDst` states on both sides.
	/// @param bLinearFilter `true` = `VK_FILTER_LINEAR` (resampled), `false` = `VK_FILTER_NEAREST`.
	virtual void BlitTexture(FRHITextureHandle Src, FRHITextureHandle Dst, bool bLinearFilter = true) = 0;

	// ── GPU timestamps ─────────────────────────────────────────────────────────────────────

	/// @brief `vkCmdResetQueryPool` on the CURRENT slot's timestamp pool (`First .. First+Count-1`).
	///
	/// @warning The reset is recorded into the command buffer (`vkCmdResetQueryPool`) rather than issued
	///          from the host, so it is ordered with the frame's other work and needs no extra host
	///          synchronization.
	/// @note Must be recorded OUTSIDE a render pass (it is: the RDG writes it at the head of the frame's
	///       first command list, before any dynamic-rendering scope is opened).
	virtual void ResetTimestampQueries(std::uint32_t First, std::uint32_t Count) = 0;

	/// @brief `vkCmdWriteTimestamp` into the CURRENT slot's timestamp pool at `QueryIndex`.
	/// @param bBottomOfPipe `true` writes the timestamp once every previously recorded command in the
	///        stream completed (the END of a pass); `false` writes it as early as possible (the START).
	/// @note Each write needs a reset earlier in this batch's submission order. Submit no
	/// timestamp commands if the graphics queue lacks timestamp support.
	virtual void WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe) = 0;

	// ── Asynchronous (frame-recorded) buffer -> texture upload ────────────────────────────
	//
	// Appended at the END of this class on purpose: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it, and every already-built plugin that holds an
	// `IRHICommandList*` (RDG / render features) would then dispatch into the wrong body.

	/// @brief Records `vkCmdCopyBufferToImage` into the frame's command list (NON-BLOCKING, zero WaitIdle).
	///
	/// This is the partial-update primitive the virtual-texture / virtual-geometry streaming paths need:
	/// a `.mvtex` tile or a Nanite page is read from disk into a `CpuToGpu` staging buffer and copied into
	/// ONE sub-rectangle of one mip of a resident atlas image, entirely inside the frame that wants it.
	///
	/// Unlike `IRHI::UploadTexture` (a blocking one-shot: transient staging, submit, fence wait) this call
	/// ONLY records a transfer command. It never submits, never waits and therefore never increments
	/// `IRHI::GetBlockingUploadCount()` — the observable a steady-state streaming frame is asserted against.
	///
	/// @param Src             Buffer holding the tightly packed source rows. Needs `TransferSrc` usage.
	/// @param Dst             Destination texture. Needs `TransferDst` usage.
	/// @param Region          `MipLevel` selects the level; `Extent == {0,0,0}` resolves to the FULL extent
	///                        of that mip (`max(1, Width >> Mip)` x `max(1, Height >> Mip)` x
	///                        `max(1, Depth >> Mip)` for a 3D texture, `1` otherwise) — never one texel.
	///                        `DstOffset` places a smaller extent inside the mip, including `Z` for a
	///                        `Texture3D`. `BaseArrayLayer` / `LayerCount` select cube faces (`0..5`).
	/// @param SrcBufferOffset Byte offset of the first source texel inside `Src` (texel-aligned).
	///
	/// @note Caller owns the barriers: the image must already be in `TRANSFER_DST_OPTIMAL`
	///       (`TransitionTexture(..., ERHITextureState::TransferDst)`) and must be transitioned back to
	///       the state the next consumer reads it in. A `Src` that a dispatch wrote needs a
	///       `BufferBarrier(..., ERHIBufferState::TransferSrc)` first.
	/// @note Must be recorded OUTSIDE a render pass (`vkCmdCopyBufferToImage` is a transfer command).
	/// @note Rejected (one log line, nothing recorded) on: not recording, inside a render pass, a stale
	///       handle, a format that is not CPU-copyable (e.g. depth), a mip / extent / offset out of range,
	///       or `SrcBufferOffset + CopyBytes > Src.Size`.
	virtual void CopyBufferToTexture(FRHIBufferHandle Src, FRHITextureHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t SrcBufferOffset = 0) = 0;

	/// @brief Records `vkCmdCopyImageToBuffer` into the frame's command list (NON-BLOCKING, zero WaitIdle).
	///
	/// The readback mirror of `CopyBufferToTexture`: copies a mip sub-rectangle of `Src` into a host-visible
	/// `GpuToCpu` (or device-local) `Dst` buffer inside the frame's own submission. After the frame's epoch
	/// completes (`IRHI::IsFrameEpochComplete`), the caller reads `Dst` via `IRHI::ReadbackBuffer` (which
	/// hits the persistently mapped fast path for `GpuToCpu` with ZERO blocking readback / ZERO WaitIdle).
	///
	/// @param Src             Source texture. Needs `ERHITextureUsage::TransferSrc` and must already be in
	///                        `ERHITextureState::TransferSrc` (`VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL`).
	/// @param Dst             Destination buffer. Needs `ERHIBufferUsage::TransferDst`.
	/// @param Region          `MipLevel` selects the level; `Extent == {0,0,0}` resolves to the FULL extent
	///                        of that mip (`max(1, Width >> Mip)` x `max(1, Height >> Mip)` x
	///                        `max(1, Depth >> Mip)` for a 3D texture, `1` otherwise).
	///                        `DstOffset` is reused as the source image offset `(X, Y, Z)` inside that mip.
	/// @param DstBufferOffset Byte offset inside `Dst` (must be a multiple of the format's bytes-per-pixel).
	///
	/// @note Caller owns the barriers on both sides (`TransitionTexture(..., TransferSrc)` before and restoring
	///       after; optional `BufferBarrier` if a GPU stage consumes `Dst`).
	/// @note Must be recorded OUTSIDE a render pass. Never submits, never waits, never bumps `GetReadbackCount()`.
	virtual void CopyTextureToBuffer(FRHITextureHandle Src, FRHIBufferHandle Dst,
		const FRHITextureCopyRegion& Region = {}, std::uint64_t DstBufferOffset = 0) = 0;

	/// True between a successful Begin and End and after successful End. Errors are
	/// sticky for this acquisition. A valid Begin/End pair with no commands is legal.
	[[nodiscard]] virtual bool IsRecordingValid() const noexcept = 0;
	/// Allows the pass to abort the batch on failure outside an RHI command.
	virtual void FailRecording() noexcept = 0;
};

// ── Persistent pipeline cache container (Wave 2C / W2C.3) ──────────────────────────────────

/// @brief First half of the 8-byte pipeline-cache container magic (`'M' 'A' 'H' 'O'`, little-endian).
///
/// The container `IRHI::SavePipelineCacheBytes` produces starts with these eight bytes, so a file that
/// does not begin with `"MAHOCACH"` is rejected before a single byte reaches the driver.
inline constexpr std::uint32_t KPipelineCacheMagic0 = 0x4D41484Fu; // 'M''A''H''O'
/// @brief Second half of the magic (`'C' 'A' 'C' 'H'`).
inline constexpr std::uint32_t KPipelineCacheMagic1 = 0x43414348u; // 'C''A''C''H'

/// @brief Container version of everything after the magic (`FRHIPipelineCacheHeader` layout).
///
/// Version history. A load accepts EXACTLY the value below — never "a compatible neighbour":
///
/// | version | layout                                                                          |
/// |---------|---------------------------------------------------------------------------------|
/// | `1`     | 32-byte header + the raw `vkGetPipelineCacheData` payload                        |
/// | `2`     | version 1 **plus** the trailing `PSOKeySet` section (`FRHIPipelineCacheKeySectionHeader` + `KeyCount` 64-bit keys) |
///
/// @note A **version-1 file is REJECTED**, not read as "a v2 file whose key set happens to be empty".
///       From version 2 on the section is mandatory, so an old file would have to be guessed at — and
///       guessing is exactly the silent drift this whole container exists to prevent. The rejection is
///       a log line + `false`, never a fatal error: an unreadable cache simply recompiles its PSOs.
inline constexpr std::uint16_t KPipelineCacheVersion = 2u;

/// @brief `sizeof(FRHIPipelineCacheHeader)` — the exact offset the `VkPipelineCache` payload starts at.
/// @note 外部格式/external byte format: the `.mpsoc` container header as written; `sizeof` equality asserted below.
inline constexpr std::uint32_t KPipelineCacheHeaderBytes = 32u;

/// @brief Magic of the trailing `PSOKeySet` section (`'P' 'S' 'O' 'K'`, little-endian).
///
/// The container is `header | payload | section-header | KeyCount * 8-byte key`, and this magic is what
/// makes "the section is missing" a rejection instead of a silent "there were no keys".
/// @note This constant is the string read LITTLE-endian (`0x4B4F5350`), so the bytes in the file literally
///       spell `PSOK` in a hex dump. (The `MAHO`/`CACH` magic predates this and is spelled BIG-endian as a
///       NUMBER, i.e. `0x4D41484F`; that is a historical spelling only, and the two are never compared with
///       each other, so nothing here "normalizes" it — changing it would break every existing file.)
inline constexpr std::uint32_t KPipelineCacheKeySectionMagic = 0x4B4F5350u; // 'P''S''O''K'

/// @brief Version of the `PSOKeySet` section layout (independent of the container version).
inline constexpr std::uint16_t KPipelineCacheKeySectionVersion = 1u;

/// @brief `sizeof(FRHIPipelineCacheKeySectionHeader)` -- the exact offset the key array starts at.
///
/// EXTERNAL BYTE FORMAT: this is the layout of a file section header, not a C++ record that is handed
/// to the GPU. The struct below is written and read verbatim, so the number is part of the on-disk
/// contract (and is pinned by the `static_assert` right after the struct).
inline constexpr std::uint32_t KPipelineCacheKeySectionHeaderBytes = 16u;

/// @brief The 16-byte header in front of the `PSOKeySet` key array.
///
/// Its fields are all DERIVED from the key set itself (count + CRC), so two recordings of the same
/// content produce a byte-identical section: no timestamp, no sequence number, no build id.
struct FRHIPipelineCacheKeySectionHeader
{
	std::uint32_t Magic       = KPipelineCacheKeySectionMagic;
	std::uint16_t Version     = KPipelineCacheKeySectionVersion;
	std::uint16_t HeaderBytes = static_cast<std::uint16_t>(KPipelineCacheKeySectionHeaderBytes);
	std::uint32_t KeyCount    = 0; ///< number of `FPSOKey` (8-byte) entries that follow
	std::uint32_t KeysCrc32   = 0; ///< CRC-32 of those `KeyCount * 8` bytes (`0` when `KeyCount == 0`)
};

static_assert(sizeof(FRHIPipelineCacheKeySectionHeader) == KPipelineCacheKeySectionHeaderBytes,
	"the PSOKeySet section header is exactly 16 bytes (it is a file format, not a struct of convenience)");
static_assert(std::is_trivially_copyable_v<FRHIPipelineCacheKeySectionHeader>
		&& std::is_standard_layout_v<FRHIPipelineCacheKeySectionHeader>,
	"the section header crosses a process boundary verbatim (memcpy to / from disk)");

/// @brief The 32-byte header `IRHI::SavePipelineCacheBytes` writes in front of the raw payload.
///
/// The driver's `vkGetPipelineCacheData` blob is **not** portable: loading a cache produced by another
/// GPU, another driver or another driver version is at best ignored and at worst a hard crash inside the
/// ICD. Persisting it therefore requires a wrapper that lets the load be REJECTED before a single byte
/// reaches `vkMergePipelineCacheData`, and that is what this header is for:
///
///   * `Magic0` / `Magic1` reject "this is not one of our files at all" (a truncated file, a swapped
///     argument, a text file a user renamed);
///   * `Version` / `HeaderBytes` reject a file written by an incompatible container layout;
///   * `VendorId` / `DeviceId` / `ApiVersion` reject a cache from a DIFFERENT GPU — the cross-driver
///     crash this whole wrapper exists to prevent;
///   * `PayloadBytes` / `PayloadCrc32` reject a half-written (torn) or corrupted payload, so a killed
///     process cannot poison the next run.
///
/// The layout is public (and `static_assert`ed to 32 bytes) so a test, a cache-pruning tool or an
/// asset-cook step can inspect a `.mpsoc` file without calling into the RHI at all.
struct FRHIPipelineCacheHeader
{
	std::uint32_t Magic0       = KPipelineCacheMagic0;
	std::uint32_t Magic1       = KPipelineCacheMagic1;
	std::uint16_t Version      = KPipelineCacheVersion;
	std::uint16_t HeaderBytes  = static_cast<std::uint16_t>(KPipelineCacheHeaderBytes);
	std::uint32_t VendorId     = 0; ///< `VkPhysicalDeviceProperties::vendorID` the payload came from
	std::uint32_t DeviceId     = 0; ///< `VkPhysicalDeviceProperties::deviceID` the payload came from
	std::uint32_t ApiVersion   = 0; ///< device `apiVersion` the payload came from (major/minor/patch)
	std::uint32_t PayloadBytes = 0; ///< `vkGetPipelineCacheData` byte count that follows the header
	std::uint32_t PayloadCrc32 = 0; ///< CRC-32 (IEEE 802.3, reflected, polynomial 0xEDB88320)
};

static_assert(sizeof(FRHIPipelineCacheHeader) == KPipelineCacheHeaderBytes,
	"the pipeline-cache container header is exactly 32 bytes (it is a file format, not a struct of "
	"convenience)");
static_assert(std::is_trivially_copyable_v<FRHIPipelineCacheHeader>
		&& std::is_standard_layout_v<FRHIPipelineCacheHeader>,
	"the cache header crosses a process boundary verbatim (memcpy to / from disk)");

/// @brief `CRC-32` (IEEE 802.3: reflected, polynomial `0xEDB88320`, init / xor-out `0xFFFFFFFF`).
///
/// Declared in the PUBLIC header on purpose: the payload checksum is part of the container format, so
/// a tool that validates a `.mpsoc` file must compute exactly the same value the backend does. Being a
/// `constexpr`-friendly loop-free-of-tables implementation keeps it usable at compile time and keeps a
/// 256-entry table out of `RHI.dll`'s read-only data.
[[nodiscard]] inline std::uint32_t ComputePipelineCacheCrc32(std::span<const std::byte> Bytes) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (const std::byte Value : Bytes)
	{
		Crc ^= static_cast<std::uint32_t>(Value);
		for (std::uint32_t Bit = 0; Bit < 8u; ++Bit)
		{
			const std::uint32_t Mask = 0u - (Crc & 1u);
			Crc = (Crc >> 1u) ^ (0xEDB88320u & Mask);
		}
	}
	return ~Crc;
}

/// @brief Snapshot of the persistent `VkPipelineCache` (`IRHI::GetPipelineCacheStats`).
///
/// Every field is a plain counter so the whole struct can be logged in one line: the pair
/// `CachedPipelineCount` / `CacheHitCount` is what turns "did the persisted cache actually save
/// first-frame PSO compilation?" from a stopwatch measurement into an assertion.
struct FRHIPipelineCacheStats
{
	/// @brief Bytes of the driver's own payload (`vkGetPipelineCacheData`), `0` when empty.
	std::uint32_t CacheBytes = 0;

	/// @brief Size of the file `SavePipelineCacheBytes` produces (`header + payload + PSOKeySet section`).
	///
	/// @note From container version 2 on this includes the trailing `PSOKeySet` section
	///       (`KPipelineCacheKeySectionHeaderBytes + KeySetCount * 8`), because that section IS part of the
	///       file — `FRHIPSORecordingStats::SectionBytes` reports its exact share.
	std::uint32_t FileBytes = 0;

	/// @brief PSOs created through the cache since device initialization (graphics + compute).
	std::uint32_t CachedPipelineCount = 0;

	/// @brief Of those, how many the cache ALREADY knew (the payload did not grow).
	///
	/// The driver reports no "was this a hit" flag, so the backend derives it from the observable the
	/// API does provide: `vkGetPipelineCacheData` is sampled immediately before and after the creation,
	/// and "the payload did not grow" means the entry was already resident — i.e. the persisted bytes
	/// saved a compilation. That is the definition a first-frame-stutter regression wants.
	std::uint32_t CacheHitCount = 0;

	/// @brief Payload bytes accepted by the last SUCCESSFUL `LoadPipelineCacheBytes` (`0` = never loaded).
	std::uint32_t LoadedPayloadBytes = 0;

	/// @brief Loads REFUSED by the header / CRC / device check (`> 0` after a corrupt-file test).
	std::uint32_t RejectedLoadCount = 0;

	std::uint32_t VendorId = 0;
	std::uint32_t DeviceId = 0;

	/// @brief A real, device-owned `VkPipelineCache` handle exists (always `true` after init).
	bool bCacheValid = false;

	/// @brief At least one `LoadPipelineCacheBytes` was accepted (`false` on a fresh profile).
	bool bLoadedFromBytes = false;
};

// ── F5: deterministic PSO keys (the INPUT side of a future prewarm pass) ───────────────────
//
// A `VkPipelineCache` can only be fed by the driver: it never learns WHICH pipelines a scene uses, so
// "pre-build the PSOs before the level starts" needs an explicit list of pipeline states. This block
// defines the one key that list is written in terms of, plus the helper that produces it.
//
// The properties the key must have, and how each is honoured here:
//
//   * PURE AND DETERMINISTIC — `Make*PipelineStateKey` is a function of descriptor CONTENT only. There is
//     no pointer, no address, no timestamp, no thread id and no local path anywhere in the byte stream,
//     so the same descriptor hashes to the same 64-bit key on another machine, another driver or another
//     run. `DebugName` is deliberately EXCLUDED: it is diagnostic text that may name an asset path, and
//     two pipelines that are the same GPU state must not hash apart because one got a nicer name.
//
//   * STATE-EQUAL, NOT STRUCT-EQUAL — it hashes the NORMALIZED state the backend really hands to Vulkan
//     (clamped Set 0 counts, the effective blend recipe, depth test / write / bias folded away on a
//     depth-less pipeline). Two descriptors that create the same PSO therefore collapse onto one key, so
//     a recorded key can only ever name a pipeline that is genuinely creatable.
//
//   * IDENTITY, NOT A SERIALIZED DESCRIPTION — the key is a hash, never a payload. Replay creates a
//     pipeline from the recording call site's own descriptor; the key is only the identity used to
//     deduplicate, to count hits and to diff two recordings. (This is the same split UE makes between a
//     graphics pipeline-state initializer and the hash in its pipeline cache file, and between
//     `FSHAHash` shader identity and the shader's bytes.)
//
//   * COLLISION-BOUNDED — 64-bit FNV-1a over a length-prefixed, little-endian field stream. A collision
//     would need two different states to hash equal, i.e. ~2^-64 per pair; that is the same trade every
//     production PSO cache makes, and it can only ever pre-build a wrong pipeline for a key that was
//     never recorded (a miss), never change what an already-recorded key renders.
//
//   * COMPLETE OVER THE DESCRIPTOR SURFACE — every field that reaches Vulkan through
//     `FRHIGraphicsPipelineDesc` / `FRHIComputePipelineDesc` is hashed. The state the backend HARD-CODES
//     (`TRIANGLE_LIST` topology, `rasterizationSamples = 1`, the two dynamic states, the identical
//     `VK_BLEND_OP_ADD`/write-mask recipe) is constant by construction and therefore needs no field.
//     @warning Adding a field to either descriptor that changes GPU state REQUIRES hashing it here AND
//              bumping `KPipelineCacheVersion`: an old recorded key set cannot tell the two states apart,
//              so it would prewarm the wrong pipeline instead of reporting a miss.
//     @warning It ALSO requires carrying that field in the replay catalog's record
//              (`FPipelinePrewarmRecord`, `Plugins/Rendering/RHI/Private/VulkanPipelinePrewarm.h`). A field the
//              record drops would make a replayed descriptor hash to a DIFFERENT key than the demand —
//              which the replay path re-checks before every creation and reports as a failure rather
//              than building a pipeline nobody asked for.

/// @brief Identity of one pipeline state in the recorded `PSOKeySet` (`Make*PipelineStateKey` output).
using FPSOKey = std::uint64_t;

/// @brief Seed of the FNV-1a 64-bit key hash.
inline constexpr std::uint64_t KPSOKeyHashBasis = 0xCBF29CE484222325ull;

/// @brief FNV-1a 64-bit prime.
inline constexpr std::uint64_t KPSOKeyHashPrime = 0x00000100000001B3ull;

/// @brief Pipeline TYPE tag mixed in first, so a graphics and a compute key can never alias.
inline constexpr std::uint32_t KPSOKeyTypeGraphics = 1u;
inline constexpr std::uint32_t KPSOKeyTypeCompute  = 2u;

/// @brief The subpass a PSO key names.
///
/// Always `0` today: the backend uses dynamic rendering, which has exactly ONE implicit subpass. It is
/// part of the hashed stream anyway because the key FORMAT is meant to be final — a future multi-subpass
/// pipeline must become a different key without the container format having to change with it.
inline constexpr std::uint32_t KPipelineStateSubpassIndex = 0u;

/// @brief FNV-1a 64 over one `uint32`, hashed LSB first so the stream is endianness-independent.
[[nodiscard]] inline std::uint64_t HashPSOKeyU32(std::uint64_t Seed, std::uint32_t Value) noexcept
{
	for (std::uint32_t Shift = 0; Shift < 32u; Shift += 8u)
	{
		Seed ^= static_cast<std::uint64_t>((Value >> Shift) & 0xFFu);
		Seed *= KPSOKeyHashPrime;
	}
	return Seed;
}

/// @brief FNV-1a 64 over one `uint64` (two `uint32` halves, low half first).
[[nodiscard]] inline std::uint64_t HashPSOKeyU64(std::uint64_t Seed, std::uint64_t Value) noexcept
{
	Seed = HashPSOKeyU32(Seed, static_cast<std::uint32_t>(Value & 0xFFFFFFFFull));
	return HashPSOKeyU32(Seed, static_cast<std::uint32_t>((Value >> 32u) & 0xFFFFFFFFull));
}

/// @brief FNV-1a 64 over a `bool` (`0` / `1` — never the implementation's own `sizeof(bool)` pattern).
[[nodiscard]] inline std::uint64_t HashPSOKeyBool(std::uint64_t Seed, bool bValue) noexcept
{
	return HashPSOKeyU32(Seed, bValue ? 1u : 0u);
}

/// @brief FNV-1a 64 over a `float`'s exact IEEE-754 bit pattern (no rounding, no text formatting).
[[nodiscard]] inline std::uint64_t HashPSOKeyFloat(std::uint64_t Seed, float Value) noexcept
{
	return HashPSOKeyU32(Seed, std::bit_cast<std::uint32_t>(Value));
}

/// @brief FNV-1a 64 over a SPIR-V module: its word COUNT first, then each word (word-at-a-time keeps
///        the hash independent of the host's byte order).
[[nodiscard]] inline std::uint64_t HashPSOKeySpirv(std::uint64_t Seed,
	std::span<const std::uint32_t> Spirv) noexcept
{
	Seed = HashPSOKeyU64(Seed, static_cast<std::uint64_t>(Spirv.size()));
	for (const std::uint32_t Word : Spirv)
	{
		Seed = HashPSOKeyU32(Seed, Word);
	}
	return Seed;
}

/// @brief The four NORMALIZED Set 0 slot counts a pipeline is actually created with.
///
/// A separate value type because those counts are clamped twice — by the key function and by the backend
/// — and the two must agree or a recorded key would not name the pipeline that really gets created.
struct FRHIPipelineBindingCounts
{
	std::uint32_t Uniform        = 0;
	std::uint32_t SampledTexture = 0;
	std::uint32_t StorageBuffer  = 0;
	std::uint32_t StorageImage   = 0;
};

/// @brief The graphics Set 0 counts clamped to the frozen `KMax*` ceilings (the backend's own rule).
[[nodiscard]] constexpr FRHIPipelineBindingCounts ResolvePipelineBindingCounts(
	const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	return FRHIPipelineBindingCounts{
		Desc.UniformBindingCount < KMaxUniformBindings ? Desc.UniformBindingCount : KMaxUniformBindings,
		Desc.SampledTextureBindingCount < KMaxSampledTextureBindings
			? Desc.SampledTextureBindingCount
			: KMaxSampledTextureBindings,
		Desc.StorageBufferBindingCount < KMaxStorageBufferBindings ? Desc.StorageBufferBindingCount
																 : KMaxStorageBufferBindings,
		Desc.StorageImageBindingCount < KMaxStorageImageBindings ? Desc.StorageImageBindingCount
															   : KMaxStorageImageBindings,
	};
}

/// @brief The compute Set 0 counts clamped to the same ceilings.
[[nodiscard]] constexpr FRHIPipelineBindingCounts ResolvePipelineBindingCounts(
	const FRHIComputePipelineDesc& Desc) noexcept
{
	return FRHIPipelineBindingCounts{
		Desc.UniformBindingCount < KMaxUniformBindings ? Desc.UniformBindingCount : KMaxUniformBindings,
		Desc.SampledTextureBindingCount < KMaxSampledTextureBindings
			? Desc.SampledTextureBindingCount
			: KMaxSampledTextureBindings,
		Desc.StorageBufferBindingCount < KMaxStorageBufferBindings ? Desc.StorageBufferBindingCount
																 : KMaxStorageBufferBindings,
		Desc.StorageImageBindingCount < KMaxStorageImageBindings ? Desc.StorageImageBindingCount
															   : KMaxStorageImageBindings,
	};
}

/// @brief The blend recipe a graphics pipeline is ACTUALLY created with.
///
/// `bAlphaBlend` is the pre-enum spelling and is honoured only while the explicit mode is left at
/// `Opaque`, so the two spellings denote one state and must produce one key. The backend and the key
/// function both call this, so a caller that sets both fields cannot make them disagree.
[[nodiscard]] constexpr ERHIBlendModeType ResolvePipelineBlendMode(
	const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	return (Desc.BlendMode == ERHIBlendModeType::Opaque && Desc.bAlphaBlend)
		? ERHIBlendModeType::AlphaBlend
		: Desc.BlendMode;
}

/// @brief Deterministic 64-bit key of a GRAPHICS pipeline state.
/// @param Counts The already-normalized Set 0 counts (pass the ones the creation path uses; the
///        descriptor-only overload resolves them itself).
[[nodiscard]] inline FPSOKey MakeGraphicsPipelineStateKey(const FRHIGraphicsPipelineDesc& Desc,
	const FRHIPipelineBindingCounts& Counts) noexcept
{
	// 1. Pipeline TYPE, mixed in first: a graphics key and a compute key can never alias.
	std::uint64_t Key = HashPSOKeyU32(KPSOKeyHashBasis, KPSOKeyTypeGraphics);

	// 2. PROGRAM-level identity: the exact SPIR-V the pipeline is built from. This is what makes a
	//    shader edit invalidate every PSO that used it (the plan's "key must carry the shader key").
	Key = HashPSOKeySpirv(Key, Desc.VertexSpirv);
	Key = HashPSOKeySpirv(Key, Desc.FragmentSpirv);

	// 3. VERTEX LAYOUT, in DECLARED order: a reordered attribute list describes a different pipeline even
	//    when the same bytes are addressed, so the order is part of the identity (the list is hashed, never
	//    sorted — unlike, say, a set of defines).
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.VertexBindings.size()));
	for (const FRHIVertexBinding& Binding : Desc.VertexBindings)
	{
		Key = HashPSOKeyU32(Key, Binding.Binding);
		Key = HashPSOKeyU32(Key, Binding.Stride);
		Key = HashPSOKeyBool(Key, Binding.bPerInstance);
	}
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.VertexAttributes.size()));
	for (const FRHIVertexAttribute& Attribute : Desc.VertexAttributes)
	{
		Key = HashPSOKeyU32(Key, Attribute.Location);
		Key = HashPSOKeyU32(Key, Attribute.Binding);
		Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Attribute.Format));
		Key = HashPSOKeyU32(Key, Attribute.Offset);
	}

	// 4. ATTACHMENT FORMATS: attachment 0, the multi-render-target tail, then depth.
	const bool bHasDepth = Desc.DepthFormat != ERHIFormat::Unknown;
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.ColorFormat));
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.DepthFormat));
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.ExtraColorFormats.size()));
	for (const ERHIFormat ExtraFormat : Desc.ExtraColorFormats)
	{
		Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(ExtraFormat));
	}

	// 5. RENDER STATE, in its NORMALIZED form (exactly what the backend folds for Vulkan): the effective
	//    blend recipe, and depth state that disappears on a pipeline with no depth attachment.
	Key = HashPSOKeyU32(Key, Desc.PushConstantBytes);
	Key = HashPSOKeyU32(Key, Counts.Uniform);
	Key = HashPSOKeyU32(Key, Counts.SampledTexture);
	Key = HashPSOKeyU32(Key, Counts.StorageBuffer);
	Key = HashPSOKeyU32(Key, Counts.StorageImage);
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(ResolvePipelineBlendMode(Desc)));
	Key = HashPSOKeyBool(Key, bHasDepth && Desc.bDepthTest);
	Key = HashPSOKeyBool(Key, bHasDepth && Desc.bDepthWrite);
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.DepthCompareOp));
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.CullMode));
	Key = HashPSOKeyU32(Key, static_cast<std::uint32_t>(Desc.FrontFace));
	Key = HashPSOKeyBool(Key, Desc.bUseBindlessSet1);

	const bool bEffectiveBias = bHasDepth && Desc.bDepthBias;
	Key = HashPSOKeyBool(Key, bEffectiveBias);
	if (bEffectiveBias)
	{
		// The bias factors are ignored entirely on a depth-less pipeline, so they are hashed only where
		// they can affect the result: otherwise two callers that leave different stale floats in the
		// struct would record two keys for one pipeline.
		Key = HashPSOKeyFloat(Key, Desc.DepthBiasConstant);
		Key = HashPSOKeyFloat(Key, Desc.DepthBiasSlope);
	}

	// 6. SUBPASS.
	Key = HashPSOKeyU32(Key, KPipelineStateSubpassIndex);
	return Key;
}

/// @brief Descriptor-only graphics key (resolves the Set 0 counts with the same clamps the backend uses).
[[nodiscard]] inline FPSOKey MakeGraphicsPipelineStateKey(
	const FRHIGraphicsPipelineDesc& Desc) noexcept
{
	return MakeGraphicsPipelineStateKey(Desc, ResolvePipelineBindingCounts(Desc));
}

/// @brief Deterministic 64-bit key of a COMPUTE pipeline state.
[[nodiscard]] inline FPSOKey MakeComputePipelineStateKey(const FRHIComputePipelineDesc& Desc,
	const FRHIPipelineBindingCounts& Counts) noexcept
{
	std::uint64_t Key = HashPSOKeyU32(KPSOKeyHashBasis, KPSOKeyTypeCompute);
	Key = HashPSOKeySpirv(Key, Desc.ComputeSpirv);
	Key = HashPSOKeyU32(Key, Desc.PushConstantBytes);
	Key = HashPSOKeyU32(Key, Counts.Uniform);
	Key = HashPSOKeyU32(Key, Counts.SampledTexture);
	Key = HashPSOKeyU32(Key, Counts.StorageBuffer);
	Key = HashPSOKeyU32(Key, Counts.StorageImage);
	Key = HashPSOKeyBool(Key, Desc.bUseBindlessSet1);
	Key = HashPSOKeyU32(Key, KPipelineStateSubpassIndex);
	return Key;
}

/// @brief Descriptor-only compute key (same clamp rule as the backend).
[[nodiscard]] inline FPSOKey MakeComputePipelineStateKey(
	const FRHIComputePipelineDesc& Desc) noexcept
{
	return MakeComputePipelineStateKey(Desc, ResolvePipelineBindingCounts(Desc));
}

/// @brief Snapshot of the PSO-key recorder (`IRHI::GetPSORecordingStats`).
///
/// The hit / miss pair is the acceptance lever for prewarm: a run that replays a recorded key set must
/// report `KeyHitCount > 0` and `KeyMissCount == 0`, and a run that introduces one new pipeline state
/// must move `KeyMissCount` by exactly one. It is measured on the KEY (did this exact state get created
/// before?), which is narrower than `FRHIPipelineCacheStats::CacheHitCount` (did the DRIVER already have
/// the compiled blob?) — the two answer different questions and both are kept.
///
/// @note The counters only move while recording is enabled: the hook's entire cost on the normal path is
///       one relaxed flag load, which is what makes "zero overhead when off" checkable rather than
///       aspirational.
struct FRHIPSORecordingStats
{
	/// @brief The recorder is currently collecting (`BeginPSORecording` .. `EndPSORecording`).
	bool bRecording = false;

	/// @brief Distinct keys created since `BeginPSORecording` (the run's own usage, `BoundPSOsOnly`).
	std::uint32_t RecordedKeyCount = 0;

	/// @brief Distinct keys accepted from the last loaded container (`0` on a fresh profile).
	std::uint32_t LoadedKeyCount = 0;

	/// @brief `|loaded ∪ recorded|` — exactly the key count `SavePipelineCacheBytes` writes.
	std::uint32_t KeySetCount = 0;

	/// @brief Bytes of the trailing `PSOKeySet` section for that set (`16 + KeySetCount * 8`).
	std::uint32_t SectionBytes = 0;

	/// @brief Creations whose key was ALREADY known (loaded or earlier in this run).
	std::uint64_t KeyHitCount = 0;

	/// @brief Creations that introduced a key (a prewarm pass would have to build these).
	std::uint64_t KeyMissCount = 0;
};

// ── F5r: PSO replay (the OUTPUT side of the recorder: bounded prewarm batches) ──────────────
//
// Recording (the block above) answers "which pipeline STATES did this content create?". Replay answers
// the only question a warm start still has: "build them again, BEFORE the frame that needs them".
//
// Two halves meet here, and keeping them apart is what makes replay honest:
//
//   * the DEMAND is the `PSOKeySet` section the container already carries — a set of 64-bit KEYS, i.e.
//     identities, never descriptions (`FPSOKey` is a hash, not a serialized descriptor);
//   * the SUPPLY is a catalog of descriptors the content REGISTERS
//     (`RegisterPrewarmGraphicsPipelines` / `RegisterPrewarmComputePipelines`). A demanded key with no
//     catalogued descriptor cannot be built: that is the `SkippedCount` case — counted, logged, never
//     guessed at, because inventing a descriptor for a hash is exactly the "bypass the real mechanism"
//     failure R0 forbids.
//
// This is the same split UE's `FShaderPipelineCache` makes: the cache file contributes the keys (which
// PSOs were really used — `SaveMode::BoundPSOsOnly`), the game content contributes the precache
// descriptors (how to build them), and `BatchMode::Background` drains the intersection a few at a time.
// (See `docs/MAHO_OFFLINE_SHADER_AND_PSO_PIPELINE_PLAN.md` §5 and the `FShaderPipelineCache` material in
// `docs/ue_distill/MAHO_FULL_MODULES_UE56_ALGORITHM_AUDIT.md`, row R58.)
//
// CONTRACT of every call in this block:
//
//   * DEFAULT OFF. Nothing here allocates, hashes, or even re-tests a flag until `EnablePipelinePrewarm`
//     succeeds, so a process that never asks for a prewarm behaves EXACTLY as it did before F5r.
//   * Every call is marshalled onto the RHI thread, because that is where the ONE `VkPipelineCache` is
//     externally synchronized and where the catalog lives.
//   * `RunPipelinePrewarmBatch` is a SAFE-POINT call: it records nothing into a command list and touches
//     no render-graph pass, so it must be invoked at a frame boundary / load screen — never from inside a
//     pass. ONE call performs at most `BatchSize` creations, so the caller owns the pacing.
//   * "Background" here means CALLER-PACED, not "on another thread": the pass deliberately owns no thread
//     of its own, because the ONE `VkPipelineCache` is externally synchronized on the RHI thread. The
//     caller decides how many batches a load screen, or an idle frame, affords — which is the same
//     control `FShaderPipelineCache`'s `BatchMode::Background` gives a game, with one fewer thread to
//     reason about.
//   * A replayed pipeline goes through the SAME `CreateGraphicsPipeline` / `CreateComputePipeline` the
//     content itself uses (there is no second creation branch), is released again immediately, and its
//     creation is deliberately NOT recorded as content usage: the artefact a prewarm produces is the
//     driver's `VkPipelineCache` entry, which is what the later real creation reads back.
//   * "This level's subset" (the plan's `GameFileMask` analogue) is expressed on the SUPPLY side, not with
//     a second selection parameter: register only the descriptors this level can build, and the rest of
//     the demand comes back as `SkippedCount`. One pass therefore has exactly one meaning, and the
//     difference between "the key set is bigger than this level" and "the catalog is incomplete" stays
//     visible instead of being folded into a filter nobody can audit.

/// @brief Batch size used when a caller passes `0` to `EnablePipelinePrewarm`.
inline constexpr std::uint32_t KPipelinePrewarmDefaultBatchSize = 8u;

/// @brief Hard ceiling of one batch: a caller asking for more is clamped, never refused.
inline constexpr std::uint32_t KPipelinePrewarmMaxBatchSize = 256u;

/// @brief How many per-batch skips the prewarm pass LOGS before it stops repeating them.
///
/// A batch that skips hundreds of entries would otherwise print hundreds of lines; the count is still
/// reported in full, only the individual messages are capped.
inline constexpr std::uint32_t KPipelinePrewarmMaxLoggedMisses = 8u;

/// @brief Tuning of the prewarm pass (`IRHI::EnablePipelinePrewarm`).
struct FRHIPipelinePrewarmConfig
{
	/// @brief Demanded keys ONE `RunPipelinePrewarmBatch` may process (`0` = the default, `8`).
	///
	/// A "processed" key is built, skipped or failed — a skipped key costs a hash-map probe instead of a
	/// driver compilation, but it still consumes one unit of the budget, because the batch's contract is
	/// "bounded work per call", not "bounded successes per call". `BuiltCount` in the stats is therefore
	/// always `<= BatchSize` per call.
	std::uint32_t BatchSize = KPipelinePrewarmDefaultBatchSize;
};

/// @brief Progress / result snapshot of the prewarm pass (`IRHI::GetPipelinePrewarmStats`).
///
/// The three outcome counters are the acceptance lever and they partition the demanded set exactly:
/// `ProcessedKeyCount == BuiltCount + FailedCount + SkippedCount`. A prewarm that reports
/// `SkippedCount > 0` is not broken — it is telling you that a recorded key names a pipeline state this
/// build/level never registered, which is the diagnostic a cook-time manifest will eventually consume.
struct FRHIPipelinePrewarmStats
{
	/// @brief The pass is armed (`EnablePipelinePrewarm` in effect).
	bool bEnabled = false;

	/// @brief Every demanded key has been processed (or the demand was empty to begin with).
	bool bComplete = false;

	/// @brief Effective batch size of the current arming (`0` while the pass is disarmed).
	std::uint32_t BatchSize = 0;

	/// @brief Descriptors currently in the catalog (graphics + compute, de-duplicated by key).
	std::uint32_t CatalogRecordCount = 0;

	/// @brief Keys the pass was armed with (`0` when the container carries no key set).
	std::uint32_t DemandKeyCount = 0;

	/// @brief `BuiltCount + FailedCount + SkippedCount`.
	std::uint32_t ProcessedKeyCount = 0;

	/// @brief Keys that were really created through the one pipeline-creation path (and released again).
	std::uint32_t BuiltCount = 0;

	/// @brief Keys whose catalogued descriptor could NOT be built (the creation path rejected it, or the
	///        rebuilt descriptor no longer hashes to the demanded key — i.e. the catalog drifted).
	std::uint32_t FailedCount = 0;

	/// @brief Keys with NO catalogued descriptor: "this key names a shader/state this build never
	///        registered". Counted and logged; never silently dropped and never guessed at.
	std::uint32_t SkippedCount = 0;

	/// @brief `DemandKeyCount - ProcessedKeyCount`.
	std::uint32_t RemainingKeyCount = 0;

	/// @brief How many `RunPipelinePrewarmBatch` calls actually ran a batch (`0` while disabled).
	std::uint32_t BatchCount = 0;
};

// ── Device service ──────────────────────────────────────────────────────────────────────────

/// @brief Backend-agnostic RHI service (implemented by the anonymous `RHI.dll` plugin in Step 2.2).
///
/// Threading contract: the RHI is a stateless async processor that owns its own submission thread and
/// never refuses work. `AcquireCommandList(Slot, ParallelWorkerSlot)` hands out a command list that is
/// exclusively owned by that `(slot, worker)` pair, so passes record in parallel with zero locks.
class IRHI
{
public:
	virtual ~IRHI() = default;

	// ── Lifetime ───────────────────────────────────────────────────────────────────────────

	/// @brief Creates the device / swapchain.
	/// @param FramesInFlight      The process's single `K` (from `r.FramesInFlight`), never a local copy.
	/// @param ParallelWorkerSlots `FWorkerPool::GetParallelSlotCount()`, the per-worker recording width.
	virtual bool InitializeForPlatform(std::size_t FramesInFlight, std::size_t ParallelWorkerSlots) = 0;
	virtual void ShutdownDevice() = 0;
	virtual bool Resize(std::uint32_t Width, std::uint32_t Height) = 0;
	virtual void WaitIdle() = 0;

	// ── Resources ──────────────────────────────────────────────────────────────────────────

	virtual FRHIBufferHandle   CreateBuffer(const FRHIBufferDesc& Desc) = 0;
	virtual void               DestroyBuffer(FRHIBufferHandle Buffer) = 0;
	virtual bool               UploadBuffer(FRHIBufferHandle Buffer, std::span<const std::byte> Data,
		std::uint64_t DstOffset = 0) = 0;

	/// @brief Device address of `Buffer`, for `GL_EXT_buffer_reference` / GPU-side pointer arithmetic.
	///
	/// The escape hatch for the fixed Set 0 binding table: a compute or graphics shader can reach an
	/// arbitrary number of buffers through `layout(buffer_reference) buffer` pointers passed in a push
	/// constant or a uniform block, which is how a modern GPU-driven pipeline addresses its instance table,
	/// BVH nodes, visible lists and material table without consuming a descriptor slot each.
	///
	/// @return The `VkDeviceAddress`, or `0` when the device does not enable
	///         `IRHI::GetCapabilities().bBufferDeviceAddress` (the Desktop tier), when the handle
	///         is stale, or when the device did not report the feature.
	/// @note Buffers created while BDA is available are automatically created with
	///       `VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT`, so no extra descriptor flag is needed at the call
	///       site. An address is stable for the buffer's lifetime.
	[[nodiscard]] virtual std::uint64_t GetBufferDeviceAddress(FRHIBufferHandle Buffer) const
		noexcept = 0;

	virtual FRHITextureHandle  CreateTexture(const FRHITextureDesc& Desc) = 0;
	virtual void               DestroyTexture(FRHITextureHandle Texture) = 0;

	/// @brief Uploads CPU pixel data into `Texture` and leaves it in `FinalState`.
	///
	/// @param PixelData Tightly packed rows of the region's extent, in the texture's own format (RGBA8 =
	///                  4 bytes / pixel, B8G8R8A8 = 4, R16G16B16A16 = 8). Depth formats are rejected.
	/// @param Region    `Extent == {0, 0, 0}` means "the WHOLE mip": it resolves to
	///                  `max(1, Width >> Mip)` x `max(1, Height >> Mip)` x `max(1, Depth >> Mip)` for a
	///                  `Texture3D` (`1` for a 2D / cube texture) — never one texel. A non-zero extent is
	///                  used verbatim and must fit inside that mip. `BaseArrayLayer` / `LayerCount` select
	///                  a cube face range (`0..5`), whose layers are packed back-to-back in `PixelData`.
	/// @param FinalState State the texture is left in (`ShaderRead` by default, ready for sampling).
	///
	/// Recording contract: a BLOCKING one-shot upload, marshalled onto the RHI thread. It records
	/// `Undefined -> TransferDst`, `vkCmdCopyBufferToImage` from a transient host-visible staging buffer,
	/// then `TransferDst -> FinalState` (Synchronization2 or legacy barriers per tier), submits and waits
	/// `UploadFence`, and destroys the staging buffer. Call it at a frame boundary: a texture must not be
	/// sampled while it is being uploaded, which is exactly what an async asset pump guarantees.
	/// @return `false` on a stale handle / bad extent / unmapped format / failed submit.
	virtual bool               UploadTexture(FRHITextureHandle Texture, std::span<const std::byte> PixelData,
		const FRHITextureCopyRegion& Region = {}, ERHITextureState FinalState = ERHITextureState::ShaderRead) = 0;

	virtual FRHIPipelineHandle CreateGraphicsPipeline(const FRHIGraphicsPipelineDesc& Desc) = 0;
	virtual void               DestroyPipeline(FRHIPipelineHandle Pipeline) = 0;

	/// @brief One-shot, BLOCKING mip-chain generation for `Texture` (init-time upload / bake helper).
	///
	/// Exactly the work `IRHICommandList::GenerateMipmaps` records, but marshalled onto the RHI thread
	/// with its own transient command buffer and the shared upload fence — so an asset or a PCG bake can
	/// build its mips without owning a command list. Call it at a frame boundary.
	/// @param CurrentState Layout mip 0 is in right now (default `ShaderRead`, unlike the command-list
	///                     form whose default is `TransferDst`: this entry point usually runs right after
	///                     `UploadTexture`, which leaves the texture in `ShaderRead`).
	/// @param FinalState   Layout every mip is left in.
	/// @return `false` on a stale handle / a texture without `TransferSrc|TransferDst` / a failed submit.
	///         A `MipLevels <= 1` texture succeeds with a single transition.
	virtual bool               GenerateTextureMipmaps(FRHITextureHandle Texture,
		ERHITextureState CurrentState = ERHITextureState::ShaderRead,
		ERHITextureState FinalState   = ERHITextureState::ShaderRead) = 0;

	// ── Global Bindless texture table (Set 1, HighEnd) ────────────────────────────────────

	/// @brief Registers `Texture` + `Sampler` into the global Set 1 Bindless sampled-texture table.
	/// @return Dense slot index (`0 .. MaxBindlessTextures - 1`), or `KInvalidBindlessIndex` when
	///         Bindless is unavailable (Desktop), the table is full, or the handle is invalid.
	[[nodiscard]] virtual std::uint32_t RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;

	/// @brief Releases a slot previously returned by `RegisterBindlessTexture` (safe no-op when Bindless is off).
	virtual void UnregisterBindlessTexture(std::uint32_t BindlessIndex) = 0;

	// ── Compute pipelines / GPU readback ───────────────────────────────────────────────────

	/// @brief Creates a compute pipeline (dispatch-only; see `FRHIComputePipelineDesc`).
	/// @return An invalid handle on a stale device / empty SPIR-V / failed `vkCreateComputePipelines`.
	virtual FRHIComputePipelineHandle CreateComputePipeline(const FRHIComputePipelineDesc& Desc) = 0;
	virtual void                      DestroyComputePipeline(FRHIComputePipelineHandle Pipeline) = 0;

	/// @brief Copies `OutData.size()` bytes of `Buffer` back to the CPU.
	///
	/// A `GpuToCpu` buffer is persistently mapped, so this is an invalidate + `memcpy` with zero GPU
	/// transfer; any other memory type goes through a transient host-visible staging buffer and the
	/// upload fence (a BLOCKING one-shot, marshalled onto the RHI thread exactly like `UploadBuffer`).
	///
	/// @warning The caller owns the completion guarantee: the GPU work that filled `Buffer` must have
	///          finished (`WaitIdle`, or a slot fence boundary) before the bytes are meaningful.
	/// @return `false` on a stale handle / out-of-range read / failed staging copy.
	virtual bool ReadbackBuffer(FRHIBufferHandle Buffer, std::span<std::byte> OutData,
		std::uint64_t SrcOffset = 0) = 0;

	/// @brief Copies mip 0 of `Texture` back to the CPU as tightly packed RGBA8 rows.
	///
	/// This is the AI/agent "eye": the one call that turns a rendered image into bytes a user, a diff or
	/// a multimodal model can look at. The whole operation is a BLOCKING one-shot marshalled onto the RHI
	/// thread, exactly like `UploadTexture`:
	///
	///   1. `vkDeviceWaitIdle` (the caller may hold a handle whose last submit has not been waited);
	///   2. a transient `GpuToCpu` staging buffer of `Width * Height * 4` bytes;
	///   3. one command buffer recording `CurrentState -> TransferSrc` (skipped when it already is),
	///      `vkCmdCopyImageToBuffer` of the whole mip, then `TransferSrc -> CurrentState` on the way back;
	///   4. submit + fence wait, then the mapped bytes are copied out.
	///
	/// Channel order is normalized to RGBA8 on the way out: an `R8G8B8A8_*` texture is copied verbatim
	/// and a `B8G8R8A8_*` texture is swapped in place, so a caller never has to know which of the two
	/// its swapchain / render target happened to use.
	///
	/// @warning ONLY the four 4-byte RGBA8 / BGRA8 formats are accepted, and that is checked against an
	///          EXPLICIT enumerator list — never against "bytes per pixel == 4". `R32_SFloat` and
	///          `R16G16_SFloat` are also 4 bytes, and copying one of those out as if it were packed RGBA8
	///          would hand the caller a plausible-looking but meaningless image instead of a rejection.
	///
	/// @param CurrentState The layout the texture is in RIGHT NOW (the default `TransferSrc` is what a
	///                     render target is left in after `Render.PresentPass`). The texture is put back
	///                     into exactly this layout afterwards, so a capture never perturbs the render
	///                     graph's own state tracking.
	/// @param OutWidth     Receives the texture width (mip 0) on success.
	/// @param OutHeight    Receives the texture height (mip 0) on success.
	/// @param OutRgba8     Replaced with `Width * Height * 4` bytes of RGBA8 (`OutWidth * OutHeight * 4`).
	/// @return `false` on a stale handle, an unsupported format (depth / float formats), an empty
	///         texture, or a failed staging copy — in which case every output is left cleared.
	/// @warning The texture must have been created with `ERHITextureUsage::TransferSrc`.
	virtual bool ReadbackTexture(FRHITextureHandle Texture, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8,
		ERHITextureState CurrentState = ERHITextureState::TransferSrc) = 0;

	// ── GPU timestamps (per-pass profiling) ────────────────────────────────────────────────

	/// @brief Nanoseconds per timestamp tick (`VkPhysicalDeviceLimits::timestampPeriod`).
	/// @return `0.0` when the device cannot write timestamps at all (the profiling path then stays off).
	[[nodiscard]] virtual double GetTimestampPeriodNs() const noexcept = 0;

	/// @brief Guaranteed timestamp queries per slot before any reservation (zero if unsupported).
	/// IRHITimestampsV1 can grow an individual slot above this baseline.
	[[nodiscard]] virtual std::uint32_t GetMaxTimestampQueriesPerSlot() const noexcept = 0;

	/// @brief Copies the timestamp ticks captured from the PREVIOUS round of ring slot `Slot`.
	///
	/// On re-admission the completed slot publishes its previous ticks for CPU-only access.
	/// The returned extent is the lesser of OutTicks.size() and the larger of the guaranteed
	/// baseline and the written high-water mark. Missing queries read as zero for compatibility.
	/// Use IRHITimestampsV1 to distinguish a genuine zero tick from a missing query.
	[[nodiscard]] virtual std::uint32_t ReadFrameTimestamps(std::size_t Slot,
		std::span<std::uint64_t> OutTicks) const = 0;

	// ── Frame execution / parallel recording ───────────────────────────────────────────────

	/// @brief Waits that slot's previous GPU fence and resets its per-worker command pools.
	/// The caller must check admission before recording. A new admission discards any
	/// unsubmitted recordings in that slot, after the previous host work has joined.
	virtual bool BeginFrameSlot(std::size_t Slot) = 0;

	/// @brief Hands out the command list owned by `(Slot, ParallelWorkerSlot)` (zero locking).
	///
	/// Recording contract: `AcquireCommandList(Slot, ParallelWorkerSlot)` may be called MULTIPLE times
	/// for the same `(Slot, ParallelWorkerSlot)` inside one frame (several passes may happen to land on
	/// the same worker thread); each call returns an independent recordable `IRHICommandList*`. The next
	/// `BeginFrameSlot(Slot)` waits that slot's fence and resets the whole pool, recycling every list.
	virtual IRHICommandList* AcquireCommandList(std::size_t Slot, std::size_t ParallelWorkerSlot) = 0;

	/// @brief Submits every recorded command list and presents `PresentSrcTexture`.
	///
	/// When `PresentSrcTexture.IsValid()` and the device is not headless, the CALLER must have already
	/// transitioned it to `ERHITextureState::TransferSrc` in its latest command list. The RHI then
	/// records, in a dedicated present command buffer, `Undefined -> TransferDst` on the acquired
	/// swapchain image, a `vkCmdBlitImage` linear blit from `PresentSrcTexture`, and
	/// `TransferDst -> Present`, submitting it TOGETHER with `CommandLists` in ONE `vkQueueSubmit`
	/// followed by `vkQueuePresentKHR`.
	///
	/// When `!PresentSrcTexture.IsValid()` or `IsHeadless()`, only `CommandLists` are submitted and
	/// `InFlightFences[Slot]` is signalled: the swapchain is never acquired and nothing is presented.
	virtual bool SubmitFrameAndPresent(std::size_t Slot,
		std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture) = 0;

	// ── Read-only state / validation diagnostics ───────────────────────────────────────────

	[[nodiscard]] virtual bool          IsInitialized() const noexcept = 0;
	[[nodiscard]] virtual bool          IsHeadless() const noexcept = 0;
	[[nodiscard]] virtual ERHIFormat    GetSwapchainFormat() const noexcept = 0;
	[[nodiscard]] virtual FRHIExtent2D  GetSwapchainExtent() const noexcept = 0;

	/// @brief Effective hardware tier resolved by `InitializeForPlatform`.
	[[nodiscard]] virtual ERHIFeatureLevel        GetFeatureLevel() const noexcept = 0;

	/// @brief Capabilities of the effective tier (valid after `InitializeForPlatform`).
	[[nodiscard]] virtual const FRHICapabilities& GetCapabilities() const noexcept = 0;

	/// @brief Opaque native Vulkan handles for out-of-tree interop (`vulkan.h` never crosses the DLL).
	[[nodiscard]] virtual FRHINativeVulkanHandles GetNativeVulkanHandles() const noexcept = 0;

	/// @brief Count of validation-layer errors (automated regressions assert this stays 0).
	[[nodiscard]] virtual std::uint64_t GetValidationErrorCount() const noexcept = 0;

	/// @brief Count of validation-layer warnings (diagnostic companion of the error count).
	[[nodiscard]] virtual std::uint64_t GetValidationWarningCount() const noexcept = 0;

	/// @brief Count of BLOCKING one-shot uploads the RHI has performed (staging copy + fence wait).
	///
	/// This is the observable behind the GPU-driven "steady state never synchronizes" gate: a texture or an upload of a
	/// `GpuOnly` buffer goes through a transient staging buffer and a fence, so every such call stalls the
	/// caller for a full round trip. A `CpuToGpu` (persistently mapped) upload is a plain `memcpy` and is
	/// therefore NOT counted — which is exactly why a per-frame writer should allocate mapped memory.
	///
	/// A renderer regression can assert `GetBlockingUploadCount()` does not move across a steady-state
	/// frame window instead of eyeballing a profiler.
	[[nodiscard]] virtual std::uint64_t GetBlockingUploadCount() const noexcept = 0;

	/// @brief Count of BLOCKING device readbacks (`ReadbackBuffer` / `ReadbackTexture` through staging).
	///
	/// The companion counter to `GetBlockingUploadCount`: a readback waits for the device, so a steady-state
	/// frame must not perform one (statistics belong on the delayed counter history, not on a stall).
	[[nodiscard]] virtual std::uint64_t GetReadbackCount() const noexcept = 0;

	// ── Explicit frame-ordering epochs (Wave 0 / W0-1) ────────────────────────────────────
	//
	// Appended at the very END of `IRHI` on purpose: every method declared after an inserted virtual would
	// move its vtable slot, and every already-built plugin that holds an `IRHI*` would dispatch into the
	// wrong body.
	//
	// The problem these five calls close is the implicit "the host waited the fence for me" contract every
	// streaming / upload / readback path used to rely on. A MONOTONIC EPOCH is a value a feature can store
	// in its own bookkeeping and test later, with no GPU object, no semaphore and no assumption about which
	// ring slot the work landed in:
	//   - `GetCurrentFrameEpoch()`   increments by EXACTLY ONE per accepted `SubmitFrameAndPresent`, and is
	//                                `0` before the first submit;
	//   - `GetCompletedFrameEpoch()` advances when polled or a ring slot's fence is waited (`BeginFrameSlot`) or when
	//                                the caller returns from `WaitIdle()`; it never moves backwards and is
	//                                only ever the epoch of a submission whose GPU work is finished;
	//   - `IsFrameEpochComplete(E)`  is the gate a readback / staging-reuse / free-memory path must test
	//                                (`E == 0` is trivially complete: "no submission" holds no GPU work);
	//   - `IsSlotComplete(Slot)`     is the per-ring-slot form (fence already waited, or nothing in flight).
	//
	// All five are `noexcept`, lock-free and safe to call from ANY thread (the RHI writes them on its own
	// submission thread, a consumer reads them from a worker): a feature may keep a `std::uint64_t` and ask
	// the question later, instead of calling `WaitIdle()` -- which is exactly the steady-state stall the
	// "0 blocking uploads / 0 readbacks" gate forbids.

	/// @brief Monotonic epoch of the LAST ACCEPTED frame submission (`0` before the first one).
	///
	/// Strictly increasing by one per successful `SubmitFrameAndPresent`, on every branch (presented,
	/// headless, minimized, out-of-date): the epoch counts SUBMITTED frames, never swapchain images.
	[[nodiscard]] virtual std::uint64_t GetCurrentFrameEpoch() const noexcept = 0;

	/// @brief Highest epoch whose GPU work is known to have completed.
	///
	/// Published when a ring slot's fence is observed signalled by polling or waited (`BeginFrameSlot`) as
	/// `max(CompletedFrameEpoch, SlotSubmittedEpoch[Slot])`, and forced up to `GetCurrentFrameEpoch()` by
	/// `WaitIdle()`. Monotonic; `0` means "nothing has been confirmed complete yet".
	[[nodiscard]] virtual std::uint64_t GetCompletedFrameEpoch() const noexcept = 0;

	/// @brief `true` when every submission up to `Epoch` has finished on the GPU.
	/// @note `Epoch == 0` is always complete (there is no work to wait for).
	[[nodiscard]] virtual bool IsFrameEpochComplete(std::uint64_t Epoch) const noexcept = 0;

	/// @brief `true` when ring slot `Slot` has no submission in flight.
	///
	/// Out-of-range values (`Slot >= GetFramesInFlight()`) are `false`, never UB: a caller that computed a
	/// slot from a stale `K` gets a rejection instead of a read past the fence array.
	[[nodiscard]] virtual bool IsSlotComplete(std::size_t Slot) const noexcept = 0;

	/// @brief Ring size `K` this device was created with (`0` before `InitializeForPlatform`).
	///
	/// A feature that sizes its own per-slot bookkeeping must use THIS value, not a local copy of the
	/// `r.FramesInFlight` it happened to read, so the RHI ring and the feature's ring can never drift.
	///
	/// The device either serves exactly the K it was created with or REFUSES the creation outright
	/// (`InitializeForPlatform` returns `false` for an unusable K) — it never silently truncates a larger K
	/// to a smaller internal one. A consumer must do the same: derive its own depth from this value, and
	/// REFUSE (with an error) a disagreement or an out-of-range slot instead of clamping either one.
	[[nodiscard]] virtual std::size_t GetFramesInFlight() const noexcept = 0;

	// ── Wave 2C / W2C.3: persistent `VkPipelineCache` ────────────────────────────────────────
	//
	// Appended at the very END of `IRHI` for the same reason the epoch block was: inserting a virtual
	// anywhere above would move the vtable slot of every method declared after it, and every already
	// built plugin holding an `IRHI*` would dispatch into the wrong body.
	//
	// The device owns exactly ONE `VkPipelineCache` for its whole lifetime and EVERY
	// `vkCreateGraphicsPipelines` / `vkCreateComputePipelines` in the backend passes it (never
	// `VK_NULL_HANDLE`), so an in-process pipeline cache is always live — those three calls only add
	// the DISK half on top of it.

	/// @brief Merges a previously saved cache container into the live `VkPipelineCache`.
	///
	/// The blob is the container `SavePipelineCacheBytes` produces (NOT a raw `vkGetPipelineCacheData`
	/// buffer):
	///
	/// ```
	/// offset 0                          : FRHIPipelineCacheHeader            (32 bytes)
	/// offset 32                         : vkGetPipelineCacheData payload     (PayloadBytes)
	/// offset 32 + PayloadBytes          : FRHIPipelineCacheKeySectionHeader  (16 bytes)
	/// offset 48 + PayloadBytes          : KeyCount * 8-byte FPSOKey          (ascending)
	/// ```
	///
	/// It is parsed and validated HERE, and a blob that fails ANY check — magic, container version,
	/// header size, `VendorId` / `DeviceId` / `ApiVersion` mismatch, a length field disagreeing with the
	/// span, a missing / malformed `PSOKeySet` section, or either CRC-32 — is REJECTED as a whole with
	/// one log line and a `false` return. Nothing is partially merged, so a stale file from another GPU
	/// can never corrupt the running device's cache (that is the cross-driver crash this gate exists
	/// for).
	///
	/// @param CacheBytes The complete container (at least `KPipelineCacheHeaderBytes` bytes).
	/// @return `true` when the payload was accepted and merged; `false` on any rejection (including an
	///         uninitialized device or an empty span). A `false` return is never fatal: an empty cache
	///         simply recompiles the PSOs.
	/// @note Marshalled onto the RHI thread, so it may be called at load time from any thread. It is
	///       legal to call it several times (each accepted blob is merged in turn).
	/// @note An accepted `PSOKeySet` becomes the HIT BASELINE of the next recording session (so recording
	///       the same content again reports `KeyMissCount == 0`). It does NOT create a single PSO by
	///       itself: the accepted keys become the DEMAND of the F5r prewarm pass, which
	///       `EnablePipelinePrewarm` arms and `RunPipelinePrewarmBatch` drains (see that block).
	/// @note A container written by an OLDER version is rejected, not upgraded: see
	///       `KPipelineCacheVersion` for why the section is mandatory from version 2 on.
	virtual bool LoadPipelineCacheBytes(std::span<const std::byte> CacheBytes) = 0;

	/// @brief Serializes the live cache (and the recorded PSO key set) into one container.
	///
	/// @param OutCacheBytes Replaced with the container bytes; cleared on failure. On success it is
	///        `KPipelineCacheHeaderBytes + CacheBytes + KSectionHeaderBytes + KeySetCount * 8` long,
	///        starts with the `"MAHOCACH"` magic, and ends with the `"PSOK"` section.
	/// @return `true` when a (possibly empty, payload-free) container was produced. `false` only when the
	///         device has no cache / `vkGetPipelineCacheData` failed.
	/// @note Marshalled onto the RHI thread. The container is validated by `LoadPipelineCacheBytes` on
	///       the way back in, which is what makes a torn / corrupted file a rejection instead of a crash.
	/// @note An EMPTY driver payload is still a valid container (32 header bytes, `PayloadBytes == 0`):
	///       a caller may persist it unconditionally without special-casing "nothing compiled yet".
	/// @note The `PSOKeySet` section is written EVEN WHEN RECORDING NEVER RAN, in which case it carries
	///       `KeyCount == 0` (a 16-byte section, `KeysCrc32 == 0`). That is what keeps the v2 layout
	///       unconditional: a reader never has to guess whether a missing section means "no keys" or "a
	///       truncated file".
	/// @note Deterministic: the keys are written ASCENDING, so two recordings of the same content produce
	///       a byte-identical section.
	virtual bool SavePipelineCacheBytes(std::vector<std::byte>& OutCacheBytes) = 0;

	/// @brief Fills `OutStats` with the live cache's counters, sizes and device identity.
	///
	/// The reported `CacheBytes` is the CURRENT size of `vkGetPipelineCacheData`, i.e. it moves as PSOs
	/// are created; `bCacheValid` is `false` only before the device exists.
	/// @note Marshalled onto the RHI thread, because `vkGetPipelineCacheData` requires external
	///       synchronization of the cache handle (querying it from a worker while the RHI thread creates
	///       a PSO with the same cache would be a data race, not a "read-only" call). The counters
	///       themselves are atomics, so the call is still cheap.
	/// @note A zero-initialized struct is written on an uninitialized device.
	virtual void GetPipelineCacheStats(FRHIPipelineCacheStats& OutStats) = 0;

	// ── Wave 2C / W2C.3: dedicated async-compute queue ───────────────────────────────────────

	/// @brief Submits ONE recorded async-compute command list and returns its monotonic epoch.
	///
	/// The list MUST come from `AcquireAsyncComputeCommandList` (NOT from `AcquireCommandList`): the
	/// two pools are created for DIFFERENT queue families on a device with a dedicated compute family,
	/// and Vulkan only lets a command buffer be submitted to a queue of its own pool's family. Handing
	/// this call a graphics-frame list is therefore REJECTED (one log line, `false`) instead of
	/// producing a validation error — the backend verifies the handle's encoding.
	///
	/// The submission travels on its own `VkQueue`, its own `VkCommandPool` and its own fence ring, so
	/// it never waits for the frame's graphics work and never blocks the frame's fence. The recorded
	/// list must already be `End()`ed.
	///
	/// @param CommandList   A finished recording from `AcquireAsyncComputeCommandList`.
	/// @param OutAsyncEpoch Receives the epoch this submission owns (strictly increasing from `1`,
	///                      `0` on failure). Pass it to `IsAsyncComputeComplete` later.
	/// @return `true` when the submit was accepted by the driver.
	/// @note Marshalled onto the RHI thread (queue access is externally synchronized there). At most
	///       EIGHT submissions may be in flight at once; a ninth blocks until the oldest one completes,
	///       which is the same back-pressure a real frame ring applies.
	virtual bool SubmitAsyncCompute(FRHICommandListHandle CommandList,
		std::uint64_t& OutAsyncEpoch) = 0;

	/// @brief `true` when the async submission that owns `AsyncEpoch` has finished on the GPU.
	///
	/// @param AsyncEpoch A value previously returned by `SubmitAsyncCompute`.
	/// @note `0` is trivially complete ("nothing was submitted"), exactly like `IsFrameEpochComplete(0)`.
	/// @note This call POLLS the fence on the RHI thread when the answer is not already published, so a
	///       caller may spin on it with a timeout. The published fast path (`AsyncEpoch` already
	///       complete) is a lock-free atomic read that never touches the server.
	virtual bool IsAsyncComputeComplete(std::uint64_t AsyncEpoch) = 0;

	/// @brief Hands out the async-compute recording list for ring position `Slot`.
	///
	/// This is the only legal source of a `SubmitAsyncCompute` argument, because its `VkCommandPool` is
	/// created for the ASYNC COMPUTE QUEUE FAMILY (the dedicated one when
	/// `FRHICapabilities::bHasDedicatedAsyncComputeQueue` is `true`, the main family otherwise). The
	/// returned list is an ordinary `IRHICommandList`: record `BindComputePipeline` / `Dispatch` into it
	/// exactly like a frame list, `End()` it, then submit it.
	///
	/// @param Slot The ring position the caller is recording into (`0 .. GetFramesInFlight()-1`); it
	///        mirrors `AcquireCommandList`'s frame slot so an async pass can name the frame it belongs to.
	/// @return `nullptr` before `InitializeForPlatform` / for an out-of-range slot. The returned object
	///         is OWNED by the RHI and stays alive until `ShutdownDevice`; call again for the next
	///         submission (and always use the handle `GetHandle()` returns at THAT point).
	/// @note Marshalled onto the RHI thread, because it may recycle the async command pool — which is
	///       only legal once every in-flight async submission has completed, a fact only the thread that
	///       owns the fences knows. The pool is recycled automatically in that case, so the previous
	///       round's lists become recordable again with no host-side wait and no extra API.
	virtual IRHICommandList* AcquireAsyncComputeCommandList(std::size_t Slot) = 0;

	// ── F5: PSO key recording (the INPUT side of prewarm; replay is the F5r block below) ───────
	//
	// Appended at the very END of `IRHI` for the same reason every block above was: inserting a virtual
	// anywhere earlier would move the vtable slot of every method declared after it, and every already
	// built plugin holding an `IRHI*` would dispatch into the wrong body.
	//
	// The recorder answers one question that neither the driver's `VkPipelineCache` nor the render graph
	// can: "which pipeline STATES did this content actually create?" It answers it by hashing every
	// creation on the RHI's ONE pipeline-creation path into a `FPSOKey`
	// (`MakeGraphicsPipelineStateKey` / `MakeComputePipelineStateKey`) and collecting the distinct keys.
	//
	// Contract, in the order a caller uses it:
	//
	//   1. `BeginPSORecording()`  — start a session: the session's key set is emptied, the keys accepted
	//                               from a previously loaded container stay as the hit baseline;
	//   2. (run the content: entering a level, a capture, a benchmark — nothing else to call)
	//   3. `GetPSORecordingStats(...)` — read `KeyHitCount` / `KeyMissCount` (the prewarm metric);
	//   4. `EndPSORecording()`, then `SavePipelineCacheBytes(...)` — persists the driver payload AND the
	//                               `PSOKeySet` section in the one existing `MAHO`/`CACH` container.
	//
	// And a LOADED container seeds the baseline, so a second recording of the same content reports
	// `KeyMissCount == 0`: that is "the key set round-tripped", which the acceptance gate asserts.
	//
	// @note NOTHING here changes what is created, in which order, or with which state: recording only
	//       observes the descriptor of a PSO that was created successfully, and the hook's whole cost on
	//       the normal (recording-off) path is one relaxed atomic load.
	// @note F5r added REPLAY below: `GetPSOKeySet` is the demand list a prewarm pass drains, and a
	//       pipeline the prewarm builds is never recorded as content usage (see the F5r block).

	/// @brief Starts (or restarts) a PSO-key recording session.
	///
	/// Clears the SESSION key set and enables the creation hook. The keys accepted from a previously
	/// loaded container are NOT cleared: they are the baseline the hit / miss counters are measured
	/// against, which is what makes "the same content recorded twice yields a byte-identical key set"
	/// (and `KeyMissCount == 0` the second time) checkable.
	///
	/// @note Idempotent, and safe to call before the first PSO exists. Marshalled onto the RHI thread (it
	///       touches the session set); a device that is not initialized ignores it.
	/// @note Recording is a DEVELOPMENT / ACCEPTANCE facility, not a shipping mode: it allocates the key
	///       set and hashes each PSO's SPIR-V. Ship builds simply never call it.
	virtual void BeginPSORecording() = 0;

	/// @brief Stops collecting keys; the session's set stays readable for saving.
	/// @note Marshalled onto the RHI thread. Idempotent.
	virtual void EndPSORecording() = 0;

	/// @brief `true` while `BeginPSORecording` is in effect (lock-free: one atomic load, any thread).
	virtual bool IsPSORecording() const noexcept = 0;

	/// @brief Copies the key set `SavePipelineCacheBytes` would write: `loaded ∪ recorded`, ASCENDING.
	///
	/// Sorted and de-duplicated, so two runs over the same content produce the same sequence — the
	/// "byte-identical `PSOKeySet`" acceptance property is a property of this ordering, not of hash-map
	/// iteration order.
	///
	/// @param OutKeys Replaced with the key set (cleared on failure).
	/// @return `true` when the device is initialized (`false` leaves `OutKeys` empty).
	/// @note Marshalled onto the RHI thread. Read-only: it never starts a recording session and never
	///       mutates the set.
	virtual bool GetPSOKeySet(std::vector<FPSOKey>& OutKeys) = 0;

	/// @brief Fills `OutStats` with the recorder's counters and key-set sizes.
	///
	/// @note Marshalled onto the RHI thread (the key sets live there); the hit / miss counters themselves
	///       are atomics. A zero-initialized struct is written on an uninitialized device.
	virtual void GetPSORecordingStats(FRHIPSORecordingStats& OutStats) = 0;

	// ── F5r: PSO replay / prewarm (see the `FRHIPipelinePrewarmConfig` block for the contract) ─────────
	//
	// Appended at the very END of `IRHI` for the same reason every block above was: inserting a virtual
	// anywhere earlier would move the vtable slot of every method declared after it, and every already
	// built plugin holding an `IRHI*` would dispatch into the wrong body.
	//
	// The order a caller uses:
	//
	//   1. `LoadPipelineCacheBytes(...)`  — the container's `PSOKeySet` becomes the DEMAND;
	//   2. `RegisterPrewarm*Pipelines(...)` — the content declares HOW to build the states it can build;
	//   3. `EnablePipelinePrewarm({BatchSize})` — arm the pass (snapshots the demand, DEFAULT OFF);
	//   4. at a safe point per frame: `RunPipelinePrewarmBatch()` until it returns `0`;
	//   5. `GetPipelinePrewarmStats(...)` / `GetPipelinePrewarmMissedKeys(...)` — the acceptance read.
	//
	// Steps 1-2 are order-independent, but step 3 must come AFTER step 1: the demand is the key set the
	// container carries at the moment the pass is armed.

	/// @brief Adds graphics pipeline states the content can build to the REPLAY CATALOG.
	///
	/// A registration is not a creation: it copies the descriptor's scalars plus OWNED copies of the
	/// SPIR-V words and of the vertex layout (`FRHIGraphicsPipelineDesc` carries non-owning spans, so a
	/// catalog cannot store one as-is), hashes it with the SAME `MakeGraphicsPipelineStateKey` the
	/// recorder uses, and files it under that key. A key that is already catalogued is kept as-is
	/// (idempotent), which is what lets a level register its whole PSO set every time it loads.
	///
	/// @param Descs Descriptors to catalogue. `DebugName` is copied for diagnostics and, like in the key,
	///        never affects identity.
	/// @return How many descriptors became NEW catalog entries (`0` when the device is not initialized).
	/// @note A descriptor with no vertex SPIR-V is refused with one log line and is NOT catalogued — it
	///       can never be built, so counting it as a prewarm failure later would be noise.
	/// @note Marshalled onto the RHI thread. The SPIR-V copies live until `ResetPipelinePrewarm`.
	virtual std::uint32_t RegisterPrewarmGraphicsPipelines(
		std::span<const FRHIGraphicsPipelineDesc> Descs) = 0;

	/// @brief The compute form of `RegisterPrewarmGraphicsPipelines`.
	/// @return How many descriptors became NEW catalog entries.
	virtual std::uint32_t RegisterPrewarmComputePipelines(
		std::span<const FRHIComputePipelineDesc> Descs) = 0;

	/// @brief Arms the prewarm pass (DEFAULT: disarmed).
	///
	/// The DEMAND is snapshotted here as the container's key set (`loaded ∪ recorded`, ascending), minus
	/// the keys an earlier arming already built. Re-arming after adding catalog entries therefore retries
	/// exactly the keys that could not be built before, and never rebuilds one that succeeded.
	///
	/// @return `true` when the pass is armed. `false` only when the device is not initialized — an empty
	///         key set still arms the pass (it simply reports `bComplete` at once, with a warning).
	/// @note Marshalled onto the RHI thread. Calling it on an ARMED pass RESTARTS the pass: the demand is
	///       re-snapshotted and the progress counters restart, but a key an earlier arming already built
	///       is never rebuilt (so re-arming after adding catalog entries retries exactly the misses).
	virtual bool EnablePipelinePrewarm(const FRHIPipelinePrewarmConfig& Config) = 0;

	/// @brief Disarms the pass. Keys already built stay built; the stats stay readable for reporting.
	/// @note Marshalled onto the RHI thread. Idempotent, and a no-op on a device that is not initialized.
	virtual void DisablePipelinePrewarm() = 0;

	/// @brief Processes up to `BatchSize` demanded keys through the ONE pipeline-creation path.
	///
	/// Each demanded key is resolved against the catalog:
	///   * catalogued  -> the rebuilt descriptor is re-hashed (it MUST still yield the demanded key) and
	///                    handed to `CreateGraphicsPipeline` / `CreateComputePipeline`; the pipeline is
	///                    released again immediately, so the only thing that survives is the driver's
	///                    `VkPipelineCache` entry — which is exactly what the later real creation reads;
	///   * uncatalogued -> `SkippedCount` + a log line (never a guess, never a silent no-op);
	///   * creation refused / key drift -> `FailedCount` (the creation path logs the reason itself).
	///
	/// @return How many pipelines were BUILT by this call (`0` when the pass is disarmed, the demand is
	///         exhausted, or every key in the batch was skipped / failed).
	/// @warning SAFE POINT ONLY: call it at a frame boundary or on a load screen. It marshals onto the RHI
	///          thread and performs real driver compilations, so calling it from inside a render-graph
	///          pass would stall the frame it belongs to — the pass exists to move that cost OUT of it.
	/// @note Marshalled onto the RHI thread. Not re-entrant with recording: a prewarmed creation is not
	///       recorded (see the F5r contract block).
	virtual std::uint32_t RunPipelinePrewarmBatch() = 0;

	/// @brief Fills `OutStats` with the pass's progress and result counters.
	/// @note Marshalled onto the RHI thread. A zero-initialized struct is written on an uninitialized
	///       device.
	virtual void GetPipelinePrewarmStats(FRHIPipelinePrewarmStats& OutStats) = 0;

	/// @brief Copies the demanded keys that could NOT be built (skipped: no catalog entry; failed: the
	///        creation path refused it), ASCENDING and de-duplicated.
	///
	/// This is the diagnostic half of the result: the counters say "how many", this says "which". A
	/// cook-time PSO manifest will consume exactly this list.
	///
	/// @param OutKeys Replaced with the missed keys (cleared on failure). Reset by the next arming.
	/// @return `true` when the device is initialized (`false` leaves `OutKeys` empty).
	/// @note Marshalled onto the RHI thread.
	virtual bool GetPipelinePrewarmMissedKeys(std::vector<FPSOKey>& OutKeys) = 0;

	/// @brief Drops the catalog, the demand, the progress counters AND the "already built" set.
	///
	/// The `VkPipelineCache` is untouched — the driver entries a prewarm produced survive, so resetting
	/// between levels never throws away the work; it only releases the SPIR-V copies the catalog owns.
	///
	/// @note Marshalled onto the RHI thread. Implies `DisablePipelinePrewarm`.
	virtual void ResetPipelinePrewarm() = 0;

	// ── R14: live-handle / leak observability (the acceptance read) ───────────────────────────
	//
	// Appended at the very END of `IRHI` for the same reason every block above was: inserting a virtual
	// anywhere earlier would move the vtable slot of every method declared after it, and every already
	// built plugin holding an `IRHI*` would dispatch into the wrong body.
	//
	// The pair is the machine-checkable half of R14 ("0 GPU handle leaks") -- the two numbers an
	// acceptance run reads instead of eyeballing a task manager:
	//
	//   1. BEFORE `ShutdownDevice()`: `GetLiveResourceCount()` must have fallen back to the RHI's own
	//      baseline (zero in a headless run). Everything above the device has already released what it
	//      created, so a non-zero number names a live handle whose owner forgot it -- on THIS frame, not
	//      after the process exits.
	//   2. AFTER `ShutdownDevice()`: `GetLastReclaimedLeakCount()` is how many of those handles the
	//      shutdown path had to free on the caller's behalf. `0` is the healthy answer; anything else is
	//      a leak, and the RHI logs one warning that names the first few survivors.
	//
	// Neither call touches the GPU: the live count is the length of the four handle pools (each read
	// under its own shared lock) and the reclaimed count is a counter the shutdown path already
	// computed. That is what makes them usable from a test, a CLI and the player's exit path.

	/// @brief How many GPU handles the device currently owns: buffers + textures + graphics pipelines +
	///        compute pipelines.
	///
	/// A handle returned by a `Create*` call is counted from the moment it succeeds until the matching
	/// `Destroy*` invalidates it (deferred destruction included: the HANDLE is gone as soon as it is
	/// destroyed, even while the underlying `VkBuffer` / `VkImage` / `VkPipeline` is still waiting out the
	/// in-flight ring).
	/// @return The four pool sizes added together. `0` before `InitializeForPlatform` and after
	///         `ShutdownDevice` (the shutdown path drains every pool, so a leak can never hide here).
	/// @note Safe to call from ANY thread while the device runs. The four pools are read one after the
	///       other, so a creation racing this call can make the sum briefly disagree with any single
	///       instant; that is harmless for the leak gate, which compares two numbers across a frame
	///       window rather than sampling one exact instant.
	[[nodiscard]] virtual std::uint64_t GetLiveResourceCount() const = 0;

	/// @brief How many still-live handles the MOST RECENT `ShutdownDevice` had to reclaim on the caller's
	///        behalf (`0` == every buffer / texture / pipeline was destroyed by its owner).
	///
	/// The RHI frees the survivors through the normal deferred path -- VMA's "all allocations must be
	/// freed before the allocator" assert would otherwise fire in the last line of `vmaDestroyAllocator`
	/// with no clue which resource leaked -- and reports the count, so the leak stays VISIBLE instead of
	/// being silently absorbed.
	/// @note Readable AFTER `ShutdownDevice` returned, which is the whole point: a host reads it next to
	///       `GetValidationErrorCount()` to decide its exit code. A re-`InitializeForPlatform` generation
	///       starts from its own shutdown, and a shutdown that reclaimed nothing reports `0`.
	[[nodiscard]] virtual std::uint64_t GetLastReclaimedLeakCount() const noexcept = 0;

	/// One submission per admission, with every acquired list exactly once, in caller order.
	/// An empty batch (no lists acquired) signals a fence. OutReceipt is cleared on rejection.
	/// On a presentation failure the call can return false with an accepted, live Epoch.
	virtual bool SubmitFrameAndPresent(std::size_t Slot,
		std::span<const FRHICommandListHandle> CommandLists, FRHITextureHandle PresentSrcTexture,
		FRHIFrameReceipt* OutReceipt) = 0;
	/// Nonzero only while the device accepts work. Compare before using any saved epoch.
	[[nodiscard]] virtual std::uint64_t GetDeviceGeneration() const noexcept = 0;
	/// Poll actual graphics fences on the RHI thread, without waiting for GPU work or resetting pools.
	virtual bool PollFrameEpochs() = 0;
	/// Counts every vkDeviceWaitIdle, including resize and diagnostic paths.
	[[nodiscard]] virtual std::uint64_t GetWaitIdleCount() const noexcept = 0;
};

/// @brief Anonymous cross-DLL lookup of the RHI service (`nullptr` when `RHI` is not installed).
[[nodiscard]] inline IRHI* GetRHI() noexcept
{
	return GetService<IRHI>();
}

/// @brief One accepted graphics batch. Ticks and Available extend to the highest written
/// query plus one. Both are empty for an untimed submission. A zero tick can be valid.
struct FRHITimestampSnapshot
{
	FRHIFrameReceipt Receipt{};
	std::uint32_t Capacity{}, ValidBits{};
	double PeriodNs{};
	std::vector<std::uint64_t> Ticks;
	std::vector<std::uint8_t> Available;
};

/// @brief Versioned graphics timestamp companion. See docs/ue_distill/RenderTimestampQueries.md.
class IRHITimestampsV1
{
public:
	virtual ~IRHITimestampsV1() = default;
	/// Reserve query pairs during serial setup, after admission and before the first acquisition.
	/// The graph can time at most one pair per addressable command list. Returns actual slot
	/// capacity, or zero on rejection. An unsuccessful growth leaves the existing pool intact.
	[[nodiscard]] virtual std::uint32_t ReserveTimestampQueries(IRHI* Device, std::size_t Slot,
		std::uint32_t Count) = 0;
	/// Nonblocking. Only the current completed receipt for this slot, until its next admission.
	/// Both read methods clear Out on failure and identify batches by device generation, slot and epoch.
	[[nodiscard]] virtual bool ReadTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
		FRHITimestampSnapshot& Out) = 0;
	/// CPU-only view of the preceding round published by the most recent re-admission.
	/// If that preceding round was abandoned or rejected there is no retired receipt.
	[[nodiscard]] virtual bool ReadRetiredTimestampSnapshot(IRHI* Device, const FRHIFrameReceipt& Receipt,
		FRHITimestampSnapshot& Out) = 0;
	/// Addressable query count for a graph of one timed pass per command list.
	/// Returns zero for unsupported, foreign or inactive devices.
	[[nodiscard]] virtual std::uint32_t TimestampQueryLimit(const IRHI* Device) const noexcept = 0;
};

[[nodiscard]] inline IRHITimestampsV1* GetRHITimestamps() noexcept
{
	return GetService<IRHITimestampsV1>();
}

/// @brief Independent byte limits for one storage binding, one buffer and one allocation.
/// A buffer may be bound in subranges. Alignment, allocator overhead and remaining heap
/// capacity can still prevent allocations below these limits.
struct FRHIBufferLimits
{
	std::uint64_t MaxStorageBufferRange = 0;
	std::uint64_t MaxBufferSize = 0;
	std::uint64_t MaxMemoryAllocationSize = 0;
};

/// @brief Versioned companion. Keep IRHI and FRHICapabilities binary compatible.
class IRHIBufferLimitsV1
{
public:
	virtual ~IRHIBufferLimitsV1() = default;
	[[nodiscard]] virtual FRHIBufferLimits BufferLimits(const IRHI* Device) const noexcept = 0;
};

/// @brief Returns zeros for an absent service, foreign or inactive device.
/// Query again after a device generation change.
[[nodiscard]] inline FRHIBufferLimits GetRHIBufferLimits(const IRHI* Device = GetRHI()) noexcept
{
	const auto* Service = GetService<IRHIBufferLimitsV1>();
	return Service ? Service->BufferLimits(Device) : FRHIBufferLimits{};
}

/// @brief Enabled raster features and limits of one device. The maximum area is for a
/// positive, full-size viewport and scissor at the origin, without an attachment.
struct FRHIRasterCapabilities
{
	bool bVertexPipelineStoresAndAtomics = false;
	bool bFragmentStoresAndAtomics = false;
	bool bSingleSampleNoAttachments = false;
	std::uint32_t SubPixelPrecisionBits = 0;
	std::uint32_t MaxRasterWidth = 0;
	std::uint32_t MaxRasterHeight = 0;
};

/// @brief Versioned companion. Keep IRHI and FRHICapabilities binary compatible.
class IRHIRasterV1
{
public:
	virtual ~IRHIRasterV1() = default;
	[[nodiscard]] virtual FRHIRasterCapabilities RasterCapabilities(const IRHI* Device) const noexcept = 0;
};

/// @brief Returns empty capabilities for an absent service, foreign or inactive device.
/// Query again after a device generation change.
[[nodiscard]] inline FRHIRasterCapabilities GetRHIRasterCapabilities(const IRHI* Device = GetRHI()) noexcept
{
	const auto* Service = GetService<IRHIRasterV1>();
	return Service ? Service->RasterCapabilities(Device) : FRHIRasterCapabilities{};
}

} // namespace Maho
