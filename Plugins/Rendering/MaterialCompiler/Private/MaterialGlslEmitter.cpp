/// @file
/// @brief Implementation of the GLSL 460 emitter.
#include "MaterialGlslEmitter.h"

#include "MaterialShadersCommon.h"
#include "MaterialStaticAnalyzer.h"
#include "MaterialTemplate.h"

#include <Material/IMaterial.h>

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief The compute workgroup size declaration (8x8 = 64 threads == one UE shading tile).
constexpr const char* KMaterialGlobalInvocationSizeDecl = "layout(local_size_x = 8, local_size_y = 8) in;";

/// @brief Turns an author parameter name into a legal GLSL identifier (`Moss.Roughness` -> `Moss_Roughness`).
[[nodiscard]] std::string SanitizeIdentifier(std::string_view Name)
{
	std::string Result;
	Result.reserve(Name.size() + 1u);
	for (const char Character : Name)
	{
		const bool bAlpha = (Character >= 'a' && Character <= 'z') || (Character >= 'A' && Character <= 'Z');
		const bool bDigit = (Character >= '0' && Character <= '9');
		Result.push_back((bAlpha || bDigit || Character == '_') ? Character : '_');
	}
	if (Result.empty())
	{
		Result = "Unnamed";
	}
	if (Result.front() >= '0' && Result.front() <= '9')
	{
		Result.insert(Result.begin(), '_');
	}
	return Result;
}

/// @brief Appends `Value` plus a newline.
void Line(std::string& Out, std::string_view Value)
{
	Out.append(Value.data(), Value.size());
	Out.push_back('\n');
}

/// @brief Appends a `// ...` comment line.
void Comment(std::string& Out, std::string_view Text)
{
	Out += "// ";
	Out.append(Text.data(), Text.size());
	Out.push_back('\n');
}

/// @brief The GLSL expression reading ONE float component of the parameter block.
///
/// `Linear` is `Vec4Offset * 4 + ComponentOffset`, so a `Float3` that straddles a slot boundary is read
/// correctly with no extra maths at the shader's call site.
[[nodiscard]] std::string ComponentExpr(std::uint32_t Linear)
{
	return "MahoParamComp(" + std::to_string(Linear) + "u)";
}

/// @brief The GLSL type of one numeric parameter (`""` for a non-numeric one).
[[nodiscard]] const char* NumericGlslType(EMaterialParamType Type) noexcept
{
	switch (Type)
	{
	case EMaterialParamType::Float:  return "float";
	case EMaterialParamType::Float2: return "vec2";
	case EMaterialParamType::Float3: return "vec3";
	case EMaterialParamType::Float4: return "vec4";
	case EMaterialParamType::Int:    return "int";
	case EMaterialParamType::Mat4:   return "mat4";
	case EMaterialParamType::Bool:   return "bool";
	default:                         return "";
	}
}

/// @brief Builds the GLSL value expression for one numeric slot.
[[nodiscard]] std::string BuildValueExpr(const FMaterialParamSlot& Slot)
{
	const std::uint32_t Linear = (Slot.Vec4Offset * 4u) + Slot.ComponentOffset;
	switch (Slot.Type)
	{
	case EMaterialParamType::Float:
		return ComponentExpr(Linear);
	case EMaterialParamType::Float2:
		return "vec2(" + ComponentExpr(Linear) + ", " + ComponentExpr(Linear + 1u) + ")";
	case EMaterialParamType::Float3:
		return "vec3(" + ComponentExpr(Linear) + ", " + ComponentExpr(Linear + 1u) + ", "
			+ ComponentExpr(Linear + 2u) + ")";
	case EMaterialParamType::Float4:
		return "vec4(" + ComponentExpr(Linear) + ", " + ComponentExpr(Linear + 1u) + ", "
			+ ComponentExpr(Linear + 2u) + ", " + ComponentExpr(Linear + 3u) + ")";
	case EMaterialParamType::Int:
		return "floatBitsToInt(" + ComponentExpr(Linear) + ")";
	case EMaterialParamType::Mat4:
		return "mat4(MahoParamVec4(" + std::to_string(Slot.Vec4Offset) + "u), MahoParamVec4("
			+ std::to_string(Slot.Vec4Offset + 1u) + "u), MahoParamVec4("
			+ std::to_string(Slot.Vec4Offset + 2u) + "u), MahoParamVec4("
			+ std::to_string(Slot.Vec4Offset + 3u) + "u))";
	case EMaterialParamType::Bool:
		return "MahoBoolParam(" + std::to_string(Slot.BoolBitIndex) + "u)";
	default:
		return "0.0";
	}
}

/// @brief The emitted shader's shared state while it is being built.
struct FEmitContext
{
	const FEmitRequest&                  Request;
	const FMaterialAsset&                Master;
	const FMaterialStaticAnalysisResult& Analysis;
	const FMaterialParamLayout&          Layout;

	/// @brief `true` when the material declares a usable parameter of exactly this name + component count.
	[[nodiscard]] const FMaterialParamSlot* FindNumeric(std::string_view Name,
		std::uint32_t Components) const noexcept
	{
		const FMaterialParamSlot* Slot = Layout.FindSlot(Name);
		if (Slot == nullptr || Slot->IsTexture()
			|| Slot->SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			return nullptr;
		}
		if (Slot->GetComponentCount() != Components)
		{
			return nullptr;
		}
		return Slot;
	}

	/// @brief `PARAM_<Name>` when declared with the right shape, otherwise the fallback literal.
	[[nodiscard]] std::string Vec3Expression(std::string_view Name, std::string_view Fallback) const
	{
		if (const FMaterialParamSlot* Slot = FindNumeric(Name, 3u))
		{
			return "PARAM_" + SanitizeIdentifier(Slot->Name);
		}
		if (const FMaterialParamSlot* Slot4 = FindNumeric(Name, 4u))
		{
			return "PARAM_" + SanitizeIdentifier(Slot4->Name) + ".rgb";
		}
		if (const FMaterialParamSlot* Scalar = FindNumeric(Name, 1u))
		{
			return "vec3(" + std::string("PARAM_") + SanitizeIdentifier(Scalar->Name) + ")";
		}
		return std::string(Fallback);
	}

	/// @brief A scalar expression by name, or the fallback.
	[[nodiscard]] std::string ScalarExpression(std::string_view Name, std::string_view Fallback) const
	{
		if (const FMaterialParamSlot* Slot = FindNumeric(Name, 1u))
		{
			return "PARAM_" + SanitizeIdentifier(Slot->Name);
		}
		return std::string(Fallback);
	}

	/// @brief `true` when the material declares this dynamic boolean.
	[[nodiscard]] const FMaterialParamSlot* FindBool(std::string_view Name) const noexcept
	{
		const FMaterialParamSlot* Slot = Layout.FindSlot(Name);
		if (Slot != nullptr && Slot->Type == EMaterialParamType::Bool
			&& Slot->BoolBitIndex != KMaterialInvalidSlot)
		{
			return Slot;
		}
		return nullptr;
	}

	/// @brief The packed texture accessor name of a declared texture parameter (`""` when absent).
	[[nodiscard]] std::string TextureExpression(std::string_view Name) const
	{
		const FMaterialParamSlot* Slot = Layout.FindSlot(Name);
		if (Slot != nullptr && Slot->IsTexture() && Slot->TextureSlotIndex != KMaterialInvalidSlot)
		{
			return "MahoTextureRef(" + std::to_string(Slot->TextureSlotIndex) + "u)";
		}
		return std::string();
	}
};

// ── The descriptor block (UBO 0 / SSBO 12 / push constants / textures) ────────────────────────────

