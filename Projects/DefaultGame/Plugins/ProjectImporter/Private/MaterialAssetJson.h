/// @file
/// @brief A zero-dependency reader for the converter's `.mmat.json` / `.mmatinst.json` files.
///
/// WHY THIS EXISTS (and why it is NOT `IMaterialService::DeserializeMaterialAsset`):
///
///   The Material plugin's own JSON codec goes through the process-wide `IReflectRegistry` +
///   `IArchiveService`. That is the right door for a tool that owns both services, but it is the WRONG one
///   for an importer driven by an arbitrary host: the registry is keyed by TYPE NAME, and a host that has
///   already registered a different struct called `FMaterialAsset` (the asset hub does exactly that) makes
///   `RegisterType` reject the material plugin's own builder. The archive then "successfully" deserializes
///   into the foreign descriptor and every field silently stays at its default -- a failure that looks like
///   success, which is the worst possible outcome for a bridge whose whole job is to be observable.
///
///   `ProjectImporter.dll` already ships `MiniJson.h` (its manifest / GLB reader), so reading the two
///   material files itself costs one more translation-unit-only header, has NO dependency on the reflect or
///   archive services, and fails LOUDLY (a `false` return the caller counts) instead of quietly.
///
/// SCOPE: exactly the fields `IMaterialService::RegisterMaterial` / `CreateInstance` consume. Unknown keys
/// are ignored on purpose -- the converter may grow fields this build does not know, and a reader that
/// rejected them would make every export incompatible with every older engine.
///
/// LAYERING: `Private/` only. Nothing outside this plugin may include it, and it names only `Material`'s
/// public VALUE types, so no `.lib` is linked either way.
#pragma once

#include <Material/MaterialIR.h>
#include <Material/MaterialTypes.h>

#include "MiniJson.h"

#include <cstdint>
#include <string>
#include <string_view>

namespace Maho::ProjectImportDetail::MaterialAssetJson
{

using MahoProjectImportJson::FJsonValue;

/// @brief Case-insensitive ASCII comparison against one of the converter's enum spellings.
[[nodiscard]] inline bool EqualsIgnoreCase(std::string_view Lhs, std::string_view Rhs) noexcept
{
	if (Lhs.size() != Rhs.size())
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Lhs.size(); ++Index)
	{
		char A = Lhs[Index];
		char B = Rhs[Index];
		if (A >= 'A' && A <= 'Z')
		{
			A = static_cast<char>(A - 'A' + 'a');
		}
		if (B >= 'A' && B <= 'Z')
		{
			B = static_cast<char>(B - 'A' + 'a');
		}
		if (A != B)
		{
			return false;
		}
	}
	return true;
}

/// @brief One hex digit (`-1` when the character is not hexadecimal).
[[nodiscard]] inline int HexDigit(char Character) noexcept
{
	if (Character >= '0' && Character <= '9')
	{
		return Character - '0';
	}
	if (Character >= 'a' && Character <= 'f')
	{
		return (Character - 'a') + 10;
	}
	if (Character >= 'A' && Character <= 'F')
	{
		return (Character - 'A') + 10;
	}
	return -1;
}

/// @brief Parses one 64-bit half of a guid from `Count` hex characters (`false` on any non-hex digit).
[[nodiscard]] inline bool ParseHex64(std::string_view Text, std::uint64_t& Out) noexcept
{
	if (Text.empty() || Text.size() > 16u)
	{
		return false;
	}
	std::uint64_t Value = 0;
	for (const char Character : Text)
	{
		const int Digit = HexDigit(Character);
		if (Digit < 0)
		{
			return false;
		}
		Value = (Value << 4u) | static_cast<std::uint64_t>(Digit);
	}
	Out = Value;
	return true;
}

/// @brief Reads the reflection codec's 32-hex-character guid (`High` = the first half, `Low` = the second).
///
/// A malformed / missing guid leaves `Out` untouched and answers `false`: an asset without an identity is
/// still registrable (the service hashes its CONTENT), so this must never be a hard error.
[[nodiscard]] inline bool ReadGuid(const FJsonValue& Root, std::string_view Name, FAssetGuid& Out)
{
	const FJsonValue* Node = Root.Find(Name);
	if (Node == nullptr || !Node->IsString() || Node->String.size() != 32u)
	{
		return false;
	}
	std::uint64_t High = 0;
	std::uint64_t Low  = 0;
	if (!ParseHex64(std::string_view(Node->String).substr(0u, 16u), High)
		|| !ParseHex64(std::string_view(Node->String).substr(16u, 16u), Low))
	{
		return false;
	}
	Out.High = High;
	Out.Low  = Low;
	return true;
}

