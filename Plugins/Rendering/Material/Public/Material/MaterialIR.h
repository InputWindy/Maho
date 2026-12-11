/// @file
/// @brief The TYPED Material IR: `.mmat` (Master Material), `.mmatlayer` (reusable micro-surface layer) and
///        `.mmatinst` (zero-recompile Material Instance) as PLAIN VALUE STRUCTS.
///
/// There is deliberately no node graph here. UE 5.6's own direction is exactly this: a declarative IR plus
/// a named-parameter template (`FMaterialIRModule` -> `FMaterialIRToHLSLTranslator` ->
/// `FStringTemplateResolver`), not the historical string-concatenating translator. A textual, typed IR is
/// also what makes an Agent a first-class author: the whole material is one JSON document a model can read
/// and write, and every field is reflected (`<Reflect/IReflect.h>`) so the Archive codecs already know how
/// to serialize it.
///
/// Layering (and why zero recompiles happen):
///   - **L0 `.mmat`** — the Master Material. Its parameter SCHEMA (names, types, spaces) is frozen at
///     registration time into `FMaterialParamLayout`; the GPU layout is therefore a property of the
///     material, never of an instance.
///   - **L1 `.mmatlayer`** — a reusable micro surface (stone / moss / snow / water film / metal flake)
///     referenced by guid from a Master's fixed linear layer stack (max four, no recursion).
///   - **L2 `.mmatinst`** — values only. `Scalar/Vector/Int/Bool/Texture` overrides are written into the
///     unified `MaterialParamSSBO` at the next frame boundary: 0 recompiles, 0 `vkDeviceWaitIdle`.
///   - **L3 per-instance** — `FVec4 CustomData[4]` hanging off the RENDER instance (wind phase, per-plant
///     tint, wetness, damage), so a whole meadow is one material instance.
///
/// @note Every struct is default-constructible and reflect-friendly: no unions, no anonymous structs, no
///       bitfields and no pointers, so `TReflectTypeBuilder<T>` can measure every field offset.
#pragma once

#include <Material/MaterialTypes.h>

#include <Asset/AssetContainer.h>
#include <Math/IMath.h>

#include <cstdint>
#include <string>
#include <vector>

namespace Maho
{

/// @brief The newest `.mmat` / `.mmatlayer` / `.mmatinst` schema version this build understands.
inline constexpr std::uint32_t KMaterialAssetVersion = 1;

/// @brief Hard ceiling on a Master Material's linear layer stack (no recursion, no tree).
inline constexpr std::uint32_t KMaterialMaxLayers = 4;

/// @brief Hard ceiling on a `.mmatinst` inheritance chain (cycles are rejected, not tolerated).
inline constexpr std::uint32_t KMaterialMaxInstanceInheritanceDepth = 8;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) Parameters
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One declared parameter of a Master Material (a SCHEMA entry, not a value).
///
/// The declaration ORDER in `FMaterialAsset::Params` is irrelevant: the analyzer sorts by
/// `(SpaceType, Name)` before assigning slots and before hashing, so two materials that differ only in
/// declaration order produce byte-identical layouts and identical content hashes (UE
/// `MaterialShader.cpp:1429-1472` does the same with its static parameter set).
struct FMaterialParamDesc
{
	std::string             Name;
	EMaterialParamType      Type      = EMaterialParamType::Float;
	EMaterialParamSpaceType SpaceType = EMaterialParamSpaceType::Uniform;

	/// @brief Default value (the component count used depends on `Type`).
	FVec4                   DefaultFloat4 = FVec4{ 0.0f, 0.0f, 0.0f, 1.0f };
	std::int32_t            DefaultInt     = 0;
	bool                    DefaultBool    = false;

	/// @brief The default texture (a guid resolved by the asset layer, or the reserved white/black slot).
	FAssetGuid              DefaultTextureGuid{};

	/// @brief Editor range (a UI drag-clamp; it is NOT enforced in the shader).
	float                   MinValue = 0.0f;
	float                   MaxValue = 1.0f;

	/// @brief Inspector grouping (`"Appearance"`, `"Weather"`, ...).
	std::string             UiGroup;