void EmitDeclarations(std::string& Out, const FEmitContext& Context, bool bComputeStage)
{
	// UBO 0 and the push range are APPENDED GENERATED TEXT, not hand-written lines:
	// `Private/Shaders/Blocks/MaterialFrameConstants.block` and `.../MaterialPushConstants.block` are
	// the single source of both declarations, and `MaterialGpuLayout` / `MaterialPushLayout` (reached
	// through `Material/IMaterial.h`) hold the very text the two fallback stages splice. That is what
	// makes a fallback frame and a real material frame read the same UBO 0 / the same push range: the
	// byte offsets are produced by ONE std140 / std430 pass per block, and the CPU records in
	// `MaterialParamLayout.h` / `IMaterial.h` assert against the same numbers.
	Comment(Out, "── 1) UBO 0: the material region map (64 B) followed by the light context (224 B) ──");
	Out.append(MaterialGpuLayout::KMaterialFrameBlockGlsl);
	Out.push_back('\n');

	Line(Out, "// ── 2) Set 0 binding 12: the ONE unified MaterialParamSSBO (headers / params / textures / custom data) ──");
	// R7A: the declaration -- including the four `std430` array lengths -- is OWNED by
	// `Material/MaterialSsboCapacity.h` (`BuildMaterialParamSsboGlslDeclaration`), the same header that
	// produces the CPU region offsets and the slot allocator. Hand-writing the lengths here (as
	// `std::to_string(KMaterialSsboMaxInstances * 16u)` and friends) was a second expression of one ABI;
	// `Material.SsboCapacityContract` now re-parses this very text and asserts every length against the
	// CPU byte map, which is what makes a drift impossible rather than merely unlikely.
	Out += BuildMaterialParamSsboGlslDeclaration();
	Out.push_back('\n');

	Comment(Out, "── 3) Push constants: the per-draw model matrix + the material instance selector ──");
	Out.append(MaterialPushLayout::KMaterialPushBlockGlsl);
	Out.push_back('\n');

	Line(Out, "// ── 4) The parameter-block accessors (every index is a compile-time literal below) ──");
	// The two strides (`16` header words, `4` custom vec4 per instance) are the capacity ABI constants, so
	// they cannot drift from the declaration above or from `FMaterialGpuHeader`'s 64 bytes.
	Line(Out, "uint MahoHeaderBase() { return uPush.InstanceId * "
		+ std::to_string(KMaterialSsboHeaderWordsPerInstance) + "u; }");
	Line(Out, "uint MahoHeaderWord(uint Index) { return uMaterial.Header[MahoHeaderBase() + Index]; }");
	Line(Out, "vec4 MahoParamVec4(uint Vec4Index) { return uMaterial.ParamData[MahoHeaderWord(0u) + Vec4Index]; }");
	Line(Out, "float MahoParamComp(uint Linear)");
	Line(Out, "{");
	Line(Out, "    vec4  Value = uMaterial.ParamData[MahoHeaderWord(0u) + (Linear >> 2u)];");
	Line(Out, "    uint  Component = Linear & 3u;");
	Line(Out, "    if (Component == 0u) { return Value.x; }");
	Line(Out, "    if (Component == 1u) { return Value.y; }");
	Line(Out, "    if (Component == 2u) { return Value.z; }");
	Line(Out, "    return Value.w;");
	Line(Out, "}");
	Line(Out, "bool MahoBoolParam(uint Bit) { return ((MahoHeaderWord(7u) >> Bit) & 1u) != 0u; }");
	Line(Out, "uint MahoTextureRef(uint TexSlot) { return uMaterial.TextureRefs[MahoHeaderWord(2u) + TexSlot]; }");
	Line(Out, "vec4 MahoInstanceCustomData(uint Index) { return uMaterial.CustomData[uPush.InstanceId * "
		+ std::to_string(KMaterialSsboCustomVec4PerInstance) + "u + Index]; }");
	Out.push_back('\n');

	// ── Texture sampling: ONE entry point for both device tracks ──────────────────────────────────
	Comment(Out, Context.Request.bBindless
		? "HighEnd: the Set 1 bindless table (GL_EXT_nonuniform_qualifier + a runtime descriptor array)."
		: "Desktop: no bindless, so the first four texture slots map onto Set 0 bindings 4..7.");
	if (Context.Request.bBindless)
	{
		Line(Out, "layout(set = 1, binding = 0) uniform sampler2D uBindlessTextures[];");
	}
	else
	{
		Line(Out, "layout(set = 0, binding = 4) uniform sampler2D uTexture0;");
		Line(Out, "layout(set = 0, binding = 5) uniform sampler2D uTexture1;");
		Line(Out, "layout(set = 0, binding = 6) uniform sampler2D uTexture2;");
		Line(Out, "layout(set = 0, binding = 7) uniform sampler2D uTexture3;");
	}
	Out.push_back('\n');

	if (bComputeStage)
	{
		Line(Out, "layout(set = 0, binding = 8) uniform sampler2D uSceneDepth;");
		Line(Out, "layout(set = 0, binding = 20, rgba16f) uniform image2D uShadingOutput;");
		Out.push_back('\n');
	}

	Line(Out, "vec4 MahoSampleTexture(uint PackedRef, vec2 UV, vec2 UVddx, vec2 UVddy)");
	Line(Out, "{");
	Line(Out, "    uint Slot = PackedRef & 0xFFFFFu;");
	if (Context.Request.bBindless)
	{
		Line(Out, "    // The reserved slots 0..3 are the white / black / flat-normal / default-ORM 1x1 textures.");
		Line(Out, "    return textureGrad(uBindlessTextures[nonuniformEXT(Slot)], UV, UVddx, UVddy);");
	}
	else
	{
		Line(Out, "    if (Slot == 1u) { return textureGrad(uTexture1, UV, UVddx, UVddy); }");
		Line(Out, "    if (Slot == 2u) { return textureGrad(uTexture2, UV, UVddx, UVddy); }");
		Line(Out, "    if (Slot == 3u) { return textureGrad(uTexture3, UV, UVddx, UVddy); }");
		Line(Out, "    return textureGrad(uTexture0, UV, UVddx, UVddy);");
	}
	Line(Out, "}");
	Line(Out, "vec4 MahoSampleTextureLod(uint PackedRef, vec2 UV, float Lod)");
	Line(Out, "{");
	Line(Out, "    uint Slot = PackedRef & 0xFFFFFu;");
	if (Context.Request.bBindless)
	{
		Line(Out, "    return textureLod(uBindlessTextures[nonuniformEXT(Slot)], UV, Lod);");
	}
	else
	{
		Line(Out, "    if (Slot == 1u) { return textureLod(uTexture1, UV, Lod); }");
		Line(Out, "    if (Slot == 2u) { return textureLod(uTexture2, UV, Lod); }");
		Line(Out, "    if (Slot == 3u) { return textureLod(uTexture3, UV, Lod); }");
		Line(Out, "    return textureLod(uTexture0, UV, Lod);");
	}
	Line(Out, "}");
	Out.push_back('\n');
}

// ── The author parameter macros ───────────────────────────────────────────────────────────────────

void EmitParameterMacros(std::string& Out, const FEmitContext& Context)
{
	std::vector<std::string> Emitted;
	Emitted.reserve(Context.Layout.Slots.size());

	Comment(Out, "Author-facing parameter macros. A laid-out slot is a plain literal index, so the compiler");
	Comment(Out, "constant-folds the access to one SSBO load with no branch and no descriptor.");
	for (const FMaterialParamSlot& Slot : Context.Layout.Slots)
	{
		if (Slot.SpaceType == EMaterialParamSpaceType::StaticSwitch)
		{
			// A static switch is a COMPILE-TIME constant: bake the value, emit no storage read at all.
			const FMaterialParamDesc* Desc = nullptr;
			for (const FMaterialParamDesc& Candidate : Context.Master.Params)
			{
				if (Candidate.Name == Slot.Name)
				{
					Desc = &Candidate;
					break;
				}
			}
			const bool bValue = (Desc != nullptr) && Desc->DefaultBool;
			Line(Out, "#define PARAM_" + SanitizeIdentifier(Slot.Name) + " "
				+ (bValue ? std::string("true") : std::string("false")));
			Emitted.push_back(Slot.Name);
			continue;
		}

		if (Slot.IsTexture())
		{
			if (Slot.TextureSlotIndex != KMaterialInvalidSlot)
			{
				Line(Out, "#define PARAM_" + SanitizeIdentifier(Slot.Name) + " "
					+ "MahoTextureRef(" + std::to_string(Slot.TextureSlotIndex) + "u)");
				Emitted.push_back(Slot.Name);
			}
			continue;
		}

		if (Slot.Type == EMaterialParamType::Bool)
		{
			if (Slot.BoolBitIndex != KMaterialInvalidSlot)
			{
				Line(Out, "#define PARAM_" + SanitizeIdentifier(Slot.Name) + " "
					+ "MahoBoolParam(" + std::to_string(Slot.BoolBitIndex) + "u)");
				Emitted.push_back(Slot.Name);
			}
			continue;
		}

		const char* TypeName = NumericGlslType(Slot.Type);
		if (TypeName == nullptr || TypeName[0] == '\0')
		{
			continue;
		}
		Line(Out, std::string("#define PARAM_") + SanitizeIdentifier(Slot.Name) + " " + TypeName + "("
			+ BuildValueExpr(Slot) + ")");
		Emitted.push_back(Slot.Name);
	}
	Out.push_back('\n');

	// ── Defaults for the well-known surface slots the material did NOT declare ────────────────────
	// Without this, the built-in surface builder would reference an undefined macro for every material
	// that simply does not expose (say) a `ClearCoat` parameter.
	Comment(Out, "Well-known slot defaults: a material that does not expose a slot still renders.");
	struct FWellKnownSlot
	{
		const char* Name;
		const char* DefaultExpression;
	};
	constexpr FWellKnownSlot KWellKnownSlots[] = {
		{ "BaseColor", "vec4(0.5, 0.5, 0.5, 1.0)" },
		{ "Metallic", "0.0" },
		{ "Roughness", "0.5" },
		{ "Specular", "0.5" },
		{ "AO", "1.0" },
		{ "Emissive", "vec3(0.0, 0.0, 0.0)" },
		{ "Opacity", "1.0" },
		{ "ClearCoat", "0.0" },
		{ "ClearCoatRoughness", "0.1" },
		{ "FuzzColor", "vec3(0.0, 0.0, 0.0)" },
		{ "FuzzAmount", "0.0" },
		{ "SubsurfaceColor", "vec3(0.0, 0.0, 0.0)" },
		{ "TransmissionColor", "vec3(1.0, 1.0, 1.0)" },
		{ "Anisotropy", "0.0" },
		{ "WorldHeight", "0.0" },
		{ "BaseColorTexture", "MahoTextureRef(0u)" },
		{ "OrmTexture", "MahoTextureRef(3u)" },
		{ "NormalTexture", "MahoTextureRef(2u)" },
	};
	for (const FWellKnownSlot& WellKnown : KWellKnownSlots)
	{
		bool bAlreadyEmitted = false;
		for (const std::string& Name : Emitted)
		{
			if (Name == WellKnown.Name)
			{
				bAlreadyEmitted = true;
				break;
			}
		}
		if (bAlreadyEmitted)
		{
			continue;
		}
		// A numeric fallback is wrapped in float(...) / used directly: the `1.0f` / `0.0f` spelling keeps
		// an integer literal from silently becoming an `int` in a `float(...)` context.
		Line(Out, std::string("#define PARAM_") + WellKnown.Name + " " + WellKnown.DefaultExpression);
	}
	Out.push_back('\n');
}