[[nodiscard]] inline EMaterialDomainType ParseDomain(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "PostProcess"))
	{
		return EMaterialDomainType::PostProcess;
	}
	if (EqualsIgnoreCase(Name, "DeferredDecal"))
	{
		return EMaterialDomainType::DeferredDecal;
	}
	if (EqualsIgnoreCase(Name, "UserInterface"))
	{
		return EMaterialDomainType::UserInterface;
	}
	return EMaterialDomainType::Surface;
}

[[nodiscard]] inline EMaterialBlendModeType ParseBlendMode(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "Masked"))
	{
		return EMaterialBlendModeType::Masked;
	}
	if (EqualsIgnoreCase(Name, "Translucent"))
	{
		return EMaterialBlendModeType::Translucent;
	}
	if (EqualsIgnoreCase(Name, "Additive"))
	{
		return EMaterialBlendModeType::Additive;
	}
	if (EqualsIgnoreCase(Name, "PremultipliedAlpha"))
	{
		return EMaterialBlendModeType::PremultipliedAlpha;
	}
	return EMaterialBlendModeType::Opaque;
}

[[nodiscard]] inline EShadingModelType ParseShadingModel(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "StylizedToon"))
	{
		return EShadingModelType::StylizedToon;
	}
	if (EqualsIgnoreCase(Name, "SubsurfaceFoliage"))
	{
		return EShadingModelType::SubsurfaceFoliage;
	}
	if (EqualsIgnoreCase(Name, "WaterOptical"))
	{
		return EShadingModelType::WaterOptical;
	}
	if (EqualsIgnoreCase(Name, "TranslucentGlass"))
	{
		return EShadingModelType::TranslucentGlass;
	}
	if (EqualsIgnoreCase(Name, "Unlit"))
	{
		return EShadingModelType::Unlit;
	}
	if (EqualsIgnoreCase(Name, "CustomLighting"))
	{
		return EShadingModelType::CustomLighting;
	}
	return EShadingModelType::DefaultLit;
}

[[nodiscard]] inline EMaterialParamType ParseParamType(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "Float2"))
	{
		return EMaterialParamType::Float2;
	}
	if (EqualsIgnoreCase(Name, "Float3"))
	{
		return EMaterialParamType::Float3;
	}
	if (EqualsIgnoreCase(Name, "Float4"))
	{
		return EMaterialParamType::Float4;
	}
	if (EqualsIgnoreCase(Name, "Int"))
	{
		return EMaterialParamType::Int;
	}
	if (EqualsIgnoreCase(Name, "Bool"))
	{
		return EMaterialParamType::Bool;
	}
	if (EqualsIgnoreCase(Name, "Mat4"))
	{
		return EMaterialParamType::Mat4;
	}
	if (EqualsIgnoreCase(Name, "Texture2D"))
	{
		return EMaterialParamType::Texture2D;
	}
	if (EqualsIgnoreCase(Name, "TextureCube"))
	{
		return EMaterialParamType::TextureCube;
	}
	if (EqualsIgnoreCase(Name, "Texture2DArray"))
	{
		return EMaterialParamType::Texture2DArray;
	}
	if (EqualsIgnoreCase(Name, "VirtualTexture"))
	{
		return EMaterialParamType::VirtualTexture;
	}
	return EMaterialParamType::Float;
}

[[nodiscard]] inline EMaterialParamSpaceType ParseParamSpace(std::string_view Name) noexcept
{
	if (EqualsIgnoreCase(Name, "StaticSwitch"))
	{
		return EMaterialParamSpaceType::StaticSwitch;
	}
	if (EqualsIgnoreCase(Name, "CustomData"))
	{
		return EMaterialParamSpaceType::CustomData;
	}
	return EMaterialParamSpaceType::Uniform;
}

/// @brief Reads one `[x, y, z, w]` array into an `FVec4` (`false` when the node is not a numeric array).
[[nodiscard]] inline bool ReadVec4(const FJsonValue* Node, FVec4& Out) noexcept
{
	if (Node == nullptr || !Node->IsArray() || Node->Items.empty() || !Node->Items[0].IsNumber())
	{
		return false;
	}
	const auto Component = [Node](std::size_t Index, float Fallback) noexcept
	{
		return (Index < Node->Items.size() && Node->Items[Index].IsNumber())
			? static_cast<float>(Node->Items[Index].Number)
			: Fallback;
	};
	Out = FVec4{ Component(0u, 0.0f), Component(1u, 0.0f), Component(2u, 0.0f), Component(3u, 1.0f) };
	return true;
}

