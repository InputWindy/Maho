/// @file
/// @brief `world_scene_manifest.json` -> `Maho::FProjectManifest`: the ONE input format of this plugin.
///
/// The manifest is the native scene package's own contract and this file reads it EXACTLY, field for field,
/// with the same defaults and the same clamps every consumer was written against:
///   - the file is found RECURSIVELY (a package can nest it a directory or two down) and the shallowest hit
///     wins, so two bundles on one machine can never shadow each other;
///   - every array is optional and every absent field keeps the C++ default, which is what makes an older
///     bundle (predating a field) load with the pre-field behaviour instead of a zeroed one;
///   - `isBlockoutMaterial` / `isBlockout` are CONSUMED as the booleans the package already carries (the
///     DCC pipeline decides them from the DataLayer initial runtime state and the project's editor-tool
///     material rule table); this parser never re-derives them from a NAME, because two implementations of
///     one criterion is how the importer and the pipeline disagreed about the same asset;
///   - every scalar a shader multiplies with is clamped here, once, so no downstream step has to defend
///     against a hostile `0` (a zero UV tiling collapses a whole surface onto one texel);
///   - **SECTION 5: nothing is filtered before it is reported.** A record with a missing / empty required
///     key, a collection of the wrong JSON type, a duplicate id or a dangling reference produces a
///     structured `FProjectAssetDiagnostic` carrying its RAW array index, and only then is it kept out of
///     the parsed lists. The verdict at the end of this function is `AssetDiagnostics.HasRequiredFailure()`,
///     never a count of what survived.
///
/// No engine service is touched: this step is pure text -> values, which is why it can report a readable
/// error for a bundle a renderer-less process cannot draw.
#include "ProjectImporterInternal.h"

#include <ProjectImporter/InstanceIdentity.h>