	/// @brief Retired parameters stay in the schema (so old instances still load) but are never used.
	bool                    bDeprecated = false;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) Layer stack
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One entry of a Master Material's linear micro-surface layer stack.
///
/// The stack is deliberately a FLAT `std::vector` of at most four entries (`KMaterialMaxLayers`): a tree
/// would need a per-pixel traversal and an operator table (UE `SubstrateTree`), which buys nothing once the
/// depth is capped. The bind order is `stack[0]` = base, ascending = applied on top.
struct FMaterialLayerSlot
{
	/// @brief The `.mmatlayer` asset this slot references (`{0,0}` = an unresolved / inline layer).
	FAssetGuid              LayerGuid{};
	std::string             LayerName;

	/// @brief How this layer is combined with everything below it.
	EMaterialLayerBlendType BlendType = EMaterialLayerBlendType::HeightLerp;

	/// @brief Overall coverage of the layer (`0..1`); the analyzer clamps a hostile value.
	float                   Weight           = 1.0f;
	/// @brief Height offset in metres (added to the layer's own height before the difference).
	float                   HeightBias       = 0.0f;
	/// @brief Blend-band width in metres (`max(1e-4, HeightBlendWidth)` is enforced in the shader).
	float                   HeightBlendWidth = 0.1f;
	/// @brief Boundary hardness (`max(1e-3, Contrast)` is enforced in the shader).
	float                   Contrast         = 1.0f;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) L0 — `.mmat` Master Material
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The complete declared state of ONE Master Material.
///
/// Everything in here is a COMPILE input except the `Default*` values inside `Params`, which only seed the
/// instance's parameter block. That split is the whole zero-recompile story: `BlendMode`, `ShadingModel`,
/// `UsageFlags`, the layer stack's blend TYPES and the `StaticSwitch` parameters change the generated GLSL
/// (so they recompile); a value does not.
struct FMaterialAsset
{
	// ── Identity ──────────────────────────────────────────────────────────────────────────
	std::string           Name;
	FAssetGuid            Guid{};
	std::uint32_t         Version = KMaterialAssetVersion;

	// ── Pipeline state ────────────────────────────────────────────────────────────────────
	EMaterialDomainType   Domain       = EMaterialDomainType::Surface;
	EMaterialBlendModeType BlendMode   = EMaterialBlendModeType::Opaque;
	EShadingModelType     ShadingModel = EShadingModelType::DefaultLit;

	/// @brief `ERHICullMode` as a value (0 none / 1 back / 2 front); `bTwoSided` overrides it to none.
	///        `uint32` (not `uint8`) because the reflection table only carries fixed-width 32/64-bit fields.
	std::uint32_t         CullMode  = 1u;
	bool                  bTwoSided = false;
	bool                  bDepthTest  = true;
	bool                  bDepthWrite = true;

	/// @brief Alpha clip threshold (Masked only; the shader compares `surf.Opacity` against it).
	float                 AlphaClipValue = 0.5f;
	bool                  bCastShadow    = true;
	bool                  bReceiveShadow = true;

	/// @brief Injects the RVT terrain-height blend into the surface chain.
	bool                  bEnableRvtTerrainBlend = false;

	/// @brief Which geometry families may ever request a permutation of this material.
	EMaterialUsageFlags   UsageFlags = EMaterialUsageFlags::DefaultAllStatic;

	// ── Outline (first class) ────────────────────────────────────────────────────────────
	FMaterialOutlineDesc  Outline{};

	// ── Schema (frozen at registration; instances may only change VALUES) ────────────────
	std::vector<FMaterialParamDesc> Params;

	// ── Linear micro-surface stack (max `KMaterialMaxLayers`) ────────────────────────────
	std::vector<FMaterialLayerSlot> Layers;

	// ── Sandboxed author / Agent code (each is a FUNCTION BODY, never a complete shader) ─
	std::string           SurfaceCode;        ///< `void MahoSurface(in FMaterialPixelParams mp,
	                                          ///  inout FMaterialSurfaceOut surf)`
	std::string           VertexOffsetCode;   ///< `vec3 MahoVertexOffset(in FMaterialVertexParams mv)`
	std::string           CustomLightingCode; ///< `vec3 MahoCustomLighting(in FMaterialSurfaceOut surf,
	                                          ///  in FLightContext light, in FMaterialPixelParams mp)`

