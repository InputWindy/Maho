/// @file
/// @brief The FROZEN GPU parameter ABI: the deterministic parameter layout, the 64-byte per-instance GPU
///        header, the frame constant block (material globals + light context) and the std430 pack of the
///        single unified `MaterialParamSSBO`.
///
/// Three constraints shape everything here:
///   1. **`IRHI` freezes Set 0 at 4 UBO / 8 Sampler / 4 SSBO / 4 StorageImage.** A material table that
///      wanted one SSBO per material would blow the whole budget on the FIRST material, so the entire
///      material system (headers, `vec4` parameter data, packed texture references, L3 custom data) lives
///      in ONE `std430` buffer occupying exactly ONE Set 0 SSBO slot.
///   2. **A GPU layout must never depend on an INSTANCE.** The Master Material freezes the layout once
///      (sorted by `(SpaceType, Name)`, `vec4`-packed with no `vec3` holes), and every Material Instance of
///      it reuses that layout verbatim. That is what makes a value edit a `memcpy` instead of a recompile.
///   3. **No `uint16` truncation anywhere.** UE's `MaterialUniformExpressions` has a documented 16-bit
///      offset clamp; every offset here is 32-bit, so a material with 65 536 `vec4` slots still addresses
///      correctly.
///
/// The layout math is header-only and pure CPU on purpose: the Sandbox unit test (and an Agent's
/// `material.compile_check`) can grade it with no device, no RHI and no `Material.dll` at all.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialTypes.h>

