/// @file
/// @brief Implementation of the reflection registration and the three asset round trips.
#include "MaterialCodec.h"

#include <Archive/IArchive.h>
#include <Reflect/IReflect.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace Maho::MaterialDetail
{

namespace
{

/// @brief The registered type ids, so `Shutdown` can withdraw exactly what `Startup` published.
std::vector<const void*>& RegisteredTypeIds()
{
	static std::vector<const void*> Ids;
	return Ids;
}

/// @brief Publishes one builder and records its type id for the reverse-order withdrawal.
template <typename T>
void RegisterBuilder(IReflectRegistry& Registry, const TReflectTypeBuilder<T>& Builder)
{
	if (Builder.Register(Registry))
	{
		RegisteredTypeIds().push_back(TypeToken<T>());
	}
}

/// @brief Enum value tables (a UI shows the name, a JSON document may store either form).
[[nodiscard]] std::vector<FReflectEnumEntry> MakeDomainEntries()
{
	return { { "Surface", 0 }, { "PostProcess", 1 }, { "DeferredDecal", 2 }, { "UserInterface", 3 } };
}

[[nodiscard]] std::vector<FReflectEnumEntry> MakeBlendModeEntries()
{
	return { { "Opaque", 0 }, { "Masked", 1 }, { "Translucent", 2 }, { "Additive", 3 },
		{ "PremultipliedAlpha", 4 } };
}

[[nodiscard]] std::vector<FReflectEnumEntry> MakeShadingModelEntries()
{
	return { { "DefaultLit", 0 }, { "StylizedToon", 1 }, { "SubsurfaceFoliage", 2 },
		{ "WaterOptical", 3 }, { "TranslucentGlass", 4 }, { "Unlit", 5 }, { "CustomLighting", 6 } };
}

[[nodiscard]] std::vector<FReflectEnumEntry> MakeParamTypeEntries()
{
	return { { "Float", 0 }, { "Float2", 1 }, { "Float3", 2 }, { "Float4", 3 }, { "Int", 4 },
		{ "Bool", 5 }, { "Mat4", 6 }, { "Texture2D", 7 }, { "TextureCube", 8 }, { "Texture2DArray", 9 },
		{ "VirtualTexture", 10 } };
}

[[nodiscard]] std::vector<FReflectEnumEntry> MakeParamSpaceEntries()
{
	return { { "Uniform", 0 }, { "StaticSwitch", 1 }, { "CustomData", 2 } };
}

[[nodiscard]] std::vector<FReflectEnumEntry> MakeLayerBlendEntries()
{
	return { { "HeightLerp", 0 }, { "WorldAlignedUp", 1 }, { "VertexColor", 2 }, { "CurvatureAO", 3 },
		{ "VerticalCoat", 4 } };
}

/// @brief Maps the material format onto the archive hub's own enum.
[[nodiscard]] EArchiveFormatType ToArchiveFormat(EMaterialCodecFormat Format) noexcept
{
	return (Format == EMaterialCodecFormat::Json) ? EArchiveFormatType::Json : EArchiveFormatType::Binary;
}

/// @brief Shared body of the six round-trip helpers.
template <typename T>
[[nodiscard]] bool SerializeTyped(const IArchiveService* Archive, const T& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes)
{
	OutBytes.clear();
	if (Archive == nullptr)
	{
		return false;
	}
	const FArchiveResult Result = Archive->SerializeRaw(std::addressof(Asset), TypeToken<T>(),
		ToArchiveFormat(Format), OutBytes);
	return Result.bSucceeded && !OutBytes.empty();
}

/// @brief Shared body of the six round-trip helpers.
template <typename T>
[[nodiscard]] bool DeserializeTyped(const IArchiveService* Archive, T& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes)
{
	if (Archive == nullptr || Bytes.empty())
	{
		return false;
	}
	const FArchiveResult Result = Archive->DeserializeRaw(std::addressof(OutAsset), TypeToken<T>(),
		ToArchiveFormat(Format), Bytes);
	return Result.bSucceeded;
}

} // namespace

std::size_t RegisterMaterialReflection(IReflectRegistry* Registry)
{
	if (Registry == nullptr)
	{
		return 0u;
	}
	IReflectRegistry& Reflect = *Registry;
	RegisteredTypeIds().clear();

	// ── Leaf value types ──────────────────────────────────────────────────────────────────────────
	// `FVec4` is registered because an `Array` of them (the L3 `CustomData` block) needs an element type
	// descriptor; the flat `FieldVec4` path never looks it up.
	RegisterBuilder(Reflect, TReflectTypeBuilder<FVec4>("FVec4", 1)
		.Field("X", &FVec4::X)
		.Field("Y", &FVec4::Y)
		.Field("Z", &FVec4::Z)
		.Field("W", &FVec4::W));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialTextureRef>("FMaterialTextureRef", 1)
		.Field("Packed", &FMaterialTextureRef::Packed));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialOutlineDesc>("FMaterialOutlineDesc", 1)
		.Field("bEnabled", &FMaterialOutlineDesc::bEnabled)
		.Field("WidthMeters", &FMaterialOutlineDesc::WidthMeters)
		.FieldVec4("ColorLinear", &FMaterialOutlineDesc::ColorLinear)
		.Field("NearDistanceScale", &FMaterialOutlineDesc::NearDistanceScale)
		.Field("FarDistanceScale", &FMaterialOutlineDesc::FarDistanceScale)
		.Field("FarDistanceMeters", &FMaterialOutlineDesc::FarDistanceMeters)
		.Field("bUseSmoothedNormal", &FMaterialOutlineDesc::bUseSmoothedNormal)
		.Field("ScreenOutlineMaskId", &FMaterialOutlineDesc::ScreenOutlineMaskId));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialParamDesc>("FMaterialParamDesc", 1)
		.Field("Name", &FMaterialParamDesc::Name)
		.FieldEnum("Type", &FMaterialParamDesc::Type, MakeParamTypeEntries())
		.FieldEnum("SpaceType", &FMaterialParamDesc::SpaceType, MakeParamSpaceEntries())
		.FieldVec4("DefaultFloat4", &FMaterialParamDesc::DefaultFloat4)
		.Field("DefaultInt", &FMaterialParamDesc::DefaultInt)
		.Field("DefaultBool", &FMaterialParamDesc::DefaultBool)
		.FieldGuid("DefaultTextureGuid", &FMaterialParamDesc::DefaultTextureGuid)
		.Field("MinValue", &FMaterialParamDesc::MinValue)
		.Field("MaxValue", &FMaterialParamDesc::MaxValue)
		.Field("UiGroup", &FMaterialParamDesc::UiGroup)
		.Field("bDeprecated", &FMaterialParamDesc::bDeprecated));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialLayerSlot>("FMaterialLayerSlot", 1)
		.FieldGuid("LayerGuid", &FMaterialLayerSlot::LayerGuid)
		.Field("LayerName", &FMaterialLayerSlot::LayerName)
		.FieldEnum("BlendType", &FMaterialLayerSlot::BlendType, MakeLayerBlendEntries())
		.Field("Weight", &FMaterialLayerSlot::Weight)
		.Field("HeightBias", &FMaterialLayerSlot::HeightBias)
		.Field("HeightBlendWidth", &FMaterialLayerSlot::HeightBlendWidth)
		.Field("Contrast", &FMaterialLayerSlot::Contrast));

	// ── Override value types ─────────────────────────────────────────────────────────────────────
	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialScalarOverride>("FMaterialScalarOverride", 1)
		.Field("Name", &FMaterialScalarOverride::Name)
		.Field("Value", &FMaterialScalarOverride::Value));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialVectorOverride>("FMaterialVectorOverride", 1)
		.Field("Name", &FMaterialVectorOverride::Name)
		.FieldVec4("Value", &FMaterialVectorOverride::Value));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialIntOverride>("FMaterialIntOverride", 1)
		.Field("Name", &FMaterialIntOverride::Name)
		.Field("Value", &FMaterialIntOverride::Value));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialBoolOverride>("FMaterialBoolOverride", 1)
		.Field("Name", &FMaterialBoolOverride::Name)
		.Field("Value", &FMaterialBoolOverride::Value));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialTextureOverride>("FMaterialTextureOverride", 1)
		.Field("Name", &FMaterialTextureOverride::Name)
		.FieldGuid("TextureGuid", &FMaterialTextureOverride::TextureGuid)
		.FieldStruct("Reference", &FMaterialTextureOverride::Reference));

	RegisterBuilder(Reflect,
		TReflectTypeBuilder<FMaterialStaticSwitchOverride>("FMaterialStaticSwitchOverride", 1)
			.Field("Name", &FMaterialStaticSwitchOverride::Name)
			.Field("Value", &FMaterialStaticSwitchOverride::Value));

	// ── The three asset types ────────────────────────────────────────────────────────────────────
	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialLayerAsset>("FMaterialLayerAsset", 1)
		.Field("Name", &FMaterialLayerAsset::Name)
		.FieldGuid("Guid", &FMaterialLayerAsset::Guid)
		.Field("Version", &FMaterialLayerAsset::Version)
		.FieldArray("Params", &FMaterialLayerAsset::Params)
		.Field("bEnableHexTiling", &FMaterialLayerAsset::bEnableHexTiling)
		.Field("SurfaceCode", &FMaterialLayerAsset::SurfaceCode));

	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialAsset>("FMaterialAsset", 1)
		.Field("Name", &FMaterialAsset::Name)
		.FieldGuid("Guid", &FMaterialAsset::Guid)
		.Field("Version", &FMaterialAsset::Version)
		.FieldEnum("Domain", &FMaterialAsset::Domain, MakeDomainEntries())
		.FieldEnum("BlendMode", &FMaterialAsset::BlendMode, MakeBlendModeEntries())
		.FieldEnum("ShadingModel", &FMaterialAsset::ShadingModel, MakeShadingModelEntries())
		.Field("CullMode", &FMaterialAsset::CullMode)
		.Field("bTwoSided", &FMaterialAsset::bTwoSided)
		.Field("bDepthTest", &FMaterialAsset::bDepthTest)
		.Field("bDepthWrite", &FMaterialAsset::bDepthWrite)
		.Field("AlphaClipValue", &FMaterialAsset::AlphaClipValue)
		.Field("bCastShadow", &FMaterialAsset::bCastShadow)
		.Field("bReceiveShadow", &FMaterialAsset::bReceiveShadow)
		.Field("bEnableRvtTerrainBlend", &FMaterialAsset::bEnableRvtTerrainBlend)
		.FieldEnum("UsageFlags", &FMaterialAsset::UsageFlags,
			{ { "None", 0 }, { "LocalMesh", 1 }, { "GpuDrivenCluster", 2 }, { "Terrain", 4 },
				{ "Foliage", 8 }, { "Water", 16 }, { "SurfaceCache", 32 }, { "RvtBake", 64 },
				{ "SkinnedMesh", 128 }, { "DefaultAllStatic", 35 } })
		.FieldStruct("Outline", &FMaterialAsset::Outline)
		.FieldArray("Params", &FMaterialAsset::Params)
		.FieldArray("Layers", &FMaterialAsset::Layers)
		.Field("SurfaceCode", &FMaterialAsset::SurfaceCode)
		.Field("VertexOffsetCode", &FMaterialAsset::VertexOffsetCode)
		.Field("CustomLightingCode", &FMaterialAsset::CustomLightingCode));

	// `ParentMaterialHandle` is intentionally NOT reflected: a live handle must never be persisted.
	RegisterBuilder(Reflect, TReflectTypeBuilder<FMaterialInstanceAsset>("FMaterialInstanceAsset", 1)
		.Field("Name", &FMaterialInstanceAsset::Name)
		.FieldGuid("Guid", &FMaterialInstanceAsset::Guid)
		.FieldGuid("ParentGuid", &FMaterialInstanceAsset::ParentGuid)
		.FieldArray("ScalarOverrides", &FMaterialInstanceAsset::ScalarOverrides)
		.FieldArray("VectorOverrides", &FMaterialInstanceAsset::VectorOverrides)
		.FieldArray("IntOverrides", &FMaterialInstanceAsset::IntOverrides)
		.FieldArray("BoolOverrides", &FMaterialInstanceAsset::BoolOverrides)
		.FieldArray("TextureOverrides", &FMaterialInstanceAsset::TextureOverrides)
		.FieldArray("StaticSwitchOverrides", &FMaterialInstanceAsset::StaticSwitchOverrides)
		.FieldArray("CustomData", &FMaterialInstanceAsset::CustomData));

	return RegisteredTypeIds().size();
}

