/// @file
/// @brief A zero-dependency Binary glTF 2.0 (`.glb`) reader that produces an engine `FStaticMeshAsset`.
///
/// Why read the `.glb` directly instead of going through the engine importer: the converter has already
/// normalised coordinate system, metres and CCW winding, so the file IS the mesh. A direct read costs
/// no COOK, no packed-asset round trip and no second on-disk representation, and -- the reason this
/// module exists -- it keeps the CPU vertex / index arrays in hand, which are exactly what the physics
/// bake needs (`IPhysicsService::AddStaticTriangleMesh`) right after the same streams went to
/// `IRenderKitService::UploadStaticMesh`. One parse, two consumers, zero Assimp runtime latency.
///
/// What it supports (matching what an offline UE bridge actually emits, with strict bounds checking):
///   - the 12-byte GLB header + the JSON chunk (`0x4E4F534A`) + the BIN chunk (`0x004E4942`);
///   - `componentType` 5126 (FLOAT), 5125 (UINT32), 5123 (UINT16), 5121 (UINT8) and their signed
///     variants for normalised attribute streams;
///   - `bufferView.byteStride` (tightly packed OR interleaved vertex layouts), `accessor.byteOffset`
///     and `bufferView.byteOffset`;
///   - several nodes / meshes / primitives, each node carrying a `matrix` OR
///     `translation`/`rotation`/`scale`, composed down the parent chain and merged into ONE asset
///     (`LoadGlbFile`, what the physics bake and every legacy caller wants), OR split into ONE
///     `FGlbSubMesh` per glTF `material` slot (`LoadGlbFileSubMeshes`, what the renderer wants: a
///     converted machine is routinely "slot 0 painted shell + slot 1 chrome + slot 2 emissive lamp +
///     slot 3 glass", and a single merged asset can only ever bind ONE of those surfaces);
///   - the fallbacks the four-stream contract needs: smooth area-weighted normals when `NORMAL` is
///     missing, a UV-gradient (or orthogonal-default) tangent when `TANGENT` is missing, `{0,0}` UVs;
///   - the GENERIC auxiliary vertex slots (`AuxSlot0..3`, `<StandardAssets/StandardAssets.h>`): every
///     `TEXCOORD_n` / `COLOR_0` / `TANGENT` stream the file carries is decoded into a `FVec4` SoA channel
///     on the slot the mesh's `vertexSlotBindings[]` names, or -- when the mesh declares none -- on the
///     DEFAULT mapping (`Slot0 = TANGENT`, `Slot1 = COLOR_0`, `Slot2 = TEXCOORD_1`). Each slot carries
///     its physical metadata (interpolation + object-transform rule), never a business name;
///   - a corrupt / truncated / hostile file returns `false` and never reads out of bounds.
///
/// Naming: every classification field is spelled `Type`, per the engine-wide rule.
#pragma once

#include "MiniJson.h"

