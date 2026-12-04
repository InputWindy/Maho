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
	/// @brief Vulkan 1.1 baseline: the backend internally manages `VkRenderPass` / `VkFramebuffer`
	///        caches + legacy `vkCmdPipelineBarrier` + transient `VkDescriptorPool`.
	Mobile = 0,

	/// @brief Vulkan 1.3 Core baseline: native Dynamic Rendering + Synchronization2 + transient
	///        `VkDescriptorPool`.
	Desktop = 1,

	/// @brief Vulkan 1.3 + high-end extensions: probes and reports Bindless / BDA / RayTracing /
	///        MeshShader capabilities on top of Desktop.
	HighEnd = 2,
};

/// @brief Human-readable feature-level name (`"Mobile"` / `"Desktop"` / `"HighEnd"`).
[[nodiscard]] constexpr const char* ToString(ERHIFeatureLevel Level) noexcept
{
	switch (Level)
	{
	case ERHIFeatureLevel::Mobile:  return "Mobile";
	case ERHIFeatureLevel::Desktop: return "Desktop";
	case ERHIFeatureLevel::HighEnd: return "HighEnd";
	}
	return "Unknown";
}

/// @brief Effective device capabilities, resolved once at `IRHI::InitializeForPlatform` from the
///        real hardware probe and the `r.RHI.MaxFeatureLevel` ceiling.
struct FRHICapabilities
{
	ERHIFeatureLevel FeatureLevel         = ERHIFeatureLevel::Mobile;
	bool             bDynamicRendering     = false; // true = Desktop/HighEnd use vkCmdBeginRendering
	bool             bSynchronization2     = false; // true = vkCmdPipelineBarrier2, false = legacy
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
	///       slots (`binding = KStorageImageBindingBase + i`, i.e. 16..19 by default) and is transitioned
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
	/// This is the only state a storage image may be bound in, on BOTH tiers: a compute shader that
	/// writes `imageStore(...)` needs GENERAL, and the barrier that reaches it must synchronize against
	/// `VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT` (Synchronization2 or the legacy 1.1 spelling, exactly as
	/// every other state in the table).
	StorageWrite,
};

/// @brief Buffer state used by `IRHICommandList::BufferBarrier`.
///
/// Buffers have no layout, but they DO need a stage/access dependency: a compute shader that wrote an
/// SSBO must be synchronized against the `vkCmdCopyBuffer` that reads it, or the copy may observe stale
/// bytes on tile-based hardware. Every entry carries both the Synchronization2 and the legacy Vulkan
/// 1.1 spelling, so `BufferBarrier` is one call on both tiers.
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
/// floor that Mobile-class hardware guarantees.
inline constexpr std::uint32_t KMaxUniformBindings = 4;

/// @brief Number of Set 0 sampled-texture slots (`binding = KMaxUniformBindings + 0 .. + 7`, i.e. 4..11).
///
/// ONE convention across every tier, exactly like `KMaxUniformBindings`: the sampled images live in the
/// SAME Set 0, immediately after the uniform slots, so a pass binds a single descriptor set and the
/// upper layer never has to know about set indices. `BindSampledTexture(Binding, ...)` takes the
/// `0 .. KMaxSampledTextureBindings - 1` slot index, NOT the raw GLSL binding.
/// @note Eight slots (not four) because a modern lit surface needs albedo + normal + ORM + emissive +
///       a shadow map + an SSAO / linear-depth pair + one spare, and the whole Set 0 table still fits
///       inside the Vulkan 1.1 guaranteed `maxPerStageDescriptorSamplers` floor of 16.
inline constexpr std::uint32_t KMaxSampledTextureBindings = 8;

/// @brief Number of Set 0 STORAGE-BUFFER slots (`binding = 12 .. 15`).
///
/// The four Set 0 groups are fixed and never overlap, so a shader's `layout(set = 0, binding = N)` is a
/// pure arithmetic function of the group and the slot index — no reflection, no per-pipeline manifest:
///
/// | group                | bindings | slot index range                   |
/// |----------------------|----------|------------------------------------|
/// | `UniformBuffer`      | 0 .. 3   | `0 .. KMaxUniformBindings-1`       |
/// | `CombinedImageSampler`| 4 .. 11 | `0 .. KMaxSampledTextureBindings-1`|
/// | `StorageBuffer`      | 12 .. 15 | `0 .. KMaxStorageBufferBindings-1` |
/// | `StorageImage`       | 16 .. 19 | `0 .. KMaxStorageImageBindings-1`  |
///
/// The whole table is 20 bindings, which stays inside every Vulkan 1.1 guaranteed per-stage floor
/// (16 samplers / 8 storage buffers / 4 storage images) that both device tracks must honour.
inline constexpr std::uint32_t KMaxStorageBufferBindings = 4;

