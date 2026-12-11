/// @file
/// @brief Implementation of the sandbox, the feature scan, the frozen layout and the canonical content hash.
#include "MaterialStaticAnalyzer.h"

#include "MaterialTemplate.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief Strips `//` line comments so a comment may legitimately mention a forbidden token.
[[nodiscard]] std::string StripLineComments(std::string_view Code)
{
	std::string Result;
	Result.reserve(Code.size());

	std::size_t Cursor = 0;
	while (Cursor < Code.size())
	{
		std::size_t LineEnd = Code.find('\n', Cursor);
		if (LineEnd == std::string_view::npos)
		{
			LineEnd = Code.size();
		}
		std::string_view Line = Code.substr(Cursor, LineEnd - Cursor);
		const std::size_t CommentPos = Line.find("//");
		if (CommentPos != std::string_view::npos)
		{
			Line = Line.substr(0, CommentPos);
		}
		Result.append(Line.data(), Line.size());
		if (LineEnd < Code.size())
		{
			Result.push_back('\n');
		}
		Cursor = LineEnd + 1u;
	}
	return Result;
}

/// @brief The six forbidden constructs, in the order they are reported.
struct FForbiddenToken
{
	const char*    Token;
	const char*    Hint;
};

constexpr FForbiddenToken KForbiddenTokens[] = {
	{ "layout(",     "the sandbox forbids 'layout(' — a material may never rebind a descriptor" },
	{ "void main",   "the sandbox forbids 'void main' — the emitter owns the entry point" },
	{ "#version",    "the sandbox forbids '#version' — the emitter pins GLSL 460" },
	{ "#extension",  "the sandbox forbids '#extension' — an extension would change the device contract" },
	{ "gl_FragColor","the sandbox forbids 'gl_FragColor' — write 'surf.BaseColor' instead" },
	{ "discard",     "the sandbox forbids 'discard' — use 'surf.Opacity' + BlendMode::Masked so the "
	                 "VisBuffer / depth prepass stay consistent" },
};

/// @brief 1-based line number of the first occurrence of `Token` in `Code` (`0` when absent).
[[nodiscard]] std::uint32_t FindTokenLine(std::string_view Code, std::string_view Token) noexcept
{
	const std::size_t Position = Code.find(Token);
	if (Position == std::string_view::npos)
	{
		return 0u;
	}
	std::uint32_t Line = 1u;
	for (std::size_t Index = 0; Index < Position; ++Index)
	{
		if (Code[Index] == '\n')
		{
			++Line;
		}
	}
	return Line;
}

/// @brief `true` when `Code` mentions `Token` anywhere.
[[nodiscard]] bool Mentions(std::string_view Code, std::string_view Token) noexcept
{
	return Code.find(Token) != std::string_view::npos;
}

/// @brief The concatenation of all three author blocks (the flag scan looks at them together).
[[nodiscard]] std::string JoinAuthorCode(const FMaterialAsset& Master)
{
	std::string All;
	All.reserve(Master.SurfaceCode.size() + Master.VertexOffsetCode.size()
		+ Master.CustomLightingCode.size() + 4u);
	All += Master.SurfaceCode;
	All += '\n';
	All += Master.VertexOffsetCode;
	All += '\n';
	All += Master.CustomLightingCode;
	return All;
}

} // namespace

bool ValidateSandboxedCode(std::string_view Section, std::string_view Code,
	FMaterialCompileDiagnostic& OutDiag)
{
	if (Code.empty())
	{
		return true;
	}

	const std::string Sanitized = StripLineComments(Code);
	for (const FForbiddenToken& Forbidden : KForbiddenTokens)
	{
		const std::uint32_t Line = FindTokenLine(Sanitized, Forbidden.Token);
		if (Line != 0u)
		{
			OutDiag.bSuccess = false;
			OutDiag.Section.assign(Section.data(), Section.size());
			OutDiag.Line   = Line;
			OutDiag.Column = 0;
			OutDiag.Message = std::string(Forbidden.Hint) + " (found '" + Forbidden.Token + "' at line "
				+ std::to_string(Line) + ")";
			OutDiag.RawCompilerLog.clear();
			return false;
		}
	}
	return true;
}