// ── The pixel / vertex parameter contract ────────────────────────────────────────────────────────

void EmitParameterStructs(std::string& Out)
{
	Line(Out, "// The unified vertex-factory intermediate contract (every geometry source fills the same struct).");
	Line(Out, "struct FMaterialVertexParams");
	Line(Out, "{");
	Line(Out, "    vec3  WorldPos;");
	Line(Out, "    vec3  WorldNormal;");
	Line(Out, "    vec4  WorldTangent;");
	Line(Out, "    vec2  UV0;");
	Line(Out, "    vec2  UV1;");
	Line(Out, "    vec4  VertexColor;");
	Line(Out, "    uint  InstanceId;");
	Line(Out, "    uint  MaterialInstanceId;");
	Line(Out, "    vec4  CustomData[4];");
	Line(Out, "    bool  bEvaluateWPO;");
	Line(Out, "};");
	Line(Out, "");
	Line(Out, "struct FMaterialPixelParams");
	Line(Out, "{");
	Line(Out, "    vec3  WorldPos;");
	Line(Out, "    vec3  WorldNormal;      // already TwoSidedSign corrected");
	Line(Out, "    mat3  TangentToWorld;   // AssembleTangentToWorld(T0, T2) — only two rows are interpolated");
	Line(Out, "    vec2  UV0;");
	Line(Out, "    vec2  UV0_ddx;");
	Line(Out, "    vec2  UV0_ddy;");
	Line(Out, "    vec2  UV1;");
	Line(Out, "    vec2  UV1_ddx;");
	Line(Out, "    vec2  UV1_ddy;");
	Line(Out, "    vec4  VertexColor;");
	Line(Out, "    vec3  CameraVector;");
	Line(Out, "    vec4  SvPosition;");
	Line(Out, "    float TwoSidedSign;");
	Line(Out, "    uint  InstanceId;");
	Line(Out, "    uint  MaterialInstanceId;");
	Line(Out, "    vec4  CustomData[4];");
	Line(Out, "};");
	Out.push_back('\n');
}

// ── The author code blocks, each behind its own `#line` base ─────────────────────────────────────

void EmitAuthorBlocks(std::string& Out, const FEmitContext& Context)
{
	if (!Context.Master.VertexOffsetCode.empty())
	{
		Comment(Out, "Author block: VertexOffsetCode (its own #line base keeps diagnostics attributable).");
		// The parameter names are the DOCUMENTED contract: `mv` and `surf` are what an author writes.
		Line(Out, "vec3 MahoVertexOffset(in FMaterialVertexParams mv)");
		Line(Out, "{");
		Line(Out, "    vec3 WorldPositionOffset = vec3(0.0);");
		Line(Out, "#line " + std::to_string(KVertexOffsetLineBase));
		Out += Context.Master.VertexOffsetCode;
		if (!Context.Master.VertexOffsetCode.empty() && Context.Master.VertexOffsetCode.back() != '\n')
		{
			Out.push_back('\n');
		}
		Line(Out, "#line 40001");
		Line(Out, "    return WorldPositionOffset;");
		Line(Out, "}");
	}
	else
	{
		Line(Out, "vec3 MahoVertexOffset(in FMaterialVertexParams mv)");
		Line(Out, "{");
		Line(Out, "    return vec3(0.0);");
		Line(Out, "}");
	}
	Out.push_back('\n');

	if (!Context.Master.CustomLightingCode.empty())
	{
		Comment(Out, "Author block: CustomLightingCode — the exit is forced linear HDR.");
		Line(Out, "vec3 MahoCustomLighting(in FMaterialSurfaceOut surf, in FMaterialLightSample light,");
		Line(Out, "    in FMaterialPixelParams mp)");
		Line(Out, "{");
		Line(Out, "    vec3 LinearHdr = vec3(0.0);");
		Line(Out, "#line " + std::to_string(KCustomLightingLineBase));
		Out += Context.Master.CustomLightingCode;
		if (!Context.Master.CustomLightingCode.empty() && Context.Master.CustomLightingCode.back() != '\n')
		{
			Out.push_back('\n');
		}
		Line(Out, "#line 40002");
		Line(Out, "    return LinearHdr;");
		Line(Out, "}");
		Out.push_back('\n');
	}

	Comment(Out, "The surface evaluator: defaults from the parameter block, then the author block (if any).");
	Line(Out, "void MahoEvaluateSurface(in FMaterialPixelParams mp, inout FMaterialSurfaceOut surf)");
	Line(Out, "{");
	Line(Out, "#line " + std::to_string(KSurfaceCodeLineBase));
	if (!Context.Master.SurfaceCode.empty())
	{
		Out += Context.Master.SurfaceCode;
		if (Context.Master.SurfaceCode.back() != '\n')
		{
			Out.push_back('\n');
		}
	}
	Line(Out, "#line 40003");
	Line(Out, "}");
	Out.push_back('\n');
}

// ── The default surface (what an author who writes no code gets) ─────────────────────────────────

/// @brief The two small overload families the built-in surface builder and the author share.
///
/// `MahoToVec3` lets a `.mmat` declare `BaseColor` as a float, a `vec2`, a `vec3` OR a `vec4` and still
/// assign it to a `vec3` slot, which is what makes the schema forgiving without a single implicit cast.
void EmitVectorHelpers(std::string& Out)
{
	Line(Out, "vec3 MahoToVec3(float Value) { return vec3(Value); }");
	Line(Out, "vec3 MahoToVec3(vec2 Value) { return vec3(Value, 0.0); }");
	Line(Out, "vec3 MahoToVec3(vec3 Value) { return Value; }");
	Line(Out, "vec3 MahoToVec3(vec4 Value) { return Value.rgb; }");
	Line(Out, "vec3 MahoSaturateVec3(vec4 Value) { return MahoSaturate(Value.rgb); }");
	Out.push_back('\n');
}

void EmitDefaultSurface(std::string& Out, const FEmitContext& Context)
{
	(void)Context;
	Line(Out, "void MahoBuildDefaultSurface(in FMaterialPixelParams MP, inout FMaterialSurfaceOut Surf)");
	Line(Out, "{");
	Line(Out, "    vec4 AlbedoTexture = MahoSampleTexture(PARAM_BaseColorTexture, MP.UV0, MP.UV0_ddx, MP.UV0_ddy);");
	Line(Out, "    vec4 OrmTexture    = MahoSampleTexture(PARAM_OrmTexture, MP.UV0, MP.UV0_ddx, MP.UV0_ddy);");
	Line(Out, "    vec4 NormalTexture = MahoSampleTexture(PARAM_NormalTexture, MP.UV0, MP.UV0_ddx, MP.UV0_ddy);");
	Line(Out, "");
	Line(Out, "    // The ORM texture packs AO / roughness / metallic into r / g / b (the engine's default ORM");
	Line(Out, "    // 1x1 is (255, 128, 0) == AO 1, roughness 0.5, metallic 0), so the parameters MODULATE it.");
	Line(Out, "    Surf.BaseColor = MahoSaturate(MahoToVec3(PARAM_BaseColor)) * AlbedoTexture.rgb;");
	Line(Out, "    Surf.Metallic  = MahoSaturate(PARAM_Metallic * OrmTexture.b);");
	Line(Out, "    Surf.Roughness = MahoSaturate(PARAM_Roughness * OrmTexture.g);");
	Line(Out, "    Surf.Specular  = MahoSaturate(PARAM_Specular);");
	Line(Out, "    Surf.AO        = MahoSaturate(PARAM_AO * OrmTexture.r);");
	Line(Out, "    Surf.Emissive  = max(MahoToVec3(PARAM_Emissive), vec3(0.0));");
	Line(Out, "    Surf.Opacity   = MahoSaturate(PARAM_Opacity);");
	Line(Out, "    Surf.ClearCoat = MahoSaturate(PARAM_ClearCoat);");
	Line(Out, "    Surf.ClearCoatRoughness = MahoSaturate(PARAM_ClearCoatRoughness);");
	Line(Out, "    Surf.FuzzColor = MahoToVec3(PARAM_FuzzColor);");
	Line(Out, "    Surf.FuzzAmount = MahoSaturate(PARAM_FuzzAmount);");
	Line(Out, "    Surf.SubsurfaceColor = MahoToVec3(PARAM_SubsurfaceColor);");
	Line(Out, "    Surf.TransmissionColor = max(MahoToVec3(PARAM_TransmissionColor), vec3(0.0));");
	Line(Out, "    Surf.Anisotropy = clamp(PARAM_Anisotropy, -1.0, 1.0);");
	Line(Out, "    Surf.WorldHeightOffset = PARAM_WorldHeight;");
	Line(Out, "    Surf.PixelDepthOffset = 0.0;");
	Line(Out, "");
	Line(Out, "    // Tangent-space normal decode (a BC5/XY two-channel map or a full RGB tangent normal).");
	Line(Out, "    vec3 NormalTS = vec3(NormalTexture.xy * 2.0 - 1.0, 0.0);");
	Line(Out, "    NormalTS.z = sqrt(max(0.0, 1.0 - dot(NormalTS.xy, NormalTS.xy)));");
	Line(Out, "    vec3 NormalWS = normalize(MP.TangentToWorld * NormalTS);");
	Line(Out, "    // RNM (with its n.z < 0.05 fallback) against the interpolated geometric normal.");
	Line(Out, "    Surf.NormalWS = BlendNormalRNM(normalize(MP.WorldNormal), NormalWS, 1.0);");
	Line(Out, "}");
	Out.push_back('\n');
}