#include <StandardAssets/StandardAssets.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace MahoProjectImportGlb
{

/// @brief What one `.glb` contributed, for the host's load diagnostics.
struct FGlbLoadStats
{
	std::uint32_t NodeCount       = 0;
	std::uint32_t MeshCount       = 0;
	std::uint32_t PrimitiveCount  = 0;
	std::uint32_t VertexCount     = 0;
	std::uint32_t TriangleCount   = 0;
	bool          bGeneratedNormals  = false;
	bool          bGeneratedTangents = false;
	bool          bGeneratedUvs      = false;

	/// @brief How many distinct `material` slots the document split into (`LoadGlbFileSubMeshes` only).
	std::uint32_t SubMeshCount    = 0;

	/// @brief How many primitives carried NO explicit `material` index (resolved by ordinal, see below).
	std::uint32_t ImplicitSlotCount = 0;

	/// @brief How many (primitive, generic slot) attribute streams the document really carried.
	///
	/// The observable that answers "did the generic vertex layer read anything at all": a bundle whose
	/// `.glb` files carry `COLOR_0` / `TEXCOORD_1` while this reads `0` means the attribute never reached
	/// the asset, which is exactly the kind of defect a picture can only hint at.
	std::uint32_t AuxSlotStreamCount = 0;

	/// @brief How many populated slots were DROPPED because their stream was not parallel to `POSITION`.
	///
	/// A generic slot's contract is "empty, or exactly one `FVec4` per vertex" (the asset's `IsValid()`
	/// enforces it). A `.glb` whose primitives disagree about which attributes they carry can produce a
	/// slot that covers only part of a slice; that slot is dropped and COUNTED here rather than padded
	/// with invented values, because a fabricated colour / UV is worse than an absent one.
	std::uint32_t DroppedAuxSlotCount = 0;
};

/// @brief ONE declared attribute -> generic `AuxSlot` binding (see `FProjectVertexSlotBinding`).
///
/// The byte reader must not depend on the manifest's PODs, so the importer hands it this reduction: the
/// slot, the glTF attribute that feeds it, and the DCC's optional physical metadata. Everything here is
/// PHYSICAL (`Linear` / `Tangent4` / `None`); no business name (`Color0SemanticMasks`, ...) crosses this
/// boundary, because a name must never decide how a value is transformed or interpolated.
struct FGlbAuxSlotBinding
{
	/// @brief The generic slot this binding feeds (`0 .. KStaticMeshMaxAuxSlots - 1`).
	std::uint8_t SlotIndex = 0;

	/// @brief The glTF `attributes` key that carries the stream (`"TANGENT"`, `"COLOR_0"`, ...).
	std::string GltfAttribute;

	/// @brief The declared QEM interpolation (`""` == derive it from `GltfAttribute`).
	std::string InterpolationType;

	/// @brief The declared object-transform rule (`""` == derive it from `GltfAttribute`).
	std::string TransformType;
};

/// @brief The most distinct material slots ONE `.glb` may split into.
///
/// A DCC export carries a handful of slots (the widest mesh in a converted level is 6); the cap exists
/// so a hostile / broken file that gives every primitive its own `material` index cannot turn one load
/// into an unbounded number of GPU mesh uploads. A slot past the cap folds into slot `0`, which always
/// has the instance's primary material, so the geometry is still DRAWN correctly -- it just wears the
/// primary surface instead of its own.
inline constexpr std::uint32_t KMaxGlbSubMeshes = 32;

/// @brief One material slot's slice of a `.glb`: every primitive declaring that glTF `material`.
///
/// `Geometry` is a complete, self-contained `FStaticMeshAsset` (its own vertex streams and its own
/// 0-based index buffer) in the SAME node-transformed space the merged asset uses, so the host can
/// upload it as its own `MeshId` and drive it with its own `FMeshRenderComponent`.
struct FGlbSubMesh
{
	/// @brief The glTF `material` slot this slice belongs to (`0` when the file declares none).
	std::uint32_t MaterialSlotIndex = 0;

	/// @brief The slice's geometry (positions / normals / tangents / uv0 / indices + local bounds).
	Maho::FStaticMeshAsset Geometry;
};

namespace Detail
{

/// @brief glTF `componentType` values this reader understands.
enum class EComponentType : std::uint32_t
{
	Byte   = 5120,
	UByte  = 5121,
	Short  = 5122,
	UShort = 5123,
	UInt   = 5125,
	Float  = 5126,
};

/// @brief One `bufferViews[]` entry, already reduced to what a read needs.
struct FBufferView
{
	std::size_t ByteOffset = 0;
	std::size_t ByteLength = 0;
	std::size_t ByteStride = 0; ///< 0 == tightly packed
	std::size_t Buffer     = 0;
};

/// @brief One `accessors[]` entry, already reduced to what a read needs.
struct FAccessor
{
	std::size_t    BufferView    = 0;
	bool           bHasBufferView = false;
	std::size_t    ByteOffset    = 0;
	std::uint32_t  ComponentType = 0;
	std::size_t    Count         = 0;
	std::uint32_t  Components    = 0; ///< 1 = SCALAR, 2 = VEC2, 3 = VEC3, 4 = VEC4
	bool           bNormalized   = false;
};

/// @brief The pieces of one parsed document the mesh extraction reads.
struct FDocument
{
	std::vector<FAccessor>   Accessors;
	std::vector<FBufferView> BufferViews;
	const std::uint8_t*      Binary       = nullptr;
	std::size_t              BinarySize   = 0;
	const MahoProjectImportJson::FJsonValue* Meshes = nullptr;
	const MahoProjectImportJson::FJsonValue* Nodes  = nullptr;
	const MahoProjectImportJson::FJsonValue* Scenes = nullptr;

	/// @brief How many entries `materials[]` declares (`0` == the file names no material at all).
	std::size_t MaterialCount = 0;
};

/// @brief Bytes per component for a glTF `componentType` (`0` == unsupported).
[[nodiscard]] inline std::size_t ComponentSize(std::uint32_t ComponentType) noexcept
{
	switch (static_cast<EComponentType>(ComponentType))
	{
	case EComponentType::Byte:
	case EComponentType::UByte:
		return 1;
	case EComponentType::Short:
	case EComponentType::UShort:
		return 2;
	case EComponentType::UInt:
	case EComponentType::Float:
		return 4;
	default:
		return 0;
	}
}

/// @brief Components per glTF accessor `type`.
[[nodiscard]] inline std::uint32_t TypeComponents(std::string_view Type) noexcept
{
	if (Type == "SCALAR")
	{
		return 1;
	}
	if (Type == "VEC2")
	{
		return 2;
	}
	if (Type == "VEC3")
	{
		return 3;
	}
	if (Type == "VEC4")
	{
		return 4;
	}
	if (Type == "MAT4")
	{
		return 16;
	}
	return 0;
}

/// @brief Reads one component as a `float` (normalised integer streams map to `[-1,1]` / `[0,1]`).
[[nodiscard]] inline float ReadComponent(const std::uint8_t* Data, std::uint32_t ComponentType,
	bool bNormalized) noexcept
{
	switch (static_cast<EComponentType>(ComponentType))
	{
	case EComponentType::Float:
	{
		float Value = 0.0f;
		std::memcpy(&Value, Data, sizeof(Value));
		return Value;
	}
	case EComponentType::UByte:
	{
		const std::uint8_t Value = *Data;
		return bNormalized ? static_cast<float>(Value) / 255.0f : static_cast<float>(Value);
	}
	case EComponentType::Byte:
	{
		std::int8_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		const float Raw = static_cast<float>(Value);
		return bNormalized ? (std::max)(Raw / 127.0f, -1.0f) : Raw;
	}
	case EComponentType::UShort:
	{
		std::uint16_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		return bNormalized ? static_cast<float>(Value) / 65535.0f : static_cast<float>(Value);
	}
	case EComponentType::Short:
	{
		std::int16_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		const float Raw = static_cast<float>(Value);
		return bNormalized ? (std::max)(Raw / 32767.0f, -1.0f) : Raw;
	}
	case EComponentType::UInt:
	{
		std::uint32_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		return static_cast<float>(Value);
	}
	default:
		return 0.0f;
	}
}

/// @brief Reads one unsigned integer component (indices: 5121 / 5123 / 5125).
[[nodiscard]] inline bool ReadIndex(const std::uint8_t* Data, std::uint32_t ComponentType,
	std::uint32_t& Out) noexcept
{
	switch (static_cast<EComponentType>(ComponentType))
	{
	case EComponentType::UByte:
		Out = *Data;
		return true;
	case EComponentType::UShort:
	{
		std::uint16_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		Out = Value;
		return true;
	}
	case EComponentType::UInt:
	{
		std::uint32_t Value = 0;
		std::memcpy(&Value, Data, sizeof(Value));
		Out = Value;
		return true;
	}
	default:
		return false;
	}
}

/// @brief The byte address of element `Index` inside an accessor, or `nullptr` when out of bounds.
[[nodiscard]] inline const std::uint8_t* ElementAddress(const FDocument& Doc, const FAccessor& Acc,
	std::size_t Index, std::size_t& OutStride) noexcept
{
	if (!Acc.bHasBufferView || Acc.BufferView >= Doc.BufferViews.size())
	{
		return nullptr;
	}
	const FBufferView& View      = Doc.BufferViews[Acc.BufferView];
	const std::size_t  CompSize  = ComponentSize(Acc.ComponentType);
	if (CompSize == 0 || Acc.Components == 0)
	{
		return nullptr;
	}
	const std::size_t ElementSize = CompSize * Acc.Components;
	const std::size_t Stride      = (View.ByteStride != 0) ? View.ByteStride : ElementSize;
	if (Stride < ElementSize)
	{
		return nullptr;
	}
	const std::size_t Base = View.ByteOffset + Acc.ByteOffset + Stride * Index;
	if (Base > Doc.BinarySize || ElementSize > Doc.BinarySize - Base)
	{
		return nullptr;
	}
	OutStride = Stride;
	return Doc.Binary + Base;
}

/// @brief Reads the whole accessor as VEC3 floats (`Out` resized to `Acc.Count`).
[[nodiscard]] inline bool ReadVec3(const FDocument& Doc, const FAccessor& Acc,
	std::vector<Maho::FVec3>& Out)
{
	if (Acc.Components != 3 || Acc.Count == 0)
	{
		return false;
	}
	Out.assign(Acc.Count, Maho::FVec3{});
	for (std::size_t Index = 0; Index < Acc.Count; ++Index)
	{
		std::size_t        Stride = 0;
		const std::uint8_t* Data  = ElementAddress(Doc, Acc, Index, Stride);
		if (Data == nullptr)
		{
			return false;
		}
		const std::size_t CompSize = ComponentSize(Acc.ComponentType);
		Out[Index] = Maho::FVec3{
			ReadComponent(Data, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize * 2, Acc.ComponentType, Acc.bNormalized),
		};
	}
	return true;
}

/// @brief Reads the whole accessor as VEC4 floats (`Out` resized to `Acc.Count`).
[[nodiscard]] inline bool ReadVec4(const FDocument& Doc, const FAccessor& Acc,
	std::vector<Maho::FVec4>& Out)
{
	if (Acc.Components != 4 || Acc.Count == 0)
	{
		return false;
	}
	Out.assign(Acc.Count, Maho::FVec4{});
	for (std::size_t Index = 0; Index < Acc.Count; ++Index)
	{
		std::size_t        Stride = 0;
		const std::uint8_t* Data  = ElementAddress(Doc, Acc, Index, Stride);
		if (Data == nullptr)
		{
			return false;
		}
		const std::size_t CompSize = ComponentSize(Acc.ComponentType);
		Out[Index] = Maho::FVec4{
			ReadComponent(Data, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize * 2, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize * 3, Acc.ComponentType, Acc.bNormalized),
		};
	}
	return true;
}

/// @brief Reads the whole accessor as VEC2 floats.
[[nodiscard]] inline bool ReadVec2(const FDocument& Doc, const FAccessor& Acc,
	std::vector<Maho::FVec2>& Out)
{
	if (Acc.Components != 2 || Acc.Count == 0)
	{
		return false;
	}
	Out.assign(Acc.Count, Maho::FVec2{});
	for (std::size_t Index = 0; Index < Acc.Count; ++Index)
	{
		std::size_t        Stride = 0;
		const std::uint8_t* Data  = ElementAddress(Doc, Acc, Index, Stride);
		if (Data == nullptr)
		{
			return false;
		}
		const std::size_t CompSize = ComponentSize(Acc.ComponentType);
		Out[Index] = Maho::FVec2{
			ReadComponent(Data, Acc.ComponentType, Acc.bNormalized),
			ReadComponent(Data + CompSize, Acc.ComponentType, Acc.bNormalized),
		};
	}
	return true;
}

/// @brief Reads a SCALAR index accessor as 32-bit indices.
[[nodiscard]] inline bool ReadIndices(const FDocument& Doc, const FAccessor& Acc,
	std::vector<std::uint32_t>& Out)
{
	if (Acc.Components != 1 || Acc.Count == 0)
	{
		return false;
	}
	Out.assign(Acc.Count, 0u);
	for (std::size_t Index = 0; Index < Acc.Count; ++Index)
	{
		std::size_t        Stride = 0;
		const std::uint8_t* Data  = ElementAddress(Doc, Acc, Index, Stride);
		if (Data == nullptr)
		{
			return false;
		}
		std::uint32_t Value = 0;
		if (!ReadIndex(Data, Acc.ComponentType, Value))
		{
			return false;
		}
		Out[Index] = Value;
	}
	return true;
}

/// @brief Case-insensitive ASCII equality (the schema's enum names are a short, closed vocabulary).
[[nodiscard]] inline bool EqualsNoCase(std::string_view Left, std::string_view Right) noexcept
{
	if (Left.size() != Right.size())
	{
		return false;
	}
	const auto Lower = [](char Character) noexcept
	{
		if (Character >= 'A' && Character <= 'Z')
		{
			return static_cast<char>(Character - 'A' + 'a');
		}
		return Character;
	};
	for (std::size_t Index = 0; Index < Left.size(); ++Index)
	{
		if (Lower(Left[Index]) != Lower(Right[Index]))
		{
			return false;
		}
	}
	return true;
}

/// @brief The physical metadata one generic `AuxSlot` carries (mirrors `Maho::FStaticMeshAuxSlot`).
struct FGlbAuxSlotMetadata
{
	Maho::EStaticMeshAuxSlotInterpolationType InterpolationType =
		Maho::EStaticMeshAuxSlotInterpolationType::Linear;
	Maho::EStaticMeshAuxSlotTransformType TransformType = Maho::EStaticMeshAuxSlotTransformType::None;

	/// @brief How many of the four floats are meaningful (`1..4`).
	std::uint8_t ComponentCount = 4;
};

/// @brief The DEFAULT attribute -> slot mapping, used when a mesh declares no `vertexSlotBindings[]`.
///
/// `Slot0 = TANGENT` (the shading basis every material needs), `Slot1 = COLOR_0`, `Slot2 = TEXCOORD_1`
/// and `Slot3` unused. It is the plan's documented default and the reason an old bundle -- one that never
/// heard of a slot binding -- still gets its colour / second UV through the generic layer.
constexpr std::string_view KDefaultAuxSlotAttributes[Maho::KStaticMeshMaxAuxSlots] = {
	"TANGENT", "COLOR_0", "TEXCOORD_1", "" };

/// @brief Resolves which glTF attribute feeds each generic slot (declared bindings win over the default).
///
/// The rules, in order:
///   1. every slot starts on the DEFAULT mapping above;
///   2. a declaration REPLACES the default for its OWN slot only, so a DCC that binds `COLOR_0` to slot 3
///      keeps `Slot0 = TANGENT` -- the shading basis a material's default `TangentSlot = 0` expects;
///   3. a NON-declared slot drops its default when a declared slot already claims that same attribute,
///      because one stream must not be decoded twice into two slots (that would be 16 wasted bytes per
///      vertex and two slots whose meaning silently coincides).
///
/// A binding whose slot is outside the table is ignored (the manifest parser already refuses those; this is
/// the byte reader's own bound check).
///
/// @note The returned views point INTO `Bindings` (and into this header's own literals), so the caller
///       must keep the span alive for as long as the plan is in use -- which is exactly one load.
[[nodiscard]] inline std::array<std::string_view, Maho::KStaticMeshMaxAuxSlots> ResolveAuxSlotPlan(
	std::span<const FGlbAuxSlotBinding> Bindings) noexcept
{
	std::array<std::string_view, Maho::KStaticMeshMaxAuxSlots> Plan{};
	std::array<bool, Maho::KStaticMeshMaxAuxSlots>             bDeclared{};
	for (std::uint32_t Slot = 0; Slot < Maho::KStaticMeshMaxAuxSlots; ++Slot)
	{
		Plan[Slot] = KDefaultAuxSlotAttributes[Slot];
	}
	for (const FGlbAuxSlotBinding& Binding : Bindings)
	{
		if (static_cast<std::uint32_t>(Binding.SlotIndex) < Maho::KStaticMeshMaxAuxSlots
			&& !Binding.GltfAttribute.empty())
		{
			Plan[Binding.SlotIndex]       = Binding.GltfAttribute;
			bDeclared[Binding.SlotIndex]  = true;
		}
	}
	for (std::uint32_t Slot = 0; Slot < Maho::KStaticMeshMaxAuxSlots; ++Slot)
	{
		if (bDeclared[Slot] || Plan[Slot].empty())
		{
			continue;
		}
		for (std::uint32_t DeclaredSlot = 0; DeclaredSlot < Maho::KStaticMeshMaxAuxSlots; ++DeclaredSlot)
		{
			if (bDeclared[DeclaredSlot] && EqualsNoCase(Plan[DeclaredSlot], Plan[Slot]))
			{
				Plan[Slot] = std::string_view{};
				break;
			}
		}
	}
	return Plan;
}

/// @brief Reads one attribute accessor as `FVec4` values (`Out` resized to `Acc.Count`).
///
/// A channel the accessor does not have takes `PadW` for `w` and `0` for `xyz`, which is the documented
/// packing of the generic layer: a `COLOR_0` VEC3 becomes `(r, g, b, 1)` -- an opaque tint -- while a
/// `TEXCOORD_1` VEC2 becomes `(u, v, 0, 0)`, i.e. no third / fourth channel at all. Integer streams
/// (`5121` / `5123` with `normalized`) arrive through `ReadComponent`, which is the same decoder the
/// tangent / UV streams use, so a `COLOR_0` authored as normalized bytes and one authored as floats land
/// on the same values.
[[nodiscard]] inline bool ReadAttributeVec4(const FDocument& Doc, const FAccessor& Acc,
	std::vector<Maho::FVec4>& Out, float PadW)
{
	if (Acc.Count == 0 || Acc.Components < 1 || Acc.Components > 4)
	{
		return false;
	}
	Out.assign(Acc.Count, Maho::FVec4{ 0.0f, 0.0f, 0.0f, PadW });
	const std::size_t CompSize = ComponentSize(Acc.ComponentType);
	if (CompSize == 0)
	{
		return false;
	}
	for (std::size_t Index = 0; Index < Acc.Count; ++Index)
	{
		std::size_t        Stride = 0;
		const std::uint8_t* Data  = ElementAddress(Doc, Acc, Index, Stride);
		if (Data == nullptr)
		{
			return false;
		}
		const float Components[4] = {
			ReadComponent(Data, Acc.ComponentType, Acc.bNormalized),
			(Acc.Components > 1) ? ReadComponent(Data + CompSize, Acc.ComponentType, Acc.bNormalized) : 0.0f,
			(Acc.Components > 2)
				? ReadComponent(Data + CompSize * 2, Acc.ComponentType, Acc.bNormalized)
				: 0.0f,
			(Acc.Components > 3)
				? ReadComponent(Data + CompSize * 3, Acc.ComponentType, Acc.bNormalized)
				: PadW,
		};
		Out[Index] = Maho::FVec4{ Components[0], Components[1], Components[2], Components[3] };
	}
	return true;
}

/// @brief The intrinsic physical metadata of one glTF attribute (what the SPEC says the values ARE).
///
/// This is the fallback a declaration overrides, and it is derived from the attribute's own meaning
/// rather than from a project convention: `TANGENT` is a tangent frame (xyz + handedness), `NORMAL` is a
/// direction, a `TEXCOORD` is a linear pair, a `COLOR` is linear interpolation, and anything this reader
/// does not know is carried as opaque linear data.
[[nodiscard]] inline FGlbAuxSlotMetadata DefaultAuxSlotMetadata(std::string_view Attribute,
	std::uint32_t ComponentCount) noexcept
{
	FGlbAuxSlotMetadata Metadata;
	Metadata.ComponentCount = static_cast<std::uint8_t>(
		(ComponentCount < 1u) ? 1u : ((ComponentCount > 4u) ? 4u : ComponentCount));
	if (EqualsNoCase(Attribute, "TANGENT"))
	{
		Metadata.InterpolationType = Maho::EStaticMeshAuxSlotInterpolationType::TangentVec4;
		Metadata.TransformType     = Maho::EStaticMeshAuxSlotTransformType::Tangent4;
		Metadata.ComponentCount    = static_cast<std::uint8_t>(4u);
		return Metadata;
	}
	if (EqualsNoCase(Attribute, "NORMAL"))
	{
		Metadata.InterpolationType = Maho::EStaticMeshAuxSlotInterpolationType::NormalizedDirection;
		Metadata.TransformType     = Maho::EStaticMeshAuxSlotTransformType::Direction;
		Metadata.ComponentCount    = static_cast<std::uint8_t>(3u);
		return Metadata;
	}
	if (EqualsNoCase(Attribute, "TEXCOORD_0") || EqualsNoCase(Attribute, "TEXCOORD_1")
		|| EqualsNoCase(Attribute, "TEXCOORD_2") || EqualsNoCase(Attribute, "TEXCOORD_3"))
	{
		Metadata.ComponentCount = static_cast<std::uint8_t>(2u);
	}
	return Metadata;
}

/// @brief Applies a DECLARED interpolation name over the intrinsic one (`false` when unknown / unusable).
///
/// A declaration that the DATA cannot satisfy is refused rather than accepted: `TangentVec4` needs exactly
/// four components (there is no three-component tangent frame) and `NormalizedDirection` needs at least
/// three. Accepting them anyway would produce an asset whose metadata lies about its own stream, which the
/// asset layer's `IsValid()` refuses -- so the refusal happens HERE, where the reason is still known.
[[nodiscard]] inline bool TryApplyDeclaredInterpolation(std::string_view Name, std::uint8_t ComponentCount,
	Maho::EStaticMeshAuxSlotInterpolationType& Out) noexcept
{
	using EInterpolation = Maho::EStaticMeshAuxSlotInterpolationType;
	EInterpolation Candidate = Out;
	if (EqualsNoCase(Name, "Linear"))
	{
		Candidate = EInterpolation::Linear;
	}
	else if (EqualsNoCase(Name, "NormalizedDirection"))
	{
		if (ComponentCount < 3u)
		{
			return false;
		}
		Candidate = EInterpolation::NormalizedDirection;
	}
	else if (EqualsNoCase(Name, "TangentVec4"))
	{
		if (ComponentCount != 4u)
		{
			return false;
		}
		Candidate = EInterpolation::TangentVec4;
	}
	else if (EqualsNoCase(Name, "Discrete"))
	{
		Candidate = EInterpolation::Discrete;
	}
	else
	{
		return false;
	}
	Out = Candidate;
	return true;
}

/// @brief Applies a DECLARED object-transform rule over the intrinsic one (`false` when unknown).
[[nodiscard]] inline bool TryApplyDeclaredTransform(std::string_view Name,
	Maho::EStaticMeshAuxSlotTransformType& Out) noexcept
{
	using ETransform = Maho::EStaticMeshAuxSlotTransformType;
	if (EqualsNoCase(Name, "None"))
	{
		Out = ETransform::None;
		return true;
	}
	if (EqualsNoCase(Name, "Direction"))
	{
		Out = ETransform::Direction;
		return true;
	}
	if (EqualsNoCase(Name, "Tangent4"))
	{
		Out = ETransform::Tangent4;
		return true;
	}
	return false;
}

/// @brief The 3x3 inverse-transpose of a matrix's linear part (identity fallback when singular).
[[nodiscard]] inline void NormalMatrix(const Maho::FMat4& Model, float Out[9]) noexcept
{
	const float A = Model.At(0, 0);
	const float B = Model.At(1, 0);
	const float C = Model.At(2, 0);
	const float D = Model.At(0, 1);
	const float E = Model.At(1, 1);
	const float F = Model.At(2, 1);
	const float G = Model.At(0, 2);
	const float H = Model.At(1, 2);
	const float I = Model.At(2, 2);

	// cofactor matrix (== det * inverse-transpose without the determinant division)
	const float C00 = E * I - F * H;
	const float C01 = F * G - D * I;
	const float C02 = D * H - E * G;
	const float C10 = C * H - B * I;
	const float C11 = A * I - C * G;
	const float C12 = B * G - A * H;
	const float C20 = B * F - C * E;
	const float C21 = C * D - A * F;
	const float C22 = A * E - B * D;

	const float Determinant = A * C00 + B * C01 + C * C02;
	if (!(std::fabs(Determinant) > 1.0e-12f))
	{
		Out[0] = 1.0f; Out[1] = 0.0f; Out[2] = 0.0f;
		Out[3] = 0.0f; Out[4] = 1.0f; Out[5] = 0.0f;
		Out[6] = 0.0f; Out[7] = 0.0f; Out[8] = 1.0f;
		return;
	}
	// The row-major cofactor matrix IS the transposed adjugate; dividing by the determinant yields
	// inverse-transpose directly, which is the transform a normal needs under non-uniform scale.
	Out[0] = C00 / Determinant;
	Out[1] = C01 / Determinant;
	Out[2] = C02 / Determinant;
	Out[3] = C10 / Determinant;
	Out[4] = C11 / Determinant;
	Out[5] = C12 / Determinant;
	Out[6] = C20 / Determinant;
	Out[7] = C21 / Determinant;
	Out[8] = C22 / Determinant;
}

/// @brief Transforms a point by an affine matrix (column-major, `At(col, row)`).
[[nodiscard]] inline Maho::FVec3 TransformPoint(const Maho::FMat4& Model, const Maho::FVec3& Point) noexcept
{
	return Maho::FVec3{
		Model.At(0, 0) * Point.X + Model.At(1, 0) * Point.Y + Model.At(2, 0) * Point.Z + Model.At(3, 0),
		Model.At(0, 1) * Point.X + Model.At(1, 1) * Point.Y + Model.At(2, 1) * Point.Z + Model.At(3, 1),
		Model.At(0, 2) * Point.X + Model.At(1, 2) * Point.Y + Model.At(2, 2) * Point.Z + Model.At(3, 2),
	};
}

/// @brief Transforms a direction (a linear-only transform, no translation).
[[nodiscard]] inline Maho::FVec3 TransformDirection(const Maho::FMat4& Model,
	const Maho::FVec3& Direction) noexcept
{
	return Maho::FVec3{
		Model.At(0, 0) * Direction.X + Model.At(1, 0) * Direction.Y + Model.At(2, 0) * Direction.Z,
		Model.At(0, 1) * Direction.X + Model.At(1, 1) * Direction.Y + Model.At(2, 1) * Direction.Z,
		Model.At(0, 2) * Direction.X + Model.At(1, 2) * Direction.Y + Model.At(2, 2) * Direction.Z,
	};
}

/// @brief Builds the local matrix of a node (`matrix`, or `T * R * S` from the TRS trio).
[[nodiscard]] inline Maho::FMat4 NodeLocalMatrix(const MahoProjectImportJson::FJsonValue& Node)
{
	if (const MahoProjectImportJson::FJsonValue* Matrix = Node.Find("matrix");
		Matrix != nullptr && Matrix->IsArray() && Matrix->Items.size() == 16)
	{
		Maho::FMat4 Result{};
		for (std::size_t Index = 0; Index < 16; ++Index)
		{
			if (Matrix->Items[Index].IsNumber())
			{
				Result.At(static_cast<int>(Index % 4), static_cast<int>(Index / 4)) =
					static_cast<float>(Matrix->Items[Index].Number);
			}
		}
		return Result;
	}

	Maho::FVec3 Translation{ 0.0f, 0.0f, 0.0f };
	Maho::FVec3 Scale{ 1.0f, 1.0f, 1.0f };
	(void)Node.GetVector3("translation", Translation.X, Translation.Y, Translation.Z);
	if (!Node.GetVector3("scale", Scale.X, Scale.Y, Scale.Z)
		|| (Scale.X == 0.0f && Scale.Y == 0.0f && Scale.Z == 0.0f))
	{
		Scale = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
	}
	if (const MahoProjectImportJson::FJsonValue* RotationNode = Node.Find("rotation");
		RotationNode != nullptr && RotationNode->IsArray() && RotationNode->Items.size() == 4)
	{
		const auto Component = [RotationNode](std::size_t Index) -> float
		{
			return RotationNode->Items[Index].IsNumber()
				? static_cast<float>(RotationNode->Items[Index].Number)
				: 0.0f;
		};
		// glTF stores the quaternion as (x, y, z, w), the same order `Maho::FQuat` uses.
		const Maho::FQuat Quat{ Component(0), Component(1), Component(2), Component(3) };
		return Maho::FMat4::MakeTRS(Translation, Quat.Normalized(), Scale);
	}
	// No rotation member at all: the node is axis-aligned (the common case for a single-node export).
	return Maho::FMat4::MakeTRS(Translation, Maho::FVec3{ 0.0f, 0.0f, 0.0f }, Scale);
}

/// @brief The smooth (area-weighted) normals the four-stream contract needs when `NORMAL` is absent.
inline void GenerateNormals(const std::vector<Maho::FVec3>& Positions,
	const std::vector<std::uint32_t>& Indices, std::vector<Maho::FVec3>& Out)
{
	Out.assign(Positions.size(), Maho::FVec3{ 0.0f, 0.0f, 0.0f });
	for (std::size_t Index = 0; Index + 2 < Indices.size(); Index += 3)
	{
		const std::uint32_t I0 = Indices[Index];
		const std::uint32_t I1 = Indices[Index + 1];
		const std::uint32_t I2 = Indices[Index + 2];
		if (I0 >= Positions.size() || I1 >= Positions.size() || I2 >= Positions.size())
		{
			continue;
		}
		// The un-normalised cross product IS twice the triangle area, so accumulating it weights
		// big triangles more than slivers -- exactly the "area-weighted smooth normal" rule.
		const Maho::FVec3 Edge1 = Positions[I1] - Positions[I0];
		const Maho::FVec3 Edge2 = Positions[I2] - Positions[I0];
		const Maho::FVec3 Face  = Edge1.Cross(Edge2);
		Out[I0] = Out[I0] + Face;
		Out[I1] = Out[I1] + Face;
		Out[I2] = Out[I2] + Face;
	}
	for (Maho::FVec3& Normal : Out)
	{
		Normal = Normal.Normalized();
		if (!(Normal.LengthSq() > 0.0f))
		{
			Normal = Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		}
	}
}

/// @brief The tangents: the UV-gradient TBN when UVs exist, otherwise an orthogonal default.
inline void GenerateTangents(const std::vector<Maho::FVec3>& Positions,
	const std::vector<Maho::FVec3>& Normals, const std::vector<Maho::FVec2>& Uvs,
	const std::vector<std::uint32_t>& Indices, std::vector<Maho::FVec4>& Out)
{
	Out.assign(Positions.size(), Maho::FVec4{ 1.0f, 0.0f, 0.0f, 1.0f });

	std::vector<Maho::FVec3> Accumulated(Positions.size(), Maho::FVec3{ 0.0f, 0.0f, 0.0f });
	const bool bHasUvs = Uvs.size() == Positions.size();
	if (bHasUvs)
	{
		for (std::size_t Index = 0; Index + 2 < Indices.size(); Index += 3)
		{
			const std::uint32_t I0 = Indices[Index];
			const std::uint32_t I1 = Indices[Index + 1];
			const std::uint32_t I2 = Indices[Index + 2];
			if (I0 >= Positions.size() || I1 >= Positions.size() || I2 >= Positions.size())
			{
				continue;
			}
			const Maho::FVec3 Edge1 = Positions[I1] - Positions[I0];
			const Maho::FVec3 Edge2 = Positions[I2] - Positions[I0];
			const float DeltaU1 = Uvs[I1].X - Uvs[I0].X;
			const float DeltaV1 = Uvs[I1].Y - Uvs[I0].Y;
			const float DeltaU2 = Uvs[I2].X - Uvs[I0].X;
			const float DeltaV2 = Uvs[I2].Y - Uvs[I0].Y;
			const float Determinant = DeltaU1 * DeltaV2 - DeltaU2 * DeltaV1;
			if (std::fabs(Determinant) < 1.0e-12f)
			{
				continue;
			}
			const float        Inverse = 1.0f / Determinant;
			const Maho::FVec3  Tangent = (Edge1 * DeltaV2 - Edge2 * DeltaV1) * Inverse;
			Accumulated[I0] = Accumulated[I0] + Tangent;
			Accumulated[I1] = Accumulated[I1] + Tangent;
			Accumulated[I2] = Accumulated[I2] + Tangent;
		}
	}

	for (std::size_t Index = 0; Index < Positions.size(); ++Index)
	{
		const Maho::FVec3 Normal = (Index < Normals.size()) ? Normals[Index]
														   : Maho::FVec3{ 0.0f, 1.0f, 0.0f };
		Maho::FVec3 Tangent = Accumulated[Index];
		// Gram-Schmidt against the normal, so the TBN basis stays orthonormal even on a coarse mesh.
		Tangent = Tangent - Normal * Tangent.Dot(Normal);
		if (!(Tangent.LengthSq() > 1.0e-12f))
		{
			const Maho::FVec3 Reference = (std::fabs(Normal.Y) < 0.9f)
				? Maho::FVec3{ 0.0f, 1.0f, 0.0f }
				: Maho::FVec3{ 1.0f, 0.0f, 0.0f };
			Tangent = Normal.Cross(Reference);
			if (!(Tangent.LengthSq() > 1.0e-12f))
			{
				Tangent = Maho::FVec3{ 1.0f, 0.0f, 0.0f };
			}
		}
		Out[Index] = Maho::FVec4{ Tangent.Normalized(), 1.0f };
	}
}

/// @brief Reads the `accessors` / `bufferViews` tables into the flat form the extraction uses.
[[nodiscard]] inline bool BuildDocument(const MahoProjectImportJson::FJsonValue& Root, const std::uint8_t* Binary,
	std::size_t BinarySize, FDocument& Out, std::string* OutError)
{
	Out = FDocument{};
	Out.Binary     = Binary;
	Out.BinarySize = BinarySize;

	const MahoProjectImportJson::FJsonValue* Accessors = Root.Find("accessors");
	if (Accessors == nullptr || !Accessors->IsArray())
	{
		if (OutError != nullptr)
		{
			*OutError = "glTF: no 'accessors' array";
		}
		return false;
	}
	Out.Accessors.reserve(Accessors->Items.size());
	for (const MahoProjectImportJson::FJsonValue& Node : Accessors->Items)
	{
		FAccessor Accessor;
		if (!Node.IsObject())
		{
			return false;
		}
		double Number = 0.0;
		if (Node.GetNumber("componentType", Number))
		{
			Accessor.ComponentType = static_cast<std::uint32_t>(Number);
		}
		if (Node.GetNumber("count", Number) && Number >= 0.0)
		{
			Accessor.Count = static_cast<std::size_t>(Number);
		}
		if (Node.GetNumber("byteOffset", Number) && Number >= 0.0)
		{
			Accessor.ByteOffset = static_cast<std::size_t>(Number);
		}
		if (const MahoProjectImportJson::FJsonValue* ViewNode = Node.Find("bufferView");
			ViewNode != nullptr && ViewNode->IsNumber())
		{
			const double ViewIndex = ViewNode->Number;
			if (ViewIndex >= 0.0)
			{
				Accessor.BufferView     = static_cast<std::size_t>(ViewIndex);
				Accessor.bHasBufferView = true;
			}
		}
		bool bNormalized = false;
		(void)Node.GetBool("normalized", bNormalized);
		Accessor.bNormalized = bNormalized;
		std::string TypeName;
		if (Node.GetString("type", TypeName))
		{
			Accessor.Components = TypeComponents(TypeName);
		}
		if (ComponentSize(Accessor.ComponentType) == 0 || Accessor.Components == 0)
		{
			// An accessor this reader cannot address is kept as a placeholder so index-based lookups
			// stay aligned; a consumer asking for it simply gets `false`.
			Accessor.Count      = 0;
			Accessor.Components = 0;
		}
		Out.Accessors.push_back(Accessor);
	}

	if (const MahoProjectImportJson::FJsonValue* Views = Root.Find("bufferViews");
		Views != nullptr && Views->IsArray())
	{
		Out.BufferViews.reserve(Views->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Views->Items)
		{
			FBufferView View;
			double       Number = 0.0;
			if (Node.GetNumber("byteOffset", Number) && Number >= 0.0)
			{
				View.ByteOffset = static_cast<std::size_t>(Number);
			}
			if (Node.GetNumber("byteLength", Number) && Number >= 0.0)
			{
				View.ByteLength = static_cast<std::size_t>(Number);
			}
			if (Node.GetNumber("byteStride", Number) && Number >= 0.0)
			{
				View.ByteStride = static_cast<std::size_t>(Number);
			}
			if (Node.GetNumber("buffer", Number) && Number >= 0.0)
			{
				View.Buffer = static_cast<std::size_t>(Number);
			}
			if (View.ByteOffset > BinarySize || View.ByteLength > BinarySize - View.ByteOffset)
			{
				if (OutError != nullptr)
				{
					*OutError = "glTF: a bufferView runs past the binary chunk";
				}
				return false;
			}
			Out.BufferViews.push_back(View);
		}
	}

	Out.Meshes = Root.Find("meshes");
	Out.Nodes  = Root.Find("nodes");
	Out.Scenes = Root.Find("scenes");
	if (const MahoProjectImportJson::FJsonValue* Materials = Root.Find("materials");
		Materials != nullptr && Materials->IsArray())
	{
		Out.MaterialCount = Materials->Items.size();
	}
	return true;
}

/// @brief The `material` slot one primitive belongs to.
///
/// The glTF spec makes `primitive.material` OPTIONAL, and the converter this loader exists for emits
/// the material table but omits the per-primitive index: every primitive is one material slot, in the
/// declared order (`materials[0]` is primitive 0, `materials[1]` is primitive 1, ...). Ignoring that
/// would fold a four-slot machine -- painted shell / chrome / emissive lamp / glass -- back into ONE
/// surface, which is the exact visual bug the sub-mesh split exists to fix.
///
/// So the resolution order is:
///   1. an explicit numeric `material` wins, always (a spec-conforming file is never second-guessed);
///   2. otherwise the primitive's ORDINAL inside its mesh is the slot -- but only when the document
///      actually declares a `materials[]` table big enough to have an entry for it, so a
///      material-less file still collapses to slot `0`;
///   3. anything past `KMaxGlbSubMeshes` folds into slot `0` (see that constant).
[[nodiscard]] inline std::uint32_t PrimitiveMaterialSlot(const MahoProjectImportJson::FJsonValue& Primitive,
	std::size_t Ordinal, std::size_t MaterialCount, FGlbLoadStats& Stats) noexcept
{
	std::uint32_t Slot = 0;
	if (const MahoProjectImportJson::FJsonValue* MaterialNode = Primitive.Find("material");
		MaterialNode != nullptr && MaterialNode->IsNumber() && MaterialNode->Number >= 0.0)
	{
		Slot = static_cast<std::uint32_t>(MaterialNode->Number);
	}
	else if (Ordinal < MaterialCount)
	{
		Slot = static_cast<std::uint32_t>(Ordinal);
		++Stats.ImplicitSlotCount;
	}
	if (Slot >= KMaxGlbSubMeshes)
	{
		Slot = 0;
	}
	return Slot;
}

/// @brief The slot -> sub-mesh accumulator: one `FStaticMeshAsset` per distinct `material` slot.
///
/// A linear scan is the right container here: a real export has a handful of slots, so it beats a hash
/// map on both memory and per-primitive cost, and it keeps the output in FIRST-SEEN order (slot 0 first
/// for the common single-slot mesh), which is what makes the host's slot list deterministic.
struct FSubMeshSink
{
	std::vector<FGlbSubMesh> SubMeshes;

	/// @brief The SLICE a primitive with slot `Slot` appends into (created on first sight).
	///
	/// The slice (not only its `Geometry`) is returned because a primitive now feeds two destinations that
	/// must stay in lockstep: the four classic streams on `Geometry` and the generic `AuxSlots` on the same
	/// asset.
	[[nodiscard]] FGlbSubMesh& Select(std::uint32_t Slot)
	{
		for (FGlbSubMesh& Existing : SubMeshes)
		{
			if (Existing.MaterialSlotIndex == Slot)
			{
				return Existing;
			}
		}
		FGlbSubMesh Added;
		Added.MaterialSlotIndex = Slot;
		SubMeshes.push_back(std::move(Added));
		return SubMeshes.back();
	}
};

/// @brief The per-LOAD constants every primitive append needs.
///
/// Bundled instead of threaded through five parameters so a future reader change (a new declaration kind)
/// does not re-plumb every call site: the auxiliary-slot plan is resolved ONCE per file and every
/// primitive of every node reads it.
struct FLoadContext
{
	/// @brief Which glTF attribute feeds each generic slot (declared bindings win, see `ResolveAuxSlotPlan`).
	std::array<std::string_view, Maho::KStaticMeshMaxAuxSlots> AuxSlotPlan{};

	/// @brief The declared physical metadata per slot (`""` == derive it from the attribute).
	std::array<const FGlbAuxSlotBinding*, Maho::KStaticMeshMaxAuxSlots> AuxBindingBySlot{};

	/// @brief The load's counters (never null for the duration of a load).
	FGlbLoadStats* Stats = nullptr;

	/// @brief The load's error sink (`nullptr` is allowed).
	std::string* OutError = nullptr;
};

/// @brief Appends one primitive's streams (already in node space) to ONE slice.
[[nodiscard]] inline bool AppendPrimitive(const FDocument& Doc,
	const MahoProjectImportJson::FJsonValue& Primitive, const Maho::FMat4& Model, FGlbSubMesh& OutSlice,
	FLoadContext& Context)
{
	Maho::FStaticMeshAsset& Out = OutSlice.Geometry;
	FGlbLoadStats& Stats = *Context.Stats;
	std::string* const OutError = Context.OutError;
	if (!Primitive.IsObject())
	{
		return true;
	}
	const MahoProjectImportJson::FJsonValue* Attributes = Primitive.Find("attributes");
	if (Attributes == nullptr || !Attributes->IsObject())
	{
		return true;
	}
	const auto AccessorIndex = [](const MahoProjectImportJson::FJsonValue& Object,
		std::string_view Name, std::size_t& OutIndex) -> bool
	{
		const MahoProjectImportJson::FJsonValue* Node = Object.Find(Name);
		if (Node == nullptr || !Node->IsNumber() || Node->Number < 0.0)
		{
			return false;
		}
		OutIndex = static_cast<std::size_t>(Node->Number);
		return true;
	};

	std::size_t PositionIndex = 0;
	if (!AccessorIndex(*Attributes, "POSITION", PositionIndex) || PositionIndex >= Doc.Accessors.size())
	{
		return true; // a primitive with no positions contributes nothing
	}
	std::vector<Maho::FVec3> LocalPositions;
	if (!ReadVec3(Doc, Doc.Accessors[PositionIndex], LocalPositions))
	{
		if (OutError != nullptr)
		{
			*OutError = "glTF: a POSITION accessor could not be read";
		}
		return false;
	}
	const std::size_t VertexCount = LocalPositions.size();

	std::vector<Maho::FVec3> LocalNormals;
	std::size_t              NormalIndex = 0;
	if (AccessorIndex(*Attributes, "NORMAL", NormalIndex) && NormalIndex < Doc.Accessors.size())
	{
		if (!ReadVec3(Doc, Doc.Accessors[NormalIndex], LocalNormals)
			|| LocalNormals.size() != VertexCount)
		{
			LocalNormals.clear();
		}
	}
	std::vector<Maho::FVec4> LocalTangents;
	std::size_t              TangentIndex = 0;
	if (AccessorIndex(*Attributes, "TANGENT", TangentIndex) && TangentIndex < Doc.Accessors.size())
	{
		if (!ReadVec4(Doc, Doc.Accessors[TangentIndex], LocalTangents)
			|| LocalTangents.size() != VertexCount)
		{
			LocalTangents.clear();
		}
	}
	std::vector<Maho::FVec2> LocalUvs;
	std::size_t              UvIndex = 0;
	if (AccessorIndex(*Attributes, "TEXCOORD_0", UvIndex) && UvIndex < Doc.Accessors.size())
	{
		if (!ReadVec2(Doc, Doc.Accessors[UvIndex], LocalUvs) || LocalUvs.size() != VertexCount)
		{
			LocalUvs.clear();
		}
	}

	// ── The GENERIC auxiliary vertex streams (`AuxSlot0..3`) ─────────────────────────────────────────
	//
	// One decode per slot the mesh DECLARES (or per default slot when it declares none). The `w` pad is
	// the attribute's own meaning: a `COLOR_0` VEC3 becomes `(r, g, b, 1)` -- an opaque tint, never a
	// surface that multiplies the albedo to zero -- while a `TEXCOORD_1` VEC2 becomes `(u, v, 0, 0)`, i.e.
	// it has no third / fourth channel at all.
	//
	// A stream that does not deliver exactly one value per POSITION is refused here and the slot simply
	// stays absent: the generic layer's contract is "empty, or parallel to the vertices", and a fabricated
	// colour / UV is worse than an absent one (the end-of-load check counts a partially covered slot and
	// drops it).
	std::array<std::vector<Maho::FVec4>, Maho::KStaticMeshMaxAuxSlots> LocalAux;
	std::array<FGlbAuxSlotMetadata, Maho::KStaticMeshMaxAuxSlots>      LocalAuxMetadata{};
	for (std::uint32_t Slot = 0; Slot < Maho::KStaticMeshMaxAuxSlots; ++Slot)
	{
		const std::string_view Attribute = Context.AuxSlotPlan[Slot];
		if (Attribute.empty())
		{
			continue;
		}
		std::size_t AuxAccessorIndex = 0;
		if (!AccessorIndex(*Attributes, Attribute, AuxAccessorIndex)
			|| AuxAccessorIndex >= Doc.Accessors.size())
		{
			continue;
		}
		const FAccessor& AuxAccessor = Doc.Accessors[AuxAccessorIndex];
		const bool bColour = EqualsNoCase(Attribute, "COLOR_0") || EqualsNoCase(Attribute, "COLOR_1");
		std::vector<Maho::FVec4> Stream;
		if (!ReadAttributeVec4(Doc, AuxAccessor, Stream, bColour ? 1.0f : 0.0f)
			|| Stream.size() != VertexCount)
		{
			continue;
		}
		// The DECLARED metadata, over the attribute's intrinsic one. A declaration the data cannot satisfy
		// (`TangentVec4` on a VEC2 stream) is refused by the applier, so the slot never claims a layout it
		// does not have -- which is exactly what the asset layer's `IsValid()` would reject.
		FGlbAuxSlotMetadata Metadata = DefaultAuxSlotMetadata(Attribute, AuxAccessor.Components);
		if (const FGlbAuxSlotBinding* const Declared = Context.AuxBindingBySlot[Slot]; Declared != nullptr)
		{
			if (!Declared->InterpolationType.empty())
			{
				(void)TryApplyDeclaredInterpolation(Declared->InterpolationType, Metadata.ComponentCount,
					Metadata.InterpolationType);
			}
			if (!Declared->TransformType.empty())
			{
				(void)TryApplyDeclaredTransform(Declared->TransformType, Metadata.TransformType);
			}
		}
		LocalAux[Slot]         = std::move(Stream);
		LocalAuxMetadata[Slot] = Metadata;
		++Stats.AuxSlotStreamCount;
	}

	std::vector<std::uint32_t> LocalIndices;
	std::size_t                IndexIndex = 0;
	if (AccessorIndex(Primitive, "indices", IndexIndex) && IndexIndex < Doc.Accessors.size())
	{
		if (!ReadIndices(Doc, Doc.Accessors[IndexIndex], LocalIndices))
		{
			if (OutError != nullptr)
			{
				*OutError = "glTF: an index accessor could not be read";
			}
			return false;
		}
	}
	if (LocalIndices.empty())
	{
		// No index buffer: a triangle list in vertex order (legal glTF, and what a naive exporter emits).
		LocalIndices.resize(VertexCount);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			LocalIndices[Index] = static_cast<std::uint32_t>(Index);
		}
	}
	if (LocalIndices.size() < 3)
	{
		return true;
	}
	const std::size_t TriangleCount = LocalIndices.size() / 3;
	for (std::size_t Index = 0; Index < TriangleCount * 3; ++Index)
	{
		if (LocalIndices[Index] >= VertexCount)
		{
			if (OutError != nullptr)
			{
				*OutError = "glTF: an index points past the vertex stream";
			}
			return false;
		}
	}

	// The fallbacks are computed in LOCAL space (the transform is affine, so a normal regenerated
	// after transforming positions would still be correct -- but generating them first keeps the
	// handedness of a mirrored node intact).
	if (LocalNormals.empty())
	{
		GenerateNormals(LocalPositions, LocalIndices, LocalNormals);
		Stats.bGeneratedNormals = true;
	}
	if (LocalUvs.empty())
	{
		LocalUvs.assign(VertexCount, Maho::FVec2{ 0.0f, 0.0f });
		Stats.bGeneratedUvs = true;
	}
	if (LocalTangents.empty())
	{
		GenerateTangents(LocalPositions, LocalNormals, LocalUvs, LocalIndices, LocalTangents);
		Stats.bGeneratedTangents = true;
	}

	float NormalBasis[9] = { 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f };
	NormalMatrix(Model, NormalBasis);

	// The slot METADATA is a property of the stream, so it is stamped once per primitive rather than once
	// per vertex; every primitive of a slice that carries the same attribute therefore re-stamps the same
	// values, and a later primitive that lacks the stream leaves them untouched.
	for (std::uint32_t Slot = 0; Slot < Maho::KStaticMeshMaxAuxSlots; ++Slot)
	{
		if (LocalAux[Slot].empty())
		{
			continue;
		}
		Maho::FStaticMeshAuxSlot& Target = Out.AuxSlots[Slot];
		Target.InterpolationType = LocalAuxMetadata[Slot].InterpolationType;
		Target.TransformType     = LocalAuxMetadata[Slot].TransformType;
		Target.ComponentCount    = LocalAuxMetadata[Slot].ComponentCount;
	}

	const std::uint32_t BaseVertex = static_cast<std::uint32_t>(Out.Positions.size());
	for (std::size_t Index = 0; Index < VertexCount; ++Index)
	{
		Out.Positions.push_back(TransformPoint(Model, LocalPositions[Index]));

		const Maho::FVec3 LocalNormal = LocalNormals[Index];
		const Maho::FVec3 WorldNormal{
			NormalBasis[0] * LocalNormal.X + NormalBasis[1] * LocalNormal.Y + NormalBasis[2] * LocalNormal.Z,
			NormalBasis[3] * LocalNormal.X + NormalBasis[4] * LocalNormal.Y + NormalBasis[5] * LocalNormal.Z,
			NormalBasis[6] * LocalNormal.X + NormalBasis[7] * LocalNormal.Y + NormalBasis[8] * LocalNormal.Z,
		};
		Out.Normals.push_back(WorldNormal.Normalized());

		const Maho::FVec4 LocalTangent = LocalTangents[Index];
		const Maho::FVec3 WorldTangent = TransformDirection(Model,
			Maho::FVec3{ LocalTangent.X, LocalTangent.Y, LocalTangent.Z });
		Out.Tangents.push_back(Maho::FVec4{ WorldTangent.Normalized(), LocalTangent.W });
		Out.UV0.push_back(LocalUvs[Index]);

		for (std::uint32_t Slot = 0; Slot < Maho::KStaticMeshMaxAuxSlots; ++Slot)
		{
			if (LocalAux[Slot].empty())
			{
				continue;
			}
			Maho::FVec4 Value = LocalAux[Slot][Index];
			if (LocalAuxMetadata[Slot].TransformType != Maho::EStaticMeshAuxSlotTransformType::None)
			{
				// A direction / tangent frame lives in the same OBJECT space as `POSITION`, so the node
				// transform applies to its `xyz`. `w` (a tangent's handedness) is carried VERBATIM, exactly
				// as the `Out.Tangents` stream above does -- so a mesh whose slot 0 IS its tangent keeps ONE
				// frame instead of two that disagree about handedness.
				const Maho::FVec3 Direction =
					TransformDirection(Model, Maho::FVec3{ Value.X, Value.Y, Value.Z });
				const Maho::FVec3 Unit = (Direction.LengthSq() > 0.0f)
					? Direction.Normalized()
					: Maho::FVec3{ Value.X, Value.Y, Value.Z };
				Value = Maho::FVec4{ Unit, Value.W };
			}
			Out.AuxSlots[Slot].Values.push_back(Value);
		}
	}

	Out.Indices.reserve(Out.Indices.size() + TriangleCount * 3);
	for (std::size_t Index = 0; Index < TriangleCount * 3; ++Index)
	{
		Out.Indices.push_back(BaseVertex + LocalIndices[Index]);
	}
	Stats.VertexCount += static_cast<std::uint32_t>(VertexCount);
	Stats.TriangleCount += static_cast<std::uint32_t>(TriangleCount);
	++Stats.PrimitiveCount;
	return true;
}

/// @brief Walks `Node`s (children first) composing world matrices and appending every mesh primitive.
///
/// `bSplitBySlot` is the ONE switch between the two public shapes: `false` funnels every primitive into
/// slot `0` (the legacy merged asset, whose primitive order is therefore byte-identical to the pre-split
/// loader), `true` routes each primitive into the sub-mesh its `material` slot names.
[[nodiscard]] inline bool AppendNode(const FDocument& Doc, std::size_t NodeIndex,
	const Maho::FMat4& Parent, FSubMeshSink& Sink, bool bSplitBySlot, FLoadContext& Context, int Depth)
{
	if (Depth > 64 || Doc.Nodes == nullptr || NodeIndex >= Doc.Nodes->Items.size())
	{
		return true;
	}
	const MahoProjectImportJson::FJsonValue& Node = Doc.Nodes->Items[NodeIndex];
	if (!Node.IsObject())
	{
		return true;
	}
	const Maho::FMat4 Model = Parent * NodeLocalMatrix(Node);
	++(*Context.Stats).NodeCount;

	if (const MahoProjectImportJson::FJsonValue* MeshNode = Node.Find("mesh");
		MeshNode != nullptr && MeshNode->IsNumber() && Doc.Meshes != nullptr && MeshNode->Number >= 0.0)
	{
		const auto MeshIndex = static_cast<std::size_t>(MeshNode->Number);
		if (MeshIndex < Doc.Meshes->Items.size())
		{
			const MahoProjectImportJson::FJsonValue& Mesh = Doc.Meshes->Items[MeshIndex];
			if (const MahoProjectImportJson::FJsonValue* Primitives = Mesh.Find("primitives");
				Primitives != nullptr && Primitives->IsArray())
			{
				++(*Context.Stats).MeshCount;
				std::size_t Ordinal = 0;
				for (const MahoProjectImportJson::FJsonValue& Primitive : Primitives->Items)
				{
					const std::uint32_t Slot = bSplitBySlot
						? PrimitiveMaterialSlot(Primitive, Ordinal, Doc.MaterialCount, *Context.Stats)
						: 0u;
					++Ordinal;
					if (!AppendPrimitive(Doc, Primitive, Model, Sink.Select(Slot), Context))
					{
						return false;
					}
				}
			}
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Children = Node.Find("children");
		Children != nullptr && Children->IsArray())
	{
		for (const MahoProjectImportJson::FJsonValue& Child : Children->Items)
		{
			if (!Child.IsNumber() || Child.Number < 0.0)
			{
				continue;
			}
			if (!AppendNode(Doc, static_cast<std::size_t>(Child.Number), Model, Sink, bSplitBySlot, Context,
					Depth + 1))
			{
				return false;
			}
		}
	}
	return true;
}

/// @brief Parses the 12-byte header, the JSON / BIN chunk pair and the traversal roots.
///
/// Split out of the two public entry points so the merged and the per-slot readers share ONE hardened
/// container parser: a hostile / truncated file has to be rejected identically whichever shape the
/// caller asked for.
/// @param OutRoot     Receives the parsed JSON document (the `FDocument` holds pointers INTO it, so the
///                    caller must keep it alive for as long as the document is used).
/// @param OutDocument Receives the flat accessor / bufferView tables plus the scene pointers.
/// @param OutRoots    Receives the node indices the mesh walk starts from.
[[nodiscard]] inline bool ParseGlbDocument(std::span<const std::byte> Bytes,
	MahoProjectImportJson::FJsonValue& OutRoot, FDocument& OutDocument,
	std::vector<std::size_t>& OutRoots, std::string* OutError)
{
	OutDocument = FDocument{};
	OutRoots.clear();
	if (OutError != nullptr)
	{
		OutError->clear();
	}
	const auto Fail = [OutError](const char* Reason) -> bool
	{
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	};

	if (Bytes.size() < 20u)
	{
		return Fail("glb: file too small for the 12-byte header + one chunk");
	}
	const auto* Raw = reinterpret_cast<const std::uint8_t*>(Bytes.data());
	if (std::memcmp(Raw, "glTF", 4) != 0)
	{
		return Fail("glb: bad magic (not a binary glTF)");
	}
	std::uint32_t Version = 0;
	std::uint32_t TotalLength = 0;
	std::memcpy(&Version, Raw + 4, sizeof(Version));
	std::memcpy(&TotalLength, Raw + 8, sizeof(TotalLength));
	if (Version != 2u)
	{
		return Fail("glb: only glTF 2.0 is supported");
	}
	if (TotalLength < 20u || TotalLength > Bytes.size())
	{
		return Fail("glb: the declared length disagrees with the file size");
	}

	// ── Unlike the spec's "chunks in any order", a JSON-first layout is required: the BIN chunk is
	//    resolved BY INDEX from the JSON's own `buffers[0]`, so the JSON must be in hand first.
	const std::uint8_t* JsonBytes     = nullptr;
	std::size_t         JsonLength    = 0;
	const std::uint8_t* BinaryBytes   = nullptr;
	std::size_t         BinaryLength  = 0;

	std::size_t Cursor = 12u;
	while (Cursor + 8u <= TotalLength)
	{
		std::uint32_t ChunkLength = 0;
		std::uint32_t ChunkType   = 0;
		std::memcpy(&ChunkLength, Raw + Cursor, sizeof(ChunkLength));
		std::memcpy(&ChunkType, Raw + Cursor + 4, sizeof(ChunkType));
		Cursor += 8u;
		if (ChunkLength > TotalLength - Cursor)
		{
			return Fail("glb: a chunk runs past the declared file length");
		}
		if (ChunkType == 0x4E4F534Au) // 'JSON'
		{
			JsonBytes  = Raw + Cursor;
			JsonLength = ChunkLength;
		}
		else if (ChunkType == 0x004E4942u) // 'BIN\0'
		{
			BinaryBytes  = Raw + Cursor;
			BinaryLength = ChunkLength;
		}
		Cursor += ChunkLength;
		// Chunks are 4-byte aligned; a missing pad byte is tolerated (it is inside TotalLength).
		const std::size_t Remainder = ChunkLength % 4u;
		if (Remainder != 0u && Cursor + (4u - Remainder) <= TotalLength)
		{
			Cursor += 4u - Remainder;
		}
	}
	if (JsonBytes == nullptr || JsonLength == 0u)
	{
		return Fail("glb: no JSON chunk");
	}

	// The three aliases below rename the OUT-parameters to the names the merged loader's body already used,
	// so the hardened container logic stayed byte-identical when it moved out of that function.
	MahoProjectImportJson::FJsonValue& Root = OutRoot;
	std::string                 JsonError;
	if (!MahoProjectImportJson::Parse(
			std::string_view(reinterpret_cast<const char*>(JsonBytes), JsonLength), Root, &JsonError))
	{
		if (OutError != nullptr)
		{
			*OutError = "glb: the JSON chunk is not valid JSON: " + JsonError;
		}
		return false;
	}
	if (!Root.IsObject())
	{
		return Fail("glb: the JSON chunk is not an object");
	}

	FDocument& Document = OutDocument;
	if (!BuildDocument(Root, BinaryBytes, BinaryLength, Document, OutError))
	{
		return false;
	}

	// The traversal roots: the default scene's nodes when declared, otherwise every node that no
	// other node claims as a child (a document without `scenes` still has to render).
	std::vector<std::size_t>& Roots = OutRoots;
	std::vector<bool>        bHasParent;
	if (Document.Nodes != nullptr && Document.Nodes->IsArray())
	{
		bHasParent.assign(Document.Nodes->Items.size(), false);
		for (const MahoProjectImportJson::FJsonValue& Node : Document.Nodes->Items)
		{
			const MahoProjectImportJson::FJsonValue* Children = Node.Find("children");
			if (Children == nullptr || !Children->IsArray())
			{
				continue;
			}
			for (const MahoProjectImportJson::FJsonValue& Child : Children->Items)
			{
				if (Child.IsNumber() && Child.Number >= 0.0
					&& static_cast<std::size_t>(Child.Number) < bHasParent.size())
				{
					bHasParent[static_cast<std::size_t>(Child.Number)] = true;
				}
			}
		}
	}
	bool bSceneResolved = false;
	if (Document.Scenes != nullptr && Document.Scenes->IsArray() && !Document.Scenes->Items.empty())
	{
		std::size_t SceneIndex = 0;
		double      SceneNumber = 0.0;
		if (Root.GetNumber("scene", SceneNumber) && SceneNumber >= 0.0)
		{
			SceneIndex = static_cast<std::size_t>(SceneNumber);
		}
		if (SceneIndex < Document.Scenes->Items.size())
		{
			if (const MahoProjectImportJson::FJsonValue* Nodes = Document.Scenes->Items[SceneIndex].Find("nodes");
				Nodes != nullptr && Nodes->IsArray())
			{
				for (const MahoProjectImportJson::FJsonValue& Node : Nodes->Items)
				{
					if (Node.IsNumber() && Node.Number >= 0.0)
					{
						Roots.push_back(static_cast<std::size_t>(Node.Number));
					}
				}
				bSceneResolved = !Roots.empty();
			}
		}
	}
	if (!bSceneResolved && Document.Nodes != nullptr && Document.Nodes->IsArray())
	{
		for (std::size_t Index = 0; Index < bHasParent.size(); ++Index)
		{
			if (!bHasParent[Index])
			{
				Roots.push_back(Index);
			}
		}
	}

	return true;
}

/// @brief The shared extraction: walks the scene and fills one asset per `material` slot.
///
/// `bSplitBySlot == false` reproduces the legacy merged asset exactly (every primitive lands in slot 0,
/// in document order), which is what the physics bake registers.
[[nodiscard]] inline bool LoadGlbBytesImpl(std::span<const std::byte> Bytes, bool bSplitBySlot,
	std::span<const FGlbAuxSlotBinding> AuxBindings, std::vector<FGlbSubMesh>& Out, FGlbLoadStats* Stats,
	std::string* OutError)
{
	Out.clear();
	if (Stats != nullptr)
	{
		*Stats = FGlbLoadStats{};
	}
	const auto Fail = [OutError](const char* Reason) -> bool
	{
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	};

	MahoProjectImportJson::FJsonValue Root;
	FDocument                 Document;
	std::vector<std::size_t>  Roots;
	if (!ParseGlbDocument(Bytes, Root, Document, Roots, OutError))
	{
		return false;
	}

	// The generic-slot plan is resolved ONCE per file: which attribute feeds which slot (a declared binding
	// wins over the default mapping) and which declaration supplies the slot's physical metadata.
	FGlbLoadStats LocalStats;
	FLoadContext  Context;
	Context.AuxSlotPlan = ResolveAuxSlotPlan(AuxBindings);
	for (const FGlbAuxSlotBinding& Binding : AuxBindings)
	{
		if (static_cast<std::uint32_t>(Binding.SlotIndex) < Maho::KStaticMeshMaxAuxSlots)
		{
			Context.AuxBindingBySlot[Binding.SlotIndex] = &Binding;
		}
	}
	Context.Stats    = &LocalStats;
	Context.OutError = OutError;

	FSubMeshSink      Sink;
	const Maho::FMat4 Identity = Maho::FMat4::Identity();
	for (const std::size_t RootIndex : Roots)
	{
		if (!AppendNode(Document, RootIndex, Identity, Sink, bSplitBySlot, Context, 0))
		{
			return false;
		}
	}

	// A primitive that contributed no geometry (no POSITION, or fewer than one triangle) leaves an empty
	// slice behind; dropping it keeps the host's slot list exactly the slots that can be drawn.
	Sink.SubMeshes.erase(
		std::remove_if(Sink.SubMeshes.begin(), Sink.SubMeshes.end(),
			[](const FGlbSubMesh& Sub) { return Sub.Geometry.Positions.empty() || Sub.Geometry.Indices.size() < 3; }),
		Sink.SubMeshes.end());
	if (Sink.SubMeshes.empty())
	{
		return Fail("glb: the document contains no renderable triangle");
	}
	for (FGlbSubMesh& Sub : Sink.SubMeshes)
	{
		Maho::FStaticMeshAsset& Geometry = Sub.Geometry;
		// A degenerate stream count is a hard error: the renderer's four-stream contract needs them equal.
		if (Geometry.Normals.size() != Geometry.Positions.size()
			|| Geometry.Tangents.size() != Geometry.Positions.size()
			|| Geometry.UV0.size() != Geometry.Positions.size())
		{
			return Fail("glb: the merged vertex streams disagree in length");
		}
		// ── The generic slots: "empty, or exactly parallel", never a truncated run ────────────────────
		//
		// A `.glb` whose primitives disagree about which attributes they carry can leave a slot covering
		// only part of a slice. Such a slot is DROPPED (and counted) instead of being padded: a fabricated
		// colour / UV is a visible lie, while an absent slot is the honest state this asset layer already
		// defines, and every consumer reads "not populated" as "this mesh has no such data".
		for (Maho::FStaticMeshAuxSlot& Slot : Geometry.AuxSlots)
		{
			if (Slot.IsPopulated() && Slot.Values.size() != Geometry.Positions.size())
			{
				Slot = Maho::FStaticMeshAuxSlot{};
				++LocalStats.DroppedAuxSlotCount;
			}
		}
		Maho::UpdateMeshBounds(Geometry);
	}
	LocalStats.SubMeshCount = static_cast<std::uint32_t>(Sink.SubMeshes.size());
	Out = std::move(Sink.SubMeshes);
	if (Stats != nullptr)
	{
		*Stats = LocalStats;
	}
	return true;
}

} // namespace Detail

/// @brief Parses one in-memory `.glb` into ONE asset per glTF `material` slot (the render path).
///
/// A converted machine / building routinely declares several slots -- painted shell, chrome trim, an
/// emissive indicator, glass -- and each slot must be drawn with its OWN PBR surface. The merged reader
/// can only bind one of them, which is why a four-slot machine used to come out painted entirely in its
/// primary material. Every slice here is a complete `FStaticMeshAsset` in the same node-transformed
/// space, so the caller can upload each one as its own mesh and give it its own material.
/// @param Out     Replaced with one entry per distinct slot, in first-seen order (slot 0 first for the
///                common single-slot mesh). Empty on failure.
/// @param Stats   Optional load diagnostics (`SubMeshCount` / `ImplicitSlotCount` included).
/// @param OutError Optional human-readable reason on failure.
/// @param AuxBindings The mesh's declared attribute -> generic-slot mapping; empty means the default
///                mapping (`Slot0 = TANGENT`, `Slot1 = COLOR_0`, `Slot2 = TEXCOORD_1`).
[[nodiscard]] inline bool LoadGlbBytesSubMeshes(std::span<const std::byte> Bytes,
	std::vector<FGlbSubMesh>& Out, FGlbLoadStats* Stats, std::string* OutError,
	std::span<const FGlbAuxSlotBinding> AuxBindings = {})
{
	return Detail::LoadGlbBytesImpl(Bytes, true, AuxBindings, Out, Stats, OutError);
}

/// @brief Parses one in-memory `.glb` into an `FStaticMeshAsset` (all primitives merged, world space).
///
/// The KEPT-FOR-COMPATIBILITY shape: the physics bake and every pre-split caller want one triangle soup
/// per file, and this is byte-for-byte the asset the loader produced before the sub-mesh split existed.
/// @param Bytes   The whole file.
/// @param Out     Replaced with the merged asset (positions/normals/tangents/uv0/indices + bounds).
/// @param Stats   Optional load diagnostics.
/// @param OutError Optional human-readable reason on failure.
/// @return `false` on any structural error; `Out` is then empty (never half-filled garbage).
[[nodiscard]] inline bool LoadGlbBytes(std::span<const std::byte> Bytes, Maho::FStaticMeshAsset& Out,
	FGlbLoadStats* Stats, std::string* OutError)
{
	Out = Maho::FStaticMeshAsset{};
	std::vector<FGlbSubMesh> Slots;
	// `false` == one sink slot, so the traversal order (and therefore the merged asset) is unchanged. The
	// merged shape inherits the generic slots from its single slice, so a caller of this entry point gets
	// them too without asking for anything extra.
	if (!Detail::LoadGlbBytesImpl(Bytes, false, {}, Slots, Stats, OutError))
	{
		return false;
	}
	// The merged read asks for exactly one slot by construction; the guard keeps that a fact of the code.
	if (Slots.size() != 1u)
	{
		if (OutError != nullptr)
		{
			*OutError = "glb: the merged reader produced more than one slot";
		}
		return false;
	}
	Out = std::move(Slots.front().Geometry);
	return Out.IsValid();
}

/// @brief Concatenates every sub-mesh back into ONE asset (the triangle soup the physics bake wants).
///
/// The host owns a single merged CPU copy per `.glb` for collision while the GPU owns one upload per
/// slot; building that merged copy from the slices it already parsed is what keeps the load at ONE file
/// parse instead of two. The result is the same triangle SET the merged reader produces (the order
/// differs: slices are contiguous), which is all a BVH cares about.
///
/// The GENERIC slots are deliberately NOT merged: this asset exists for collision, which reads positions
/// and indices and nothing else, so concatenating a tangent / colour stream here would allocate a
/// per-vertex array nobody reads. A caller that wants the generic data reads it from the slices.
///
/// @return `false` when the list is empty, a slice is incomplete, or the vertex count would overflow the
///         32-bit index space.
[[nodiscard]] inline bool MergeSubMeshes(const std::vector<FGlbSubMesh>& SubMeshes,
	Maho::FStaticMeshAsset& Out)
{
	Out = Maho::FStaticMeshAsset{};
	std::size_t VertexTotal  = 0;
	std::size_t IndexTotal   = 0;
	for (const FGlbSubMesh& Sub : SubMeshes)
	{
		const std::size_t VertexCount = Sub.Geometry.Positions.size();
		if (VertexCount == 0 || Sub.Geometry.Indices.size() < 3)
		{
			continue;
		}
		if (Sub.Geometry.Normals.size() != VertexCount
			|| Sub.Geometry.Tangents.size() != VertexCount || Sub.Geometry.UV0.size() != VertexCount)
		{
			return false;
		}
		if (VertexTotal + VertexCount > 0xFFFFFFFFu)
		{
			return false;
		}
		VertexTotal += VertexCount;
		IndexTotal  += Sub.Geometry.Indices.size();
	}
	if (VertexTotal == 0 || IndexTotal < 3)
	{
		return false;
	}
	Out.Positions.reserve(VertexTotal);
	Out.Normals.reserve(VertexTotal);
	Out.Tangents.reserve(VertexTotal);
	Out.UV0.reserve(VertexTotal);
	Out.Indices.reserve(IndexTotal);
	for (const FGlbSubMesh& Sub : SubMeshes)
	{
		const Maho::FStaticMeshAsset& Geometry    = Sub.Geometry;
		const std::size_t             VertexCount = Geometry.Positions.size();
		if (VertexCount == 0 || Geometry.Indices.size() < 3)
		{
			continue;
		}
		const std::uint32_t BaseVertex = static_cast<std::uint32_t>(Out.Positions.size());
		Out.Positions.insert(Out.Positions.end(), Geometry.Positions.begin(), Geometry.Positions.end());
		Out.Normals.insert(Out.Normals.end(), Geometry.Normals.begin(), Geometry.Normals.end());
		Out.Tangents.insert(Out.Tangents.end(), Geometry.Tangents.begin(), Geometry.Tangents.end());
		Out.UV0.insert(Out.UV0.end(), Geometry.UV0.begin(), Geometry.UV0.end());
		for (const std::uint32_t Index : Geometry.Indices)
		{
			Out.Indices.push_back(BaseVertex + Index);
		}
	}
	Maho::UpdateMeshBounds(Out);
	return Out.IsValid();
}

/// @brief Reads one `.glb` file into memory (the shared front half of both file entry points).
[[nodiscard]] inline bool ReadGlbFileBytes(const std::filesystem::path& Path,
	std::vector<std::byte>& Out, std::string* OutError)
{
	Out.clear();
	std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
	if (!Stream)
	{
		if (OutError != nullptr)
		{
			*OutError = "glb: the file could not be opened";
		}
		return false;
	}
	const std::streamoff Size = Stream.tellg();
	if (Size <= 0 || Size > (256ll << 20))
	{
		if (OutError != nullptr)
		{
			*OutError = "glb: implausible file size";
		}
		return false;
	}
	Out.resize(static_cast<std::size_t>(Size));
	Stream.seekg(0, std::ios::beg);
	Stream.read(reinterpret_cast<char*>(Out.data()), static_cast<std::streamsize>(Out.size()));
	if (!Stream)
	{
		Out.clear();
		if (OutError != nullptr)
		{
			*OutError = "glb: the file could not be read";
		}
		return false;
	}
	return true;
}

/// @brief Reads one `.glb` file and parses it (`false` also covers "the file could not be read").
[[nodiscard]] inline bool LoadGlbFile(const std::filesystem::path& Path, Maho::FStaticMeshAsset& Out,
	FGlbLoadStats* Stats, std::string* OutError)
{
	Out = Maho::FStaticMeshAsset{};
	std::vector<std::byte> Bytes;
	if (!ReadGlbFileBytes(Path, Bytes, OutError))
	{
		return false;
	}
	return LoadGlbBytes(std::span<const std::byte>(Bytes.data(), Bytes.size()), Out, Stats, OutError);
}

/// @brief Reads one `.glb` file and parses it into ONE asset per `material` slot (the render path).
///
/// The multi-material answer to `LoadGlbFile`: identical container hardening, identical per-slice
/// stream validation, but the output keeps the slots separate so each one can bind its own PBR surface.
/// @param AuxBindings The mesh's declared attribute -> generic-slot mapping (empty == the default).
[[nodiscard]] inline bool LoadGlbFileSubMeshes(const std::filesystem::path& Path,
	std::vector<FGlbSubMesh>& Out, FGlbLoadStats* Stats, std::string* OutError,
	std::span<const FGlbAuxSlotBinding> AuxBindings = {})
{
	Out.clear();
	std::vector<std::byte> Bytes;
	if (!ReadGlbFileBytes(Path, Bytes, OutError))
	{
		return false;
	}
	return LoadGlbBytesSubMeshes(std::span<const std::byte>(Bytes.data(), Bytes.size()), Out, Stats,
		OutError, AuxBindings);
}

} // namespace MahoProjectImportGlb