// `AtmosphereUnitIsFinite` -- the ENGINE's own "is this a real number a shader can consume" predicate
// (`Atmosphere/IAtmosphere.h:376`). The `worldFx.skyAtmosphere` block is validated with it instead of a
// local `std::isfinite`, because a second finiteness convention is exactly how one layer ends up accepting
// a value another layer rejects.
#include <Atmosphere/IAtmosphere.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace Maho
{
namespace ProjectImportDetail
{
namespace
{

using Maho::ProjectImport::ClampFloat;
using Maho::ProjectImport::ToUtf8Text;

/// @brief `true` when `Haystack` ends with `Needle` (case-insensitive ASCII).
[[nodiscard]] bool HasSuffixIgnoreCase(std::string_view Haystack, std::string_view Needle) noexcept
{
	if (Needle.size() > Haystack.size())
	{
		return false;
	}
	const std::size_t Offset = Haystack.size() - Needle.size();
	for (std::size_t Index = 0; Index < Needle.size(); ++Index)
	{
		char Left  = Haystack[Offset + Index];
		char Right = Needle[Index];
		if (Left >= 'A' && Left <= 'Z')
		{
			Left = static_cast<char>(Left - 'A' + 'a');
		}
		if (Right >= 'A' && Right <= 'Z')
		{
			Right = static_cast<char>(Right - 'A' + 'a');
		}
		if (Left != Right)
		{
			return false;
		}
	}
	return true;
}

/// @brief Recursively finds the shallowest `world_scene_manifest.json` under `Root` (empty if absent).
[[nodiscard]] std::filesystem::path FindManifestFile(const std::filesystem::path& Root)
{
	std::error_code Error;
	if (!std::filesystem::exists(Root, Error) || Error)
	{
		return {};
	}
	if (std::filesystem::is_regular_file(Root, Error) && !Error
		&& HasSuffixIgnoreCase(ToUtf8Text(Root.filename()), "world_scene_manifest.json"))
	{
		return Root;
	}
	std::filesystem::recursive_directory_iterator Iterator(
		Root, std::filesystem::directory_options::skip_permission_denied, Error);
	const std::filesystem::recursive_directory_iterator End;
	std::filesystem::path                                    Best;
	std::size_t                                              BestDepth = 0;
	while (!Error && Iterator != End)
	{
		const std::filesystem::directory_entry& Entry = *Iterator;
		if (Entry.is_regular_file(Error) && !Error
			&& HasSuffixIgnoreCase(ToUtf8Text(Entry.path().filename()), "world_scene_manifest.json"))
		{
			const std::size_t Depth = static_cast<std::size_t>(Iterator.depth());
			if (Best.empty() || Depth < BestDepth)
			{
				Best      = Entry.path();
				BestDepth = Depth;
			}
		}
		Iterator.increment(Error);
	}
	return Best;
}

/// @brief Reads one text file into a string (`false` when it cannot be opened).
[[nodiscard]] bool ReadTextFile(const std::filesystem::path& Path, std::string& Out)
{
	std::ifstream Stream(Path, std::ios::binary | std::ios::ate);
	if (!Stream)
	{
		return false;
	}
	const std::streamoff Size = Stream.tellg();
	if (Size <= 0 || Size > (512ll << 20))
	{
		return false;
	}
	Out.resize(static_cast<std::size_t>(Size));
	Stream.seekg(0, std::ios::beg);
	Stream.read(Out.data(), static_cast<std::streamsize>(Size));
	return static_cast<bool>(Stream);
}

/// @brief Reads a `[x,y,z]` array node into an `FVec3` (`Default` when absent / malformed).
[[nodiscard]] Maho::FVec3 ReadVectorArray(const MahoProjectImportJson::FJsonValue* Node,
	Maho::FVec3 Default = Maho::FVec3{ 0.0f, 0.0f, 0.0f }) noexcept
{
	if (Node == nullptr || !Node->IsArray() || Node->Items.empty() || !Node->Items[0].IsNumber())
	{
		return Default;
	}
	Maho::FVec3 Result = Default;
	Result.X = static_cast<float>(Node->Items[0].Number);
	if (Node->Items.size() > 1 && Node->Items[1].IsNumber())
	{
		Result.Y = static_cast<float>(Node->Items[1].Number);
	}
	if (Node->Items.size() > 2 && Node->Items[2].IsNumber())
	{
		Result.Z = static_cast<float>(Node->Items[2].Number);
	}
	return Result;
}

/// @brief Reads a `[x,y,z,w]` array node into an `FVec4`.
[[nodiscard]] Maho::FVec4 ReadVector4Array(const MahoProjectImportJson::FJsonValue* Node,
	Maho::FVec4 Default = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f }) noexcept
{
	if (Node == nullptr || !Node->IsArray() || Node->Items.empty() || !Node->Items[0].IsNumber())
	{
		return Default;
	}
	const Maho::FVec3 Rgb = ReadVectorArray(Node, Maho::FVec3{ Default.X, Default.Y, Default.Z });
	float             W   = Default.W;
	if (Node->Items.size() > 3 && Node->Items[3].IsNumber())
	{
		W = static_cast<float>(Node->Items[3].Number);
	}
	return Maho::FVec4{ Rgb.X, Rgb.Y, Rgb.Z, W };
}

// ── R6B: the two bounded readers `worldFx.skyAtmosphere` is parsed with ──────────────────────────
//
// A physical atmosphere's constants are not free parameters: an albedo outside `0..1` reflects more
// energy than arrives, a negative coefficient describes a medium that emits, a Henyey-Greenstein `g` of
// exactly `+/-1` divides the phase function by zero, and a NaN propagates into the LUT bake and then into
// every pixel of the frame. So every author value is checked against the domain the ENGINE's own
// `FAtmosphereParams` / kernels are defined on (`Atmosphere/IAtmosphere.h`) and clamped once, here, at
// the boundary -- not defended against again downstream.
//
// A value that is absent OR not finite leaves the caller's default member untouched: the default is
// `FAtmosphereParams`' own Earth value, so one corrupt channel reproduces the historical sky instead of
// taking the other two physical channels down with it.
constexpr float KAtmosphereCoefficientMax = 1.0e0f; ///< `km^-1`: above this the air is a solid.
constexpr float KAtmosphereScaleHeightMin = 1.0e-2f; ///< `km`: a scale height of 0 is a degenerate profile.
constexpr float KAtmosphereScaleHeightMax = 1.0e2f; ///< `km`: ten atmospheres of e-folding.
constexpr float KAtmosphereAltitudeMax    = 1.0e3f; ///< `km`: far above any modelled planet's surface.
constexpr float KAtmosphereRadiusMin      = 1.0e2f; ///< `km`: a body smaller than this is not a planet.
constexpr float KAtmosphereRadiusMax      = 1.0e6f; ///< `km`: an order of magnitude above Jupiter.
constexpr float KAtmosphereAnisotropyMax  = 9.99e-1f; ///< `g`: `+/-1` is a delta lobe (division by zero).

/// @brief Reads `Key` as a bounded scalar; `false` (field untouched) when absent or non-finite.
[[nodiscard]] bool ReadBoundedScalar(const MahoProjectImportJson::FJsonValue& Node, const char* Key,
	float& Field, float Low, float High) noexcept
{
	float Value = 0.0f;
	if (!Node.GetFloat(Key, Value) || !Maho::AtmosphereUnitIsFinite(Value))
	{
		return false;
	}
	Field = ClampFloat(Value, Low, High);
	return true;
}

/// @brief Reads `Key` as a per-channel bounded `[r,g,b]`; `false` (field untouched) when absent.
///
/// Per CHANNEL on purpose: a corrupt blue channel keeps blue at its default while the authored red and
/// green still reach the sky, which is the same rule `atmosphere`'s illuminance scaling follows.
[[nodiscard]] bool ReadBoundedVector(const MahoProjectImportJson::FJsonValue& Node, const char* Key,
	Maho::FVec3& Field, float Low, float High) noexcept
{
	const MahoProjectImportJson::FJsonValue* Value = Node.Find(Key);
	if (Value == nullptr)
	{
		return false;
	}
	const Maho::FVec3 Fallback = Field;
	const Maho::FVec3 Raw      = ReadVectorArray(Value, Fallback);
	const auto        Bounce   = [Low, High](float Channel, float Default) noexcept
	{
		return Maho::AtmosphereUnitIsFinite(Channel) ? ClampFloat(Channel, Low, High) : Default;
	};
	Field = Maho::FVec3{ Bounce(Raw.X, Fallback.X), Bounce(Raw.Y, Fallback.Y), Bounce(Raw.Z, Fallback.Z) };
	return true;
}

/// @brief Reads a `[...]` array of strings (`false` when the node is not an array).
[[nodiscard]] bool ReadStringArray(const MahoProjectImportJson::FJsonValue* Node,
	std::vector<std::string>& Out)
{
	if (Node == nullptr || !Node->IsArray())
	{
		return false;
	}
	Out.clear();
	for (const MahoProjectImportJson::FJsonValue& Item : Node->Items)
	{
		if (Item.IsString())
		{
			Out.push_back(Item.String);
		}
	}
	return true;
}

/// @brief Maps the manifest's `lightType` names onto this plugin's numeric type.
[[nodiscard]] std::uint32_t ParseLightTypeName(std::string_view Name) noexcept
{
	if (Name == "Directional")
	{
		return 0;
	}
	if (Name == "Point")
	{
		return 1;
	}
	if (Name == "Spot")
	{
		return 2;
	}
	if (Name == "Rect")
	{
		return 3;
	}
	if (Name == "Sky")
	{
		return 4;
	}
	return 0;
}

/// @brief Lower-cases ASCII into a fresh string (the manifest's names are authored in mixed case).
[[nodiscard]] std::string ToLowerAscii(std::string_view Text)
{
	std::string Lower;
	Lower.reserve(Text.size());
	for (const char Character : Text)
	{
		Lower.push_back((Character >= 'A' && Character <= 'Z')
				? static_cast<char>(Character - 'A' + 'a')
				: Character);
	}
	return Lower;
}

/// @brief Maps the manifest's `intensityUnit` onto the importer's unit enum (F4 + R6B's `Lux`).
///
/// The five names are the converter's / UE's `ELightUnits` spelling plus `Lux` (the DIRECTIONAL light's
/// unit). Matching is CASE-INSENSITIVE and suffix-based because UE's Python API stringifies an enum as
/// `ELightUnits.LUMENS` (and some project subclasses as `LightUnits::Lumens`), so a strict equality test
/// would silently fall back to lumens for every light -- which is the very assumption F4 removes.
///
/// An unknown / absent name returns `Lumens`, the pre-F4 behaviour: a bundle that predates the field must
/// keep converting exactly as it did. A DIRECTIONAL light's resolved unit is `Lux` regardless (see
/// `WorldEnvironment.cpp`), because that is what UE's illuminance-in-lux semantics say it is; what this
/// function buys for the sun is a faithful AUDIT of what the manifest actually wrote.
[[nodiscard]] Maho::FProjectLightDesc::EIntensityUnit ParseIntensityUnit(std::string_view Name) noexcept
{
	using EUnit = Maho::FProjectLightDesc::EIntensityUnit;
	const std::string Lower = ToLowerAscii(Name);
	const auto EndsWith = [&Lower](std::string_view Needle)
	{
		return Lower.size() >= Needle.size()
			&& Lower.compare(Lower.size() - Needle.size(), Needle.size(), Needle) == 0;
	};
	// `lux` is tested BEFORE the rest only for readability: no other spelling ends with it.
	if (EndsWith("luxes") || EndsWith("lux"))
	{
		return EUnit::Lux;
	}
	if (EndsWith("candelas") || EndsWith("candela"))
	{
		return EUnit::Candelas;
	}
	if (EndsWith("unitless"))
	{
		return EUnit::Unitless;
	}
	if (EndsWith("ev") || EndsWith("exposurevalue"))
	{
		return EUnit::Ev;
	}
	return EUnit::Lumens;
}

/// @brief Maps a native `shadingModelType` name onto the renderer's shading-model ordinal.
///
/// The ordinals are NOT this file's private numbering: they are `Maho::EShadingModelType` (the
/// `Plugins/Rendering/Material` authority, `MaterialTypes.h:106-116`), which the render bridge pins value
/// for value with a `static_assert`.
///
/// WHY THIS IS AN EXACT NAME TABLE AND NOT A SUBSTRING LADDER. `MahoStudio` -- the only asset source this
/// engine consumes -- writes the ENGINE's OWN enum spellings into `materials[].shadingModelType`, because
/// it compiles against the same schema this engine defines. The vendor-specific spellings an upstream
/// converter used to emit are gone, and with them every reason for a `find(...)` ladder: a substring table
/// is a second, drifting implementation of a closed enumeration, and it mis-labelled exactly the material
/// it was written for (one name contained another's keyword, which is how 421 materials turned into flat
/// emissive plates). An unrecognised spelling now falls back to `DefaultLit` -- the safe, physical model --
/// instead of being guessed into something else.
///
/// @return `EShadingModelType` ordinal (`0` = `DefaultLit`, the safe fallback).
[[nodiscard]] std::uint32_t ParseShadingModelType(std::string_view Name)
{
	const std::string Lower = ToLowerAscii(Name);
	if (Lower == "defaultlit")
	{
		return 0u; // DefaultLit
	}
	if (Lower == "stylizedtoon")
	{
		return 1u; // StylizedToon
	}
	if (Lower == "subsurfacefoliage")
	{
		return 2u; // SubsurfaceFoliage
	}
	if (Lower == "wateroptical")
	{
		return 3u; // WaterOptical
	}
	if (Lower == "translucentglass")
	{
		return 4u; // TranslucentGlass
	}
	if (Lower == "unlit")
	{
		return 5u; // Unlit
	}
	if (Lower == "customlighting")
	{
		return 6u; // CustomLighting
	}
	return 0u; // DefaultLit
}

/// @brief Maps a native `blendModeType` name onto the authority's five ordinals.
///
/// Same rule as `ParseShadingModelType`: exact, case-insensitive equality against the ENGINE's own five
/// `EMaterialBlendModeType` names, never a substring search. The retired
/// ladder mapped `additive` onto `Translucent` and caught `premultipliedalpha` with an `alpha` test,
/// which threw away the one fact the draw stage needs: an additive card ACCUMULATES onto the frame
/// (`SrcAlpha + One`) while a translucent one occludes it (`SrcAlpha + OneMinusSrcAlpha`).
///
/// `Modulate` is the one extra name, and it is a first-class engine recipe rather than a UE leftover: it
/// is `ERHIBlendModeType::Modulate` (`DstColor / Zero`, `<RHI/IRHI.h>`), the multiply blend a projected
/// decal uses. On the MATERIAL axis it is still a blended surface, so it keeps the `Translucent` ordinal
/// and the fact that distinguishes it travels as `FProjectMaterialDesc::bModulate`.
///
/// @return `0 Opaque / 1 Masked / 2 Translucent / 3 Additive / 4 PremultipliedAlpha`.
[[nodiscard]] std::uint32_t ParseBlendModeType(std::string_view Name)
{
	const std::string Lower = ToLowerAscii(Name);
	if (Lower == "masked")
	{
		return 1u;
	}
	if (Lower == "translucent")
	{
		return 2u;
	}
	if (Lower == "additive")
	{
		return 3u;
	}
	if (Lower == "premultipliedalpha")
	{
		return 4u;
	}
	if (Lower == "modulate")
	{
		return 2u; // Translucent (the multiply RECIPE is carried separately, see `bModulate`)
	}
	return 0u; // Opaque
}

/// @brief `true` when the authored blend name is the multiplicative (`DstColor / Zero`) decal recipe.
[[nodiscard]] bool IsModulateBlendName(std::string_view Name)
{
	return ToLowerAscii(Name) == "modulate";
}

/// @brief Parses `meshes[].vertexSlotBindings[]` into `Out` (an absent / empty array parses to nothing).
///
/// A binding is only kept when it names a slot INSIDE the engine's `[0, KVertexAuxSlotCount)` range and a
/// glTF attribute: a declaration outside the range addresses a slot the asset layer does not have, and one
/// without an attribute binds nothing at all. A duplicated slot keeps its FIRST declaration, so the result
/// never depends on the order a bundle happens to serialise its members in.
void ParseVertexSlotBindings(const MahoProjectImportJson::FJsonValue& MeshNode,
	std::vector<Maho::FProjectVertexSlotBinding>& Out)
{
	const MahoProjectImportJson::FJsonValue* Bindings = MeshNode.Find("vertexSlotBindings");
	if (Bindings == nullptr || !Bindings->IsArray())
	{
		return;
	}
	Out.reserve(Bindings->Items.size());
	for (const MahoProjectImportJson::FJsonValue& Node : Bindings->Items)
	{
		if (!Node.IsObject())
		{
			continue;
		}
		double     SlotNumber = 0.0;
		const bool bHasSlot   = Node.GetNumber("slotIndex", SlotNumber)
			|| Node.GetNumber("slot", SlotNumber);
		if (!bHasSlot || !(SlotNumber >= 0.0)
			|| SlotNumber >= static_cast<double>(Maho::ProjectImport::KVertexAuxSlotCount))
		{
			continue;
		}
		Maho::FProjectVertexSlotBinding Binding;
		Binding.SlotIndex = static_cast<std::uint8_t>(SlotNumber);
		(void)Node.GetStringAny({ "gltfAttribute", "attribute", "gltfAttributeName" }, Binding.GltfAttribute);
		if (Binding.GltfAttribute.empty())
		{
			continue;
		}
		(void)Node.GetStringAny({ "roleType", "role", "semantic" }, Binding.RoleType);
		(void)Node.GetStringAny({ "interpolationType", "interpolation" }, Binding.InterpolationType);
		(void)Node.GetStringAny({ "transformType", "transform" }, Binding.TransformType);
		bool bAlreadyBound = false;
		for (const Maho::FProjectVertexSlotBinding& Existing : Out)
		{
			if (Existing.SlotIndex == Binding.SlotIndex)
			{
				bAlreadyBound = true;
				break;
			}
		}
		if (bAlreadyBound)
		{
			continue;
		}
		Out.push_back(std::move(Binding));
	}
}

/// @brief Reads one material `uint8` generic-slot binding in the domain `0..3` plus the `0xFF` sentinel.
///
/// Anything else (negative, non-integral, past the last slot) is NOT clamped into range: it falls back to
/// the field's own default, because "slot 7 of a 4-slot asset" is a compiler bug the importer must not turn
/// into a silent alias for slot 3.
[[nodiscard]] std::uint8_t ReadAuxSlotBinding(const MahoProjectImportJson::FJsonValue& Node,
	std::initializer_list<std::string_view> Keys, std::uint8_t DefaultValue)
{
	double     SlotNumber = 0.0;
	bool       bHasSlot   = false;
	for (const std::string_view Key : Keys)
	{
		if (Node.GetNumber(Key, SlotNumber))
		{
			bHasSlot = true;
			break;
		}
	}
	if (!bHasSlot || !std::isfinite(SlotNumber) || SlotNumber < 0.0)
	{
		return DefaultValue;
	}
	if (SlotNumber == static_cast<double>(Maho::ProjectImport::KUnboundVertexAuxSlot))
	{
		return Maho::ProjectImport::KUnboundVertexAuxSlot;
	}
	if (SlotNumber < static_cast<double>(Maho::ProjectImport::KVertexAuxSlotCount))
	{
		return static_cast<std::uint8_t>(SlotNumber);
	}
	return DefaultValue;
}

/// @brief Parses ONE `instances[]`-shaped array into `Out` (the parser of BOTH instance lists).
///
/// `instances[]` and `skeletalInstances[]` are the same record shape -- a world transform, a `meshId`, a
/// material-slot list and the shadow / mirror hints -- so they are read by ONE function. What differs is
/// POLICY, and it is the caller's: a skeletal instance is a capability this build does not have, so it is
/// reported as unsupported instead of being parsed into a static-looking record.
///
/// SECTION 5 CONTRACT (this is the whole point of this function's shape): a record that is unreadable, of
/// the wrong JSON type, missing its `meshId` or carrying an empty one is NOT silently dropped. The RAW ARRAY
/// INDEX and the owning record's id are recorded in `Out.Diagnostics` first, and only then is the record
/// kept out of the spawn list. Filtering before reporting is exactly the defect that let a bundle with 33
/// cleared `meshId`s import as a "successful" empty world.
///
/// @param Array        The array node (may be `nullptr`: an absent list parses to nothing).
/// @param ArrayName    The document key the array came from (`"instances"` / `"skeletalInstances"`).
/// @param ReferenceType What a record of this array IS (for the diagnostic).
/// @param MeshBackdropById `meshId -> meshes[].isBackdrop`, the map the instance-level flag inherits from.
/// @param Diagnostics  The report the raw-index diagnostics are appended to.
void ParseInstanceArray(const MahoProjectImportJson::FJsonValue* Array, std::string_view ArrayName,
	Maho::EProjectAssetReferenceType ReferenceType,
	const std::unordered_map<std::string, bool>& MeshBackdropById,
	std::vector<Maho::FProjectInstanceDesc>& Out, Maho::FProjectAssetDiagnostics& Diagnostics)
{
	if (Array == nullptr || !Array->IsArray())
	{
		return;
	}
	Out.reserve(Array->Items.size());
	const auto Report = [&Diagnostics, ArrayName, ReferenceType](Maho::EProjectImportValidationType Validation,
		const std::string& OwnerId, std::uint32_t RecordIndex, std::string Reason)
	{
		Maho::FProjectAssetDiagnostic Diagnostic;
		Diagnostic.ReferenceType  = ReferenceType;
		Diagnostic.StageType      = Maho::EProjectImportStageType::ValidateStructure;
		Diagnostic.ValidationType = Validation;
		Diagnostic.bRequired      = true;
		// The array/index locator is the one fact that survives any later filtering, so it is always
		// recorded; a record that carries its own id is named by that id in addition.
		Diagnostic.OwnerId     = OwnerId.empty()
			? (std::string(ArrayName) + "[" + std::to_string(RecordIndex) + "]")
			: OwnerId;
		Diagnostic.RecordIndex = RecordIndex;
		Diagnostic.Reason      = std::move(Reason);
		Diagnostics.Add(std::move(Diagnostic));
	};
	for (std::size_t Ordinal = 0; Ordinal < Array->Items.size(); ++Ordinal)
	{
		const MahoProjectImportJson::FJsonValue& Node = Array->Items[Ordinal];
		const std::uint32_t RecordIndex = static_cast<std::uint32_t>(Ordinal);
		if (!Node.IsObject())
		{
			Report(Maho::EProjectImportValidationType::MalformedRecord, {}, RecordIndex,
				"'" + std::string(ArrayName) + "' element " + std::to_string(RecordIndex)
					+ " is not an object; an instance record must be a JSON object");
			continue;
		}
		Maho::FProjectInstanceDesc Instance;
		(void)Node.GetStringAny({ "meshId", "mesh" }, Instance.MeshId);
		(void)Node.GetStringAny({ "name", "displayName" }, Instance.Name);
		(void)Node.GetStringAny({ "region", "regionName" }, Instance.Region);
		// ── T08: the PERSISTENT identity, read verbatim ─────────────────────────────────────────
		//
		// `instanceId` is the field the exporting project allocates; `entityId` is the historical spelling
		// older bundles carry for the same thing, so it is the documented fallback and nothing else is
		// consulted. The value is COPIED, never trimmed, lower-cased or re-hashed: an identity is domain
		// data, and a normalisation here would make the importer's namespace disagree with the project's.
		//
		// An absent (or empty) id is the backward-compatible "this bundle predates identities" state --
		// such an instance gets no persistent GUID at all. Guessing one from `name` or from the array
		// index is exactly the failure this field exists to remove, so it is deliberately not done.
		(void)Node.GetStringAny({ "instanceId", "entityId" }, Instance.InstanceId);
		(void)ReadStringArray(Node.Find("materialIds"), Instance.MaterialIds);

		// ── The REQUIRED reference: `meshId` ──────────────────────────────────────────────────────
		//
		// Report FIRST (with the raw index), keep or drop SECOND. A missing key and an empty string are
		// different diagnostics on purpose: `"meshId": ""` is a writer that meant to name a mesh and lost
		// it, while an absent key is a writer that never had the concept -- an operator fixes those two
		// differently, and a test asserts on the exact type.
		const MahoProjectImportJson::FJsonValue* MeshIdNode = Node.FindAny({ "meshId", "mesh" });
		if (Instance.MeshId.empty())
		{
			const bool bKeyPresent = MeshIdNode != nullptr;
			Report(bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
							   : Maho::EProjectImportValidationType::MissingField,
				Instance.InstanceId, RecordIndex,
				"'" + std::string(ArrayName) + "' element " + std::to_string(RecordIndex)
					+ (Instance.Name.empty() ? std::string() : (" ('" + Instance.Name + "')"))
					+ (bKeyPresent ? " carries an EMPTY meshId" : " carries NO meshId")
					+ "; an instance that names no mesh cannot be imported");
			continue;
		}
		// ── The RESOLVED world-geometry flag (mesh default, instance override) ────────────────────
		//
		// `meshes[]` is parsed BEFORE the instance arrays (see `ParseWorldManifest`), so the backdrop
		// statement an instance inherits is available here without a second pass over the document. An
		// instance that states its own `isBackdrop` wins over the mesh record, which is what a placed actor
		// with its own profile means.
		if (const auto Inherited = MeshBackdropById.find(Instance.MeshId);
			Inherited != MeshBackdropById.end())
		{
			Instance.bBackdrop = Inherited->second;
		}
		bool bInstanceBackdrop = false;
		if (Node.GetBool("isBackdrop", bInstanceBackdrop))
		{
			Instance.bBackdrop = bInstanceBackdrop;
		}
		if (const MahoProjectImportJson::FJsonValue* Position = Node.Find("position");
			Position != nullptr)
		{
			Instance.Position = ReadVectorArray(Position);
		}
		else if (const MahoProjectImportJson::FJsonValue* Translation = Node.Find("translation");
			Translation != nullptr)
		{
			Instance.Position = ReadVectorArray(Translation);
		}
		// The converter writes RADIANS in `rotationEuler` (the ECS component's own unit), which is
		// why the field name is honoured verbatim instead of being re-read as degrees.
		Instance.RotationEuler = ReadVectorArray(Node.Find("rotationEuler"));
		if (const MahoProjectImportJson::FJsonValue* Scale = Node.Find("scale"); Scale != nullptr)
		{
			Instance.Scale = ReadVectorArray(Scale, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			if (Instance.Scale.X == 0.0f && Instance.Scale.Y == 0.0f && Instance.Scale.Z == 0.0f)
			{
				Instance.Scale = Maho::FVec3{ 1.0f, 1.0f, 1.0f };
			}
		}
		bool bCastShadow = true;
		(void)Node.GetBool("castShadow", bCastShadow);
		Instance.bCastShadow = bCastShadow;
		// ── The editor white-box flag, CONSUMED and never re-decided ─────────────────────────────
		//
		// `isBlockout` is the Bundle's explicit boolean: the exporter derived it from the actor's
		// DataLayers (an instance whose every layer starts with the `Unloaded` initial runtime state is
		// draft geometry, `UDataLayerInstance::GetInitialRuntimeState()` --
		// `Engine/Source/Runtime/Engine/Public/WorldPartition/DataLayer/DataLayerInstance.h:192`), and
		// `converter/world_emitter.mjs` only transports it. This parser does not re-derive the same flag
		// from a SECOND material-name token list: one criterion, one implementation, so the importer and
		// the converter cannot disagree about the same asset. An absent key means an older Bundle that
		// carries no such information: nothing is hidden, and nothing is guessed.
		bool bBlockout = false;
		(void)Node.GetBool("isBlockout", bBlockout);
		Instance.bBlockout = bBlockout;
		Out.push_back(std::move(Instance));
	}
}

/// @brief Records one MANIFEST-level failure (the document itself, before any record was readable).
///
/// A file that cannot be found / read / parsed is still a structured diagnostic, not a bare string: the
/// report is the ONLY thing a host prints, so "which stage failed" must be in it for every failure, not
/// merely for the ones that happened to reach the per-record checks.
void ReportManifestFailure(Maho::FProjectManifest& Out, Maho::EProjectImportStageType StageType,
	Maho::EProjectImportValidationType ValidationType, std::string Reason)
{
	Maho::FProjectAssetDiagnostic Diagnostic;
	Diagnostic.ReferenceType  = Maho::EProjectAssetReferenceType::Manifest;
	Diagnostic.StageType      = StageType;
	Diagnostic.ValidationType = ValidationType;
	Diagnostic.bRequired      = true;
	Diagnostic.OwnerId        = "world_scene_manifest.json";
	Diagnostic.Reason         = std::move(Reason);
	Out.AssetDiagnostics.Add(std::move(Diagnostic));
}

} // namespace

/// @brief Parses `world_scene_manifest.json` from `ProjectDir` (recursively searched).
[[nodiscard]] bool FProjectImporterModule::ParseWorldManifest(const std::filesystem::path& ProjectDir,
	Maho::FProjectManifest& Out, std::string* OutError, FRenderManifestSource* Source)
{
	Out = Maho::FProjectManifest{};
	std::filesystem::path ManifestPath = FindManifestFile(ProjectDir);
	if (Source && !ManifestPath.empty())
	{
		std::filesystem::path Canonical;
		if (!ResolveRenderInput(ProjectDir, ManifestPath, Canonical, Source->Read.RelativePath))
		{
			if (OutError) *OutError = "manifest is outside the native project directory";
			return false;
		}
		ManifestPath = std::move(Canonical);
	}
	if (ManifestPath.empty())
	{
		const std::string Reason = "no world_scene_manifest.json found under '" + ToUtf8Text(ProjectDir) + "'";
		ReportManifestFailure(Out, Maho::EProjectImportStageType::Locate,
			Maho::EProjectImportValidationType::UnreadableFile, Reason);
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	}
	std::string Text;
	if (!ReadTextFile(ManifestPath, Text))
	{
		const std::string Reason = "world_scene_manifest.json could not be read";
		ReportManifestFailure(Out, Maho::EProjectImportStageType::Parse,
			Maho::EProjectImportValidationType::UnreadableFile, Reason);
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	}
	MahoProjectImportJson::FJsonValue Root;
	std::string                             ParseError;
	if (!MahoProjectImportJson::Parse(Text, Root, &ParseError, Source != nullptr) || !Root.IsObject())
	{
		const std::string Reason = "world_scene_manifest.json is not a valid JSON object: " + ParseError;
		ReportManifestFailure(Out, Maho::EProjectImportStageType::Parse,
			Maho::EProjectImportValidationType::CorruptFile, Reason);
		if (OutError != nullptr)
		{
			*OutError = Reason;
		}
		return false;
	}

	Out.ManifestPath = ToUtf8Text(ManifestPath);
	Out.ProjectDir   = ToUtf8Text(ProjectDir);
	(void)Root.GetStringAny({ "worldName", "name" }, Out.WorldName);
	(void)Root.GetStringAny({ "sourceEngine", "engine" }, Out.SourceEngine);
	Out.BoundsMin = ReadVectorArray(Root.Find("worldBoundsMin"));
	Out.BoundsMax = ReadVectorArray(Root.Find("worldBoundsMax"));

	// ── the structural-report helpers (the only writers of `Out.AssetDiagnostics` in this file) ────
	//
	// Each of them records the RAW array index and keeps the required-check counters in step, so the
	// report can never claim "0 failures" after a `continue` dropped a record.
	const auto Report = [&Out](Maho::EProjectAssetReferenceType ReferenceType,
		Maho::EProjectImportValidationType ValidationType, std::string AssetId, std::string OwnerId,
		std::uint32_t RecordIndex, std::string Reason)
	{
		Maho::FProjectAssetDiagnostic Diagnostic;
		Diagnostic.ReferenceType  = ReferenceType;
		Diagnostic.StageType      = Maho::EProjectImportStageType::ValidateStructure;
		Diagnostic.ValidationType = ValidationType;
		Diagnostic.bRequired      = true;
		Diagnostic.AssetId        = std::move(AssetId);
		Diagnostic.OwnerId        = std::move(OwnerId);
		Diagnostic.RecordIndex    = RecordIndex;
		Diagnostic.Reason         = std::move(Reason);
		Out.AssetDiagnostics.Add(std::move(Diagnostic));
	};

	/// @brief Returns the named collection when it is a JSON array, records a diagnostic when it is not.
	///
	/// A PRESENT field of the wrong JSON type is a hard structural failure, never an absent one: reading an
	/// object where the schema declares an array as "no instances" is exactly how a broken bundle used to
	/// import as a legal empty world.
	const auto RequireArray = [&Root, &Report](std::string_view Key,
		Maho::EProjectAssetReferenceType ReferenceType) -> const MahoProjectImportJson::FJsonValue*
	{
		if (const MahoProjectImportJson::FJsonValue* Node = Root.Find(Key); Node != nullptr)
		{
			if (!Node->IsArray())
			{
				Report(ReferenceType, Maho::EProjectImportValidationType::WrongFieldType, std::string(Key),
					{}, 0, "'" + std::string(Key) + "' is present but is not a JSON ARRAY; the schema "
						"declares an array, so the document is refused instead of read as an empty list");
				return nullptr;
			}
			return Node;
		}
		return nullptr; // absent is legal: every collection in the manifest is optional
	};

	// A record locator that survives every later filter: `meshes[3]` is the form an operator can act on.
	const auto Locate = [](std::string_view Array, std::uint32_t Index)
	{
		return std::string(Array) + "[" + std::to_string(Index) + "]";
	};

	if (const MahoProjectImportJson::FJsonValue* Meshes = RequireArray("meshes",
			Maho::EProjectAssetReferenceType::Mesh))
	{
		Out.Meshes.reserve(Meshes->Items.size());
		std::unordered_set<std::string> SeenMeshIds;
		for (std::size_t Ordinal = 0; Ordinal < Meshes->Items.size(); ++Ordinal)
		{
			const std::uint32_t                        Index = static_cast<std::uint32_t>(Ordinal);
			const MahoProjectImportJson::FJsonValue& Node  = Meshes->Items[Ordinal];
			if (!Node.IsObject())
			{
				Report(Maho::EProjectAssetReferenceType::Mesh,
					Maho::EProjectImportValidationType::MalformedRecord, {}, Locate("meshes", Index), Index,
					"a 'meshes' element is not an object; a mesh record must be a JSON object");
				continue;
			}
			Maho::FProjectMeshDesc Mesh;
			(void)Node.GetStringAny({ "meshId", "id" }, Mesh.MeshId);
			(void)Node.GetStringAny({ "glbPath", "relativePath", "path" }, Mesh.GlbPath);
			(void)Node.GetStringAny({ "meshName", "name" }, Mesh.Name);
			// `isBackdrop` states "this mesh is never world geometry" (a sky dome, a cloud shell). It is
			// CONSUMED as the boolean the pipeline authored; `ManifestParser` never re-derives it from a name.
			bool bBackdrop = false;
			if (Node.GetBool("isBackdrop", bBackdrop))
			{
				Mesh.bBackdrop = bBackdrop;
			}
			// The DCC's own attribute -> generic-slot mapping, carried verbatim (see `FProjectVertexSlotBinding`).
			ParseVertexSlotBindings(Node, Mesh.VertexSlotBindings);

			// The TWO required keys of a mesh record, reported before the record can be filtered out.
			if (Mesh.MeshId.empty())
			{
				const bool bKeyPresent = Node.FindAny({ "meshId", "id" }) != nullptr;
				Report(Maho::EProjectAssetReferenceType::Mesh,
					bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
								: Maho::EProjectImportValidationType::MissingField,
					{}, Locate("meshes", Index), Index,
					"a mesh record" + std::string(bKeyPresent ? " carries an EMPTY meshId"
															  : " carries NO meshId")
						+ "; nothing can reference a mesh that names no id");
				continue;
			}
			if (Mesh.GlbPath.empty())
			{
				const bool bKeyPresent = Node.FindAny({ "glbPath", "relativePath", "path" }) != nullptr;
				Report(Maho::EProjectAssetReferenceType::Mesh,
					bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
								: Maho::EProjectImportValidationType::MissingField,
					Mesh.MeshId, Locate("meshes", Index), Index,
					"mesh '" + Mesh.MeshId + "'"
						+ (bKeyPresent ? " carries an EMPTY glbPath" : " carries NO glbPath")
						+ "; a mesh record must name the .glb it was compiled from");
				continue;
			}
			if (!SeenMeshIds.insert(Mesh.MeshId).second)
			{
				Report(Maho::EProjectAssetReferenceType::Mesh,
					Maho::EProjectImportValidationType::DuplicateId, Mesh.MeshId, Locate("meshes", Index),
					Index,
					"mesh id '" + Mesh.MeshId
						+ "' is declared more than once; an id may name exactly ONE mesh record");
				continue;
			}
			Out.AssetDiagnostics.CountPassedRequired();
			Out.Meshes.push_back(std::move(Mesh));
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Textures = RequireArray("textures",
			Maho::EProjectAssetReferenceType::Texture))
	{
		Out.Textures.reserve(Textures->Items.size());
		std::unordered_set<std::string> SeenTextureIds;
		for (std::size_t Ordinal = 0; Ordinal < Textures->Items.size(); ++Ordinal)
		{
			const std::uint32_t                        Index = static_cast<std::uint32_t>(Ordinal);
			const MahoProjectImportJson::FJsonValue& Node  = Textures->Items[Ordinal];
			if (!Node.IsObject())
			{
				Report(Maho::EProjectAssetReferenceType::Texture,
					Maho::EProjectImportValidationType::MalformedRecord, {}, Locate("textures", Index),
					Index, "a 'textures' element is not an object; a texture record must be a JSON object");
				continue;
			}
			Maho::FProjectTextureDesc Texture;
			(void)Node.GetStringAny({ "textureId", "id" }, Texture.TextureId);
			(void)Node.GetStringAny({ "pngPath", "relativePath", "path" }, Texture.PngPath);
			(void)Node.GetBool("srgb", Texture.bSrgb);
			(void)Node.GetBool("isNormalMap", Texture.bNormalMap);
			if (Texture.TextureId.empty())
			{
				const bool bKeyPresent = Node.FindAny({ "textureId", "id" }) != nullptr;
				Report(Maho::EProjectAssetReferenceType::Texture,
					bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
								: Maho::EProjectImportValidationType::MissingField,
					{}, Locate("textures", Index), Index,
					"a texture record" + std::string(bKeyPresent ? " carries an EMPTY textureId"
																: " carries NO textureId")
						+ "; a material could never bind it");
				continue;
			}
			if (Texture.PngPath.empty())
			{
				const bool bKeyPresent = Node.FindAny({ "pngPath", "relativePath", "path" }) != nullptr;
				Report(Maho::EProjectAssetReferenceType::Texture,
					bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
								: Maho::EProjectImportValidationType::MissingField,
					Texture.TextureId, Locate("textures", Index), Index,
					"texture '" + Texture.TextureId
						+ (bKeyPresent ? " carries an EMPTY pngPath" : " carries NO pngPath")
						+ "; a texture record must name the .png it was exported to");
				continue;
			}
			if (!SeenTextureIds.insert(Texture.TextureId).second)
			{
				Report(Maho::EProjectAssetReferenceType::Texture,
					Maho::EProjectImportValidationType::DuplicateId, Texture.TextureId,
					Locate("textures", Index), Index,
					"texture id '" + Texture.TextureId
						+ "' is declared more than once; an id may name exactly ONE texture record");
				continue;
			}
			Out.AssetDiagnostics.CountPassedRequired();
			Out.Textures.push_back(std::move(Texture));
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Materials = RequireArray("materials",
			Maho::EProjectAssetReferenceType::Material))
	{
		Out.Materials.reserve(Materials->Items.size());
		std::unordered_set<std::string> SeenMaterialIds;
		for (std::size_t Ordinal = 0; Ordinal < Materials->Items.size(); ++Ordinal)
		{
			const std::uint32_t                        MaterialIndex = static_cast<std::uint32_t>(Ordinal);
			const MahoProjectImportJson::FJsonValue& Node = Materials->Items[Ordinal];
			if (!Node.IsObject())
			{
				Report(Maho::EProjectAssetReferenceType::Material,
					Maho::EProjectImportValidationType::MalformedRecord, {},
					Locate("materials", MaterialIndex), MaterialIndex,
					"a 'materials' element is not an object; a material record must be a JSON object");
				continue;
			}
			Maho::FProjectMaterialDesc Material;
			(void)Node.GetStringAny({ "materialId", "id" }, Material.MaterialId);
			(void)Node.GetStringAny({ "materialName", "name" }, Material.Name);
			Material.BaseColor = ReadVector4Array(Node.Find("baseColorFactor"),
				Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f });
			(void)Node.GetFloat("roughnessFactor", Material.Roughness);
			(void)Node.GetFloat("metallicFactor", Material.Metallic);
			Material.Emissive = ReadVectorArray(Node.Find("emissiveFactor"));
			(void)Node.GetStringAny({ "albedoTextureId", "baseColorTextureId" }, Material.AlbedoTextureId);
			(void)Node.GetStringAny({ "normalTextureId", "normalMapTextureId" }, Material.NormalTextureId);
			(void)Node.GetStringAny({ "ormTextureId", "roughnessMetallicTextureId",
				"metallicRoughnessTextureId" }, Material.OrmTextureId);
			// ── Gap #1 / 1.2: the SEPARATE R / M / AO maps. A UE material may author its three ORM channels as
			//    three independent textures instead of one packed `_ORM` map; treating those ids as "no ORM at
			//    all" dropped a whole class of surfaces back onto the scalar factors (every metal part became
			//    flat dielectric paint). The loader composes one engine ORM texture from whatever subset exists
			//    (see `WorldAssets.cpp`), so parsing them here is what makes that path reachable at all.
			(void)Node.GetStringAny({ "roughnessTextureId", "roughnessMapTextureId", "roughness" },
				Material.RoughnessTextureId);
			(void)Node.GetStringAny({ "metallicTextureId", "metallicMapTextureId", "metalnessTextureId" },
				Material.MetallicTextureId);
			(void)Node.GetStringAny({ "ambientOcclusionTextureId", "aoTextureId", "occlusionTextureId" },
				Material.AmbientOcclusionTextureId);
			// ── 3A-3 / F3: the EMISSIVE MAP + its level. Both are optional; an absent pair reproduces the
			//    pre-F3 factor-only surface, and `emissiveIntensity` defaults to the `1.0` the old loader
			//    hard-coded, so a bundle that carries neither loads byte-identically.
			(void)Node.GetStringAny({ "emissiveTextureId", "emissiveMapTextureId" },
				Material.EmissiveTextureId);
			(void)Node.GetFloat("emissiveIntensity", Material.EmissiveIntensity);
			// ── The SHADING MODEL surface. Every field is optional and every default reproduces the
			//    physical surface, so an older bundle (which carried none of them) still loads.
			std::string ShadingModel;
			if (Node.GetStringAny({ "shadingModelType", "shadingModel", "shadingModelName" }, ShadingModel))
			{
				Material.ShadingModelType = ParseShadingModelType(ShadingModel);
			}
			std::string BlendMode;
			if (Node.GetStringAny({ "blendModeType", "blendMode" }, BlendMode))
			{
				Material.BlendModeType = ParseBlendModeType(BlendMode);
				// The multiplicative decal recipe (`ERHIBlendModeType::Modulate`, `DstColor / Zero`). Kept as a
				// FLAG in addition to the translucency ordinal: the decal pass picks that PSO and the
				// `GD_DECAL_MODULATE` fragment variant from it.
				Material.bModulate = IsModulateBlendName(BlendMode);
			}
			// ── The compiler's OWN surface semantics + generic slot bindings (native fields) ───────────────
			//
			// These replace three name-based guess tables: `semanticSurfaceType` is the surface the author
			// chose (the DCC's own surface semantics), `rampTextureId` is the toon LUT
			// the look-dev pass baked, and the three slot indices say which generic vertex stream this
			// material reads -- `0xFF` meaning NONE, which is what stops `COLOR_0` semantic masks from being
			// multiplied into every albedo. An absent field keeps the field's own default, i.e. a bundle that
			// predates them reads exactly as before.
			(void)Node.GetStringAny({ "semanticSurfaceType" }, Material.SemanticSurfaceType);
			(void)Node.GetStringAny({ "rampTextureId", "rampLutTextureId" }, Material.RampTextureId);
			Material.VertexTintSlot = ReadAuxSlotBinding(Node, { "vertexTintSlot", "vertexColorSlot" },
				Material.VertexTintSlot);
			Material.bTangentSlotAuthored = Node.Find("tangentSlot") != nullptr;
			Material.TangentSlot = ReadAuxSlotBinding(Node, { "tangentSlot" }, Material.TangentSlot);
			Material.OutlineNormalSlot = ReadAuxSlotBinding(Node, { "outlineNormalSlot" },
				Material.OutlineNormalSlot);
			(void)Node.GetFloat("alphaCutoff", Material.AlphaCutoff);
			// ── W3-R3-R1 (round 4): the DECAL-surface fields live on the MATERIAL ─────────────────────
			//
			// The exporter writes `uvSubRect` (the atlas cell the material instance selects) and
			// `opacityLevel` (the decal master's strength) into `materials[]`, NOT into `decals[]`: the
			// converted factory has 75 materials with a sub-rect and 9 with a strength, and ZERO decals
			// with either. Reading them only from `decals[]` (as the previous revision did) left every
			// one of the 1 704 decals on the whole atlas at strength 1 -- the 4x4 sign sheet and the
			// wrong-quadrant dirt stains. Both are read here and inherited by the decal.
			if (const MahoProjectImportJson::FJsonValue* UvRect = Node.Find("uvSubRect"); UvRect != nullptr)
			{
				const Maho::FVec4 Rect = ReadVector4Array(UvRect,
					Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f });
				const bool bUsable = (std::fabs(Rect.Z) > 1.0e-6f) && (std::fabs(Rect.W) > 1.0e-6f);
				Material.UvSubRect = bUsable ? Rect : Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f };
			}
			double MaterialOpacityLevel = 1.0;
			if (Node.GetNumber("opacityLevel", MaterialOpacityLevel))
			{
				Material.OpacityLevel = static_cast<float>((std::max)(MaterialOpacityLevel, 0.0));
			}
			// Gap #1 / 1.2: `twoSided` (UE's `Two Sided` material flag). It is a BOOLEAN on the manifest and it
			// has to reach the fragment stage, because a two-sided surface drawn from behind interpolates the
			// FRONT face's normal: without the back-face flip every leaf card, curtain and fence renders as a
			// black silhouette against the sky.
			bool bTwoSided = false;
			(void)Node.GetBool("twoSided", bTwoSided);
			if (!bTwoSided)
			{
				// The converter spells the same fact `two_sided` / `isTwoSided` in some revisions; a manifest is
				// author data, so all three spellings are honoured rather than silently ignored.
				(void)Node.GetBool("two_sided", bTwoSided);
			}
			if (!bTwoSided)
			{
				(void)Node.GetBool("isTwoSided", bTwoSided);
			}
			Material.bTwoSided = bTwoSided;
			// ── Gap #1 / 1.3: the converted `.mmat` / `.mmatinst` sibling files. Absolute-under-the-project paths
			//    (the converter writes them beside the payloads); the importer resolves them against `ProjectDir`
			//    through the same `ResolveProjectPath` every other path field uses.
			(void)Node.GetStringAny({ "mmatPath", "masterMaterialPath", "mmat" }, Material.MmatPath);
			(void)Node.GetStringAny({ "mmatinstPath", "materialInstancePath", "mmatinst" },
				Material.MmatInstPath);
			if (const MahoProjectImportJson::FJsonValue* Tint = Node.Find("shadowTint"); Tint != nullptr)
			{
				Material.ShadowTint = ReadVectorArray(Tint, Maho::FVec3{ 0.32f, 0.36f, 0.46f });
			}
			(void)Node.GetFloat("directLightScale", Material.DirectLightScale);
			(void)Node.GetFloat("shadowDirectLightScale", Material.ShadowDirectLightScale);
			(void)Node.GetFloat("toonRampHardness", Material.ToonRampHardness);
			if (const MahoProjectImportJson::FJsonValue* Tiling = Node.Find("uvTiling"); Tiling != nullptr)
			{
				const Maho::FVec3 TilingVector = ReadVectorArray(Tiling, Maho::FVec3{ 1.0f, 1.0f, 0.0f });
				Material.UvTiling = Maho::FVec2{ TilingVector.X, TilingVector.Y };
			}
			bool bBlockoutMaterial = false;
			if (Node.GetBool("isBlockoutMaterial", bBlockoutMaterial))
			{
				// CONSUME the flag as-is; the blockout material rule is authored upstream by the asset
				// pipeline (MahoStudio) and applied exactly once, there.
				Material.bBlockoutMaterial = bBlockoutMaterial;
			}

			Material.Roughness = ClampFloat(Material.Roughness, 0.02f, 1.0f);
			Material.Metallic  = ClampFloat(Material.Metallic, 0.0f, 1.0f);
			Material.AlphaCutoff = ClampFloat(Material.AlphaCutoff, 0.0f, 1.0f);
			Material.DirectLightScale = ClampFloat(Material.DirectLightScale, 0.0f, 8.0f);
			Material.ShadowDirectLightScale = ClampFloat(Material.ShadowDirectLightScale, 0.0f, 1.0f);
			Material.ToonRampHardness = ClampFloat(Material.ToonRampHardness, 0.05f, 8.0f);
			// F3: the emissive level is an HDR multiplier on top of a tone-mapped frame, so it is clamped
			// into `[0, 512]`: `0` is a legal "load the map, emit nothing", and 512 keeps a corrupt
			// manifest from turning one lamp into a full-frame white clip.
			Material.EmissiveIntensity = ClampFloat(Material.EmissiveIntensity, 0.0f, 512.0f);
			// A zero / negative tiling would collapse every texel of the surface onto one point, so it is
			// replaced by the neutral 1 rather than silently multiplying the UVs by nothing.
			if (!(Material.UvTiling.X > 0.0f))
			{
				Material.UvTiling.X = 1.0f;
			}
			if (!(Material.UvTiling.Y > 0.0f))
			{
				Material.UvTiling.Y = 1.0f;
			}
			// The material's required `materialId`, reported before the record can be filtered out.
			if (Material.MaterialId.empty())
			{
				const bool bKeyPresent = Node.FindAny({ "materialId", "id" }) != nullptr;
				Report(Maho::EProjectAssetReferenceType::Material,
					bKeyPresent ? Maho::EProjectImportValidationType::EmptyField
								: Maho::EProjectImportValidationType::MissingField,
					{}, Locate("materials", MaterialIndex), MaterialIndex,
					"a material record"
						+ std::string(bKeyPresent ? " carries an EMPTY materialId"
												  : " carries NO materialId")
						+ "; an instance slot could never bind it");
				continue;
			}
			if (!SeenMaterialIds.insert(Material.MaterialId).second)
			{
				Report(Maho::EProjectAssetReferenceType::Material,
					Maho::EProjectImportValidationType::DuplicateId, Material.MaterialId,
					Locate("materials", MaterialIndex), MaterialIndex,
					"material id '" + Material.MaterialId
						+ "' is declared more than once; an id may name exactly ONE material record");
				continue;
			}
			Out.AssetDiagnostics.CountPassedRequired();
			Out.Materials.push_back(std::move(Material));
		}
	}

	// ── The TWO instance arrays are read by ONE parser (see `ParseInstanceArray`) ────────────────────
	//
	// `meshes[]` is parsed ABOVE (before every instance array), so the backdrop statement an instance
	// inherits is available here without a second pass over the document.
	std::unordered_map<std::string, bool> MeshBackdropById;
	MeshBackdropById.reserve(Out.Meshes.size() * 2u + 1u);
	for (const Maho::FProjectMeshDesc& Mesh : Out.Meshes)
	{
		MeshBackdropById.emplace(Mesh.MeshId, Mesh.bBackdrop);
	}
	ParseInstanceArray(RequireArray("instances", Maho::EProjectAssetReferenceType::Instance), "instances",
		Maho::EProjectAssetReferenceType::Instance, MeshBackdropById, Out.Instances,
		Out.AssetDiagnostics);
	ParseInstanceArray(RequireArray("skeletalInstances", Maho::EProjectAssetReferenceType::SkeletalInstance),
		"skeletalInstances", Maho::EProjectAssetReferenceType::SkeletalInstance, MeshBackdropById,
		Out.SkeletalInstances, Out.AssetDiagnostics);

	// ── The SkeletalInstance CAPABILITY REFUSAL that replaces silent support ───────────────────────
	//
	// This build has no skeletal runtime: a bind-pose `.glb` is ordinary geometry, but a real skinned
	// instance (a skeleton, a clip, a pose that changes every frame) cannot be drawn here. A manifest that
	// DECLARES skeletal instances is therefore refused with one honest diagnostic per entry -- the
	// alternative is what used to happen: the array was parsed, the entries spawned as static meshes, and
	// the report claimed success while the object was wrong.
	for (std::size_t Ordinal = 0; Ordinal < Out.SkeletalInstances.size(); ++Ordinal)
	{
		Report(Maho::EProjectAssetReferenceType::SkeletalInstance,
			Maho::EProjectImportValidationType::UnsupportedCapability, Out.SkeletalInstances[Ordinal].MeshId,
			Out.SkeletalInstances[Ordinal].InstanceId.empty()
				? Locate("skeletalInstances", static_cast<std::uint32_t>(Ordinal))
				: Out.SkeletalInstances[Ordinal].InstanceId,
			static_cast<std::uint32_t>(Ordinal),
			"skeletalInstances[" + std::to_string(Ordinal) + "] declares a skeletal object (mesh '"
				+ Out.SkeletalInstances[Ordinal].MeshId
				+ "') but this build has no skeletal runtime capability, so the reference cannot be "
				  "honoured (it is refused instead of being spawned as a static mesh)");
	}

	// ── The cross-reference closure: every id an instance names must be DECLARED ──────────────────
	//
	// This runs on the PARSED lists (each record already passed its own required-key check), and it is the
	// join that a downstream stage used to discover far too late -- a dangling `meshId` produced "0
	// entities" and a successful import, which is the "the level is empty and nobody said why" report.
	{
		std::unordered_set<std::string> MaterialIds;
		MaterialIds.reserve(Out.Materials.size() * 2u + 1u);
		for (const Maho::FProjectMaterialDesc& Material : Out.Materials)
		{
			MaterialIds.insert(Material.MaterialId);
		}
		std::unordered_set<std::string> MeshIds;
		MeshIds.reserve(Out.Meshes.size() * 2u + 1u);
		for (const Maho::FProjectMeshDesc& Mesh : Out.Meshes)
		{
			MeshIds.insert(Mesh.MeshId);
		}
		const auto CheckInstanceReferences = [&](std::vector<Maho::FProjectInstanceDesc>& Instances,
			std::string_view ArrayName, Maho::EProjectAssetReferenceType ReferenceType)
		{
			for (std::size_t Ordinal = 0; Ordinal < Instances.size(); ++Ordinal)
			{
				const Maho::FProjectInstanceDesc& Instance = Instances[Ordinal];
				const std::uint32_t Index = static_cast<std::uint32_t>(Ordinal);
				if (MeshIds.find(Instance.MeshId) == MeshIds.end())
				{
					Report(ReferenceType, Maho::EProjectImportValidationType::DanglingReference,
						Instance.MeshId,
						Instance.InstanceId.empty() ? Locate(ArrayName, Index) : Instance.InstanceId, Index,
						std::string(ArrayName) + "[" + std::to_string(Index) + "] (instance '"
							+ Instance.InstanceId + "') names meshId '" + Instance.MeshId
							+ "' that 'meshes' does not declare");
					continue;
				}
				for (const std::string& MaterialId : Instance.MaterialIds)
				{
					if (!MaterialId.empty() && MaterialIds.find(MaterialId) == MaterialIds.end())
					{
						Report(ReferenceType, Maho::EProjectImportValidationType::DanglingReference,
							MaterialId,
							Instance.InstanceId.empty() ? Locate(ArrayName, Index) : Instance.InstanceId,
							Index,
							std::string(ArrayName) + "[" + std::to_string(Index) + "] (instance '"
								+ Instance.InstanceId + "') binds materialId '" + MaterialId
								+ "' that 'materials' does not declare");
					}
				}
			}
		};
		CheckInstanceReferences(Out.Instances, "instances", Maho::EProjectAssetReferenceType::Instance);
		CheckInstanceReferences(Out.SkeletalInstances, "skeletalInstances",
			Maho::EProjectAssetReferenceType::SkeletalInstance);
	}

	// ── T08: ONE identity namespace, refused at load time if it is claimed twice ─────────────────────
	//
	// The check runs HERE, before a single entity exists, because "two objects, one identity" is not
	// repairable downstream: the world's GUID table would have to overwrite a live binding (silently
	// moving an object's edits onto another) or drop the second one (silently losing an object's
	// identity). Both are data loss, so the manifest is rejected and the import reports WHY.
	//
	// A bundle with no `instanceId` at all is legal and passes untouched (legacy compatibility); the check
	// only ever rejects a NON-EMPTY id that repeats.
	{
		std::string DuplicateId;
		std::string DuplicateSource;
		if (!Maho::ProjectImport::ValidateInstanceIdentities(
				std::span<const Maho::FProjectInstanceDesc>(Out.Instances),
				std::span<const Maho::FProjectInstanceDesc>(Out.SkeletalInstances), &DuplicateId,
				&DuplicateSource))
		{
			Report(Maho::EProjectAssetReferenceType::Instance,
				Maho::EProjectImportValidationType::DuplicateId, DuplicateId, DuplicateSource, 0,
				"duplicate instanceId '" + DuplicateId + "' in " + DuplicateSource
					+ ": a persistent identity may name only ONE logical instance (the manifest was "
					  "rejected rather than letting two objects share one GUID)");
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Lights = RequireArray("lights",
			Maho::EProjectAssetReferenceType::Light))
	{
		Out.Lights.reserve(Lights->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Lights->Items)
		{
			if (!Node.IsObject())
			{
				continue; // a light carries no required reference: an unreadable one is simply absent
			}
			Maho::FProjectLightDesc Light;
			(void)Node.GetStringAny({ "lightId", "id" }, Light.LightId);
			(void)Node.GetStringAny({ "lightName", "name" }, Light.Name);
			std::string TypeName;
			if (Node.GetStringAny({ "lightType", "type" }, TypeName))
			{
				Light.LightType = ParseLightTypeName(TypeName);
			}
			Light.Position  = ReadVectorArray(Node.Find("position"));
			Light.Direction = ReadVectorArray(Node.Find("direction"), Maho::FVec3{ 0.0f, 0.0f, -1.0f });
			Light.Color     = ReadVectorArray(Node.Find("color"), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			(void)Node.GetFloat("intensity", Light.Intensity);
			(void)Node.GetFloat("attenuationRadius", Light.Radius);
			// The light's emitting SHAPE, already in metres: `ULightComponent::SourceRadius`
			// (`Engine/Source/Runtime/Engine/Classes/Components/PointLightComponent.h:38-44`) divided by 100 by
			// the converter. Every one of this factory's 601 `lights[]` entries carries the field -- it used to
			// be dropped here, so no lamp could ever be anything but a mathematical point.
			//
			// Carried VERBATIM: `0` is UE's own component default and a legal author value (a true point
			// light), so this parser neither substitutes a luminaire size nor clamps a signed one.
			(void)Node.GetFloat("sourceRadiusMeters", Light.SourceRadiusMeters);
			(void)Node.GetFloat("innerConeAngle", Light.InnerConeDegrees);
			(void)Node.GetFloat("outerConeAngle", Light.OuterConeDegrees);
			bool bCastShadow = false;
			(void)Node.GetBool("castShadow", bCastShadow);
			Light.bCastShadow = bCastShadow;
			// F4: the authoring UNIT. Absent (or an unknown name) keeps the pre-F4 lumens assumption; the
			// `bIntensityUnitAuthored` flag records whether the manifest really wrote the key, because
			// "authored lumens" and "nobody said anything" resolve differently for a DIRECTIONAL light.
			std::string IntensityUnit;
			if (Node.GetStringAny({ "intensityUnit", "intensityUnits" }, IntensityUnit))
			{
				Light.IntensityUnit        = ParseIntensityUnit(IntensityUnit);
				Light.bIntensityUnitAuthored = true;
			}
			// UE `ULightComponent::VolumetricScatteringIntensity`: the light's OWN share of the Froxel
			// medium. Absent keeps `1.0`, which is UE's own default and the pre-fix behaviour; this
			// factory authors `0.0` on its directional light (verified on the UE 5.6 asset), so the sun
			// must contribute NOTHING to the volumetric fog while the interior spots keep their share.
			(void)Node.GetFloat("volumetricScatteringIntensity", Light.VolumetricScatteringIntensity);
			Out.Lights.push_back(std::move(Light));
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Starts = Root.Find("playerStarts");
		Starts != nullptr && Starts->IsArray())
	{
		Out.PlayerStarts.reserve(Starts->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Starts->Items)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			Maho::FProjectPlayerStartDesc Start;
			(void)Node.GetStringAny({ "name", "playerStartId" }, Start.Name);
			Start.Position = ReadVectorArray(Node.Find("position"));
			// `yawRadians` is the converter's explicit radian field; `yawDegrees` is the fallback.
			if (!Node.GetFloat("yawRadians", Start.YawRadians))
			{
				float YawDegrees = 0.0f;
				if (Node.GetFloat("yawDegrees", YawDegrees))
				{
					Start.YawRadians = YawDegrees * Maho::KDegToRad;
				}
			}
			Out.PlayerStarts.push_back(std::move(Start));
		}
	}

	if (const MahoProjectImportJson::FJsonValue* Cameras = Root.Find("benchmarkCameras");
		Cameras != nullptr && Cameras->IsArray())
	{
		Out.BenchmarkCameras.reserve(Cameras->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Cameras->Items)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			Maho::FProjectBenchmarkCameraDesc Camera;
			(void)Node.GetStringAny({ "cameraId", "id" }, Camera.CameraId);
			(void)Node.GetStringAny({ "name", "cameraName" }, Camera.Name);
			Camera.Position = ReadVectorArray(Node.Find("position"));
			Camera.Target   = ReadVectorArray(Node.Find("target"), Maho::FVec3{ 0.0f, 0.0f, -1.0f });
			(void)Node.GetFloat("fovYRadians", Camera.FovYRadians);
			(void)Node.GetFloat("nearZ", Camera.NearZ);
			(void)Node.GetFloat("farZ", Camera.FarZ);
			(void)Node.GetStringAny({ "ueReferenceShot", "referenceShot", "ueReferencePath" },
				Camera.UeReferenceShot);
			Camera.FovYRadians = ClampFloat(Camera.FovYRadians, 0.15f, 2.6f);
			Camera.NearZ       = (Camera.NearZ > 0.001f) ? Camera.NearZ : 0.1f;
			Camera.FarZ        = (Camera.FarZ > Camera.NearZ + 1.0f) ? Camera.FarZ : 1000.0f;
			if (Camera.CameraId.empty())
			{
				Camera.CameraId = "camera_" + std::to_string(Out.BenchmarkCameras.size());
			}
			Out.BenchmarkCameras.push_back(std::move(Camera));
		}
	}

	// `worldFx` is an OBJECT in the converter's schema; an older bundle may have written an array of
	// effect records, so both shapes are accepted and the first object wins.
	if (const MahoProjectImportJson::FJsonValue* Fx = Root.Find("worldFx"); Fx != nullptr)
	{
		const MahoProjectImportJson::FJsonValue* FxObject = Fx;
		if (Fx->IsArray() && !Fx->Items.empty() && Fx->Items.front().IsObject())
		{
			FxObject = &Fx->Items.front();
		}
		if (FxObject->IsObject())
		{
			if (const MahoProjectImportJson::FJsonValue* Sky = FxObject->Find("skyLight");
				Sky != nullptr && Sky->IsObject())
			{
				Out.WorldFx.SkyLightColor = ReadVectorArray(Sky->Find("color"),
					Maho::FVec3{ 0.55f, 0.72f, 0.95f });
				Out.WorldFx.SkyLowerHemisphereColor = ReadVectorArray(Sky->Find("lowerHemisphereColor"),
					Maho::FVec3{ 0.25f, 0.24f, 0.22f });
				(void)Sky->GetFloat("intensityScale", Out.WorldFx.SkyIntensityScale);
			}
			// ── R6B: `worldFx.skyAtmosphere` -- the PHYSICAL atmosphere the level authored ─────────────
			//
			// Eleven author fields, key-for-key the native scene package's spellings, and every one of them
			// maps onto exactly one member of `Maho::FAtmosphereParams` (`Atmosphere/IAtmosphere.h:674-716`)
			// in that struct's OWN units: `km` for lengths / altitudes, `km^-1` for the volume coefficients,
			// a `0..1` albedo, and the dimensionless Henyey-Greenstein `g`.
			//
			// WHY THE PARSER AND NOT THE RENDERER DOES THE VALIDATION. The domain rules below ARE the domain
			// the engine's kernels are defined on (`IAtmosphere.h`'s transient/sky-view integration divides by
			// the scale heights, `1 + g^2 - 2g cos` by the Mie lobe, and the multi-scattering estimate bounces
			// `albedo * NdotL / PI`), so this boundary is where an authored constant becomes either a legal
			// physical state or the engine's default. Doing it further down would mean every consumer repeats
			// the same checks, and one of them eventually would not.
			//
			// ABSENT IS THE PRE-FIELD BEHAVIOUR. The object is optional; when it is missing (every bundle that
			// predates it) `bSkyAtmosphereAuthored` stays `false` and the renderer keeps driving the sun and
			// the ground bounce exactly as it always did.
			if (const MahoProjectImportJson::FJsonValue* Atmosphere = FxObject->Find("skyAtmosphere");
				Atmosphere != nullptr && Atmosphere->IsObject())
			{
				Out.WorldFx.bSkyAtmosphereAuthored = true;

				// The two vectors whose three channels are all absorption / scattering coefficients: `0` is a
				// legal extreme (no Rayleigh at all) and `1 /km` is already an opaque medium.
				(void)ReadBoundedVector(*Atmosphere, "rayleighScattering",
					Out.WorldFx.AtmosphereRayleighScattering, 0.0f, KAtmosphereCoefficientMax);
				(void)ReadBoundedVector(*Atmosphere, "ozoneAbsorption",
					Out.WorldFx.AtmosphereOzoneAbsorption, 0.0f, KAtmosphereCoefficientMax);

				(void)ReadBoundedScalar(*Atmosphere, "rayleighScaleHeightKm",
					Out.WorldFx.AtmosphereRayleighScaleHeightKm, KAtmosphereScaleHeightMin,
					KAtmosphereScaleHeightMax);
				(void)ReadBoundedScalar(*Atmosphere, "mieScaleHeightKm",
					Out.WorldFx.AtmosphereMieScaleHeightKm, KAtmosphereScaleHeightMin,
					KAtmosphereScaleHeightMax);

				// `mieExtinction` is read AFTER `mieScattering` because the one CROSS-FIELD invariant follows
				// from it: extinction is scattering + absorption, so a manifest whose extinction is below its
				// scattering describes a medium with a negative absorption -- it would AMPLIFY the sun instead
				// of attenuating it. The floor is the scattering coefficient itself (a purely scattering
				// aerosol, the physical limit), which leaves every legal author value untouched.
				(void)ReadBoundedScalar(*Atmosphere, "mieScattering", Out.WorldFx.AtmosphereMieScattering, 0.0f,
					KAtmosphereCoefficientMax);
				(void)ReadBoundedScalar(*Atmosphere, "mieExtinction", Out.WorldFx.AtmosphereMieExtinction, 0.0f,
					KAtmosphereCoefficientMax);
				Out.WorldFx.AtmosphereMieExtinction =
					(std::max)(Out.WorldFx.AtmosphereMieExtinction, Out.WorldFx.AtmosphereMieScattering);

				(void)ReadBoundedScalar(*Atmosphere, "mieAnisotropyG", Out.WorldFx.AtmosphereMieAnisotropyG,
					-KAtmosphereAnisotropyMax, KAtmosphereAnisotropyMax);

				// The ground albedo is the ONE field with a second source (`skyLight.lowerHemisphereColor`
				// drives the ground bounce today), so its presence is recorded rather than assumed: the
				// renderer only lets the authored albedo win when this flag says the manifest really wrote it.
				Out.WorldFx.bAtmosphereGroundAlbedoAuthored = ReadBoundedVector(*Atmosphere, "groundAlbedo",
					Out.WorldFx.AtmosphereGroundAlbedo, 0.0f, 1.0f);

				(void)ReadBoundedScalar(*Atmosphere, "cameraAltitudeKm",
					Out.WorldFx.AtmosphereCameraAltitudeKm, 0.0f, KAtmosphereAltitudeMax);
				(void)ReadBoundedScalar(*Atmosphere, "planetRadiusKm", Out.WorldFx.AtmospherePlanetRadiusKm,
					KAtmosphereRadiusMin, KAtmosphereRadiusMax);
				(void)ReadBoundedScalar(*Atmosphere, "atmosphereRadiusKm", Out.WorldFx.AtmosphereRadiusKm,
					KAtmosphereRadiusMin, KAtmosphereRadiusMax);

				// The ONE cross-field invariant the transient/sky-view march needs: the shell must have a
				// non-zero thickness. The floor is the ENGINE's own expression for it
				// (`IAtmosphere.h:804`, `TopRadius = max(AtmosphereRadiusKm, PlanetRadius + 1e-3)`), not a
				// second opinion about how thick an atmosphere should be.
				Out.WorldFx.AtmosphereRadiusKm =
					(std::max)(Out.WorldFx.AtmosphereRadiusKm, Out.WorldFx.AtmospherePlanetRadiusKm + 1.0e-3f);
			}
			if (const MahoProjectImportJson::FJsonValue* Fog = FxObject->Find("heightFog");
				Fog != nullptr && Fog->IsObject())
			{
				Out.WorldFx.FogColor = ReadVectorArray(Fog->Find("fogInscatteringColor"),
					Maho::FVec3{ 0.50f, 0.54f, 0.56f });
				(void)Fog->GetFloat("fogDensity", Out.WorldFx.FogDensity);
				(void)Fog->GetFloat("fogHeightFalloff", Out.WorldFx.FogHeightFalloff);
				(void)Fog->GetFloat("startDistanceMeters", Out.WorldFx.FogStartDistance);
				(void)Fog->GetBool("bVolumetricFog", Out.WorldFx.bVolumetricFog);
			}
			if (const MahoProjectImportJson::FJsonValue* Grade = FxObject->Find("postProcess");
				Grade != nullptr && Grade->IsObject())
			{
				(void)Grade->GetFloat("exposureCompensation", Out.WorldFx.ExposureCompensation);
				(void)Grade->GetFloat("bloomIntensity", Out.WorldFx.BloomIntensity);
				(void)Grade->GetBool("bAutoExposure", Out.WorldFx.bAutoExposure);
				// The AUTHORED exposure window, already converted to `EV100` by the converter (UE's own
				// `log2(brightness)`). Absent keeps the engine's `-4 .. +12`; the factory carries
				// `0.0 / 0.0`, i.e. a LOCKED 1x exposure, which is what restores its deep black point.
				(void)Grade->GetFloat("minEv100", Out.WorldFx.MinEv100);
				(void)Grade->GetFloat("maxEv100", Out.WorldFx.MaxEv100);

				// ── W2B.4d: the COLOUR GRADE the level really authored ────────────────────────────────
				//
				// `authoredOverrides` is the converter's own record of WHICH fields the volume overrode;
				// it is the honest switch for "this level asked for a grade", so a bundle whose volume
				// never touched the grade keeps the engine's historical look instead of being silently
				// flattened to neutral. The three-vector fields are UE's PER-CHANNEL values and the
				// engine's `FPostProcessParams` carries ONE scalar for saturation / contrast, so the
				// importer publishes the vector and `RenderKit` reduces it (the mean) -- the conversion
				// lives at the boundary that owns the scalar, not here.
				bool bGradeAuthored = false;
				if (const MahoProjectImportJson::FJsonValue* Overrides = Grade->Find("authoredOverrides");
					Overrides != nullptr)
				{
					std::vector<std::string> Names;
					if (ReadStringArray(Overrides, Names))
					{
						for (const std::string& Name : Names)
						{
							const std::string Lower = ToLowerAscii(Name);
							if (Lower == "colorsaturation" || Lower == "colorcontrast" || Lower == "colorgamma"
								|| Lower == "colorgain" || Lower == "whitetemp" || Lower == "whitetint"
								|| Lower == "vignetteintensity" || Lower == "filmslope" || Lower == "filmtoe"
								|| Lower == "filmshoulder" || Lower == "filmblackclip"
								|| Lower == "filmwhiteclip")
							{
								bGradeAuthored = true;
								break;
							}
						}
					}
				}
				const std::string GradeKeys[4] = { "colorSaturation", "colorContrast", "colorGamma", "colorGain" };
				Maho::FVec3* GradeTargets[4] = { &Out.WorldFx.ColorSaturation, &Out.WorldFx.ColorContrast,
					&Out.WorldFx.ColorGamma, &Out.WorldFx.ColorGain };
				for (std::size_t Index = 0; Index < 4u; ++Index)
				{
					if (const MahoProjectImportJson::FJsonValue* Channel = Grade->Find(GradeKeys[Index]);
						Channel != nullptr)
					{
						*GradeTargets[Index] = ReadVectorArray(Channel,
							Maho::FVec3{ 1.0f, 1.0f, 1.0f });
						bGradeAuthored      = true;
					}
				}
				float WhiteTemp = 6500.0f;
				float WhiteTint = 0.0f;
				float Vignette  = 0.0f;
				if (Grade->GetFloat("whiteTemp", WhiteTemp))
				{
					Out.WorldFx.WhiteTempKelvin = WhiteTemp;
					bGradeAuthored              = true;
				}
				if (Grade->GetFloat("whiteTint", WhiteTint))
				{
					Out.WorldFx.WhiteTint = WhiteTint;
					bGradeAuthored        = true;
				}
				if (Grade->GetFloat("vignetteIntensity", Vignette))
				{
					Out.WorldFx.VignetteIntensity = Vignette;
					bGradeAuthored                = true;
				}
				// ── the UE 5.6 film curve: five numbers, each optional, each clamped into the range
				//    `TonemapCommon.ush`'s arithmetic is defined on (`Slope > 0`, the other four 0..1).
				float FilmSlope    = 0.88f;
				float FilmToe      = 0.55f;
				float FilmShoulder = 0.26f;
				float FilmBlack    = 0.0f;
				float FilmWhite    = 0.04f;
				// Read every authored control even when an earlier one is present.
				bool bAnyFilm = Grade->GetFloat("filmSlope", FilmSlope);
				bAnyFilm |= Grade->GetFloat("filmToe", FilmToe);
				bAnyFilm |= Grade->GetFloat("filmShoulder", FilmShoulder);
				bAnyFilm |= Grade->GetFloat("filmBlackClip", FilmBlack);
				bAnyFilm |= Grade->GetFloat("filmWhiteClip", FilmWhite);
				if (bAnyFilm)
				{
					Out.WorldFx.FilmSlope       = ClampFloat(FilmSlope, 1.0e-3f, 4.0f);
					Out.WorldFx.FilmToe         = ClampFloat(FilmToe, 0.0f, 1.0f);
					Out.WorldFx.FilmShoulder    = ClampFloat(FilmShoulder, 0.0f, 1.0f);
					Out.WorldFx.FilmBlackClip   = ClampFloat(FilmBlack, 0.0f, 1.0f);
					Out.WorldFx.FilmWhiteClip   = ClampFloat(FilmWhite, 0.0f, 1.0f);
					Out.WorldFx.bFilmCurveAuthored = true;
					bGradeAuthored                 = true;
				}
				Out.WorldFx.bColorGradeAuthored = bGradeAuthored;
			}
		}
	}

	// ── W2B.4d: `reflectionCaptures[]` -- the level's reflection probes ───────────────────────────────
	//
	// Parsed and COUNTED here (the line an acceptance run asserts on is
	// `reflection probes: 40 loaded`). The 40 sphere probes of the converted factory are what will light the
	// interior specular once the cubemap bake is wired to them; until then the nearest probe's brightness and
	// influence radius are metadata the render side can consult, which is strictly better than the previous
	// behaviour of dropping the array on the floor.
	if (const MahoProjectImportJson::FJsonValue* Captures = Root.Find("reflectionCaptures");
		Captures != nullptr && Captures->IsArray())
	{
		Out.ReflectionCaptures.reserve(Captures->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Captures->Items)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			Maho::FProjectReflectionCaptureDesc Capture;
			(void)Node.GetStringAny({ "captureId", "id" }, Capture.CaptureId);
			(void)Node.GetStringAny({ "captureName", "name" }, Capture.Name);
			(void)Node.GetStringAny({ "captureType", "type" }, Capture.CaptureType);
			Capture.Position      = ReadVectorArray(Node.Find("position"));
			Capture.RotationEuler = ReadVectorArray(Node.Find("rotationEuler"));
			Capture.Scale         = ReadVectorArray(Node.Find("scale"), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			(void)Node.GetFloat("influenceRadiusMeters", Capture.InfluenceRadiusMeters);
			(void)Node.GetFloat("boxTransitionDistanceMeters", Capture.BoxTransitionDistanceMeters);
			(void)Node.GetFloat("brightness", Capture.Brightness);
			bool bVisible = true;
			(void)Node.GetBool("bVisible", bVisible);
			Capture.bVisible = bVisible;
			// A negative / non-finite radius would make the nearest-probe query pick a probe that influences
			// nothing; `0` is the documented "unbounded" value, so the guard only clamps the impossible.
			if (!(Capture.InfluenceRadiusMeters >= 0.0f))
			{
				Capture.InfluenceRadiusMeters = 0.0f;
			}
			if (!(Capture.Brightness >= 0.0f))
			{
				Capture.Brightness = 1.0f;
			}
			Out.ReflectionCaptures.push_back(std::move(Capture));
		}
	}

	// ── W2B.4f: `decals[]` -- the level's projected decals ─────────────────────────────────────────────
	//
	// A UE `DecalComponent` is a box plus a material, so that is exactly what is parsed: the component
	// transform, `DecalSize` (whose halves ARE the box, in the component's own frame) and the material id the
	// pass samples. The 1,704 decals of the converted factory (floor lines, wall signage, warning plates, oil
	// stains) used to be parsed by nothing at all, which is why the plant had no markings.
	if (const MahoProjectImportJson::FJsonValue* Decals = Root.Find("decals");
		Decals != nullptr && Decals->IsArray())
	{
		Out.Decals.reserve(Decals->Items.size());
		for (const MahoProjectImportJson::FJsonValue& Node : Decals->Items)
		{
			if (!Node.IsObject())
			{
				continue;
			}
			Maho::FProjectDecalDesc Decal;
			(void)Node.GetStringAny({ "decalId", "id" }, Decal.DecalId);
			(void)Node.GetStringAny({ "componentName", "decalName", "name" }, Decal.Name);
			(void)Node.GetStringAny({ "materialId", "material" }, Decal.MaterialId);
			Decal.Position      = ReadVectorArray(Node.Find("position"));
			Decal.RotationEuler = ReadVectorArray(Node.Find("rotationEuler"));
			Decal.Scale         = ReadVectorArray(Node.Find("scale"), Maho::FVec3{ 1.0f, 1.0f, 1.0f });
			// `halfExtentMeters` is the converter's own reduction of `DecalSize` and is authoritative when
			// present; `sizeMeters` (the authored `DecalSize`) is the fallback, halved here because UE's
			// decal box is `±DecalSize`.
			if (const MahoProjectImportJson::FJsonValue* HalfExtent = Node.Find("halfExtentMeters");
				HalfExtent != nullptr)
			{
				Decal.HalfExtentMeters = ReadVectorArray(HalfExtent, Maho::FVec3{ 0.5f, 0.5f, 0.5f });
			}
			else if (const MahoProjectImportJson::FJsonValue* Size = Node.Find("sizeMeters"); Size != nullptr)
			{
				const Maho::FVec3 Full = ReadVectorArray(Size, Maho::FVec3{ 1.0f, 1.0f, 1.0f });
				Decal.HalfExtentMeters = Maho::FVec3{ Full.X * 0.5f, Full.Y * 0.5f, Full.Z * 0.5f };
			}
			double SortNumber = 0.0;
			if (Node.GetNumber("sortOrder", SortNumber))
			{
				Decal.SortOrder = static_cast<std::int32_t>(SortNumber);
			}
			// W3-R3-R1: the DECAL's own override of the material's sub-rect. The exporter normally writes
			// `uvSubRect` / `opacityLevel` on the MATERIAL, so `bUvSubRectAuthored` records whether THIS
			// node really carried one; `WorldEnvironment` only prefers it when it did.
			if (const MahoProjectImportJson::FJsonValue* UvRect = Node.Find("uvSubRect"); UvRect != nullptr)
			{
				const Maho::FVec4 Rect = ReadVector4Array(UvRect,
					Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f });
				// A degenerate rectangle would sample one texel of the atlas for the whole decal, so it is
				// refused here (the whole image is the safe, visible answer) instead of at the shader.
				const bool bUsable = (std::fabs(Rect.Z) > 1.0e-6f) && (std::fabs(Rect.W) > 1.0e-6f);
				Decal.UvSubRect = bUsable ? Rect : Maho::FVec4{ 0.0f, 0.0f, 1.0f, 1.0f };
				Decal.bUvSubRectAuthored = true;
			}
			double OpacityLevel = 1.0;
			if (Node.GetNumber("opacityLevel", OpacityLevel))
			{
				Decal.OpacityLevel = static_cast<float>((std::max)(OpacityLevel, 0.0));
				Decal.bOpacityLevelAuthored = true;
			}
			bool bVisible = true;
			(void)Node.GetBool("bVisible", bVisible);
			Decal.bVisible = bVisible;
			// A zero-sized box projects nothing, so the guard replaces it with the smallest box the pass can
			// still rasterise instead of shipping a decal that silently disappears.
			Decal.HalfExtentMeters = Maho::FVec3{ (std::max)(Decal.HalfExtentMeters.X, 1.0e-3f),
				(std::max)(Decal.HalfExtentMeters.Y, 1.0e-3f),
				(std::max)(Decal.HalfExtentMeters.Z, 1.0e-3f) };
			if (!Decal.MaterialId.empty() || !Decal.DecalId.empty())
			{
				Out.Decals.push_back(std::move(Decal));
			}
		}
	}

	// ── The MATERIAL -> TEXTURE closure (the same join, one level down) ──────────────────────────────
	//
	// A material that names a texture id the manifest never declares produces a surface whose map handle is
	// invalid, which the renderer silently replaces with white -- a textureless wall, not an error. The
	// declaration is where the author's intent lives, so an undeclared id is refused here.
	{
		std::unordered_set<std::string> TextureIds;
		TextureIds.reserve(Out.Textures.size() * 2u + 1u);
		for (const Maho::FProjectTextureDesc& Texture : Out.Textures)
		{
			TextureIds.insert(Texture.TextureId);
		}
		const auto CheckTexture = [&](const Maho::FProjectMaterialDesc& Material, const std::string& TextureId,
			const char* Key)
		{
			if (TextureId.empty() || TextureIds.find(TextureId) != TextureIds.end())
			{
				return;
			}
			Report(Maho::EProjectAssetReferenceType::Texture,
				Maho::EProjectImportValidationType::DanglingReference, TextureId, Material.MaterialId, 0,
				"material '" + Material.MaterialId + "' binds " + Key + " '" + TextureId
					+ "' that 'textures' does not declare");
		};
		for (const Maho::FProjectMaterialDesc& Material : Out.Materials)
		{
			CheckTexture(Material, Material.AlbedoTextureId, "albedoTextureId");
			CheckTexture(Material, Material.NormalTextureId, "normalTextureId");
			CheckTexture(Material, Material.OrmTextureId, "ormTextureId");
			CheckTexture(Material, Material.EmissiveTextureId, "emissiveTextureId");
			CheckTexture(Material, Material.RampTextureId, "rampTextureId");
			CheckTexture(Material, Material.RoughnessTextureId, "roughnessTextureId");
			CheckTexture(Material, Material.MetallicTextureId, "metallicTextureId");
			CheckTexture(Material, Material.AmbientOcclusionTextureId, "ambientOcclusionTextureId");
		}
		// A decal IS a material projected onto geometry, so a decal naming an undeclared material would
		// project nothing while the report claimed it was imported.
		for (const Maho::FProjectDecalDesc& Decal : Out.Decals)
		{
			if (Decal.MaterialId.empty())
			{
				continue; // a decal with no material is dropped by the environment step, not a dangling ref
			}
			bool bDeclared = false;
			for (const Maho::FProjectMaterialDesc& Material : Out.Materials)
			{
				if (Material.MaterialId == Decal.MaterialId)
				{
					bDeclared = true;
					break;
				}
			}
			if (!bDeclared)
			{
				Report(Maho::EProjectAssetReferenceType::Material,
					Maho::EProjectImportValidationType::DanglingReference, Decal.MaterialId, Decal.DecalId,
					0,
					"decal '" + Decal.DecalId + "' names materialId '" + Decal.MaterialId
						+ "' that 'materials' does not declare");
			}
		}
	}

	// ── The explicit-empty-world statement, and the STRICT verdict ─────────────────────────────────
	//
	// `bEmptyWorld` is only ever derived from what the document SAYS, never from a count of what survived
	// the parse: both arrays present and empty, or a named world with no content array at all. A document
	// whose arrays were of the wrong type already produced a required `WrongFieldType` diagnostic, and the
	// `HasRequiredFailure()` guard below is what stops it from being mistaken for an empty world.
	const bool bDeclaresContentArrays = Root.Find("meshes") != nullptr || Root.Find("instances") != nullptr;
	const bool bContentFree = Out.Meshes.empty() && Out.Instances.empty() && Out.SkeletalInstances.empty()
		&& Out.Materials.empty() && Out.Textures.empty();
	Out.bEmptyWorld = bContentFree && !Out.AssetDiagnostics.HasRequiredFailure()
		&& (bDeclaresContentArrays || !Out.WorldName.empty());

	// A document that declares neither content NOR an empty world is a manifest with nothing in it: it is
	// reported as a structural failure rather than imported as a silently empty level.
	if (bContentFree && !Out.bEmptyWorld && !Out.AssetDiagnostics.HasRequiredFailure())
	{
		Report(Maho::EProjectAssetReferenceType::Manifest,
			Maho::EProjectImportValidationType::MissingField, {}, "world_scene_manifest.json", 0,
			"the manifest declares no meshes, no instances, no materials and no textures, and it states "
			"neither an explicit empty world (\"meshes\": [] + \"instances\": []) nor a world name; there "
			"is nothing to import");
	}

	if (Out.AssetDiagnostics.HasRequiredFailure())
	{
		Out.bValid = false;
		if (OutError != nullptr)
		{
			const Maho::FProjectAssetDiagnostic& First = Out.AssetDiagnostics.Items.front();
			*OutError = First.Reason;
		}
		return false;
	}

	Out.bValid = true;
	if (Source)
	{
		Source->Root = std::move(Root);
		Source->Read.ByteCount = Text.size();
		Source->Read.Sha256 = ComputeSha256(std::as_bytes(std::span(Text)));
	}
	return true;
}

} // namespace ProjectImportDetail
} // namespace Maho