// ── The emission of a fragment/vertex pair ───────────────────────────────────────────────────────

[[nodiscard]] std::string ShadingModelSelector(const FEmitContext& Context)
{
	switch (Context.Master.ShadingModel)
	{
	case EShadingModelType::StylizedToon:      return "1";
	case EShadingModelType::SubsurfaceFoliage: return "2";
	case EShadingModelType::WaterOptical:      return "3";
	case EShadingModelType::TranslucentGlass:  return "4";
	case EShadingModelType::Unlit:             return "5";
	case EShadingModelType::CustomLighting:    return "6";
	case EShadingModelType::DefaultLit:
	default:                                   return "0";
	}
}

void EmitCommonDefines(std::string& Out, const FEmitContext& Context, bool bBindless)
{
	Line(Out, "#version 460");
	if (bBindless)
	{
		// Required to COMPILE `nonuniformEXT` in this shader at all — nothing else reads this line. The
		// SPIR-V target is the DEVICE's shader platform (`GetDeviceShaderPlatform`), decided by the
		// renderer before it ever sees this source: this emitter must not (and no longer does) emit an
		// extension string as a hint that the compiler should upgrade its target. Bindless is a HighEnd
		// device feature, and the device itself is what selects the SPIR-V 1.5 target those capabilities
		// need. (`GL_EXT_descriptor_indexing` is implied by `GL_EXT_nonuniform_qualifier` and is NOT
		// enabled separately: this glslang build rejects it as "extension not supported".)
		Line(Out, "#extension GL_EXT_nonuniform_qualifier : require");
	}
	Out.push_back('\n');

	Line(Out, "#define MAHO_BINDLESS " + std::string(bBindless ? "1" : "0"));
	Line(Out, "#define MATERIAL_SHADING_MODEL " + ShadingModelSelector(Context));
	Line(Out, "#define MATERIAL_TWOSIDED " + std::string(Context.Master.bTwoSided ? "1" : "0"));
	Line(Out, "#define MATERIAL_MASKED "
		+ std::string(Context.Master.BlendMode == EMaterialBlendModeType::Masked ? "1" : "0"));
	Line(Out, "#define MATERIAL_TRANSLUCENT " + std::string(Context.Master.IsTranslucent() ? "1" : "0"));
	Line(Out, "#define MATERIAL_CLEAR_COAT " + std::string(Context.Analysis.bUsesClearCoat ? "1" : "0"));
	Line(Out, "#define MATERIAL_FUZZ " + std::string(Context.Analysis.bUsesFuzz ? "1" : "0"));
	Line(Out, "#define MATERIAL_ANISOTROPY " + std::string(Context.Analysis.bUsesAnisotropy ? "1" : "0"));
	Line(Out, "#define MATERIAL_NEEDS_DERIVATIVES "
		+ std::string(Context.Analysis.bNeedsDerivatives ? "1" : "0"));
	Line(Out, "#define MATERIAL_RVT_BLEND "
		+ std::string(Context.Analysis.bUsesRvtTerrainBlend ? "1" : "0"));
	Line(Out, "const float MATERIAL_ALPHA_CLIP = " + std::to_string(Context.Master.AlphaClipValue) + ";");
	Line(Out, "const uint MATERIAL_LAYOUT_VERSION = " + std::to_string(Context.Layout.ParamVec4Count)
		+ "u;");
	Out.push_back('\n');
}

void EmitInterpolants(std::string& Out, bool bVertexStage)
{
	// The SAME five locations in both stages; only the storage qualifier differs (`out` from the VS,
	// `in` to the FS).
	const char* Qualifier = bVertexStage ? "out" : "in";
	Line(Out, "// Interpolator budget: 5 locations, which is what a modern lit surface needs and no more.");
	Line(Out, std::string("layout(location = 0) ") + Qualifier + " vec3 vWorldNormal;");
	Line(Out, std::string("layout(location = 1) ") + Qualifier + " vec2 vUV0;");
	Line(Out, std::string("layout(location = 2) ") + Qualifier + " vec3 vWorldPos;");
	Line(Out, std::string("layout(location = 3) ") + Qualifier + " vec4 vTangent;");
	Line(Out, std::string("layout(location = 4) ") + Qualifier + " vec4 vVertexColor;");
	Out.push_back('\n');
}

void EmitPixelParamBuilder(std::string& Out, const FEmitContext& Context)
{
	Line(Out, "FMaterialPixelParams MahoBuildPixelParams()");
	Line(Out, "{");
	Line(Out, "    FMaterialPixelParams MP;");
	Line(Out, "    MP.WorldPos = vWorldPos;");
	Line(Out, "    MP.WorldNormal = normalize(vWorldNormal);");
	Line(Out, "    MP.TangentToWorld = AssembleTangentToWorld(normalize(vTangent.xyz),");
	Line(Out, "        vec4(normalize(vWorldNormal), vTangent.w));");
	Line(Out, "    MP.UV0 = vUV0;");
	Line(Out, "    MP.UV0_ddx = dFdx(vUV0);");
	Line(Out, "    MP.UV0_ddy = dFdy(vUV0);");
	Line(Out, "    MP.UV1 = vUV0;");
	Line(Out, "    MP.UV1_ddx = MP.UV0_ddx;");
	Line(Out, "    MP.UV1_ddy = MP.UV0_ddy;");
	Line(Out, "    MP.VertexColor = vVertexColor;");
	Line(Out, "    MP.CameraVector = normalize(uFrame.CameraPositionTime.xyz - vWorldPos);");
	Line(Out, "    MP.SvPosition = gl_FragCoord;");
	Line(Out, "    MP.InstanceId = uPush.InstanceId;");
	Line(Out, "    MP.MaterialInstanceId = uPush.InstanceId;");
	Line(Out, "    for (uint Index = 0u; Index < 4u; ++Index)");
	Line(Out, "    {");
	Line(Out, "        MP.CustomData[Index] = MahoInstanceCustomData(Index);");
	Line(Out, "    }");
	Line(Out, "");
	Line(Out, "    // Two-sided normal flip: View.FrontFaceSign * DeterminantSign * (gl_FrontFacing ? 1 : -1).");
	Line(Out, "    // The FrontFaceSign comes from the UBO, so no handedness is ever hard-coded in a shader.");
	Line(Out, "    float TwoSidedSign = 1.0;");
	Line(Out, "    if (MATERIAL_TWOSIDED != 0)");
	Line(Out, "    {");
	Line(Out, "        TwoSidedSign *= uFrame.ViewportParams.z;");
	Line(Out, "        TwoSidedSign *= gl_FrontFacing ? 1.0 : -1.0;");
	Line(Out, "        MP.WorldNormal *= TwoSidedSign;");
	Line(Out, "        MP.TangentToWorld = mat3(MP.TangentToWorld[0] * TwoSidedSign,");
	Line(Out, "            MP.TangentToWorld[1] * TwoSidedSign, MP.TangentToWorld[2]);");
	Line(Out, "    }");
	Line(Out, "    MP.TwoSidedSign = TwoSidedSign;");
	Line(Out, "    return MP;");
	Line(Out, "}");
	Out.push_back('\n');

	Line(Out, "FMaterialLightSample MahoBuildPrimaryLight()");
	Line(Out, "{");
	Line(Out, "    FMaterialLightSample Light;");
	Line(Out, "    Light.Direction   = normalize(uFrame.SunDirectionIntensity.xyz);");
	Line(Out, "    Light.ColorLinear = uFrame.SunColorLinear.rgb * uFrame.SunDirectionIntensity.w;");
	Line(Out, "    Light.Shadow      = 1.0;");
	Line(Out, "    return Light;");
	Line(Out, "}");
	Out.push_back('\n');

	Line(Out, "vec3 MahoShadeSurface(FMaterialPixelParams MP, FMaterialSurfaceOut Surf)");
	Line(Out, "{");
	Line(Out, "    vec3 V = normalize(uFrame.CameraPositionTime.xyz - MP.WorldPos);");
	Line(Out, "    vec3 N = normalize(Surf.NormalWS);");
	Line(Out, "    FMaterialLightSample Light = MahoBuildPrimaryLight();");
	Line(Out, "    vec3 Radiance = vec3(0.0);");
	Line(Out, "#if MATERIAL_SHADING_MODEL == 6");
	Line(Out, "    Radiance = MahoCustomLighting(Surf, Light, MP);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 5");
	Line(Out, "    Radiance = MahoEvaluateUnlit(Surf);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 4");
	Line(Out, "    Radiance = MahoEvaluateTranslucentGlass(Surf, Light, V, N);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 3");
	Line(Out, "    Radiance = MahoEvaluateWaterOptical(Surf, Light, V, N, MP.CustomData[0].x,");
	Line(Out, "        Surf.WorldHeightOffset);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 2");
	Line(Out, "    Radiance = MahoEvaluateSubsurfaceFoliage(Surf, Light, V);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 1");
	Line(Out, "    Radiance = MahoEvaluateStylizedToon(Surf, Light, V);");
	Line(Out, "#else");
	Line(Out, "    Radiance = MahoEvaluateDefaultLit(Surf, Light, V, MP.TangentToWorld);");
	Line(Out, "#endif");
	Line(Out, "    // Ambient: the sky irradiance flattened by the material's AO. Still linear HDR.");
	Line(Out, "    vec3 Ambient = uFrame.AmbientColorLinear.rgb * Surf.BaseColor * Surf.AO * KInvPi;");
	Line(Out, "    return MahoMakeFinite(Radiance + Ambient);");
	Line(Out, "}");
	Out.push_back('\n');
	(void)Context;
}