/// @brief Reads one `Params[]` entry.
[[nodiscard]] inline bool ReadParam(const FJsonValue& Node, FMaterialParamDesc& Out)
{
	if (!Node.IsObject() || !Node.GetString("Name", Out.Name) || Out.Name.empty())
	{
		return false;
	}
	std::string EnumName;
	if (Node.GetString("Type", EnumName))
	{
		Out.Type = ParseParamType(EnumName);
	}
	if (Node.GetString("SpaceType", EnumName))
	{
		Out.SpaceType = ParseParamSpace(EnumName);
	}
	(void)ReadVec4(Node.Find("DefaultFloat4"), Out.DefaultFloat4);
	double Integral = 0.0;
	if (Node.GetNumber("DefaultInt", Integral))
	{
		Out.DefaultInt = static_cast<std::int32_t>(Integral);
	}
	bool bFlag = false;
	if (Node.GetBool("DefaultBool", bFlag))
	{
		Out.DefaultBool = bFlag;
	}
	(void)Node.GetFloat("MinValue", Out.MinValue);
	(void)Node.GetFloat("MaxValue", Out.MaxValue);
	(void)Node.GetString("UiGroup", Out.UiGroup);
	bool bDeprecated = false;
	if (Node.GetBool("bDeprecated", bDeprecated))
	{
		Out.bDeprecated = bDeprecated;
	}
	return true;
}

/// @brief Parses one `.mmat.json` document into the fields `RegisterMaterial` consumes.
///
/// `false` means "this is not a material document at all" (not an object, or no `Name`): the caller counts it
/// and moves on. A PARTIAL document is not a failure -- every absent field keeps its documented default, which
/// is exactly how the engine's own codec treats a field an older converter never wrote.
[[nodiscard]] inline bool ReadMaterialAsset(const FJsonValue& Root, FMaterialAsset& Out)
{
	if (!Root.IsObject())
	{
		return false;
	}
	Out = FMaterialAsset{};
	if (!Root.GetString("Name", Out.Name))
	{
		return false;
	}
	(void)ReadGuid(Root, "Guid", Out.Guid);
	double Integral = 0.0;
	if (Root.GetNumber("Version", Integral))
	{
		Out.Version = static_cast<std::uint32_t>(Integral);
	}
	std::string EnumName;
	if (Root.GetString("Domain", EnumName))
	{
		Out.Domain = ParseDomain(EnumName);
	}
	if (Root.GetString("BlendMode", EnumName))
	{
		Out.BlendMode = ParseBlendMode(EnumName);
	}
	if (Root.GetString("ShadingModel", EnumName))
	{
		Out.ShadingModel = ParseShadingModel(EnumName);
	}
	if (Root.GetNumber("CullMode", Integral))
	{
		Out.CullMode = static_cast<std::uint32_t>(Integral);
	}
	bool bFlag = false;
	if (Root.GetBool("bTwoSided", bFlag))
	{
		Out.bTwoSided = bFlag;
	}
	if (Root.GetBool("bDepthTest", bFlag))
	{
		Out.bDepthTest = bFlag;
	}
	if (Root.GetBool("bDepthWrite", bFlag))
	{
		Out.bDepthWrite = bFlag;
	}
	(void)Root.GetFloat("AlphaClipValue", Out.AlphaClipValue);
	if (Root.GetBool("bCastShadow", bFlag))
	{
		Out.bCastShadow = bFlag;
	}
	if (Root.GetBool("bReceiveShadow", bFlag))
	{
		Out.bReceiveShadow = bFlag;
	}
	if (Root.GetBool("bEnableRvtTerrainBlend", bFlag))
	{
		Out.bEnableRvtTerrainBlend = bFlag;
	}
	if (Root.GetNumber("UsageFlags", Integral))
	{
		Out.UsageFlags = static_cast<EMaterialUsageFlags>(static_cast<std::uint32_t>(Integral));
	}
	(void)Root.GetString("SurfaceCode", Out.SurfaceCode);
	(void)Root.GetString("VertexOffsetCode", Out.VertexOffsetCode);
	(void)Root.GetString("CustomLightingCode", Out.CustomLightingCode);

	if (const FJsonValue* Params = Root.Find("Params"); Params != nullptr && Params->IsArray())
	{
		Out.Params.reserve(Params->Items.size());
		for (const FJsonValue& Node : Params->Items)
		{
			FMaterialParamDesc Param;
			if (ReadParam(Node, Param))
			{
				Out.Params.push_back(std::move(Param));
			}
		}
	}
	// The LAYER STACK is deliberately NOT read: a `.mmatlayer` is a separate asset file resolved by guid
	// through the engine's own asset hub, and this importer never cooks one. An empty stack is a legal material
	// (the analyzer treats it as a single-surface material), so leaving it empty degrades honestly instead of
	// registering a half-resolved layer a consumer could never upload.
	return true;
}