bool ValidateLayerStack(const FMaterialAsset& Master, std::string& OutError)
{
	OutError.clear();
	if (Master.Layers.size() > KMaterialMaxLayers)
	{
		OutError = "the layer stack has " + std::to_string(Master.Layers.size()) + " entries but the ceiling is "
			+ std::to_string(KMaterialMaxLayers) + " (a linear stack is what keeps the code size bounded)";
		return false;
	}

	for (std::size_t Index = 0; Index < Master.Layers.size(); ++Index)
	{
		const FMaterialLayerSlot& Slot = Master.Layers[Index];
		if (Slot.LayerName.empty() && !Slot.LayerGuid.IsValid())
		{
			OutError = "layer slot " + std::to_string(Index) + " is anonymous (no name and no guid)";
			return false;
		}
		for (std::size_t Other = 0; Other < Index; ++Other)
		{
			if (!Slot.LayerName.empty() && Master.Layers[Other].LayerName == Slot.LayerName)
			{
				OutError = "layer name '" + Slot.LayerName + "' appears twice in the stack (names prefix the "
					"parameter block, so they must be unique)";
				return false;
			}
		}
	}
	return true;
}

bool AnalyzeMaterialAsset(const FMaterialAsset& Master,
	const std::vector<const FMaterialLayerAsset*>& Layers, FAnalysisOutput& Out)
{
	Out = FAnalysisOutput{};
	Out.Diagnostic.bSuccess = false;
	Out.Diagnostic.Section  = KSurfaceSection;

	// ── 1) Identity / schema sanity ────────────────────────────────────────────────────────────────
	if (Master.Name.empty())
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = "the material has no Name (a `.mmat` must be addressable)";
		return false;
	}
	if (Master.Version > KMaterialAssetVersion)
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = "the material declares schema version "
			+ std::to_string(Master.Version) + " but this build understands at most "
			+ std::to_string(KMaterialAssetVersion);
		return false;
	}

	std::string LayerError;
	if (!ValidateLayerStack(Master, LayerError))
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = LayerError;
		return false;
	}

	// ── 2) The sandbox (six forbidden constructs, per block, with an exact line) ──────────────────
	if (!ValidateSandboxedCode(KSurfaceSection, Master.SurfaceCode, Out.Diagnostic))
	{
		return false;
	}
	if (!ValidateSandboxedCode(KVertexOffsetSection, Master.VertexOffsetCode, Out.Diagnostic))
	{
		return false;
	}
	if (!ValidateSandboxedCode(KCustomLightingSection, Master.CustomLightingCode, Out.Diagnostic))
	{
		return false;
	}
	for (const FMaterialLayerAsset* Layer : Layers)
	{
		if (Layer == nullptr)
		{
			continue;
		}
		if (!ValidateSandboxedCode(KSurfaceSection, Layer->SurfaceCode, Out.Diagnostic))
		{
			return false;
		}
	}

	// ── 3) A `CustomLighting` material MUST have a custom lighting body (and vice versa is legal) ──
	if (Master.ShadingModel == EShadingModelType::CustomLighting && Master.CustomLightingCode.empty())
	{
		Out.Diagnostic.Section = KCustomLightingSection;
		Out.Diagnostic.Line    = 1;
		Out.Diagnostic.Message = "ShadingModel::CustomLighting requires a non-empty CustomLightingCode";
		return false;
	}

	// ── 4) The frozen layout (declaration order irrelevant, deterministic) ────────────────────────
	Out.Layout = ComputeMaterialParamLayout(Master, Layers);

	if (Out.Layout.BoolParamCount > KMaterialMaxBoolParams)
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = "the schema declares " + std::to_string(Out.Layout.BoolParamCount)
			+ " dynamic Bools but the GPU header carries only " + std::to_string(KMaterialMaxBoolParams)
			+ " bits (BoolBits)";
		return false;
	}

	// Every instance owns a FIXED slice of the unified buffer, so a schema that does not fit is rejected
	// here — loudly — instead of silently corrupting a neighbour's parameters at run time.
	if (Out.Layout.ParamVec4Count > KMaterialSsboParamVec4PerInstance)
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = "the schema needs " + std::to_string(Out.Layout.ParamVec4Count)
			+ " vec4 parameter rows but one instance owns only "
			+ std::to_string(KMaterialSsboParamVec4PerInstance)
			+ " (split the material or move values into a StaticSwitch)";
		return false;
	}
	if (Out.Layout.TextureParamCount > KMaterialSsboTextureRefsPerInstance)
	{
		Out.Diagnostic.Section = KTemplateSection;
		Out.Diagnostic.Message = "the schema declares " + std::to_string(Out.Layout.TextureParamCount)
			+ " texture parameters but one instance owns only "
			+ std::to_string(KMaterialSsboTextureRefsPerInstance)
			+ " slots (the Desktop track can only sample four anyway)";
		return false;
	}

	// ── 5) Feature scan ──────────────────────────────────────────────────────────────────────────
	const std::string AllCode = JoinAuthorCode(Master);
	FMaterialStaticAnalysisResult& Analysis = Out.Analysis;

	Analysis.bUsesWPO              = !Master.VertexOffsetCode.empty();
	Analysis.bUsesPixelDepthOffset = Mentions(AllCode, "PixelDepthOffset");
	Analysis.bReadsSceneColor      = Mentions(AllCode, "SceneColor") || Mentions(AllCode, "MahoSampleSceneColor");
	Analysis.bReadsSceneDepth      = Mentions(AllCode, "SceneDepth") || Mentions(AllCode, "MahoSceneDepth");
	Analysis.bUsesAnisotropy       = Mentions(AllCode, "Anisotropy");
	Analysis.bUsesClearCoat        = Mentions(AllCode, "ClearCoat");
	Analysis.bUsesFuzz             = Mentions(AllCode, "Fuzz");
	Analysis.bUsesRvtTerrainBlend  = Master.bEnableRvtTerrainBlend || Mentions(AllCode, "RvtBlend");
	Analysis.bUsesCustomData       = Mentions(AllCode, "CustomData");
	Analysis.bNeedsDerivatives     = Mentions(AllCode, "dFdx") || Mentions(AllCode, "dFdy");
	Analysis.bIsMasked             = Master.BlendMode == EMaterialBlendModeType::Masked;
	Analysis.bWritesEveryPixel     = Master.BlendMode == EMaterialBlendModeType::Opaque
		&& !Analysis.bIsMasked && !Analysis.bUsesPixelDepthOffset;

	// A declared virtual-texture parameter (or an explicit SVT/RVT sample) arms the page-table path.
	Analysis.bUsesVirtualTexture = Mentions(AllCode, "MahoVirtualTextureSample");
	for (const FMaterialParamSlot& Slot : Out.Layout.Slots)
	{
		if (Slot.Type == EMaterialParamType::VirtualTexture)
		{
			Analysis.bUsesVirtualTexture = true;
		}
	}

	// ── 6) UV sets and vertex attributes ────────────────────────────────────────────────────────
	// UV0 is what every texture parameter defaults to, so bit 0 is always allocated.
	std::uint32_t TexCoordMask = 1u;
	if (Mentions(AllCode, "UV1") || Mentions(AllCode, "TexCoord1"))
	{
		TexCoordMask |= 1u << 1u;
	}
	if (Mentions(AllCode, "UV2") || Mentions(AllCode, "TexCoord2"))
	{
		TexCoordMask |= 1u << 2u;
	}
	if (Mentions(AllCode, "UV3") || Mentions(AllCode, "TexCoord3"))
	{
		TexCoordMask |= 1u << 3u;
	}
	Analysis.UsedTexCoordMask = TexCoordMask;

	// `EVertexAttributeType` bitmap: bit0 position, bit1 normal, bit2 tangent, bit3..6 UV0..3, bit7 colour.
	std::uint32_t AttributeMask = 1u;
	AttributeMask |= 1u << 1u; // a surface always needs a shading normal
	const bool bUsesTangentSpace = Mentions(AllCode, "NormalTS") || Mentions(AllCode, "TangentToWorld")
		|| Analysis.bUsesAnisotropy || Analysis.bUsesClearCoat;
	if (bUsesTangentSpace || !Master.Layers.empty())
	{
		AttributeMask |= 1u << 2u;
	}
	for (std::uint32_t Bit = 0; Bit < 4u; ++Bit)
	{
		if ((TexCoordMask & (1u << Bit)) != 0u)
		{
			AttributeMask |= 1u << (3u + Bit);
		}
	}
	if (Mentions(AllCode, "VertexColor"))
	{
		AttributeMask |= 1u << 7u;
	}
	Analysis.RequiredVertexAttrMask = AttributeMask;

	// ── 7) Freeze the counts the GPU header / vertex shader must agree with ──────────────────────
	Analysis.ParamVec4Count    = Out.Layout.ParamVec4Count;
	Analysis.TextureParamCount = Out.Layout.TextureParamCount;
	Analysis.BoolParamCount    = Out.Layout.BoolParamCount;

	Out.bSuccess            = true;
	Out.Diagnostic.bSuccess = true;
	Out.Diagnostic.Section.clear();
	Out.Diagnostic.Line    = 0;
	Out.Diagnostic.Column  = 0;
	Out.Diagnostic.Message.clear();
	return true;
}