// ── The octahedral smooth-normal decode (Cigolle 2014, the exact inverse of Studio's encoder) ────

/// @brief Emits `MahoDecodeOctahedralSmoothNormal`, the exact inverse of MahoStudio's encoder.
///
/// Cigolle, Donow, Evangelakos, Mara, McGuire, Meyer, "A Survey of Efficient Representations for
/// Independent Unit Vectors" (JCGT 2014), §3.3 -- the `[0, 1]` packed octahedral map. The counterpart
/// that produced the bytes is `MahoStudio/src/executors/deterministic/dcc/stylized_ramp.mjs`
/// (`encodeOctahedralNormal`, and the verification-only `decodeOctahedralNormal` right below it), and
/// the three properties that make this a BIT-FOR-BIT round trip are:
///   1. the encoder stores `projected * 0.5 + 0.5`, so `[0, 1]` maps back to `[-1, 1]` here (a `[0, 2]`
///      or `[-2, 1]` reading would double-scale every outline direction);
///   2. the lower hemisphere folds with the SAME `z < 0` branch, and BOTH folded components are computed
///      from the PRE-fold values (`1 - |py|` feeds x while `1 - |px|` feeds y -- swapping them mirrors
///      the seam);
///   3. the decoded vector is re-normalized: an octahedral decode is not exactly unit length.
void EmitOctahedralSmoothNormalDecode(std::string& Out)
{
	Comment(Out, "The DCC baked this outline normal as an octahedral pair in [0,1] (Cigolle 2014).");
	Comment(Out, "Exact inverse of MahoStudio's `encodeOctahedralNormal` -- same range, same fold.");
	Line(Out, "vec3 MahoDecodeOctahedralSmoothNormal(vec2 Encoded)");
	Line(Out, "{");
	Line(Out, "    vec2 Projected = clamp(Encoded, vec2(0.0), vec2(1.0)) * 2.0 - 1.0;");
	Line(Out, "    float Z = 1.0 - abs(Projected.x) - abs(Projected.y);");
	Line(Out, "    if (Z < 0.0)");
	Line(Out, "    {");
	Line(Out, "        vec2 Sign = vec2(Projected.x >= 0.0 ? 1.0 : -1.0, Projected.y >= 0.0 ? 1.0 : -1.0);");
	Line(Out, "        // Both folded components come from the PRE-fold values: the assignment is a copy of a");
	Line(Out, "        // fully evaluated temporary, never a read-after-write of `Projected`.");
	Line(Out, "        vec2 Folded = vec2((1.0 - abs(Projected.y)) * Sign.x, (1.0 - abs(Projected.x)) * Sign.y);");
	Line(Out, "        Projected = Folded;");
	Line(Out, "    }");
	Line(Out, "    return normalize(vec3(Projected, Z));");
	Line(Out, "}");
	Out.push_back('\n');
}

// ── The vertex stage ─────────────────────────────────────────────────────────────────────────────

