/// @file
/// @brief The FROZEN public value types of `Plugins/Rendering/Material`: 8-byte value handles, the classification
///        enums, the 32-bit packed texture reference, the one-bit static-analysis product, the compile
///        diagnostic and the service configuration / statistics blocks.
///
/// This header is pure mechanism plus pure data:
///   - **zero third-party headers** — no `vulkan/vulkan.h`, no `shaderc`, no `Windows.h`;
///   - **zero cross-plugin headers** — only the standard library and `<Core/Base/TypeToken.h>`-level
///     identity, so a cook process, a CLI tool or the Sandbox can include it without a device;
///   - **every classification is spelled `...Type`** (`EShadingModelType`, `EMaterialPassType`,
///     `EVertexFactoryType`, `EMaterialParamType`, `EMaterialBlendModeType`, ...).
///
/// @note Every enum's underlying type is a fixed-width integer and every enumerator's VALUE is frozen:
///       the values travel inside `FMaterialShaderKey` content hashes and inside the DDC file name, so
///       inserting an enumerator in the middle would silently invalidate (or worse, silently REUSE) a
///       shader that a previous build wrote.
#pragma once

#include <Core/Base/TypeToken.h>
#include <Math/IMath.h>
// `FMaterialServiceConfig`'s three capacity defaults ARE the SSBO ABI (`KMaterialSsboMax*`), so this
// header includes the capacity header instead of spelling the numbers again (R7A).
#include <Material/MaterialSsboCapacity.h>
// `FMaterialPipelineTargetDesc` names the REAL RHI enumerators (format / cull / blend / front face): the
// `RHI.Interfaces` target is header-only, so this stays an include path and never a `.lib`.
#include <RHI/IRHI.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <type_traits>
#include <vector>

namespace Maho
{

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Handles — pure 8-byte value semantics, `Generation == 0` is the invalid sentinel
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Generation-checked handle of one registered Master Material (`.mmat`).
///
/// A destroyed material bumps its generation, so a stale handle is DETECTED instead of aliasing a
/// different material that happens to reuse the index — the same property every `IRHI` handle has.
struct FMaterialHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; ///< 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialHandle&) const noexcept = default;
};

/// @brief Generation-checked handle of one Material Instance (`.mmatinst`, L2 zero-recompile).
struct FMaterialInstanceHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; ///< 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialInstanceHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialInstanceHandle&) const noexcept = default;
};

/// @brief Generation-checked handle of one reusable micro-surface layer (`.mmatlayer`, L1).
struct FMaterialLayerHandle
{
	std::uint32_t Index      = 0;
	std::uint32_t Generation = 0; ///< 0 == invalid

	[[nodiscard]] constexpr bool IsValid() const noexcept { return Generation != 0; }
	[[nodiscard]] constexpr bool operator==(const FMaterialLayerHandle&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialLayerHandle&) const noexcept = default;
};

static_assert(sizeof(FMaterialHandle) == 8 && std::is_trivially_copyable_v<FMaterialHandle>,
	"FMaterialHandle must stay an 8-byte POD value (no cross-DLL owning pointer)");
static_assert(sizeof(FMaterialInstanceHandle) == 8
		&& std::is_trivially_copyable_v<FMaterialInstanceHandle>,
	"FMaterialInstanceHandle must stay an 8-byte POD value");
static_assert(sizeof(FMaterialLayerHandle) == 8 && std::is_trivially_copyable_v<FMaterialLayerHandle>,
	"FMaterialLayerHandle must stay an 8-byte POD value");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Classification enums (all named `...Type`, all values frozen)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which semantic domain a material belongs to (drives which passes even exist).
enum class EMaterialDomainType : std::uint8_t
{
	Surface       = 0, ///< 3D world surface (mesh / NanoMesh / terrain / foliage / water)
	PostProcess   = 1, ///< reserved: full-screen custom post-process material
	DeferredDecal = 2, ///< reserved: deferred decal
	UserInterface = 3, ///< reserved: UI shader
};

/// @brief The blend mode, which drives BOTH pass routing and the PSO blend / depth-write state.
enum class EMaterialBlendModeType : std::uint8_t
{
	Opaque             = 0, ///< VisBuffer + shared PositionOnly depth / shadow
	Masked             = 1, ///< alpha clip: VisBuffer + its OWN masked depth / shadow variant
	Translucent        = 2, ///< straight alpha -> ForwardTranslucent queue (depth write off)
	Additive           = 3, ///< additive glow -> ForwardTranslucent queue
	PremultipliedAlpha = 4, ///< premultiplied alpha -> ForwardTranslucent queue
};