FMaterialHash128 ComputeMaterialIrHash(const FMaterialAsset& Master,
	const FMaterialStaticAnalysisResult& Analysis, const FMaterialParamLayout& Layout)
{
	FMaterialHasher Hasher;
	Hasher.AppendText("MahoMaterialIR");
	Hasher.AppendU32(KMaterialAssetVersion);
	Hasher.AppendU32(Master.Version);

	// Identity is the NAME (a guid may legitimately be unset while an Agent drafts a material).
	Hasher.AppendText(Master.Name);
	Hasher.AppendU32(static_cast<std::uint32_t>(Master.Domain));
	Hasher.AppendU32(static_cast<std::uint32_t>(Master.BlendMode));
	Hasher.AppendU32(static_cast<std::uint32_t>(Master.ShadingModel));
	Hasher.AppendU32(static_cast<std::uint32_t>(Master.CullMode));
	Hasher.AppendBool(Master.bTwoSided);
	Hasher.AppendBool(Master.bDepthTest);
	Hasher.AppendBool(Master.bDepthWrite);
	Hasher.AppendBool(Master.bCastShadow);
	Hasher.AppendBool(Master.bReceiveShadow);
	Hasher.AppendBool(Master.bEnableRvtTerrainBlend);
	Hasher.AppendFloat(Master.AlphaClipValue);
	Hasher.AppendU32(static_cast<std::uint32_t>(Master.UsageFlags));

	// The outline descriptor is part of the shader (the extrusion lives in the vertex stage).
	Hasher.AppendBool(Master.Outline.bEnabled);
	Hasher.AppendFloat(Master.Outline.WidthMeters);
	Hasher.AppendFloat(Master.Outline.ColorLinear.X);
	Hasher.AppendFloat(Master.Outline.ColorLinear.Y);
	Hasher.AppendFloat(Master.Outline.ColorLinear.Z);
	Hasher.AppendFloat(Master.Outline.ColorLinear.W);
	Hasher.AppendFloat(Master.Outline.NearDistanceScale);
	Hasher.AppendFloat(Master.Outline.FarDistanceScale);
	Hasher.AppendFloat(Master.Outline.FarDistanceMeters);
	Hasher.AppendBool(Master.Outline.bUseSmoothedNormal);
	Hasher.AppendU32(Master.Outline.ScreenOutlineMaskId);

	// The layer stack contributes its blend TYPES and geometry, never its weights (those are values).
	const std::uint32_t LayerCount = static_cast<std::uint32_t>(
		(Master.Layers.size() < KMaterialMaxLayers) ? Master.Layers.size() : KMaterialMaxLayers);
	Hasher.AppendU32(LayerCount);
	for (std::uint32_t Index = 0; Index < LayerCount; ++Index)
	{
		const FMaterialLayerSlot& Slot = Master.Layers[Index];
		Hasher.AppendText(Slot.LayerName);
		Hasher.AppendU64(Slot.LayerGuid.High);
		Hasher.AppendU64(Slot.LayerGuid.Low);
		Hasher.AppendU32(static_cast<std::uint32_t>(Slot.BlendType));
	}

	// The SORTED schema (the layout already carries the deterministic order, so the hash is order-free).
	const std::uint32_t SlotCount = static_cast<std::uint32_t>(Layout.Slots.size());
	Hasher.AppendU32(SlotCount);
	Hasher.AppendU64(Layout.LayoutHash);
	for (const FMaterialParamSlot& Slot : Layout.Slots)
	{
		Hasher.AppendText(Slot.Name);
		Hasher.AppendU32(static_cast<std::uint32_t>(Slot.Type));
		Hasher.AppendU32(static_cast<std::uint32_t>(Slot.SpaceType));
	}
	// Default VALUES participate: changing a default re-bakes every instance that did not override it.
	// They are hashed in the LAYOUT's (sorted) order, never in declaration order, so reversing the schema
	// cannot change the hash.
	for (const FMaterialParamSlot& Slot : Layout.Slots)
	{
		const FMaterialParamDesc* Desc = nullptr;
		for (const FMaterialParamDesc& Param : Master.Params)
		{
			if (!Param.bDeprecated && Param.Name == Slot.Name)
			{
				Desc = &Param;
				break;
			}
		}
		if (Desc == nullptr)
		{
			// A flattened layer parameter (`"<Layer>.<Name>"`) has no Master default; the layer ASSET is the
			// authority for it and contributes through the layer slice above.
			continue;
		}
		Hasher.AppendText(Slot.Name);
		Hasher.AppendFloat(Desc->DefaultFloat4.X);
		Hasher.AppendFloat(Desc->DefaultFloat4.Y);
		Hasher.AppendFloat(Desc->DefaultFloat4.Z);
		Hasher.AppendFloat(Desc->DefaultFloat4.W);
		Hasher.AppendU32(static_cast<std::uint32_t>(Desc->DefaultInt));
		Hasher.AppendBool(Desc->DefaultBool);
		Hasher.AppendU64(Desc->DefaultTextureGuid.High);
		Hasher.AppendU64(Desc->DefaultTextureGuid.Low);
	}

	// The author code (the emitter's input) and the flags it produced.
	Hasher.AppendText(Master.SurfaceCode);
	Hasher.AppendText(Master.VertexOffsetCode);
	Hasher.AppendText(Master.CustomLightingCode);
	Hasher.AppendBool(Analysis.bUsesWPO);
	Hasher.AppendBool(Analysis.bUsesPixelDepthOffset);
	Hasher.AppendBool(Analysis.bReadsSceneColor);
	Hasher.AppendBool(Analysis.bReadsSceneDepth);
	Hasher.AppendBool(Analysis.bUsesAnisotropy);
	Hasher.AppendBool(Analysis.bUsesClearCoat);
	Hasher.AppendBool(Analysis.bUsesFuzz);
	Hasher.AppendBool(Analysis.bUsesRvtTerrainBlend);
	Hasher.AppendBool(Analysis.bUsesCustomData);
	Hasher.AppendBool(Analysis.bNeedsDerivatives);
	Hasher.AppendBool(Analysis.bUsesVirtualTexture);
	Hasher.AppendBool(Analysis.bIsMasked);
	Hasher.AppendU32(Analysis.UsedTexCoordMask);
	Hasher.AppendU32(Analysis.RequiredVertexAttrMask);
	Hasher.AppendU32(Analysis.ParamVec4Count);
	Hasher.AppendU32(Analysis.TextureParamCount);
	Hasher.AppendU32(Analysis.BoolParamCount);

	return Hasher.Finalize128();
}

// M3 / F6.3: `ComputeStaticParamHash` / `ComputeEnvironmentHash` / `ComputeRenderStateHash` moved to
// `Material/MaterialShaderABI.h` (as `ComputeMaterial*Hash`) because the RUNTIME keys its permutation table
// on them with no compiler loaded. This translation unit must not keep a second copy: two implementations
// of a cache key is exactly how a cooked material and a source material end up in different job slots.

} // namespace Maho::MaterialDetail