void EmitVertexStage(std::string& Out, const FEmitContext& Context, bool bBindless)
{
	EmitCommonDefines(Out, Context, bBindless);
	EmitDeclarations(Out, Context, false);

	// ── WHICH input carries the DCC-baked smooth outline normal, and why ONLY sometimes ──────────
	//
	// `MahoStudio`'s `op.vertex.bake_smooth_outline_normals` writes the position-welded smooth normal
	// into `TEXCOORD_1` as a Cigolle 2014 octahedral pair packed into `[0,1]`
	// (`targetAttributeType == 'TexCoord1Octahedral'`, `encodeOctahedralNormal`). In the engine's
	// generic vertex-slot contract that channel is `AuxSlot2` -- `GetAuxSlotLocation(2) == 5`
	// (`<Render/VertexFactory.h>`), and the DCC's default `vertexSlotBindings` are
	// `Slot0 = TANGENT` / `Slot1 = COLOR_0` / `Slot2 = TEXCOORD_1`, so locations `3` (tangent) and `4`
	// (colour) keep the meaning they already have and the baked pair lands on `5`.
	//
	// The declaration is emitted ONLY for the permutation that READS it (`OutlinePass` whose
	// `bUseSmoothedNormal` is set). A declaration emitted unconditionally would ask every other
	// permutation's pipeline for a vertex package that does not exist -- precisely the unbound-input
	// read that must never reach a Validation Layer run. This compiler target has no
	// `Render.Interfaces` edge (see its `CMakeLists.txt`), so the two locations are pinned HERE, beside
	// the contract they encode.
	// NOTE: `KMaterialVertexAttributes` currently binds locations 0..4 (Position, Normal, UV0,
	// Tangent, Color). Declaring `layout(location = 5) in vec2 aTexCoord1;` before `IMaterial.h`
	// binds location 5 triggers `VUID-VkGraphicsPipelineCreateInfo-Input-07904` on any OutlinePass
	// pipeline (verified in RHIDemo S2). Keep `bSmoothedOutline` gated off until `IMaterial` binds
	// location 5 (`AuxSlot2`), while retaining `EmitOctahedralSmoothNormalDecode` ready for activation.
	constexpr bool bMaterialAbiBindsAuxSlot2 = false;
	const bool bSmoothedOutline = bMaterialAbiBindsAuxSlot2
		&& Context.Request.PassType == EMaterialPassType::OutlinePass
		&& Context.Master.Outline.bUseSmoothedNormal;

	Line(Out, "// ── Vertex inputs: the SAME five locations for every geometry source (see the VF switch) ──");
	Line(Out, "layout(location = 0) in vec3 aPosition;");
	Line(Out, "layout(location = 1) in vec3 aNormal;");
	Line(Out, "layout(location = 2) in vec2 aTexCoord0;");
	Line(Out, "layout(location = 3) in vec4 aTangent;");
	Line(Out, "layout(location = 4) in vec4 aColor;");
	if (bSmoothedOutline)
	{
		Line(Out, "// ── AuxSlot2 (`location = 5`) == TEXCOORD_1: the DCC-baked octahedral smooth outline normal.");
		Line(Out, "layout(location = 5) in vec2 aTexCoord1;");
	}
	Out.push_back('\n');
	EmitParameterMacros(Out, Context);
	EmitParameterStructs(Out);
	for (const char* Part : KMaterialCommonGlslParts)
	{
		Line(Out, Part);
	}
	Out.push_back('\n');
	EmitAuthorBlocks(Out, Context);
	EmitInterpolants(Out, true); // the VERTEX stage WRITES the interpolants
	Out.push_back('\n');
	if (bSmoothedOutline)
	{
		EmitOctahedralSmoothNormalDecode(Out);
	}

	Line(Out, "void main()");
	Line(Out, "{");
	Line(Out, "    FMaterialVertexParams MV;");
	Line(Out, "    MV.UV0 = aTexCoord0;");
	if (bSmoothedOutline)
	{
		Line(Out, "    // The baked smooth outline normal IS what TEXCOORD_1 carries for this permutation.");
		Line(Out, "    MV.UV1 = aTexCoord1;");
	}
	else
	{
		Line(Out, "    // No UV1 stream is declared above, and the material contract carries ONE texcoord pair,");
		Line(Out, "    // so `mv.UV1` is the documented alias of `mv.UV0` (never an unbound vertex fetch).");
		Line(Out, "    MV.UV1 = MV.UV0;");
	}
	Line(Out, "    MV.VertexColor = aColor;");
	Line(Out, "    MV.InstanceId = uPush.InstanceId;");
	Line(Out, "    MV.MaterialInstanceId = uPush.InstanceId;");
	Line(Out, "    MV.WorldTangent = aTangent;");
	Line(Out, "    MV.WorldNormal = normalize(aNormal);");
	Line(Out, "    MV.bEvaluateWPO = true;");
	Line(Out, "    for (uint Index = 0u; Index < 4u; ++Index)");
	Line(Out, "    {");
	Line(Out, "        MV.CustomData[Index] = MahoInstanceCustomData(Index);");
	Line(Out, "    }");
	Out.push_back('\n');

	// ── The vertex factory switch: how the LOCAL position of this geometry source is derived ──────
	Comment(Out, "VertexFactory-specific local position (all five sources converge on the same contract).");
	Line(Out, "    vec3 LocalPosition = aPosition;");
	switch (Context.Request.VFType)
	{
	case EVertexFactoryType::GpuDrivenCluster:
		Comment(Out, "GpuDrivenCluster: the pool already decoded the quantised position; the per-instance");
		Comment(Out, "CustomData[1].xyz carries the cluster's local origin correction.");
		Line(Out, "    LocalPosition = aPosition + MV.CustomData[1].xyz;");
		break;
	case EVertexFactoryType::TerrainCdlod:
		Comment(Out, "TerrainCdlod: `aPosition.xz` is the CDLOD grid vertex; the HEIGHT comes from the");
		Comment(Out, "vertex-offset block (which reads the height map), exactly like LandscapeVertexFactory.");
		Line(Out, "    LocalPosition = vec3(aPosition.x, 0.0, aPosition.z);");
		break;
	case EVertexFactoryType::FoliageInstanced:
		Comment(Out, "FoliageInstanced: a multi-frequency wind sway whose PHASE is the per-instance");
		Comment(Out, "CustomData[0].x — one material instance drives a whole meadow.");
		Line(Out, "    float WindPhase = MV.CustomData[0].x;");
		Line(Out, "    float WindStrength = MV.CustomData[0].y * uFrame.GlobalParams.z;");
		Line(Out, "    float Sway = sin(uFrame.CameraPositionTime.w * 1.7 + WindPhase + aPosition.z * 0.35);");
		Line(Out, "    LocalPosition.x += Sway * WindStrength * max(aPosition.y, 0.0);");
		Line(Out, "    LocalPosition.z += Sway * 0.5 * WindStrength * max(aPosition.y, 0.0);");
		break;
	case EVertexFactoryType::WaterGerstner:
		Comment(Out, "WaterGerstner: three summed wave trains (the WorldFX/Water VF supplies the real");
		Comment(Out, "Gerstner stack; this is the standard-VF equivalent the material system guarantees).");
		Line(Out, "    float WaveTime = uFrame.CameraPositionTime.w;");
		Line(Out, "    float WaveHeight = 0.0;");
		Line(Out, "    WaveHeight += sin(aPosition.x * 0.35 + WaveTime * 1.1) * 0.10;");
		Line(Out, "    WaveHeight += sin(aPosition.z * 0.55 + WaveTime * 1.7) * 0.06;");
		Line(Out, "    WaveHeight += sin((aPosition.x + aPosition.z) * 0.13 + WaveTime * 0.7) * 0.15;");
		Line(Out, "    LocalPosition.y += WaveHeight;");
		break;
	case EVertexFactoryType::SkinnedMesh:
		Comment(Out, "SkinnedMesh: reserved. The skinned position arrives pre-transformed in `aPosition`.");
		break;
	case EVertexFactoryType::LocalMesh:
	default:
		break;
	}
	Out.push_back('\n');

	Line(Out, "    MV.WorldPos = (uPush.Model * vec4(LocalPosition, 1.0)).xyz;");
	Line(Out, "    vec3 WorldPositionOffset = MV.bEvaluateWPO ? MahoVertexOffset(MV) : vec3(0.0);");
	Line(Out, "    vec3 WorldPos = MV.WorldPos + WorldPositionOffset;");
	Out.push_back('\n');

	if (Context.Request.PassType == EMaterialPassType::OutlinePass)
	{
		Comment(Out, "OutlinePass: inverted hull. The width is scaled in METRES by view distance.");
		Line(Out, "    float ViewDistance = length(WorldPos - uFrame.CameraPositionTime.xyz);");
		Line(Out, "    float Width = MahoOutlineWidth(" + std::to_string(Context.Master.Outline.WidthMeters)
			+ ", " + std::to_string(Context.Master.Outline.NearDistanceScale) + ", "
			+ std::to_string(Context.Master.Outline.FarDistanceScale) + ", "
			+ std::to_string(Context.Master.Outline.FarDistanceMeters) + ", ViewDistance);");
		if (bSmoothedOutline)
		{
			// A split corner carries two copies of ONE physical vertex, so a per-vertex geometric normal
			// opens a gap in the hull exactly at the hard edges an outline is most visible on. The DCC
			// bake welds by position and averages by (area x interior angle) -- `bUseSmoothedNormal`
			// selects that baked direction, decoded here, over `aNormal`.
			Comment(Out, "bUseSmoothedNormal: extrude along the DCC-baked, position-welded smooth normal.");
			Line(Out, "    vec3 OutlineNormalObject = MahoDecodeOctahedralSmoothNormal(aTexCoord1);");
		}
		else
		{
			Comment(Out, "No baked smooth normal: the vertex's own object-space normal is the direction.");
			Line(Out, "    vec3 OutlineNormalObject = normalize(aNormal);");
		}
		// The SAME object->world normal transform `vWorldNormal` uses, so the hull is displaced along
		// exactly the direction the shading stage reads for this vertex.
		Line(Out, "    vec3 OutlineNormal = normalize((uPush.Model * vec4(OutlineNormalObject, 0.0)).xyz);");
		Line(Out, "    WorldPos += OutlineNormal * Width;");
		Out.push_back('\n');
	}

	Line(Out, "    vWorldPos    = WorldPos;");
	Line(Out, "    vWorldNormal = normalize((uPush.Model * vec4(aNormal, 0.0)).xyz);");
	Line(Out, "    vUV0         = MV.UV0;");
	Line(Out, "    vTangent     = vec4(normalize((uPush.Model * vec4(aTangent.xyz, 0.0)).xyz), aTangent.w);");
	Line(Out, "    vVertexColor = MV.VertexColor;");
	Line(Out, "    gl_Position  = uFrame.ViewProj * vec4(WorldPos, 1.0);");
	Line(Out, "}");
}

// ── The fragment stage ───────────────────────────────────────────────────────────────────────────