/// @brief Number of Set 0 STORAGE-IMAGE slots (`binding = 16 .. 19`).
inline constexpr std::uint32_t KMaxStorageImageBindings = 4;

/// @brief First `binding` of the Set 0 storage-buffer group (`12`).
inline constexpr std::uint32_t KStorageBufferBindingBase =
	KMaxUniformBindings + KMaxSampledTextureBindings;

/// @brief First `binding` of the Set 0 storage-image group (`16`).
inline constexpr std::uint32_t KStorageImageBindingBase =
	KStorageBufferBindingBase + KMaxStorageBufferBindings;

/// @brief Highest Set 0 binding any pipeline may declare plus one (`20`), i.e. the layout is bounded.
inline constexpr std::uint32_t KSet0BindingCount =
	KStorageImageBindingBase + KMaxStorageImageBindings;

/// @brief Graphics pipeline description (no render-pass / framebuffer objects cross this boundary).
///
/// Depth-only pipelines are legal: `ColorFormat == Unknown && DepthFormat != Unknown` creates a
/// pipeline with NO color attachment (ShadowMap / DepthPrepass). `FragmentSpirv` may then be empty
/// (the depth-only case) or a real fragment stage whose outputs are simply discarded.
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

	std::string_view                        DebugName;
};

/// @brief Compute pipeline description (dispatch-only: no vertex input, no attachments, no blend state).
///
/// The four binding counts describe this pipeline's Set 0 shape with the SAME slot convention the
/// graphics path uses; the backend builds (and caches) the matching descriptor-set layout from exactly
/// these four numbers, so a compute shader and a graphics pass can share the layout of their common
/// subset instead of each carrying a private descriptor ABI.
struct FRHIComputePipelineDesc
{
	/// @brief SPIR-V 1.3 words of a `GLSLCompute` stage compiled for Vulkan 1.1 (both tiers accept it).
	std::span<const std::uint32_t> ComputeSpirv;

	/// @brief Bytes of push-constant data the shader reads (`COMPUTE` stage range starting at offset 0).
	std::uint32_t                  PushConstantBytes = 0;

	// Set 0 slots this pipeline consumes; each count fills the group from its base binding upwards.
	std::uint32_t                  UniformBindingCount        = 0; // binding 0 .. 3
	std::uint32_t                  SampledTextureBindingCount = 0; // binding 4 .. 11
	std::uint32_t                  StorageBufferBindingCount  = 0; // binding 12 .. 15
	std::uint32_t                  StorageImageBindingCount   = 0; // binding 16 .. 19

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
	/// @note Every tier (Mobile / Desktop / HighEnd) allocates and binds it from this recording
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