	/// @brief Finds a parameter by name (`nullptr` when it is not declared).
	[[nodiscard]] const FMaterialParamDesc* FindParam(std::string_view ParamName) const noexcept
	{
		for (const FMaterialParamDesc& Param : Params)
		{
			if (Param.Name == ParamName)
			{
				return &Param;
			}
		}
		return nullptr;
	}

	/// @brief `true` when this material renders in the FORWARD translucent queue (no VisBuffer at all).
	[[nodiscard]] bool IsTranslucent() const noexcept
	{
		return BlendMode == EMaterialBlendModeType::Translucent
			|| BlendMode == EMaterialBlendModeType::Additive
			|| BlendMode == EMaterialBlendModeType::PremultipliedAlpha;
	}
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) L1 — `.mmatlayer` reusable micro surface
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One reusable micro-surface definition (stone, moss, snow, water film, metal flake, ...).
///
/// A layer carries its OWN small parameter schema, which the Master Material's layout pass flattens into
/// the same parameter block (names are prefixed with the layer's name, e.g. `Moss.Roughness`), so a layer
/// costs no extra descriptor and no extra SSBO.
struct FMaterialLayerAsset
{
	std::string                      Name;
	FAssetGuid                       Guid{};
	std::uint32_t                    Version = KMaterialAssetVersion;

	/// @brief The layer's own parameters (same rules as the Master's: `(SpaceType, Name)` sorted).
	std::vector<FMaterialParamDesc>  Params;

	/// @brief De-duplicates a large tiled texture with a stochastic (hex) sampling pattern.
	bool                             bEnableHexTiling = false;

	/// @brief Optional restricted GLSL that further modifies the layer's surface (same sandbox as L0).
	std::string                      SurfaceCode;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) L2 — `.mmatinst` zero-recompile instance
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief One scalar override (a `.mmatinst` writes VALUES only).
struct FMaterialScalarOverride
{
	std::string  Name;
	float        Value = 0.0f;
};

/// @brief One vector override (2/3/4 components read from `Value.xyzw`).
struct FMaterialVectorOverride
{
	std::string  Name;
	FVec4        Value = FVec4{ 0.0f, 0.0f, 0.0f, 1.0f };
};

/// @brief One integer override (stored bit-exactly through `std::bit_cast<float>` in the SSBO).
struct FMaterialIntOverride
{
	std::string  Name;
	std::int32_t Value = 0;
};

/// @brief One boolean override (packed into the header's 32-bit `BoolBits`).
struct FMaterialBoolOverride
{
	std::string  Name;
	bool         Value = false;
};

/// @brief One texture override (a 4-byte packed reference; the guid is resolved by the asset layer).
struct FMaterialTextureOverride
{
	std::string         Name;
	FAssetGuid          TextureGuid{};
	FMaterialTextureRef Reference = FMaterialTextureRef::MakeDefault();
};

/// @brief One STATIC SWITCH override: the ONLY override that can cost a recompile.
struct FMaterialStaticSwitchOverride
{
	std::string  Name;
	bool         Value = false;
};

/// @brief A Material Instance: a pointer to a parent plus pure values.
///
/// `ParentGuid` may name a `.mmat` or another `.mmatinst` (up to
/// `KMaterialMaxInstanceInheritanceDepth` levels; a cycle is a hard error at registration). Overrides are
/// resolved child-over-parent and then written into the unified parameter block, which is why an instance
/// creation is a `memcpy` and not a compile.
struct FMaterialInstanceAsset
{
	std::string                          Name;
	FAssetGuid                           Guid{};

	/// @brief The parent `.mmat` / `.mmatinst` guid.
	FAssetGuid                           ParentGuid{};
	/// @brief The parent's live handle when the caller already registered it (0 = resolve by guid later).
	FMaterialHandle                      ParentMaterialHandle{};

	std::vector<FMaterialScalarOverride>       ScalarOverrides;
	std::vector<FMaterialVectorOverride>       VectorOverrides;
	std::vector<FMaterialIntOverride>          IntOverrides;
	std::vector<FMaterialBoolOverride>         BoolOverrides;
	std::vector<FMaterialTextureOverride>      TextureOverrides;
	std::vector<FMaterialStaticSwitchOverride> StaticSwitchOverrides;

	/// @brief L3 per-instance custom data (`vec4[0..3]`, 64 B) — wind phase, tint, wetness, damage.
	std::vector<FVec4>                         CustomData;
};

} // namespace Maho