#include <Math/IMath.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho
{

// ── The build-time generated half of UBO 0 (`maho_generate_ubo_layout`) ───────────────────────────
//
// `Private/Shaders/Blocks/MaterialFrameConstants.block` is the block's ONLY declaration.
// `maho_generate_ubo_layout` (cmake/MahoUboLayout.cmake, called from this plugin's `CMakeLists.txt`)
// turns it into `MaterialFrameConstants.generated.h` in the BUILD tree, holding -- from ONE std140
// pass -- `KMaterialFrameBlockBytes` (288), the per-field `Offset_` / `Span_` constants,
// `KMaterialFrameSet` / `KMaterialFrameBinding` (the `.block` spells both as numbers) and
// `KMaterialFrameBlockGlsl`, the GLSL declaration itself.
//
// The SAME generated text reaches every consumer of UBO 0: the run-time emitter appends it to each
// generated material shader (`MaterialGlslEmitter.cpp`), and the two fallback stages splice it at their
// `//@MAHO_UBO_BLOCK@` marker (`MaterialModule.cpp`). A field added to the `.block` therefore reaches
// the CPU record's asserts, every generated shader and the fallback at once.
//
// The generated header carries no `#include` of its own -- it is expanded INSIDE the namespace below,
// so a standard header pulled in there would be a namespace-pollution bug -- which is why `<cstdint>`
// above must precede it.
namespace MaterialGpuLayout
{
#include "MaterialFrameConstants.generated.h"
} // namespace MaterialGpuLayout

/// @brief "This parameter has no texture slot / no bool bit" sentinel.
inline constexpr std::uint32_t KMaterialInvalidSlot = 0xFFFFFFFFu;

/// @brief How many dynamic `Bool` parameters the header's 32-bit `BoolBits` word can carry.
inline constexpr std::uint32_t KMaterialMaxBoolParams = 32u;

/// @brief A magic stamped into `FMaterialGlobalConstants::LayoutMagic` (a shader asserts it in Debug).
inline constexpr std::uint32_t KMaterialLayoutMagic = 0x4D415448u; ///< "MATH"

/// @brief Identifier of the Maho coordinate convention, hashed into every shader key.
///
/// Changing the world basis, the depth range or the matrix convention MUST change this constant, because
/// it is the only thing that invalidates a cached SPIR-V blob when such a change lands.
inline constexpr std::uint32_t KMaterialCoordinateConventionV1 = 1u; ///< RH, +Y up, -Z forward, Reverse-Z, column-major, M*v

// ── The unified `MaterialParamSSBO`'s frozen capacities ────────────────────────────────────────────
//
// These three numbers are baked into the emitted GLSL's `std430` array sizes, so they are ABI, not policy:
// `FMaterialServiceConfig` is CLAMPED to them at `Initialize` (a larger request is refused rather than
// silently producing a shader whose array is shorter than the data the CPU writes).

/// @brief How many material instances one `MaterialParamSSBO` can describe.
inline constexpr std::uint32_t KMaterialSsboMaxInstances = 64u;
/// @brief Total `vec4` parameter slots in the SSBO's parameter region.
inline constexpr std::uint32_t KMaterialSsboMaxParamVec4 = 1024u;
/// @brief Total packed texture-reference slots in the SSBO's texture region.
inline constexpr std::uint32_t KMaterialSsboMaxTextureRefs = 256u;

/// @brief How many `vec4` parameter rows ONE instance owns (`16` == 64 scalar slots).
///
/// A fixed per-instance STRIDE is what makes a Material Instance edit a `memcpy` into a slice that no
/// neighbour can move: the header carries the slice's base, and the analyzer rejects a schema that would
/// not fit, so the buffer can never be overrun at run time.
inline constexpr std::uint32_t KMaterialSsboParamVec4PerInstance =
	KMaterialSsboMaxParamVec4 / KMaterialSsboMaxInstances;

/// @brief How many packed texture references ONE instance owns (`4`, which is also the Desktop limit).
inline constexpr std::uint32_t KMaterialSsboTextureRefsPerInstance =
	KMaterialSsboMaxTextureRefs / KMaterialSsboMaxInstances;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) One frozen parameter slot
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Where one declared parameter ended up in the single unified parameter buffer.
///
/// Exactly ONE of the three addresses is meaningful, chosen by the parameter's type:
///   - a numeric parameter gets `Vec4Offset` (+ `ComponentOffset`), i.e. `ParamData[Vec4Offset][Component]`;
///   - a texture parameter gets `TextureSlotIndex`, i.e. `TextureRefs[TextureSlotIndex]`;
///   - a `Bool` gets `BoolBitIndex`, i.e. `(Header.BoolBits >> BoolBitIndex) & 1`.
struct FMaterialParamSlot
{
	std::string             Name;
	EMaterialParamType      Type      = EMaterialParamType::Float;
	EMaterialParamSpaceType SpaceType = EMaterialParamSpaceType::Uniform;

	/// @brief Index into the SSBO's `vec4 ParamData[]` region.
	std::uint32_t Vec4Offset      = 0;
	/// @brief Component `0..3` inside that `vec4` (a `vec3` may straddle two slots — that is the "no hole" rule).
	std::uint32_t ComponentOffset = 0;

	std::uint32_t TextureSlotIndex = KMaterialInvalidSlot;
	std::uint32_t BoolBitIndex     = KMaterialInvalidSlot;

	/// @brief How many `float` components the value occupies (`0` for textures / bools).
	[[nodiscard]] constexpr std::uint32_t GetComponentCount() const noexcept
	{
		switch (Type)
		{
		case EMaterialParamType::Float:  return 1u;
		case EMaterialParamType::Float2: return 2u;
		case EMaterialParamType::Float3: return 3u;
		case EMaterialParamType::Float4: return 4u;
		case EMaterialParamType::Int:    return 1u;
		case EMaterialParamType::Bool:   return 0u;
		case EMaterialParamType::Mat4:   return 16u;
		default:                         return 0u;
		}
	}