	/// @brief GPU-driven indexed draw (`vkCmdDrawIndexedIndirect`). No-op stub on Mobile 1.1.
	/// @param Stride Byte stride between consecutive `FRHIDrawIndexedIndirectCommand` entries (default 20).
	virtual void DrawIndexedIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset,
		std::uint32_t DrawCount, std::uint32_t Stride = sizeof(FRHIDrawIndexedIndirectCommand)) = 0;

	/// @brief GPU-driven variable-count indexed draw (`vkCmdDrawIndexedIndirectCount`). No-op stub on Mobile 1.1.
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

	/// @brief GPU-driven indirect compute dispatch (`vkCmdDispatchIndirect`). No-op stub on Mobile 1.1.
	virtual void DispatchIndirect(FRHIBufferHandle ArgBuffer, std::uint64_t Offset = 0) = 0;

	// ── Explicit buffer synchronization / copies ───────────────────────────────────────────

	/// @brief Records one buffer stage/access dependency (`OldState -> NewState`).
	///
	/// Buffers carry no image layout, so the ONLY thing this records is the execution+memory dependency:
	/// Synchronization2 (`VkBufferMemoryBarrier2` + `vkCmdPipelineBarrier2`) on Desktop/HighEnd, the
	/// legacy `vkCmdPipelineBarrier` on Mobile. Both spellings come from ONE state table, so a compute
	/// write followed by a transfer read is correct on both tiers with the same call.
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
	///       No-op stub on Mobile 1.1.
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
	/// @note Tiers: Synchronization2 barriers on Desktop/HighEnd, legacy `vkCmdPipelineBarrier` on Mobile.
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
	/// @warning This is the ONLY legal way to recycle a query pool on the Mobile (Vulkan 1.1) track:
	///          the host-side `vkResetQueryPool` entry point does not exist before 1.2 (it needs the
	///          `hostQueryReset` feature). Recording the reset inside a command buffer works on both.
	/// @note Must be recorded OUTSIDE a render pass (it is: the RDG writes it at the head of the frame's
	///       first command list, before any dynamic-rendering scope is opened).
	virtual void ResetTimestampQueries(std::uint32_t First, std::uint32_t Count) = 0;

	/// @brief `vkCmdWriteTimestamp` into the CURRENT slot's timestamp pool at `QueryIndex`.
	/// @param bBottomOfPipe `true` writes the timestamp once every previously recorded command in the
	///        stream completed (the END of a pass); `false` writes it as early as possible (the START).
	/// @note Silently ignored on a device whose graphics queue family reports `timestampValidBits == 0`.
	virtual void WriteTimestamp(std::uint32_t QueryIndex, bool bBottomOfPipe) = 0;

	// ── Asynchronous (frame-recorded) buffer -> texture upload ────────────────────────────
	//
	// Appended at the END of this class on purpose: inserting a virtual anywhere else would shift the
	// vtable slot of every method declared after it, and every already-built plugin that holds an
	// `IRHICommandList*` (RDG / GPUDriven / project features) would then dispatch into the wrong body.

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
	///         `IRHI::GetCapabilities().bBufferDeviceAddress` (the Vulkan 1.1 Mobile tier), when the handle
	///         is stale, or when the device predates `vkGetBufferDeviceAddress`.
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
	///         Bindless is unavailable (Mobile / Desktop), the table is full, or the handle is invalid.
	[[nodiscard]] virtual std::uint32_t RegisterBindlessTexture(FRHITextureHandle Texture,
		ERHISamplerType Sampler = ERHISamplerType::LinearRepeat) = 0;

	/// @brief Releases a slot previously returned by `RegisterBindlessTexture` (safe no-op on Mobile).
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

	/// @brief How many timestamp queries ONE ring slot owns (`0` = timestamps unsupported here).
	///
	/// One RDG pass costs TWO queries (start + end), so this is also the per-frame pass budget of the
	/// profiler: `GetMaxTimestampQueriesPerSlot() / 2` passes per frame.
	[[nodiscard]] virtual std::uint32_t GetMaxTimestampQueriesPerSlot() const noexcept = 0;

	/// @brief Copies the timestamp ticks captured from the PREVIOUS round of ring slot `Slot`.
	///
	/// Reading contract: `BeginFrameSlot(Slot)` waits that slot's fence and then snapshots the whole
	/// query pool into a CPU array, so this call is a pure CPU copy — it never stalls the GPU and never
	/// issues `vkDeviceWaitIdle`. Queries that were reset but never written report `0`.
	/// @param OutTicks Receives up to `min(OutTicks.size(), GetMaxTimestampQueriesPerSlot())` ticks.
	/// @return Number of ticks written (`0` when the slot has no previous round / no timestamps).
	[[nodiscard]] virtual std::uint32_t ReadFrameTimestamps(std::size_t Slot,
		std::span<std::uint64_t> OutTicks) const = 0;

	// ── Frame execution / parallel recording ───────────────────────────────────────────────

	/// @brief Waits that slot's previous GPU fence and resets its per-worker command pools.
	virtual void BeginFrameSlot(std::size_t Slot) = 0;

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
	/// This is the observable behind the GPU-driven "steady state never synchronizes" gate: an upload of a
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
};

/// @brief Anonymous cross-DLL lookup of the RHI service (`nullptr` when `RHI` is not installed).
[[nodiscard]] inline IRHI* GetRHI() noexcept
{
	return GetService<IRHI>();
}

} // namespace Maho