void UnregisterMaterialReflection(IReflectRegistry* Registry)
{
	if (Registry == nullptr)
	{
		RegisteredTypeIds().clear();
		return;
	}
	// Reverse order: a `Struct` / `Array` field references its element type's id, so children go LAST.
	for (auto It = RegisteredTypeIds().rbegin(); It != RegisteredTypeIds().rend(); ++It)
	{
		(void)Registry->UnregisterType(*It);
	}
	RegisteredTypeIds().clear();
}

bool IsArchiveUsable(const IArchiveService* Archive)
{
	if (Archive == nullptr)
	{
		return false;
	}
	const IReflectRegistry* Reflect = GetReflectRegistry();
	if (Reflect == nullptr)
	{
		return false;
	}
	FReflectTypeDesc Desc;
	return Reflect->GetTypeDescByName("FMaterialAsset", Desc);
}

bool SerializeMaterial(const IArchiveService* Archive, const FMaterialAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes)
{
	return SerializeTyped(Archive, Asset, Format, OutBytes);
}

bool DeserializeMaterial(const IArchiveService* Archive, FMaterialAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes)
{
	return DeserializeTyped(Archive, OutAsset, Format, Bytes);
}

bool SerializeLayer(const IArchiveService* Archive, const FMaterialLayerAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes)
{
	return SerializeTyped(Archive, Asset, Format, OutBytes);
}

bool DeserializeLayer(const IArchiveService* Archive, FMaterialLayerAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes)
{
	return DeserializeTyped(Archive, OutAsset, Format, Bytes);
}

bool SerializeInstance(const IArchiveService* Archive, const FMaterialInstanceAsset& Asset,
	EMaterialCodecFormat Format, std::vector<std::byte>& OutBytes)
{
	return SerializeTyped(Archive, Asset, Format, OutBytes);
}

bool DeserializeInstance(const IArchiveService* Archive, FMaterialInstanceAsset& OutAsset,
	EMaterialCodecFormat Format, std::span<const std::byte> Bytes)
{
	return DeserializeTyped(Archive, OutAsset, Format, Bytes);
}

const char* GetMaterialExtension(std::uint32_t TypeSelector) noexcept
{
	switch (TypeSelector)
	{
	case 1u: return ".mmatlayer";
	case 2u: return ".mmatinst";
	default: return ".mmat";
	}
}

} // namespace Maho::MaterialDetail