	/// @brief `true` for `Texture2D` / `TextureCube` / `Texture2DArray` / `VirtualTexture`.
	[[nodiscard]] constexpr bool IsTexture() const noexcept
	{
		switch (Type)
		{
		case EMaterialParamType::Texture2D:
		case EMaterialParamType::TextureCube:
		case EMaterialParamType::Texture2DArray:
		case EMaterialParamType::VirtualTexture:
			return true;
		default:
			return false;
		}
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The frozen layout of one Master Material
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The complete, deterministic parameter layout of ONE Master Material.
struct FMaterialParamLayout
{
	std::vector<FMaterialParamSlot> Slots;

	std::uint32_t ParamVec4Count    = 0;
	std::uint32_t TextureParamCount = 0;
	std::uint32_t BoolParamCount    = 0;

	/// @brief FNV-1a 64 over the ORDERED `(name, type, space, address)` stream (no pointer, no `typeid`).
	std::uint64_t LayoutHash = 0;

	/// @brief Finds a slot by name (`nullptr` when the schema has no such parameter).
	[[nodiscard]] const FMaterialParamSlot* FindSlot(std::string_view SlotName) const noexcept
	{
		for (const FMaterialParamSlot& Slot : Slots)
		{
			if (Slot.Name == SlotName)
			{
				return &Slot;
			}
		}
		return nullptr;
	}

	/// @brief `true` when the schema declares this exact name (used by the instance writer to reject typos).
	[[nodiscard]] bool HasSlot(std::string_view SlotName) const noexcept
	{
		return FindSlot(SlotName) != nullptr;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) GPU blocks (std430 header + std140 frame constants)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One material instance's GPU header: exactly ONE 64-byte cache line, `std430`-safe.
struct alignas(16) FMaterialGpuHeader
{
	std::uint32_t ParamVec4Offset  = 0; ///< first `vec4` index inside the SSBO's parameter region
	std::uint32_t ParamVec4Count   = 0; ///< frozen parameter block size in `vec4`s
	std::uint32_t TextureRefOffset = 0; ///< first index inside the SSBO's texture-reference region
	std::uint32_t TextureRefCount  = 0; ///< frozen texture reference count

	std::uint32_t ShadingBinId    = 0;  ///< 0..16383 (14-bit, the VisBuffer tile-binning route)
	std::uint32_t ShadingModelType = 0; ///< `EShadingModelType`
	std::uint32_t MaterialFlags   = 0;  ///< bit0 TwoSided, bit1 Masked, bit2 RvtBlend, bit3 ClearCoat,
	                                    ///< bit4 Fuzz, bit5 Aniso, bit6 Outline, bit7 CustomLighting
	std::uint32_t BoolBits        = 0;  ///< 32 dynamic bools (UE `HLSLMaterialTranslator.cpp:4350-4368`)

	float         AlphaClipValue     = 0.5f;
	std::uint32_t OutlineColorRgba8  = 0; ///< UNORM8x4 of the linear colour (a GPU-side compare/debug aid)
	float         OutlineWidthMeters = 0.0f;
	std::uint32_t LayoutVersion      = 0; ///< Debug: a shader compares it against its compiled-in expectation

	std::uint32_t Reserved[4] = {};
};

static_assert(sizeof(FMaterialGpuHeader) == 64,
	"FMaterialGpuHeader must be exactly one 64-byte cache line (one load per material in a shading bin)");
static_assert(alignof(FMaterialGpuHeader) == 16,
	"FMaterialGpuHeader must be 16-byte aligned so std430 array stride == sizeof");
static_assert(offsetof(FMaterialGpuHeader, BoolBits) == 28,
	"the std430 layout is frozen: a shader decodes these fields by offset");
static_assert(offsetof(FMaterialGpuHeader, Reserved) == 48,
	"the std430 layout is frozen: Reserved[4] closes the 64-byte line");

/// @brief `FMaterialGpuHeader::MaterialFlags` bits (frozen).
enum class EMaterialGpuFlagType : std::uint32_t
{
	None           = 0,
	TwoSided       = 1u << 0,
	Masked         = 1u << 1,
	RvtBlend       = 1u << 2,
	ClearCoat      = 1u << 3,
	Fuzz           = 1u << 4,
	Anisotropy     = 1u << 5,
	Outline        = 1u << 6,
	CustomLighting = 1u << 7,
	WaterOptical   = 1u << 8,
	Foliage        = 1u << 9,
	Unlit          = 1u << 10,
};

/// @brief The region map of the ONE unified `MaterialParamSSBO` (UBO 0's first 64 bytes on the GPU).
///
/// Every field is an absolute BYTE offset into the buffer, so a shader indexes a region with
/// `(ByteOffset + Index * Stride) / 4` and never has to know the C++ struct order.
struct alignas(16) FMaterialGlobalConstants
{
	std::uint32_t HeaderOffsetBytes     = 0; ///< `FMaterialGpuHeader[]` region start
	std::uint32_t ParamDataOffsetBytes  = 0; ///< `vec4 ParamData[]` region start
	std::uint32_t TextureRefOffsetBytes = 0; ///< `uint TextureRefs[]` region start
	std::uint32_t CustomDataOffsetBytes = 0; ///< `vec4 CustomData[][4]` region start

	std::uint32_t InstanceCount = 0; ///< how many headers are live this frame
	std::uint32_t LayoutMagic   = KMaterialLayoutMagic;

	std::uint32_t Reserved[10] = {};
};

static_assert(sizeof(FMaterialGlobalConstants) == 64,
	"the material constants block is four uvec4 rows = 64 bytes (the head of the UBO 0 block)");
static_assert(offsetof(FMaterialGlobalConstants, InstanceCount) == 16,
	"the region map is frozen: uvec4 0 carries the four byte offsets, uvec4 1 the counts");
static_assert(offsetof(FMaterialGlobalConstants, Reserved) == 24,
	"the reserved tail pads the block to 64 bytes");

/// @brief The unified lighting environment every shading model consumes (UBO 0, after the material block).
///
/// One read-only block for all seven shading models: sun direction/irradiance, the ambient (sky L2 SH
/// fitted to a flat term), the global world parameters (wetness / snow / wind / time) and the view
/// parameters. Reverse-Z means `ViewProj` maps the near plane to `1.0` and the far plane to `0.0`;
/// `ViewportParams.z` carries `FrontFaceSign` so no shader hard-codes a handedness.
struct alignas(16) FMaterialLightContext
{
	FMat4 ViewProj;          ///< column-major `M * v`, Reverse-Z
	FMat4 InvViewProj;       ///< for depth reconstruction / world-position rebuild

	FVec4 CameraPositionTime;    ///< xyz = camera world position, w = `TimeSeconds`
	FVec4 SunDirectionIntensity; ///< xyz = unit vector TO the sun, w = global intensity scale
	FVec4 SunColorLinear;        ///< linear HDR sun irradiance (already colour-temperature applied)
	FVec4 AmbientColorLinear;    ///< linear HDR ambient (sky irradiance, L2 SH flattened)
	FVec4 GlobalParams;          ///< x wetness, y snow coverage, z wind speed, w time-of-day [0,1)
	FVec4 ViewportParams;        ///< x width, y height, z `FrontFaceSign`, w exposure scale
};

static_assert(sizeof(FMaterialLightContext) == 224,
	"the light context is two mat4 (128 B) + six vec4 (96 B) = 224 bytes");
static_assert(offsetof(FMaterialLightContext, ViewProj) == 0 && offsetof(FMaterialLightContext, InvViewProj) == 64,
	"the light context is std140: mat4 at 0 and 64, then vec4 rows from 128");
static_assert(offsetof(FMaterialGlobalConstants, InstanceCount) == 16
		&& offsetof(FMaterialGlobalConstants, Reserved) == 24,
	"the 64 B region map is four uvec4 rows: row 1 starts at the count pair (16), the reserved tail at 24");

/// @brief The complete UBO 0 block: the material region map FOLLOWED BY the light context.
///
/// Two documents wanted "the material globals at UBO 0" and "the light protocol at UBO 0"; they are the
/// same block, material map first, so a single descriptor satisfies both and a pass needs exactly ONE
/// uniform binding out of the four Set 0 allows.
struct alignas(16) FMaterialFrameConstants
{
	FMaterialGlobalConstants Globals; ///< offset 0, 64 B
	FMaterialLightContext    Light;   ///< offset 64, 224 B

	/// @brief Fills the light half from explicit values (the caller owns the matrices' convention).
	void SetLight(const FMat4& InViewProj, const FMat4& InInvViewProj, const FVec3& CameraPosition,
		float TimeSeconds, const FVec3& SunDirection, float SunIntensity, const FVec3& SunColor,
		const FVec3& AmbientColor, float Wetness, float SnowCoverage, float WindSpeed,
		float TimeOfDay, float ViewportWidth, float ViewportHeight, float FrontFaceSign) noexcept
	{
		Light.ViewProj      = InViewProj;
		Light.InvViewProj   = InInvViewProj;
		Light.CameraPositionTime = FVec4{ CameraPosition.X, CameraPosition.Y, CameraPosition.Z, TimeSeconds };
		Light.SunDirectionIntensity = FVec4{ SunDirection.X, SunDirection.Y, SunDirection.Z, SunIntensity };
		Light.SunColorLinear   = FVec4{ SunColor.X, SunColor.Y, SunColor.Z, 1.0f };
		Light.AmbientColorLinear = FVec4{ AmbientColor.X, AmbientColor.Y, AmbientColor.Z, 1.0f };
		Light.GlobalParams     = FVec4{ Wetness, SnowCoverage, WindSpeed, TimeOfDay };
		Light.ViewportParams   = FVec4{ ViewportWidth, ViewportHeight, FrontFaceSign, 1.0f };
	}
};

static_assert(sizeof(FMaterialFrameConstants) == 288,
	"UBO 0 is 64 B of material region map + 224 B of light context = 288 bytes (std140, no padding)");
static_assert(offsetof(FMaterialFrameConstants, Light) == 64,
	"the light context starts immediately after the 64-byte material block");

// ── THE CPU <-> GLSL LAYOUT GUARD FOR UBO 0 (one assert per GLSL row, mapped explicitly) ─────────
//
// `offsetof` is the CPU compiler's answer; `KMaterialFrameOffset_<Row>` is the GPU's, from the pass that
// emitted the GLSL `layout(offset = N)`. The GLSL block is TWELVE FLAT ROWS while this record nests the
// same bytes in `Globals` (FMaterialGlobalConstants, 64 B = rows `Globals0..3`) and `Light`
// (FMaterialLightContext, 224 B = the eight rows from `ViewProj` on). A GLSL row that covers SEVERAL
// C++ scalars therefore may NOT be asserted with `offsetof(T, Row)`: each row is mapped to the member
// that really owns its bytes, and its width is asserted separately.
static_assert(sizeof(FMaterialFrameConstants) == MaterialGpuLayout::KMaterialFrameBlockBytes,
	"FMaterialFrameConstants must be EXACTLY the generated std140 block: "
	"Private/Shaders/Blocks/MaterialFrameConstants.block is the single source of truth for its rows, "
	"their order and its 288 B size");
static_assert(MaterialGpuLayout::KMaterialFrameSet == 0u
		&& MaterialGpuLayout::KMaterialFrameBinding == 0u,
	"UBO 0 is Set 0 binding 0 -- the one uniform binding a material pipeline declares");
// Rows 0..3: the 64 B region map, four `uvec4` (each 16 B wide).
static_assert(offsetof(FMaterialFrameConstants, Globals) == MaterialGpuLayout::KMaterialFrameOffset_Globals0,
	"Globals0 = the four region byte offsets: it starts at the first byte of FMaterialGlobalConstants");
static_assert(offsetof(FMaterialFrameConstants, Globals) + offsetof(FMaterialGlobalConstants, InstanceCount)
		== MaterialGpuLayout::KMaterialFrameOffset_Globals1,
	"Globals1 = `InstanceCount` / `LayoutMagic` / two reserved words: it starts at that count pair");
static_assert(offsetof(FMaterialFrameConstants, Globals) + offsetof(FMaterialGlobalConstants, Reserved)
			+ 2u * sizeof(std::uint32_t) == MaterialGpuLayout::KMaterialFrameOffset_Globals2,
	"Globals2 = the reserved tail's third word onwards (Reserved[2..5])");
static_assert(offsetof(FMaterialFrameConstants, Globals) + offsetof(FMaterialGlobalConstants, Reserved)
			+ 6u * sizeof(std::uint32_t) == MaterialGpuLayout::KMaterialFrameOffset_Globals3,
	"Globals3 = the last four reserved words (Reserved[6..9]) -- the end of the 64 B region map");
static_assert(MaterialGpuLayout::KMaterialFrameSpan_Globals0 == 16u
		&& MaterialGpuLayout::KMaterialFrameSpan_Globals1 == 16u
		&& MaterialGpuLayout::KMaterialFrameSpan_Globals2 == 16u
		&& MaterialGpuLayout::KMaterialFrameSpan_Globals3 == 16u,
	"every `Globals*` row is ONE uvec4 (16 B): the 64 B region map is exactly four of them");
// Rows 4..11: the light context, eight rows of the nested FMaterialLightContext.
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, ViewProj)
		== MaterialGpuLayout::KMaterialFrameOffset_ViewProj,
	"ViewProj: the C++ offset inside the nested light context must equal the generated std140 offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, InvViewProj)
		== MaterialGpuLayout::KMaterialFrameOffset_InvViewProj,
	"InvViewProj: the C++ offset inside the nested light context must equal the generated std140 offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, CameraPositionTime)
		== MaterialGpuLayout::KMaterialFrameOffset_CameraPositionTime,
	"CameraPositionTime: the C++ offset inside the nested light context must equal the generated offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, SunDirectionIntensity)
		== MaterialGpuLayout::KMaterialFrameOffset_SunDirectionIntensity,
	"SunDirectionIntensity: the C++ offset inside the nested light context must equal the generated offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, SunColorLinear)
		== MaterialGpuLayout::KMaterialFrameOffset_SunColorLinear,
	"SunColorLinear: the C++ offset inside the nested light context must equal the generated offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, AmbientColorLinear)
		== MaterialGpuLayout::KMaterialFrameOffset_AmbientColorLinear,
	"AmbientColorLinear: the C++ offset inside the nested light context must equal the generated offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, GlobalParams)
		== MaterialGpuLayout::KMaterialFrameOffset_GlobalParams,
	"GlobalParams: the C++ offset inside the nested light context must equal the generated offset");
static_assert(offsetof(FMaterialFrameConstants, Light) + offsetof(FMaterialLightContext, ViewportParams)
		== MaterialGpuLayout::KMaterialFrameOffset_ViewportParams,
	"ViewportParams: the C++ offset inside the nested light context must equal the generated offset");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) The deterministic layout pass (header-only, zero GPU, zero third-party)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