/// @brief The seven built-in shading models. Every one of them outputs PURE LINEAR HDR radiance.
enum class EShadingModelType : std::uint8_t
{
	DefaultLit        = 0, ///< physical PBR + optional ClearCoat / WetLayer / Fuzz slab stack
	StylizedToon      = 1, ///< programmable N.L step ramp, warm/cool shadow tint, rim, shaped highlight
	SubsurfaceFoliage = 2, ///< two-sided wrapped diffuse + GGX back-scatter (UE TwoSidedFoliageBxDF)
	WaterOptical      = 3, ///< Beer-Lambert extinction + analytic in-scatter + Schlick phase
	TranslucentGlass  = 4, ///< physical Fresnel refraction + internal absorption + specular reflection
	Unlit             = 5, ///< pure emissive (no lighting at all, still linear HDR)
	CustomLighting    = 6, ///< sandboxed `CustomLightingCode` with a forced linear HDR exit
	Count             = 7,
};

/// @brief One rendering pass of the multi-pass ShaderMap (the first orthogonal axis of the permutation).
enum class EMaterialPassType : std::uint8_t
{
	DepthOnly           = 0,
	ShadowDepth         = 1,
	VisBufferRaster     = 2,
	MaterialShading     = 3, ///< VisBuffer tile-binned resolve / compute shading
	ForwardTranslucent  = 4,
	OutlinePass         = 5, ///< first class: front-cull normal extrusion + distance-scaled width
	SurfaceCacheCapture = 6, ///< V = L = N + ForceFullyRough, MRT albedo / normal / emissive
	RvtBake             = 7, ///< writes terrain / road / decal attributes into the RVT pages
	MobileForward       = 8, ///< reserved
	RayTracingHitGroup  = 9, ///< reserved
	Count               = 10,
};

/// @brief The geometry source a permutation is specialised for (the second orthogonal axis).
enum class EVertexFactoryType : std::uint8_t
{
	LocalMesh        = 0, ///< standard multi-stream static mesh
	GpuDrivenCluster = 1, ///< GPUDriven / NanoMesh quantised vertex pool
	TerrainCdlod     = 2, ///< WorldFX/Terrain CDLOD quadtree
	FoliageInstanced = 3, ///< WorldFX/Foliage GPU scatter
	WaterGerstner    = 4, ///< WorldFX/Water Gerstner mesh
	SkinnedMesh      = 5, ///< reserved: skinned vertex streams
	Count            = 6,
};

/// @brief Bitmask of "which geometry families may ever ask for this material".
///
/// This is the first of the three pruning gates: a `.mmat` that never sets `UsageFlags::Terrain` can
/// never produce a `TerrainCdlod` permutation, so the variant set stays small by construction.
enum class EMaterialUsageFlags : std::uint32_t
{
	None             = 0,
	LocalMesh        = 1u << 0,
	GpuDrivenCluster = 1u << 1,
	Terrain          = 1u << 2,
	Foliage          = 1u << 3,
	Water            = 1u << 4,
	SurfaceCache     = 1u << 5,
	RvtBake          = 1u << 6,
	SkinnedMesh      = 1u << 7,

	/// @brief What a plain opaque static-mesh material gets by default.
	DefaultAllStatic = LocalMesh | GpuDrivenCluster | SurfaceCache,
};

[[nodiscard]] constexpr EMaterialUsageFlags operator|(EMaterialUsageFlags Lhs,
	EMaterialUsageFlags Rhs) noexcept
{
	return static_cast<EMaterialUsageFlags>(static_cast<std::uint32_t>(Lhs)
		| static_cast<std::uint32_t>(Rhs));
}

[[nodiscard]] constexpr EMaterialUsageFlags operator&(EMaterialUsageFlags Lhs,
	EMaterialUsageFlags Rhs) noexcept
{
	return static_cast<EMaterialUsageFlags>(static_cast<std::uint32_t>(Lhs)
		& static_cast<std::uint32_t>(Rhs));
}