/// @brief Parses one `.mmatinst.json` document into the fields `CreateInstance` consumes.
[[nodiscard]] inline bool ReadInstanceAsset(const FJsonValue& Root, FMaterialInstanceAsset& Out)
{
	if (!Root.IsObject())
	{
		return false;
	}
	Out = FMaterialInstanceAsset{};
	if (!Root.GetString("Name", Out.Name))
	{
		return false;
	}
	(void)ReadGuid(Root, "Guid", Out.Guid);
	(void)ReadGuid(Root, "ParentGuid", Out.ParentGuid);

	if (const FJsonValue* Items = Root.Find("ScalarOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialScalarOverride Override;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty())
			{
				(void)Node.GetFloat("Value", Override.Value);
				Out.ScalarOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("VectorOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialVectorOverride Override;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty())
			{
				(void)ReadVec4(Node.Find("Value"), Override.Value);
				Out.VectorOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("IntOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialIntOverride Override;
			double Integral = 0.0;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty()
				&& Node.GetNumber("Value", Integral))
			{
				Override.Value = static_cast<std::int32_t>(Integral);
				Out.IntOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("BoolOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialBoolOverride Override;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty()
				&& Node.GetBool("Value", Override.Value))
			{
				Out.BoolOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("TextureOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialTextureOverride Override;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty())
			{
				(void)ReadGuid(Node, "TextureGuid", Override.TextureGuid);
				// The packed reference is a RUNTIME slot the asset layer resolves; the instance's own value is
				// the guid, which is what this reader carries. `MakeDefault()` is the documented "not resolved
				// yet" value, so the service keeps the parent's default until a texture really is bound.
				Override.Reference = FMaterialTextureRef::MakeDefault();
				Out.TextureOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("StaticSwitchOverrides"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FMaterialStaticSwitchOverride Override;
			if (Node.GetString("Name", Override.Name) && !Override.Name.empty()
				&& Node.GetBool("Value", Override.Value))
			{
				Out.StaticSwitchOverrides.push_back(std::move(Override));
			}
		}
	}
	if (const FJsonValue* Items = Root.Find("CustomData"); Items != nullptr && Items->IsArray())
	{
		for (const FJsonValue& Node : Items->Items)
		{
			FVec4 Row{};
			if (ReadVec4(&Node, Row))
			{
				Out.CustomData.push_back(Row);
			}
		}
	}
	return true;
}

/// @brief The `mp.<Member>` surface the engine's GLSL emitter actually declares (`FMaterialPixelParams`).
///
/// WHY THE IMPORTER CHECKS THIS AT ALL: a `.mmat` reaches `RegisterMaterial` with author code the CONVERTER
/// wrote, and the engine's sandbox (`MaterialStaticAnalyzer.cpp`) validates forbidden constructs -- not the
/// member surface of `mp`. A `SurfaceCode` that calls a member the emitter does not declare is therefore
/// accepted at registration and then fails at SPIR-V time, once per permutation, as a `shaderc` error that the
/// frame cannot act on. Validating the ABI HERE turns that into ONE import-time line that names the offending
/// member and the author line, and keeps the surface on the GPUDriven path that already shades it.
///
/// The list is the emitter's own `struct FMaterialPixelParams` (`MaterialGlslEmitter.cpp:447-465`). A member
/// added there must be added here too -- and vice versa -- which is exactly the kind of contract this header
/// exists to make visible in one place.
inline constexpr std::string_view KMaterialPixelParamsMembers[] = {
	"WorldPos", "WorldNormal", "TangentToWorld", "UV0", "UV0_ddx", "UV0_ddy", "UV1", "UV1_ddx", "UV1_ddy",
	"VertexColor", "CameraVector", "SvPosition", "TwoSidedSign", "InstanceId", "MaterialInstanceId",
	"CustomData",
};

/// @brief `true` when `Member` is one of the documented `FMaterialPixelParams` members.
[[nodiscard]] inline bool IsKnownPixelParamsMember(std::string_view Member) noexcept
{
	for (const std::string_view Known : KMaterialPixelParamsMembers)
	{
		if (Member == Known)
		{
			return true;
		}
	}
	return false;
}

/// @brief Strips `//` line comments so a comment may legitimately mention a member name.
[[nodiscard]] inline std::string StripLineComments(std::string_view Code)
{
	std::string Out;
	Out.reserve(Code.size());
	bool bInLineComment = false;
	for (std::size_t Index = 0; Index < Code.size(); ++Index)
	{
		const char Character = Code[Index];
		if (bInLineComment)
		{
			if (Character == '\n')
			{
				bInLineComment = false;
				Out.push_back(Character);
			}
			continue;
		}
		if (Character == '/' && Index + 1u < Code.size() && Code[Index + 1u] == '/')
		{
			bInLineComment = true;
			continue;
		}
		Out.push_back(Character);
	}
	return Out;
}

/// @brief 1-based line number of `Position` inside `Text` (`1` for the first line).
[[nodiscard]] inline std::uint32_t LineOf(std::string_view Text, std::size_t Position) noexcept
{
	std::uint32_t Line = 1;
	for (std::size_t Index = 0; Index < Position && Index < Text.size(); ++Index)
	{
		if (Text[Index] == '\n')
		{
			++Line;
		}
	}
	return Line;
}

/// @brief Validates that `Code` only reaches documented `mp.<Member>` fields.
///
/// @param Code         One author block (`SurfaceCode` / `VertexOffsetCode` / `CustomLightingCode`).
/// @param OutMember    Receives the FIRST unknown member name on failure.
/// @param OutLine      Receives its 1-based line inside the block.
/// @param OutMessage   Receives a ready-to-log explanation.
/// @return `true` when every `mp.` reference names a declared member (or there is none).
[[nodiscard]] inline bool ValidatePixelParamsAbi(std::string_view Code, std::string& OutMember,
	std::uint32_t& OutLine, std::string& OutMessage)
{
	OutMember.clear();
	OutLine = 0;
	OutMessage.clear();
	if (Code.empty())
	{
		return true;
	}
	const std::string Sanitized = StripLineComments(Code);
	for (std::size_t Search = Sanitized.find("mp."); Search != std::string::npos;
		Search = Sanitized.find("mp.", Search + 3u))
	{
		std::size_t Cursor = Search + 3u;
		// A member name is `[A-Za-z_][A-Za-z0-9_]*`; anything else (`mp.`, `mp .`) is not a reference.
		if (Cursor >= Sanitized.size())
		{
			continue;
		}
		const char First = Sanitized[Cursor];
		const bool bIdentifierStart = (First >= 'A' && First <= 'Z') || (First >= 'a' && First <= 'z')
			|| (First == '_');
		if (!bIdentifierStart)
		{
			continue;
		}
		const std::size_t Begin = Cursor;
		while (Cursor < Sanitized.size())
		{
			const char Character = Sanitized[Cursor];
			const bool bIdentifierPart = (Character >= 'A' && Character <= 'Z')
				|| (Character >= 'a' && Character <= 'z') || (Character >= '0' && Character <= '9')
				|| (Character == '_');
			if (!bIdentifierPart)
			{
				break;
			}
			++Cursor;
		}
		const std::string_view Member(Sanitized.data() + Begin, Cursor - Begin);
		if (IsKnownPixelParamsMember(Member))
		{
			continue;
		}
		OutMember = std::string(Member);
		OutLine   = LineOf(Sanitized, Begin);
		OutMessage = "the author code reads 'mp." + OutMember
			+ "', which is not a field of the engine's 'FMaterialPixelParams' (the emitter declares "
			  "WorldPos / WorldNormal / TangentToWorld / UV0 / UV1 / VertexColor / CameraVector / SvPosition / "
			  "TwoSidedSign / InstanceId / MaterialInstanceId / CustomData)";
		return false;
	}
	return true;
}

} // namespace Maho::ProjectImportDetail::MaterialAssetJson