namespace MaterialLayoutDetail
{

/// @brief FNV-1a 64 over a byte stream (the layout hash's only primitive).
[[nodiscard]] inline std::uint64_t HashBytes(std::uint64_t Basis, const void* Data,
	std::size_t Size) noexcept
{
	const auto* Bytes = static_cast<const unsigned char*>(Data);
	std::uint64_t Result = Basis;
	for (std::size_t Index = 0; Index < Size; ++Index)
	{
		Result ^= static_cast<std::uint64_t>(Bytes[Index]);
		Result *= 1099511628211ull;
	}
	return Result;
}

/// @brief FNV-1a 64 over a string's characters (never over its capacity or its pointer).
[[nodiscard]] inline std::uint64_t HashText(std::uint64_t Basis, std::string_view Text) noexcept
{
	return HashBytes(Basis, Text.data(), Text.size());
}

/// @brief `true` when `Lhs` sorts before `Rhs` by `(SpaceType, Name)` — UE `MaterialShader.cpp:1429-1472`.
[[nodiscard]] inline bool ParamLess(const FMaterialParamSlot& Lhs, const FMaterialParamSlot& Rhs) noexcept
{
	if (Lhs.SpaceType != Rhs.SpaceType)
	{
		return static_cast<std::uint32_t>(Lhs.SpaceType) < static_cast<std::uint32_t>(Rhs.SpaceType);
	}
	return Lhs.Name < Rhs.Name;
}

} // namespace MaterialLayoutDetail