/// @brief `true` when EVERY bit of `Flag` is set in `Value` (`None` is never "set").
[[nodiscard]] constexpr bool HasMaterialUsageFlag(EMaterialUsageFlags Value,
	EMaterialUsageFlags Flag) noexcept
{
	const std::uint32_t Bits = static_cast<std::uint32_t>(Flag);
	return Bits != 0u && (static_cast<std::uint32_t>(Value) & Bits) == Bits;
}

/// @brief The value type of one material parameter (frozen: these values feed the layout hash).
enum class EMaterialParamType : std::uint8_t
{
	Float         = 0,
	Float2        = 1,
	Float3        = 2,
	Float4        = 3,
	Int           = 4,
	Bool          = 5,
	Mat4          = 6,
	Texture2D     = 7,
	TextureCube   = 8,
	Texture2DArray = 9,
	VirtualTexture = 10,
};

/// @brief Where a parameter's value lives, and therefore WHEN it costs a recompile.
enum class EMaterialParamSpaceType : std::uint8_t
{
	Uniform      = 0, ///< L0/L2 value, packed into `MaterialParamSSBO`: changing it NEVER recompiles
	StaticSwitch = 1, ///< compile-time switch: part of `FMaterialShaderKey`, changing it recompiles
	CustomData   = 2, ///< L3 per-instance `vec4[0..3]`: no material instance needed at all
};

/// @brief How two stacked micro-surface layers are combined.
enum class EMaterialLayerBlendType : std::uint8_t
{
	HeightLerp     = 0, ///< height-difference blend with contrast (the default)
	WorldAlignedUp = 1, ///< world +Y aligned triplanar blend (snow / dust settle)
	VertexColor    = 2, ///< vertex-colour masked blend (hand painted variation)
	CurvatureAO    = 3, ///< curvature / AO masked wear (edge highlights, cavity dirt)
	VerticalCoat   = 4, ///< uncorrelated vertical coverage layering (clear coat / wet layer)
};

/// @brief Which storage mechanism a packed texture reference points at.
enum class EMaterialTextureSourceType : std::uint8_t
{
	Bindless2D = 0, ///< Set 1 bindless table slot (HighEnd) or Set 0 slot (Desktop fallback)
	VirtualSVT = 1, ///< `Plugins/Rendering/VirtualTexture` streaming virtual texture id
	VirtualRVT = 2, ///< `Plugins/Rendering/VirtualTexture` runtime virtual texture id
	Cube       = 3, ///< bindless / Set 0 cube sampler
	Array2D    = 4, ///< bindless / Set 0 2D-array sampler
};

[[nodiscard]] constexpr const char* ToString(EMaterialDomainType Value) noexcept
{
	switch (Value)
	{
	case EMaterialDomainType::Surface:       return "Surface";
	case EMaterialDomainType::PostProcess:   return "PostProcess";
	case EMaterialDomainType::DeferredDecal: return "DeferredDecal";
	case EMaterialDomainType::UserInterface: return "UserInterface";
	}
	return "Unknown";
}

[[nodiscard]] constexpr const char* ToString(EMaterialBlendModeType Value) noexcept
{
	switch (Value)
	{
	case EMaterialBlendModeType::Opaque:             return "Opaque";
	case EMaterialBlendModeType::Masked:             return "Masked";
	case EMaterialBlendModeType::Translucent:        return "Translucent";
	case EMaterialBlendModeType::Additive:           return "Additive";
	case EMaterialBlendModeType::PremultipliedAlpha: return "PremultipliedAlpha";
	}
	return "Unknown";
}

[[nodiscard]] constexpr const char* ToString(EShadingModelType Value) noexcept
{
	switch (Value)
	{
	case EShadingModelType::DefaultLit:        return "DefaultLit";
	case EShadingModelType::StylizedToon:      return "StylizedToon";
	case EShadingModelType::SubsurfaceFoliage: return "SubsurfaceFoliage";
	case EShadingModelType::WaterOptical:      return "WaterOptical";
	case EShadingModelType::TranslucentGlass:  return "TranslucentGlass";
	case EShadingModelType::Unlit:             return "Unlit";
	case EShadingModelType::CustomLighting:    return "CustomLighting";
	case EShadingModelType::Count:             return "Count";
	}
	return "Unknown";
}