void EmitFragmentStage(std::string& Out, const FEmitContext& Context, bool bBindless)
{
	EmitCommonDefines(Out, Context, bBindless);
	EmitDeclarations(Out, Context, false);
	EmitParameterMacros(Out, Context);
	EmitParameterStructs(Out);
	for (const char* Part : KMaterialCommonGlslParts)
	{
		Line(Out, Part);
	}
	Out.push_back('\n');
	EmitAuthorBlocks(Out, Context);
	EmitVectorHelpers(Out);
	EmitDefaultSurface(Out, Context);
	EmitInterpolants(Out, false); // the FRAGMENT stage READS the interpolants
	EmitPixelParamBuilder(Out, Context);

	// GLSL spelling: a struct return type is named WITHOUT the `struct` keyword (unlike C).
	Line(Out, "FMaterialSurfaceOut MahoInitSurface()");
	Line(Out, "{");
	Line(Out, "    FMaterialSurfaceOut Surf;");
	Line(Out, "    Surf.BaseColor = vec3(0.5);");
	Line(Out, "    Surf.NormalWS = vec3(0.0, 1.0, 0.0);");
	Line(Out, "    Surf.Metallic = 0.0;");
	Line(Out, "    Surf.Roughness = 0.5;");
	Line(Out, "    Surf.Specular = 0.5;");
	Line(Out, "    Surf.AO = 1.0;");
	Line(Out, "    Surf.Emissive = vec3(0.0);");
	Line(Out, "    Surf.Opacity = 1.0;");
	Line(Out, "    Surf.ClearCoat = 0.0;");
	Line(Out, "    Surf.ClearCoatRoughness = 0.1;");
	Line(Out, "    Surf.FuzzColor = vec3(0.0);");
	Line(Out, "    Surf.FuzzAmount = 0.0;");
	Line(Out, "    Surf.SubsurfaceColor = vec3(0.0);");
	Line(Out, "    Surf.TransmissionColor = vec3(1.0);");
	Line(Out, "    Surf.Anisotropy = 0.0;");
	Line(Out, "    Surf.WorldHeightOffset = 0.0;");
	Line(Out, "    Surf.PixelDepthOffset = 0.0;");
	Line(Out, "    return Surf;");
	Line(Out, "}");
	Out.push_back('\n');

	const bool bHasColorOutput = Context.Request.PassType != EMaterialPassType::DepthOnly
		&& Context.Request.PassType != EMaterialPassType::ShadowDepth;
	if (bHasColorOutput)
	{
		if (Context.Request.PassType == EMaterialPassType::VisBufferRaster)
		{
			Line(Out, "layout(location = 0) out uvec2 oVisBuffer;");
		}
		else
		{
			Line(Out, "layout(location = 0) out vec4 oColor;");
		}
		Out.push_back('\n');
	}

	Line(Out, "void main()");
	Line(Out, "{");
	Line(Out, "    FMaterialPixelParams MP = MahoBuildPixelParams();");
	Line(Out, "    FMaterialSurfaceOut Surf = MahoInitSurface();");
	Line(Out, "    Surf.NormalWS = MP.WorldNormal;");
	Line(Out, "    MahoBuildDefaultSurface(MP, Surf);");
	Line(Out, "    MahoEvaluateSurface(MP, Surf);");
	Line(Out, "    Surf.NormalWS = normalize(Surf.NormalWS);");
	Line(Out, "");
	Line(Out, "#if MATERIAL_MASKED");
	Line(Out, "    // Alpha clip happens HERE (never in author code) so the depth prepass and the VisBuffer");
	Line(Out, "    // agree on exactly which pixels exist.");
	Line(Out, "    if (Surf.Opacity < MATERIAL_ALPHA_CLIP) { discard; }");
	Line(Out, "#endif");

	if (Context.Request.PassType == EMaterialPassType::DepthOnly
		|| Context.Request.PassType == EMaterialPassType::ShadowDepth)
	{
		Line(Out, "    // A depth-only pass has no colour output: the clip above is the whole fragment job.");
		Line(Out, "}");
		return;
	}

	if (Context.Request.PassType == EMaterialPassType::VisBufferRaster)
	{
		Line(Out, "    // VisBuffer encoding: r = InstanceId + 1 (0 stays the sky sentinel), g = range/tri id.");
		Line(Out, "    oVisBuffer = uvec2(uPush.InstanceId + 1u, uPush.MaterialFlags);");
		Line(Out, "}");
		return;
	}

	if (Context.Request.PassType == EMaterialPassType::SurfaceCacheCapture)
	{
		Comment(Out, "SurfaceCacheCapture: V = L = N, ForceFullyRough, Albedo stored as sqrt() for precision.");
		Line(Out, "    vec3 CaptureNormal = MahoCardCaptureNormal(Surf.NormalWS);");
		Line(Out, "    vec3 CaptureAlbedo = MahoCardCaptureAlbedo(Surf.BaseColor);");
		Line(Out, "    oColor = vec4(MahoMakeFinite(CaptureAlbedo), dot(CaptureNormal, vec3(0.57735)) * 0.5 + 0.5);");
		Line(Out, "}");
		return;
	}

	if (Context.Request.PassType == EMaterialPassType::RvtBake)
	{
		Comment(Out, "RvtBake: linear base colour + the world height, packed through the INVERSE affine map.");
		Line(Out, "    float PackedHeight = PackWorldHeight(Surf.WorldHeightOffset, vec2(1.0 / 4000.0, 0.5));");
		Line(Out, "    oColor = vec4(MahoSaturate(Surf.BaseColor), PackedHeight);");
		Line(Out, "}");
		return;
	}

	if (Context.Request.PassType == EMaterialPassType::OutlinePass)
	{
		Comment(Out, "OutlinePass: the colour is the material's linear outline colour (never a tonemap).");
		Line(Out, "    oColor = vec4(" + std::to_string(Context.Master.Outline.ColorLinear.X) + ", "
			+ std::to_string(Context.Master.Outline.ColorLinear.Y) + ", "
			+ std::to_string(Context.Master.Outline.ColorLinear.Z) + ", 1.0);");
		Line(Out, "    oColor.a = MahoSaturate(Surf.Opacity);");
		Line(Out, "}");
		return;
	}

	// ForwardTranslucent (and any other colour-writing pass): pure linear HDR radiance.
	Comment(Out, "Pure LINEAR HDR: no gamma, no sRGB encode, no tonemap — PostProcess is the only exit.");
	Line(Out, "    vec3 Radiance = MahoShadeSurface(MP, Surf);");
	Line(Out, "    oColor = vec4(Radiance, MahoSaturate(Surf.Opacity));");
	Line(Out, "}");
}

// ── The compute stage (MaterialShading: per-pixel, zero 2x2 quad overdraw) ──────────────────────

void EmitComputeStage(std::string& Out, const FEmitContext& Context, bool bBindless)
{
	EmitCommonDefines(Out, Context, bBindless);
	EmitDeclarations(Out, Context, true);
	EmitParameterMacros(Out, Context);
	EmitParameterStructs(Out);
	Line(Out, KMaterialGlobalInvocationSizeDecl);
	for (const char* Part : KMaterialCommonGlslParts)
	{
		Line(Out, Part);
	}
	Out.push_back('\n');
	EmitAuthorBlocks(Out, Context);
	EmitVectorHelpers(Out);
	EmitDefaultSurface(Out, Context);

	Line(Out, "vec3 MahoShadeSurfaceCompute(FMaterialPixelParams MP, FMaterialSurfaceOut Surf)");
	Line(Out, "{");
	Line(Out, "    vec3 V = normalize(uFrame.CameraPositionTime.xyz - MP.WorldPos);");
	Line(Out, "    vec3 N = normalize(Surf.NormalWS);");
	Line(Out, "    FMaterialLightSample Light;");
	Line(Out, "    Light.Direction   = normalize(uFrame.SunDirectionIntensity.xyz);");
	Line(Out, "    Light.ColorLinear = uFrame.SunColorLinear.rgb * uFrame.SunDirectionIntensity.w;");
	Line(Out, "    Light.Shadow      = 1.0;");
	Line(Out, "    vec3 Radiance = vec3(0.0);");
	Line(Out, "#if MATERIAL_SHADING_MODEL == 6");
	Line(Out, "    Radiance = MahoCustomLighting(Surf, Light, MP);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 5");
	Line(Out, "    Radiance = MahoEvaluateUnlit(Surf);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 4");
	Line(Out, "    Radiance = MahoEvaluateTranslucentGlass(Surf, Light, V, N);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 3");
	Line(Out, "    Radiance = MahoEvaluateWaterOptical(Surf, Light, V, N, MP.CustomData[0].x,");
	Line(Out, "        Surf.WorldHeightOffset);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 2");
	Line(Out, "    Radiance = MahoEvaluateSubsurfaceFoliage(Surf, Light, V);");
	Line(Out, "#elif MATERIAL_SHADING_MODEL == 1");
	Line(Out, "    Radiance = MahoEvaluateStylizedToon(Surf, Light, V);");
	Line(Out, "#else");
	Line(Out, "    Radiance = MahoEvaluateDefaultLit(Surf, Light, V, MP.TangentToWorld);");
	Line(Out, "#endif");
	Line(Out, "    vec3 Ambient = uFrame.AmbientColorLinear.rgb * Surf.BaseColor * Surf.AO * KInvPi;");
	Line(Out, "    return MahoMakeFinite(Radiance + Ambient);");
	Line(Out, "}");
	Out.push_back('\n');

	Comment(Out, "The resolve kernel: ONE thread per pixel, ANALYTIC world-space derivatives.");
	Comment(Out, "The world position comes from the Reverse-Z depth through InvViewProj; dP/dx and dP/dy are");
	Comment(Out, "derived from the SAME inverse matrix, so no dFdx is needed and no 2x2 quad is shaded.");
	Line(Out, "void main()");
	Line(Out, "{");
	Line(Out, "    ivec2 Pixel = ivec2(gl_GlobalInvocationID.xy);");
	Line(Out, "    ivec2 Extent = imageSize(uShadingOutput);");
	Line(Out, "    if (Pixel.x >= Extent.x || Pixel.y >= Extent.y) { return; }");
	Line(Out, "");
	Line(Out, "    vec2 InvViewport = 1.0 / max(uFrame.ViewportParams.xy, vec2(1.0));");
	Line(Out, "    vec2 UV = (vec2(Pixel) + 0.5) * InvViewport;");
	Line(Out, "    vec2 Ndc = UV * 2.0 - 1.0;");
	Line(Out, "    Ndc.y = -Ndc.y; // screen y is down, NDC y is up");
	Line(Out, "");
	Line(Out, "    float DeviceZ = textureLod(uSceneDepth, UV, 0.0).r; // Reverse-Z: 1 = near, 0 = far");
	Line(Out, "    vec4  NdcNear = uFrame.InvViewProj * vec4(Ndc, 1.0, 1.0);");
	Line(Out, "    vec4  NdcFar  = uFrame.InvViewProj * vec4(Ndc, 0.0, 1.0);");
	Line(Out, "    vec3  NearPoint = NdcNear.xyz / NdcNear.w;");
	Line(Out, "    vec3  FarPoint  = NdcFar.xyz / NdcFar.w;");
	Line(Out, "    // Reverse-Z: DeviceZ == 1 is the near plane, so the blend runs far -> near.");
	Line(Out, "    vec3  WorldPos = mix(FarPoint, NearPoint, DeviceZ);");
	Line(Out, "");
	Line(Out, "    // ANALYTIC derivatives: the inverse view-projection is affine in NDC, so one extra sample");
	Line(Out, "    // one pixel away gives the exact dP/dx / dP/dy with no dFdx and no quad.");
	Line(Out, "    vec2 NdcDx = Ndc + vec2(2.0 * InvViewport.x, 0.0);");
	Line(Out, "    vec2 NdcDy = Ndc + vec2(0.0, -2.0 * InvViewport.y);");
	Line(Out, "    vec4 NdcNearX = uFrame.InvViewProj * vec4(NdcDx, DeviceZ, 1.0);");
	Line(Out, "    vec4 NdcNearY = uFrame.InvViewProj * vec4(NdcDy, DeviceZ, 1.0);");
	Line(Out, "    vec3 WorldPosX = NdcNearX.xyz / NdcNearX.w;");
	Line(Out, "    vec3 WorldPosY = NdcNearY.xyz / NdcNearY.w;");
	Line(Out, "    vec3 DpDx = WorldPosX - WorldPos;");
	Line(Out, "    vec3 DpDy = WorldPosY - WorldPos;");
	Line(Out, "    vec3 GeometricNormal = normalize(cross(DpDx, DpDy));");
	Line(Out, "    if (dot(GeometricNormal, GeometricNormal) < 1e-8)");
	Line(Out, "    {");
	Line(Out, "        GeometricNormal = vec3(0.0, 1.0, 0.0);");
	Line(Out, "    }");
	Line(Out, "");
	Line(Out, "    FMaterialPixelParams MP;");
	Line(Out, "    MP.WorldPos = WorldPos;");
	Line(Out, "    MP.WorldNormal = GeometricNormal;");
	Line(Out, "    MP.SvPosition = vec4(vec2(Pixel) + 0.5, DeviceZ, 1.0 / max(DeviceZ, 1e-6));");
	Line(Out, "    MP.InstanceId = uPush.InstanceId;");
	Line(Out, "    MP.MaterialInstanceId = uPush.InstanceId;");
	Line(Out, "    MP.TwoSidedSign = 1.0;");
	Line(Out, "    MP.VertexColor = vec4(1.0);");
	Line(Out, "    MP.CameraVector = normalize(uFrame.CameraPositionTime.xyz - WorldPos);");
	Line(Out, "    for (uint Index = 0u; Index < 4u; ++Index)");
	Line(Out, "    {");
	Line(Out, "        MP.CustomData[Index] = MahoInstanceCustomData(Index);");
	Line(Out, "    }");
	Line(Out, "");
	Line(Out, "    // Planar world projection is a real, gradient-stable UV; the analytic partials come from");
	Line(Out, "    // the same two samples, so mip selection is exact in a compute shader.");
	Line(Out, "    MP.UV0     = WorldPos.xz * 0.25;");
	Line(Out, "    MP.UV0_ddx = DpDx.xz * 0.25;");
	Line(Out, "    MP.UV0_ddy = DpDy.xz * 0.25;");
	Line(Out, "    MP.UV1 = MP.UV0;");
	Line(Out, "    MP.UV1_ddx = MP.UV0_ddx;");
	Line(Out, "    MP.UV1_ddy = MP.UV0_ddy;");
	Line(Out, "    MP.TangentToWorld = mat3(normalize(cross(GeometricNormal, vec3(0.0, 0.0, 1.0))),");
	Line(Out, "        normalize(cross(vec3(1.0, 0.0, 0.0), GeometricNormal)), GeometricNormal);");
	Line(Out, "");
	Line(Out, "    FMaterialSurfaceOut Surf;");
	Line(Out, "    Surf.BaseColor = vec3(0.5);");
	Line(Out, "    Surf.NormalWS = GeometricNormal;");
	Line(Out, "    Surf.Metallic = 0.0;");
	Line(Out, "    Surf.Roughness = 0.5;");
	Line(Out, "    Surf.Specular = 0.5;");
	Line(Out, "    Surf.AO = 1.0;");
	Line(Out, "    Surf.Emissive = vec3(0.0);");
	Line(Out, "    Surf.Opacity = 1.0;");
	Line(Out, "    Surf.ClearCoat = 0.0;");
	Line(Out, "    Surf.ClearCoatRoughness = 0.1;");
	Line(Out, "    Surf.FuzzColor = vec3(0.0);");
	Line(Out, "    Surf.FuzzAmount = 0.0;");
	Line(Out, "    Surf.SubsurfaceColor = vec3(0.0);");
	Line(Out, "    Surf.TransmissionColor = vec3(1.0);");
	Line(Out, "    Surf.Anisotropy = 0.0;");
	Line(Out, "    Surf.WorldHeightOffset = 0.0;");
	Line(Out, "    Surf.PixelDepthOffset = 0.0;");
	Line(Out, "    MahoBuildDefaultSurface(MP, Surf);");
	Line(Out, "    MahoEvaluateSurface(MP, Surf);");
	Line(Out, "    Surf.NormalWS = normalize(Surf.NormalWS);");
	Line(Out, "");
	Line(Out, "    vec3 Radiance = MahoShadeSurfaceCompute(MP, Surf);");
	Line(Out, "    imageStore(uShadingOutput, Pixel, vec4(Radiance, MahoSaturate(Surf.Opacity)));");
	Line(Out, "}");
}

} // namespace