/// @brief Computes the ONE frozen parameter layout of a Master Material (+ its flattened layer schemas).
///
/// Determinism rules (each one is asserted by the Sandbox unit test):
///   1. every candidate parameter is collected, then SORTED by `(SpaceType, Name)` — declaration order is
///      irrelevant, so re-ordering the `.mmat`'s `Params` array cannot change a single slot address;
///   2. numeric values are packed component-wise into `vec4` slots with **no holes**: a `Float3` may
///      straddle two slots, and only a `Float4` / `Mat4` forces the cursor onto a fresh slot boundary;
///   3. `Mat4` consumes four consecutive `vec4` slots;
///   4. `Int` occupies one component, stored bit-exactly (`std::bit_cast<float>` on the CPU,
///      `floatBitsToInt` in GLSL), so no integer magnitude is ever lost to float precision;
///   5. textures get a dense `TextureSlotIndex`, `Bool`s get a dense `BoolBitIndex` (max 32);
///   6. `StaticSwitch` parameters are carried in the slot list (the shader key hashes them) but occupy NO
///      GPU storage at all — that is precisely why flipping a static switch recompiles and changing a
///      uniform does not;
///   7. `LayerSlot` parameters are flattened with their layer's name as a `"<Layer>.<Param>"` prefix, in
///      stack order, so a layer's schema can never collide with the master's.
///
/// @param Master The Master Material whose `Params` / `Layers` schemas are frozen.
/// @param Layers The resolved `.mmatlayer` assets, in `Master.Layers` order. A null / missing entry simply
///               contributes no parameters (a layer may be a purely shader-driven effect).
/// @return The layout; `ParamVec4Count` is the SSBO region a single instance needs.
[[nodiscard]] inline FMaterialParamLayout ComputeMaterialParamLayout(const FMaterialAsset& Master,
	const std::vector<const FMaterialLayerAsset*>& Layers)
{
	FMaterialParamLayout Layout;

	// ── 1) Collect every candidate (master first, then each layer with a name prefix) ────────────────
	std::vector<FMaterialParamSlot> Candidates;
	Candidates.reserve(Master.Params.size() + 16u);

	for (const FMaterialParamDesc& Param : Master.Params)
	{
		if (Param.bDeprecated || Param.Name.empty())
		{
			continue;
		}
		FMaterialParamSlot Slot;
		Slot.Name      = Param.Name;
		Slot.Type      = Param.Type;
		Slot.SpaceType = Param.SpaceType;
		Candidates.push_back(std::move(Slot));
	}

	for (std::size_t LayerIndex = 0; LayerIndex < Master.Layers.size() && LayerIndex < KMaterialMaxLayers;
		++LayerIndex)
	{
		const FMaterialLayerAsset* Layer = (LayerIndex < Layers.size()) ? Layers[LayerIndex] : nullptr;
		if (Layer == nullptr)
		{
			continue;
		}
		const std::string Prefix = Layer->Name + ".";
		for (const FMaterialParamDesc& Param : Layer->Params)
		{
			if (Param.bDeprecated || Param.Name.empty())
			{
				continue;
			}
			FMaterialParamSlot Slot;
			Slot.Name      = Prefix + Param.Name;
			Slot.Type      = Param.Type;
			Slot.SpaceType = Param.SpaceType;
			Candidates.push_back(std::move(Slot));
		}
	}

	// ── 2) Deterministic order: `(SpaceType, Name)` ─────────────────────────────────────────────────
	std::sort(Candidates.begin(), Candidates.end(), MaterialLayoutDetail::ParamLess);

	// ── 3) Assign addresses ────────────────────────────────────────────────────────────────────────
	std::uint32_t Vec4Cursor      = 0;
	std::uint32_t ComponentCursor = 0;
	std::uint32_t TextureCursor   = 0;
	std::uint32_t BoolCursor      = 0;

	for (FMaterialParamSlot& Slot : Candidates)
	{
		// A static switch is a compile-time constant: it must NOT consume any GPU storage.
		if (Slot.SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			Layout.Slots.push_back(std::move(Slot));
			continue;
		}

		if (Slot.IsTexture())
		{
			Slot.TextureSlotIndex = TextureCursor++;
			Layout.Slots.push_back(std::move(Slot));
			continue;
		}

		if (Slot.Type == EMaterialParamType::Bool)
		{
			if (BoolCursor < KMaterialMaxBoolParams)
			{
				Slot.BoolBitIndex = BoolCursor++;
			}
			Layout.Slots.push_back(std::move(Slot));
			continue;
		}

		const std::uint32_t Components = Slot.GetComponentCount();
		if (Components == 0u)
		{
			// An unhandled type is recorded with no address so the analyzer can reject it precisely.
			Layout.Slots.push_back(std::move(Slot));
			continue;
		}

		// `Float4` / `Mat4` are natural `vec4` groups: they must start on a slot boundary. Everything else
		// packs component-wise and MAY straddle, which is what removes the `vec3` hole.
		if (Slot.Type == EMaterialParamType::Float4 || Slot.Type == EMaterialParamType::Mat4)
		{
			if (ComponentCursor != 0u)
			{
				ComponentCursor = 0u;
				++Vec4Cursor;
			}
		}

		Slot.Vec4Offset      = Vec4Cursor;
		Slot.ComponentOffset = ComponentCursor;

		ComponentCursor += Components;
		while (ComponentCursor >= 4u)
		{
			ComponentCursor -= 4u;
			++Vec4Cursor;
		}

		Layout.Slots.push_back(std::move(Slot));
	}

	// A trailing partial slot still occupies storage.
	Layout.ParamVec4Count    = Vec4Cursor + ((ComponentCursor > 0u) ? 1u : 0u);
	Layout.TextureParamCount = TextureCursor;
	Layout.BoolParamCount    = BoolCursor;

	// ── 4) The layout hash: the ORDERED schema, never a pointer / `typeid` / container capacity ─────
	std::uint64_t Hash = 14695981039346656037ull;
	Hash = MaterialLayoutDetail::HashBytes(Hash, &KMaterialCoordinateConventionV1, sizeof(std::uint32_t));
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(Layout.Slots.size());
	Hash = MaterialLayoutDetail::HashBytes(Hash, &SlotCount, sizeof(SlotCount));
	for (const FMaterialParamSlot& Slot : Layout.Slots)
	{
		Hash = MaterialLayoutDetail::HashText(Hash, Slot.Name);
		const std::uint8_t Types[2] = { static_cast<std::uint8_t>(Slot.Type),
			static_cast<std::uint8_t>(Slot.SpaceType) };
		Hash = MaterialLayoutDetail::HashBytes(Hash, Types, sizeof(Types));
		const std::uint32_t Addresses[4] = { Slot.Vec4Offset, Slot.ComponentOffset,
			Slot.TextureSlotIndex, Slot.BoolBitIndex };
		Hash = MaterialLayoutDetail::HashBytes(Hash, Addresses, sizeof(Addresses));
	}
	Layout.LayoutHash = Hash;
	return Layout;
}

/// @brief Convenience overload for a Master Material with no resolved layer assets.
[[nodiscard]] inline FMaterialParamLayout ComputeMaterialParamLayout(const FMaterialAsset& Master)
{
	return ComputeMaterialParamLayout(Master, {});
}

} // namespace Maho