[[nodiscard]] constexpr const char* ToString(EMaterialPassType Value) noexcept
{
	switch (Value)
	{
	case EMaterialPassType::DepthOnly:           return "DepthOnly";
	case EMaterialPassType::ShadowDepth:         return "ShadowDepth";
	case EMaterialPassType::VisBufferRaster:     return "VisBufferRaster";
	case EMaterialPassType::MaterialShading:     return "MaterialShading";
	case EMaterialPassType::ForwardTranslucent:  return "ForwardTranslucent";
	case EMaterialPassType::OutlinePass:         return "OutlinePass";
	case EMaterialPassType::SurfaceCacheCapture: return "SurfaceCacheCapture";
	case EMaterialPassType::RvtBake:             return "RvtBake";
	case EMaterialPassType::MobileForward:       return "MobileForward";
	case EMaterialPassType::RayTracingHitGroup:  return "RayTracingHitGroup";
	case EMaterialPassType::Count:               return "Count";
	}
	return "Unknown";
}

[[nodiscard]] constexpr const char* ToString(EVertexFactoryType Value) noexcept
{
	switch (Value)
	{
	case EVertexFactoryType::LocalMesh:        return "LocalMesh";
	case EVertexFactoryType::GpuDrivenCluster: return "GpuDrivenCluster";
	case EVertexFactoryType::TerrainCdlod:     return "TerrainCdlod";
	case EVertexFactoryType::FoliageInstanced: return "FoliageInstanced";
	case EVertexFactoryType::WaterGerstner:    return "WaterGerstner";
	case EVertexFactoryType::SkinnedMesh:      return "SkinnedMesh";
	case EVertexFactoryType::Count:            return "Count";
	}
	return "Unknown";
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The 32-bit packed texture reference (Bindless Set 1 / Desktop Set 0 / SVT / RVT in one word)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One texture slot reference, packed into FOUR bytes so a whole texture table fits in an SSBO.
///
/// Bit layout (frozen — the emitter bakes these shifts into the GLSL `MahoSampleTexture` snippet):
/// ```
///   bit  0..19 : bindless slot (0..4095) or virtual-texture id (1..8)
///   bit 20..23 : EMaterialTextureSourceType (0=Bindless2D, 1=VirtualSVT, 2=VirtualRVT, 3=Cube, 4=Array2D)
///   bit 24..27 : ERHISamplerType (0..5)
///   bit 28     : sRGB source flag (the decode is the sampler/format layer's job, never the shader's)
///   bit 29     : normal map (BC5/XY two-channel) flag
///   bit 30     : signed data flag
///   bit 31     : VALID flag
/// ```
struct FMaterialTextureRef
{
	std::uint32_t Packed = 0;

	/// @brief Reserved bindless slots `0..3` of every device's Set 1 table (and the Desktop Set 0 map).
	static constexpr std::uint32_t KDefaultWhiteSlot  = 0;
	static constexpr std::uint32_t KDefaultBlackSlot  = 1;
	static constexpr std::uint32_t KDefaultNormalSlot = 2;
	static constexpr std::uint32_t KDefaultOrmSlot    = 3;
	static constexpr std::uint32_t KSlotMask          = 0x000FFFFFu;
	static constexpr std::uint32_t KSourceShift       = 20u;
	static constexpr std::uint32_t KSamplerShift      = 24u;
	static constexpr std::uint32_t KSrgbBit           = 1u << 28u;
	static constexpr std::uint32_t KNormalMapBit      = 1u << 29u;
	static constexpr std::uint32_t KSignedBit         = 1u << 30u;
	static constexpr std::uint32_t KValidBit          = 1u << 31u;

	/// @brief Packs one reference (`Slot` is masked to 20 bits).
	[[nodiscard]] static constexpr FMaterialTextureRef Pack(std::uint32_t Slot,
		EMaterialTextureSourceType SourceType, std::uint8_t SamplerIndex, bool bSrgb,
		bool bNormalMap, bool bSigned) noexcept
	{
		FMaterialTextureRef Ref;
		Ref.Packed = (Slot & KSlotMask)
			| ((static_cast<std::uint32_t>(SourceType) & 0xFu) << KSourceShift)
			| ((static_cast<std::uint32_t>(SamplerIndex) & 0xFu) << KSamplerShift)
			| (bSrgb ? KSrgbBit : 0u)
			| (bNormalMap ? KNormalMapBit : 0u)
			| (bSigned ? KSignedBit : 0u)
			| KValidBit;
		return Ref;
	}

	/// @brief A valid White/Bindless-default reference (what an unset texture parameter becomes).
	[[nodiscard]] static constexpr FMaterialTextureRef MakeDefault(
		std::uint32_t Slot = KDefaultWhiteSlot) noexcept
	{
		return Pack(Slot, EMaterialTextureSourceType::Bindless2D, 0u, false, false, false);
	}

	[[nodiscard]] constexpr std::uint32_t GetSlot() const noexcept { return Packed & KSlotMask; }
	[[nodiscard]] constexpr EMaterialTextureSourceType GetSourceType() const noexcept
	{
		return static_cast<EMaterialTextureSourceType>((Packed >> KSourceShift) & 0xFu);
	}
	[[nodiscard]] constexpr std::uint8_t GetSamplerIndex() const noexcept
	{
		return static_cast<std::uint8_t>((Packed >> KSamplerShift) & 0xFu);
	}
	[[nodiscard]] constexpr bool IsSrgb() const noexcept { return (Packed & KSrgbBit) != 0u; }
	[[nodiscard]] constexpr bool IsNormalMap() const noexcept { return (Packed & KNormalMapBit) != 0u; }
	[[nodiscard]] constexpr bool IsSigned() const noexcept { return (Packed & KSignedBit) != 0u; }
	[[nodiscard]] constexpr bool IsValid() const noexcept { return (Packed & KValidBit) != 0u; }

	[[nodiscard]] constexpr bool operator==(const FMaterialTextureRef&) const noexcept = default;
	[[nodiscard]] constexpr bool operator!=(const FMaterialTextureRef&) const noexcept = default;
};

static_assert(sizeof(FMaterialTextureRef) == 4 && std::is_trivially_copyable_v<FMaterialTextureRef>,
	"FMaterialTextureRef must stay a 4-byte POD (a whole texture table goes into one SSBO region)");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Outline (a first-class descriptor, not a post-process afterthought)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The inverted-hull outline parameters of one Master Material.
///
/// The width curve exists because a constant world-space width turns into a black smear at 500 m and a
/// kilometre-wide band at 1 m: `WidthMeters` is scaled by a curve that is `NearDistanceScale` up close
/// and `FarDistanceScale` at (or beyond) `FarDistanceMeters`, interpolated in METRES, not in pixels.
struct FMaterialOutlineDesc
{
	bool   bEnabled            = false;
	float  WidthMeters         = 0.0f;  ///< base world-space width (metres, at the near end)
	FVec4  ColorLinear         = FVec4{ 0.0f, 0.0f, 0.0f, 1.0f }; ///< linear HDR, NOT sRGB
	float  NearDistanceScale   = 1.0f;
	float  FarDistanceScale    = 0.35f;
	float  FarDistanceMeters   = 200.0f;
	bool   bUseSmoothedNormal  = true;  ///< extrude along the averaged normal (no split seams)
	std::uint32_t ScreenOutlineMaskId = 0; ///< stencil / mask id for screen-space outline composition
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The static analysis product (a first-class compilation output, hashed into the DDC key)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Everything the analyzer could prove about a Master Material WITHOUT a GPU.
///
/// Every flag here is a compile-time DECISION input: `bUsesWPO` decides whether the material can share
/// the engine-wide PositionOnly depth pass at all, `bNeedsDerivatives` decides whether the tile-binned
/// compute path is legal, `UsedTexCoordMask` decides how many UV interpolators are emitted.
struct FMaterialStaticAnalysisResult
{
	bool bUsesWPO              = false; ///< `VertexOffsetCode` is non-empty (breaks the shared depth PSO)
	bool bUsesPixelDepthOffset = false;
	bool bReadsSceneColor      = false;
	bool bReadsSceneDepth      = false;
	bool bUsesAnisotropy       = false;
	bool bUsesClearCoat        = false;
	bool bUsesFuzz             = false;
	bool bUsesRvtTerrainBlend  = false;
	bool bUsesCustomData       = false;
	bool bNeedsDerivatives     = false; ///< explicit `dFdx` / `dFdy` (forces a 2x2 quad bin)
	bool bUsesVirtualTexture   = false;
	bool bIsMasked             = false;
	bool bWritesEveryPixel     = true;  ///< Opaque && !Masked && !PDO

	/// @brief Bitmap of used UV sets: the highest set bit + 1 IS `NumTexCoords` (UE has no such field).
	std::uint32_t UsedTexCoordMask = 1u;
	/// @brief Bitmap of required vertex attributes (an unused stream is never bound).
	std::uint32_t RequiredVertexAttrMask = 0u;

	/// @brief Frozen by the layout pass; a Material Instance may NEVER change these three.
	std::uint32_t ParamVec4Count   = 0u;
	std::uint32_t TextureParamCount = 0u;
	std::uint32_t BoolParamCount   = 0u;

	/// @brief How many UV interpolator PAIRS the generated VS must emit (`popcount`-derived).
	///
	/// UE has NO `NumTexCoords` field: the count is "the highest allocated slot + 1", which is exactly
	/// what `HLSLMaterialTranslator::GetNumUserTexCoords()` computes with `FindLast(true) + 1`.
	[[nodiscard]] std::uint32_t GetTexCoordCount() const noexcept
	{
		std::uint32_t Highest = 0;
		for (std::uint32_t Bit = 0; Bit < 32u; ++Bit)
		{
			if ((UsedTexCoordMask & (1u << Bit)) != 0u)
			{
				Highest = Bit + 1u;
			}
		}
		return (Highest != 0u) ? Highest : 1u;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The structured compile diagnostic (the Agent / MCP closure)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One structured compile outcome, mapped back onto the AUTHOR'S code block.
///
/// The `shaderc` text is line-numbered against the GENERATED GLSL; `Section` + `Line` are the product of
/// the `#line` sentinel mapping, so an Agent can answer "your `.mmat` surface body line 4 does not
/// compile" instead of dumping 900 lines of emitted GLSL.
struct FMaterialCompileDiagnostic
{
	bool          bSuccess = false;
	std::string   Section;    ///< "SurfaceCode" | "VertexOffsetCode" | "CustomLightingCode" | "Template"
	std::uint32_t Line     = 0; ///< 1-based line INSIDE that author block (0 = not attributable)
	std::uint32_t Column   = 0;
	std::string   Message;    ///< the first normalized compiler line
	std::string   RawCompilerLog; ///< the complete, untouched compiler output
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) Serialization format + service configuration / pipeline request / statistics
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Which physical encoding a `.mmat` / `.mmatlayer` / `.mmatinst` is read or written in.
///
/// Declared here (instead of reusing `EArchiveFormatType`) so this public header stays free of the
/// `Archive.Interfaces` include: a material is serializable through `IArchiveService` at RUN time, and the
/// plugin's own dependency list is the only place that names the archive hub.
enum class EMaterialCodecFormat : std::uint8_t
{
	Json   = 0, ///< UTF-8 RFC-8259, diff-able in git and directly writable by an Agent
	Binary = 1, ///< compact self-describing `"MARC"` stream (the shipping/cook form)
};

/// @brief How the material service is installed.
///
/// A cook process or the Sandbox installs it with everything at its default (no RHI, no Render, no VFS)
/// and still gets the whole CPU half: static analysis, frozen layouts, content hashing, DDC keys, the IR
/// codecs and the pure-CPU math reference used by the unit tests.
///
/// @note There is deliberately NO frame-ring-depth member here. The ring depth is the DEVICE's K
///       (`IRenderService::GetFramesInFlight()`, itself `IRHI::GetFramesInFlight()`), read once in
///       `FMaterialModule::Initialize`; a configurable copy was a second truth source that could (and did)
///       disagree with the renderer's ring and silently drop or re-use another frame's parameter buffer.
struct FMaterialServiceConfig
{
	/// @brief How many material instances the unified `MaterialParamSSBO` can describe (>= 1).
	///
	/// These three defaults ARE the ABI (`Material/MaterialSsboCapacity.h`), never a second copy of the
	/// numbers: `Initialize` clamps a larger request down to them, so a config that drifted from the
	/// emitted `std430` array lengths would silently truncate the table.
	std::uint32_t MaxInstances = KMaterialSsboMaxInstances;
	/// @brief Total `vec4` parameter slots in the SSBO's parameter region (>= 16).
	std::uint32_t MaxParamVec4 = KMaterialSsboMaxParamVec4;
	/// @brief Total packed texture-reference slots in the SSBO's texture region (>= 16).
	std::uint32_t MaxTextureRefs = KMaterialSsboMaxTextureRefs;
	/// @brief Virtual directory the disk DDC lives in (a memory fallback is used when it cannot mount).
	std::string   DdcVirtualDirectory = "/Saved/MaterialDDC";
	/// @brief When non-null, SPIR-V production is submitted to the HOST's flat task system.
	///
	/// The plugin never creates a thread of its own (that would be a private pool): a null value simply
	/// makes `PumpAsyncCompilations` do the same work inline on the frame thread.
	void*         AsyncTaskSystem = nullptr;
	/// @brief A ceiling on compilations performed inside ONE `PumpAsyncCompilations` call.
	std::uint32_t MaxCompilesPerPump = 4;
	/// @brief When true the four reserved 1x1 default textures are created on the GPU.
	bool          bCreateDefaultTextures = true;
};

/// @brief One `GetOrFallbackGraphicsPipeline` request's render-target shape.
///
/// It names the real RHI enumerators (`RHI.Interfaces` is a header-only dependency of this plugin), so a
/// caller cannot pass an out-of-range integer and silently get a pipeline with the wrong blend state.
struct FMaterialPipelineTargetDesc
{
	/// @brief The colour attachment format (`Unknown` for a depth-only pass).
	ERHIFormat         ColorFormat  = ERHIFormat::R8G8B8A8_UNorm;
	/// @brief The depth attachment format (`Unknown` for a colour-only pass).
	ERHIFormat         DepthFormat  = ERHIFormat::D32_SFloat;
	bool               bDepthTest   = true;
	bool               bDepthWrite  = true;
	/// @brief `Front` is what the inverted-hull outline pass renders with.
	ERHICullMode       CullMode     = ERHICullMode::Back;
	ERHIFrontFace      FrontFace    = ERHIFrontFace::CounterClockwise;
	ERHIBlendModeType  BlendMode    = ERHIBlendModeType::Opaque;
	/// @brief Push-constant bytes the pass reads (`0` or `sizeof(FMaterialGlobalConstants)`).
	std::uint32_t      PushConstantBytes = 0;

	// ── Gap #1 / 1.3: the OPTIONAL multi-render-target capture contract (APPENDED) ──────────────────
	//
	// The `SurfaceCacheCapture` pass is a FOUR-target capture (`Target0 = sqrt(albedo) + opacity`,
	// `Target1 = albedo`, `Target2 = normal`, `Target3 = emissive`), and until now this descriptor could not
	// express it: one `ColorFormat` and no depth, so the surface cache's hardware capture was permanently
	// "armed but unexercised" and every card fell back to the CPU software rasteriser.
	//
	// BOTH fields keep their 100 %-compatible defaults, so every existing caller (a single-target material
	// pass) produces the exact pipeline it produced before:
	//   * `ColorAttachmentCount == 1` and `ExtraColorFormats` all `Unknown` -- the historical shape;
	//   * a caller that asks for more sets `ColorAttachmentCount = 1 + ExtraCount` and fills
	//     `ExtraColorFormats[0 .. ExtraCount-1]` in `layout(location)` order (attachment 0 is still
	//     `ColorFormat`).
	//
	// The array is FIXED-SIZE (three) instead of a `std::vector` on purpose: this header is included by
	// plugin consumers on the frame path, and a fixed tail makes `FMaterialPipelineTargetDesc` trivially
	// copyable / comparable with no allocation -- which is also what lets the PSO sub-key hash it field by
	// field.
	/// @brief How many colour attachments this pass writes (`1` by default, `1 + ExtraCount` for a capture).
	std::uint32_t      ColorAttachmentCount = 1u;
	/// @brief Colour attachments 1..N, in `layout(location)` order (`Unknown` == unused tail entry).
	ERHIFormat         ExtraColorFormats[3]{};
};

/// @brief Live counters / capacities of the material service (diagnostics + regression assertions).
struct FMaterialServiceStats
{
	std::uint32_t MaterialCount      = 0;
	std::uint32_t LayerCount         = 0;
	std::uint32_t InstanceCount      = 0;
	std::uint32_t MaxInstances       = 0;
	std::uint32_t ShaderCompileCount = 0; ///< SPIR-V production attempts (a value edit must NOT move it)
	std::uint32_t ShaderCacheHits    = 0;
	std::uint32_t DdcHits            = 0;
	std::uint32_t DdcMisses          = 0;
	std::uint32_t DdcDiskWrites      = 0;
	std::uint32_t PipelineCount      = 0;
	std::uint32_t PendingCompiles    = 0;
	std::uint64_t ParamBufferBytes   = 0;
	std::uint64_t DirtyFlushCount    = 0;
	bool          bGpuReady          = false;
};

} // namespace Maho