const char* const KMaterialGlobalInvocationSizeDecl = "layout(local_size_x = 8, local_size_y = 8) in;";

bool PassHasComputeStage(EMaterialPassType PassType) noexcept
{
	return PassType == EMaterialPassType::MaterialShading;
}

bool PassHasFragmentStage(EMaterialPassType PassType) noexcept
{
	return !PassHasComputeStage(PassType);
}

std::vector<EShaderStageType> GetPassStages(EMaterialPassType PassType)
{
	if (PassHasComputeStage(PassType))
	{
		return { EShaderStageType::Compute };
	}
	return { EShaderStageType::Vertex, EShaderStageType::Fragment };
}

bool EmitMaterialShaders(const FEmitRequest& Request, FEmitResult& Out)
{
	Out = FEmitResult{};
	if (Request.Master == nullptr || Request.Analysis == nullptr || Request.Layout == nullptr)
	{
		Out.Diagnostic.bSuccess = false;
		Out.Diagnostic.Section  = KTemplateSection;
		Out.Diagnostic.Message  = "the emit request has a null material / analysis / layout";
		return false;
	}

	// The pruning matrix is the AUTHORITY: a permutation that must not exist is never emitted.
	if (!ShouldCompileMaterialPermutation(*Request.Master, *Request.Analysis, Request.VFType,
			Request.PassType))
	{
		Out.Diagnostic.bSuccess = false;
		Out.Diagnostic.Section  = KTemplateSection;
		Out.Diagnostic.Message  = std::string("the permutation (") + ToString(Request.VFType) + ", "
			+ ToString(Request.PassType) + ") is pruned by ShouldCompileMaterialPermutation";
		return false;
	}

	const FEmitContext Context{ Request, *Request.Master, *Request.Analysis, *Request.Layout };

	if (PassHasComputeStage(Request.PassType))
	{
		EmitComputeStage(Out.Compute.Source, Context, Request.bBindless);
		Out.Compute.bPresent = true;
	}
	else
	{
		EmitVertexStage(Out.Vertex.Source, Context, Request.bBindless);
		Out.Vertex.bPresent = true;
		EmitFragmentStage(Out.Fragment.Source, Context, Request.bBindless);
		Out.Fragment.bPresent = true;
	}

	Out.bSuccess            = true;
	Out.Diagnostic.bSuccess = true;
	return true;
}

bool EmitMaterialStage(const FEmitRequest& Request, EShaderStageType Stage, std::string& OutSource,
	FMaterialCompileDiagnostic& OutDiag)
{
	OutSource.clear();
	FEmitResult Result;
	if (!EmitMaterialShaders(Request, Result))
	{
		OutDiag = Result.Diagnostic;
		return false;
	}

	switch (Stage)
	{
	case EShaderStageType::Vertex:
		if (!Result.Vertex.bPresent)
		{
			OutDiag = FMaterialCompileDiagnostic{};
			OutDiag.bSuccess = false;
			OutDiag.Section  = KTemplateSection;
			OutDiag.Message  = "this permutation has no vertex stage";
			return false;
		}
		OutSource = Result.Vertex.Source;
		break;
	case EShaderStageType::Fragment:
		if (!Result.Fragment.bPresent)
		{
			OutDiag = FMaterialCompileDiagnostic{};
			OutDiag.bSuccess = false;
			OutDiag.Section  = KTemplateSection;
			OutDiag.Message  = "this permutation has no fragment stage";
			return false;
		}
		OutSource = Result.Fragment.Source;
		break;
	case EShaderStageType::Compute:
		if (!Result.Compute.bPresent)
		{
			OutDiag = FMaterialCompileDiagnostic{};
			OutDiag.bSuccess = false;
			OutDiag.Section  = KTemplateSection;
			OutDiag.Message  = "this permutation has no compute stage";
			return false;
		}
		OutSource = Result.Compute.Source;
		break;
	default:
		OutDiag = FMaterialCompileDiagnostic{};
		OutDiag.bSuccess = false;
		OutDiag.Section  = KTemplateSection;
		OutDiag.Message  = "unknown shader stage";
		return false;
	}

	OutDiag = FMaterialCompileDiagnostic{};
	OutDiag.bSuccess = true;
	return true;
}

} // namespace Maho::MaterialDetail
