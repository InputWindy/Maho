/// @file
/// @brief The asset half of the import: PNG -> GPU texture, `.glb` -> per-material-slot GPU meshes (plus
///        the merged CPU triangle soup the collision bake re-reads), manifest material -> resolved PBR +
///        shading-model surface, manifest instance -> one ECS entity per material slot.
///
/// The four steps are one direction of data flow and that order is load-bearing:
///   `LoadTextures` fills the handle map `BuildMaterials` resolves ids against;
///   `LoadMeshes` fills the slot map `SpawnInstances` instantiates from;
///   `SpawnInstances` is the ONLY place an ECS entity is created, so "the world is empty" is a fact about
///   one function rather than a property of the whole plugin.
///
/// Why the multi-slot split exists: a converted machine is routinely "slot 0 painted shell + slot 1
/// chrome + slot 2 emissive lamp + slot 3 glass". A single merged asset can only ever bind ONE of those
/// surfaces, which is what made every machine wear slot 0's paint. One entity per slot, all sharing one
/// world transform, is what makes the chrome really metal and the indicator really glow.
///
/// Everything here is best-effort per asset and fatal per world: a single unreadable `.png` or `.glb` is
/// skipped (the world still loads and the counter says so), while a world with NO mesh, NO texture, NO
/// material or NO entity fails its own check row.
#include "ProjectImporterInternal.h"

#include "MaterialAssetJson.h"

#include <ProjectImporter/InstanceIdentity.h>
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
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
using Maho::ProjectImport::KClusterTrianglesEstimate;
using Maho::ProjectImport::KDefaultSurfaceRoughness;
using Maho::ProjectImport::KMaxWorldClusters;
using Maho::ProjectImport::KMaxWorldEntities;
using Maho::ProjectImport::PathFromText;
using Maho::ProjectImport::ReadBinaryFile;
using Maho::ProjectImport::ToUtf8Text;

/// @brief The byte reader's view of one mesh's declared `vertexSlotBindings[]`.
///
/// `GlbLoader.h` is the importer's PRIVATE glTF reader and deliberately knows nothing about the manifest's
/// PODs, so the declaration is reduced at this boundary to the four things a byte reader needs: the slot,
/// the glTF attribute that feeds it, and the DCC's optional physical metadata. A binding the manifest parser
/// already refused (a slot outside `[0, 4)`, an empty attribute) never reaches here.
[[nodiscard]] std::vector<MahoProjectImportGlb::FGlbAuxSlotBinding> ToGlbAuxBindings(
	const Maho::FProjectMeshDesc& Mesh)
{
	std::vector<MahoProjectImportGlb::FGlbAuxSlotBinding> Bindings;
	Bindings.reserve(Mesh.VertexSlotBindings.size());
	for (const Maho::FProjectVertexSlotBinding& Declared : Mesh.VertexSlotBindings)
	{
		MahoProjectImportGlb::FGlbAuxSlotBinding Binding;
		Binding.SlotIndex         = Declared.SlotIndex;
		Binding.GltfAttribute     = Declared.GltfAttribute;
		Binding.InterpolationType = Declared.InterpolationType;
		Binding.TransformType     = Declared.TransformType;
		Bindings.push_back(std::move(Binding));
	}
	return Bindings;
}

/// @brief One manifest-relative path resolved against the bundle's own directory.
[[nodiscard]] std::filesystem::path ResolveProjectPath(const std::string& ProjectDir,
	std::string_view Relative)
{
	std::filesystem::path Path = PathFromText(Relative);
	if (Path.is_absolute())
	{
		return Path;
	}
	return PathFromText(ProjectDir) / Path;
}

/// @brief AREA BOX FILTER reduction so the longest edge is at most `MaxEdge`.
///
/// This used to be a SINGLE-TEXEL POINT SAMPLE: one source pixel per destination pixel, chosen by
/// `(X * Width) / NewWidth`. That is aliasing by construction -- a 2048 checker plate halved to 1024
/// produced moire, a grille turned into a random dot pattern, and a thin bright edge either vanished or
/// doubled in weight depending on parity. A box filter averages EVERY source texel the destination texel
/// covers, which is what the GPU's own mip generation does and what makes a downsampled map look like the
/// same material at a lower resolution instead of a different one.
///
/// The filter is separable in the sense that it accumulates per destination texel over the exact source
/// rectangle `[floor(x*Sx), ceil((x+1)*Sx))`, so a non-integer ratio (`2048 -> 1024` is exact, `2048 ->
/// 768` is not) still covers every source texel exactly once. Alpha is averaged the same way as colour:
/// these are RGBA8 albedo / ORM / emissive maps, not straight-alpha UI sprites, so a pre-multiplied
/// treatment would be wrong.
static void DownsampleRgba8IfNeeded(std::vector<std::byte>& Rgba8, std::uint32_t Width,
	std::uint32_t Height, std::uint32_t MaxEdge, std::uint32_t& OutWidth, std::uint32_t& OutHeight)
{
	OutWidth  = Width;
	OutHeight = Height;
	if (MaxEdge == 0u || (Width <= MaxEdge && Height <= MaxEdge) || Width == 0u || Height == 0u)
	{
		return;
	}
	const float         Scale = static_cast<float>(MaxEdge)
		/ static_cast<float>((std::max)(Width, Height));
	const std::uint32_t NewWidth = (std::max)(1u,
		static_cast<std::uint32_t>(static_cast<float>(Width) * Scale));
	const std::uint32_t NewHeight = (std::max)(1u,
		static_cast<std::uint32_t>(static_cast<float>(Height) * Scale));
	if (NewWidth == 0u || NewHeight == 0u
		|| Rgba8.size() < static_cast<std::size_t>(Width) * Height * 4u)
	{
		return;
	}
	std::vector<std::byte> Downsampled(static_cast<std::size_t>(NewWidth) * NewHeight * 4u);
	for (std::uint32_t Y = 0; Y < NewHeight; ++Y)
	{
		// Half-open source span for this destination row (`floor` / `ceil` so no row is skipped).
		const std::uint32_t SourceY0 = static_cast<std::uint32_t>(
			(static_cast<std::uint64_t>(Y) * Height) / NewHeight);
		std::uint32_t SourceY1 = static_cast<std::uint32_t>(
			(static_cast<std::uint64_t>(Y + 1u) * Height + NewHeight - 1u) / NewHeight);
		SourceY1 = (std::min)((std::max)(SourceY1, SourceY0 + 1u), Height);
		for (std::uint32_t X = 0; X < NewWidth; ++X)
		{
			const std::uint32_t SourceX0 = static_cast<std::uint32_t>(
				(static_cast<std::uint64_t>(X) * Width) / NewWidth);
			std::uint32_t SourceX1 = static_cast<std::uint32_t>(
				(static_cast<std::uint64_t>(X + 1u) * Width + NewWidth - 1u) / NewWidth);
			SourceX1 = (std::min)((std::max)(SourceX1, SourceX0 + 1u), Width);

			std::uint64_t Accumulator[4] = { 0u, 0u, 0u, 0u };
			std::uint64_t Count = 0u;
			for (std::uint32_t SampleY = SourceY0; SampleY < SourceY1; ++SampleY)
			{
				const std::size_t RowBase = static_cast<std::size_t>(SampleY) * Width;
				for (std::uint32_t SampleX = SourceX0; SampleX < SourceX1; ++SampleX)
				{
					const std::size_t Source = (RowBase + SampleX) * 4u;
					for (std::size_t Channel = 0; Channel < 4u; ++Channel)
					{
						Accumulator[Channel] += static_cast<std::uint64_t>(
							static_cast<std::uint8_t>(Rgba8[Source + Channel]));
					}
					++Count;
				}
			}
			const std::size_t Target = (static_cast<std::size_t>(Y) * NewWidth + X) * 4u;
			const std::uint64_t Divisor = (Count > 0u) ? Count : 1u;
			for (std::size_t Channel = 0; Channel < 4u; ++Channel)
			{
				// `+ Divisor/2` is the round-to-nearest biased by half a step, so a flat 51/52 average lands
				// on 52 rather than truncating every filtered texel one level darker.
				const std::uint64_t Average = (Accumulator[Channel] + Divisor / 2u) / Divisor;
				const std::uint64_t Clamped = (std::min)(Average, static_cast<std::uint64_t>(255u));
				Downsampled[Target + Channel] =
					static_cast<std::byte>(static_cast<std::uint8_t>(Clamped));
			}
		}
	}
	Rgba8     = std::move(Downsampled);
	OutWidth  = NewWidth;
	OutHeight = NewHeight;
}

} // namespace

// ── the strict pre-filter ─────────────────────────────────────────────────────────────────────────
//
// Everything below runs BEFORE a single GPU handle exists, on the RAW manifest. The point is not to
// duplicate the decoder: it is to turn "the file the bundle names is not there / is cut in half / is not
// the container it claims to be" into ONE structured diagnostic with the offending reference and its
// owner, instead of a silently missing texture or an entity that draws nothing.

namespace
{

/// @brief Visits every texture-slot field a material authors (`FieldName`, `TextureId`).
///
/// ONE list of the eight slots, used by both the pre-filter and the upload step: a new texture slot must be
/// added HERE (and the compiler then shows every consumer that has to learn about it) instead of being
/// appended to two hand-written loops that would drift apart.
template <typename TSink>
void ForEachMaterialTextureId(const Maho::FProjectMaterialDesc& Material, TSink&& Sink)
{
	// A slot the material left empty binds nothing, so it is not a reference and never reaches `Sink`.
	const auto Visit = [&Sink](std::string_view FieldName, const std::string& TextureId)
	{
		if (!TextureId.empty())
		{
			Sink(FieldName, TextureId);
		}
	};
	Visit("albedoTextureId", Material.AlbedoTextureId);
	Visit("normalTextureId", Material.NormalTextureId);
	Visit("ormTextureId", Material.OrmTextureId);
	Visit("emissiveTextureId", Material.EmissiveTextureId);
	Visit("rampTextureId", Material.RampTextureId);
	Visit("roughnessTextureId", Material.RoughnessTextureId);
	Visit("metallicTextureId", Material.MetallicTextureId);
	Visit("ambientOcclusionTextureId", Material.AmbientOcclusionTextureId);
}

/// @brief Big-endian / little-endian readers over a raw byte span (bounds are the caller's job).
[[nodiscard]] std::uint32_t ReadLittleEndian32(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset]))
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 1u])) << 8u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 2u])) << 16u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 3u])) << 24u);
}

[[nodiscard]] std::uint32_t ReadBigEndian32(std::span<const std::byte> Bytes, std::size_t Offset) noexcept
{
	return (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset])) << 24u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 1u])) << 16u)
		| (static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 2u])) << 8u)
		| static_cast<std::uint32_t>(std::to_integer<std::uint8_t>(Bytes[Offset + 3u]));
}

inline constexpr std::uint32_t KGlbMagic = 0x46546C67u; ///< `'g','l','T','F'` little-endian.
inline constexpr std::uint32_t KGlbJsonChunkType = 0x4E4F534Au; ///< `'J','S','O','N'`.
inline constexpr std::uint16_t KGlbVersion = 2u;

/// @brief Proves `Bytes` is a COMPLETE Binary glTF 2.0 container (its own header + chunk table).
///
/// A `.glb` states its total length and every chunk states its own, so a file cut in half is detectable
/// without decoding a single accessor: the last chunk's declared length overruns the real file. That is
/// exactly the "truncated .glb" case the acceptance matrix carries, and it is cheap enough to run on every
/// referenced mesh before anything is uploaded.
/// @return `EProjectImportValidationType::None` when the container is intact.
[[nodiscard]] Maho::EProjectImportValidationType ValidateGlbStructure(std::span<const std::byte> Bytes,
	std::string& OutReason)
{
	if (Bytes.size() < 12u)
	{
		OutReason = "the file is shorter than the 12-byte glTF container header (" + std::to_string(Bytes.size())
			+ " bytes)";
		return Maho::EProjectImportValidationType::TruncatedFile;
	}
	if (ReadLittleEndian32(Bytes, 0u) != KGlbMagic)
	{
		OutReason = "the file does not start with the glTF magic ('glTF')";
		return Maho::EProjectImportValidationType::CorruptFile;
	}
	if (static_cast<std::uint16_t>(ReadLittleEndian32(Bytes, 4u) & 0xFFFFu) != KGlbVersion)
	{
		OutReason = "the container version is not 2 (Binary glTF 2.0)"
			+ std::to_string(ReadLittleEndian32(Bytes, 4u) & 0xFFFFu);
		return Maho::EProjectImportValidationType::UnsupportedRevision;
	}
	const std::uint32_t DeclaredLength = ReadLittleEndian32(Bytes, 8u);
	if (DeclaredLength > Bytes.size())
	{
		OutReason = "the header declares " + std::to_string(DeclaredLength)
			+ " bytes but the file is " + std::to_string(Bytes.size()) + " bytes (truncated)";
		return Maho::EProjectImportValidationType::TruncatedFile;
	}
	if (DeclaredLength != Bytes.size())
	{
		OutReason = "the header declares " + std::to_string(DeclaredLength) + " bytes but the file is "
			+ std::to_string(Bytes.size()) + " bytes (trailing data or a bad length)";
		return Maho::EProjectImportValidationType::CorruptFile;
	}

	std::size_t        Cursor      = 12u;
	bool               bSeenJson   = false;
	std::uint32_t      ChunkOrdinal = 0;
	while (Cursor + 8u <= Bytes.size())
	{
		const std::uint32_t ChunkLength = ReadLittleEndian32(Bytes, Cursor);
		const std::uint32_t ChunkType   = ReadLittleEndian32(Bytes, Cursor + 4u);
		const std::uint64_t ChunkEnd    = static_cast<std::uint64_t>(Cursor) + 8u + ChunkLength;
		if (ChunkEnd > Bytes.size())
		{
			OutReason = "chunk " + std::to_string(ChunkOrdinal) + " declares " + std::to_string(ChunkLength)
				+ " bytes but only " + std::to_string(Bytes.size() - Cursor - 8u)
				+ " remain (truncated)";
			return Maho::EProjectImportValidationType::TruncatedFile;
		}
		if (ChunkOrdinal == 0u)
		{
			if (ChunkType != KGlbJsonChunkType)
			{
				OutReason = "the first chunk is not the JSON chunk";
				return Maho::EProjectImportValidationType::CorruptFile;
			}
			bSeenJson = true;
		}
		++ChunkOrdinal;
		Cursor = static_cast<std::size_t>(ChunkEnd);
	}
	if (!bSeenJson)
	{
		OutReason = "the container carries no JSON chunk";
		return Maho::EProjectImportValidationType::CorruptFile;
	}
	return Maho::EProjectImportValidationType::None;
}

/// @brief Proves `Bytes` is a complete PNG stream (signature + a well-formed chunk chain ending in IEND).
///
/// The same "the file says how long it is" argument as the `.glb`: every PNG chunk states its length, so a
/// truncated file is detectable before a decoder allocates a single scanline. A missing IEND is the second
/// truncation shape (a writer killed between `IDAT` and the terminator), and both are refused here.
/// @return `EProjectImportValidationType::None` when the stream is intact.
[[nodiscard]] Maho::EProjectImportValidationType ValidatePngStructure(std::span<const std::byte> Bytes,
	std::string& OutReason)
{
	static constexpr std::uint8_t KSignature[8] = { 0x89u, 0x50u, 0x4Eu, 0x47u, 0x0Du, 0x0Au, 0x1Au, 0x0Au };
	if (Bytes.size() < 8u)
	{
		OutReason = "the file is shorter than the 8-byte PNG signature";
		return Maho::EProjectImportValidationType::TruncatedFile;
	}
	for (std::size_t Index = 0; Index < 8u; ++Index)
	{
		if (std::to_integer<std::uint8_t>(Bytes[Index]) != KSignature[Index])
		{
			OutReason = "the file does not start with the PNG signature";
			return Maho::EProjectImportValidationType::CorruptFile;
		}
	}

	std::size_t Cursor         = 8u;
	std::uint32_t ChunkOrdinal = 0;
	bool          bSeenIhdr    = false;
	bool          bSeenIend    = false;
	while (Cursor + 8u <= Bytes.size())
	{
		const std::uint32_t ChunkLength = ReadBigEndian32(Bytes, Cursor);
		const std::uint32_t ChunkType   = ReadBigEndian32(Bytes, Cursor + 4u);
		const std::uint64_t ChunkEnd    = static_cast<std::uint64_t>(Cursor) + 12u + ChunkLength;
		if (ChunkEnd > Bytes.size())
		{
			OutReason = "chunk " + std::to_string(ChunkOrdinal) + " declares " + std::to_string(ChunkLength)
				+ " data bytes but only " + std::to_string(Bytes.size() - Cursor - 12u)
				+ " remain (truncated)";
			return Maho::EProjectImportValidationType::TruncatedFile;
		}
		if (ChunkOrdinal == 0u)
		{
			if (ChunkType != 0x49484452u) // 'IHDR'
			{
				OutReason = "the first chunk is not IHDR";
				return Maho::EProjectImportValidationType::CorruptFile;
			}
			bSeenIhdr = true;
		}
		if (ChunkType == 0x49454E44u) // 'IEND'
		{
			bSeenIend = true;
			break;
		}
		++ChunkOrdinal;
		Cursor = static_cast<std::size_t>(ChunkEnd);
	}
	if (!bSeenIhdr)
	{
		OutReason = "the stream carries no IHDR chunk";
		return Maho::EProjectImportValidationType::CorruptFile;
	}
	if (!bSeenIend)
	{
		OutReason = "the stream has no IEND terminator (truncated)";
		return Maho::EProjectImportValidationType::TruncatedFile;
	}
	return Maho::EProjectImportValidationType::None;
}

/// @brief Maps a cooked-material rejection onto the diagnostic vocabulary.
[[nodiscard]] Maho::EProjectImportValidationType ClassifyCookedError(
	Maho::EMaterialCookedErrorType Error) noexcept
{
	switch (Error)
	{
	case Maho::EMaterialCookedErrorType::None:
		return Maho::EProjectImportValidationType::None;
	case Maho::EMaterialCookedErrorType::UnsupportedVersion:
	case Maho::EMaterialCookedErrorType::AbiMismatch:
	case Maho::EMaterialCookedErrorType::PlatformNotPresent:
	case Maho::EMaterialCookedErrorType::ProgramKeyMissing:
	case Maho::EMaterialCookedErrorType::StageNotAvailable:
		return Maho::EProjectImportValidationType::UnsupportedRevision;
	case Maho::EMaterialCookedErrorType::TruncatedHeader:
	case Maho::EMaterialCookedErrorType::TruncatedPayload:
		return Maho::EProjectImportValidationType::TruncatedFile;
	default:
		return Maho::EProjectImportValidationType::CorruptFile;
	}
}

} // namespace

[[nodiscard]] bool FProjectImporterModule::ValidateReferences()
{
	Maho::FProjectImportResult&       Result      = *ActiveResult;
	Maho::FProjectManifest&           Manifest    = Result.Manifest;
	Maho::FProjectAssetDiagnostics&   Diagnostics = Manifest.AssetDiagnostics;
	std::vector<Maho::FProjectCheck>& Checks      = Result.Checks;

	// An explicit empty world references nothing, so it passes by construction -- and it is the ONE case
	// where "0 required checks" is a correct, complete answer rather than a parser that dropped everything.
	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"per-reference validation: the manifest is an explicit empty world, so there is no reference to "
			"resolve" });
		return true;
	}

	const std::uint32_t FailuresBefore = Diagnostics.RequiredAssetFailures;

	// ── 1) every `.glb` an INSTANCE names ────────────────────────────────────────────────────────────
	std::unordered_set<std::string> ReferencedMeshIds;
	for (const Maho::FProjectInstanceDesc& Instance : Manifest.Instances)
	{
		ReferencedMeshIds.insert(Instance.MeshId);
	}
	for (const Maho::FProjectMeshDesc& Mesh : Manifest.Meshes)
	{
		if (ReferencedMeshIds.find(Mesh.MeshId) == ReferencedMeshIds.end())
		{
			continue; // a declared mesh no live instance draws is not a required reference
		}
		Diagnostics.CountPassedRequired();
		const std::filesystem::path Path = ResolveProjectPath(Manifest.ProjectDir, Mesh.GlbPath);
		std::vector<std::byte>      Bytes;
		if (!ReadBinaryFile(Path, Bytes))
		{
			ReportIssue(Maho::EProjectAssetReferenceType::Mesh, Maho::EProjectImportStageType::Locate,
				Maho::EProjectImportValidationType::UnreadableFile, /*bRequired=*/true, Mesh.MeshId,
				Mesh.MeshId, Mesh.GlbPath, 0,
				"mesh '" + Mesh.MeshId + "' references '" + Mesh.GlbPath
					+ "' which does not exist, is empty or cannot be read");
			continue;
		}
		std::string                          Reason;
		const Maho::EProjectImportValidationType Verdict =
			ValidateGlbStructure(std::span<const std::byte>(Bytes.data(), Bytes.size()), Reason);
		if (Verdict != Maho::EProjectImportValidationType::None)
		{
			ReportIssue(Maho::EProjectAssetReferenceType::Mesh, Maho::EProjectImportStageType::Decode,
				Verdict, /*bRequired=*/true, Mesh.MeshId, Mesh.MeshId, Mesh.GlbPath, 0,
				"mesh '" + Mesh.MeshId + "' references '" + Mesh.GlbPath + "', which is not usable: "
					+ Reason);
		}
	}

	// ── 2) every `.png` a MATERIAL binds ─────────────────────────────────────────────────────────────
	std::unordered_map<std::string, std::string> MaterialOfTexture;
	std::unordered_set<std::string>               ReferencedTextureIds;
	for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
	{
		ForEachMaterialTextureId(Material, [&](std::string_view, const std::string& TextureId)
		{
			if (TextureId.empty())
			{
				return;
			}
			ReferencedTextureIds.insert(TextureId);
			(void)MaterialOfTexture.emplace(TextureId, Material.MaterialId);
		});
	}
	for (const Maho::FProjectTextureDesc& Texture : Manifest.Textures)
	{
		if (ReferencedTextureIds.find(Texture.TextureId) == ReferencedTextureIds.end())
		{
			continue;
		}
		Diagnostics.CountPassedRequired();
		const std::string           OwnerId = [&MaterialOfTexture, &Texture]()
		{
			const auto Found = MaterialOfTexture.find(Texture.TextureId);
			return (Found != MaterialOfTexture.end()) ? Found->second : std::string();
		}();
		const std::filesystem::path Path = ResolveProjectPath(Manifest.ProjectDir, Texture.PngPath);
		std::vector<std::byte>      Bytes;
		if (!ReadBinaryFile(Path, Bytes))
		{
			ReportIssue(Maho::EProjectAssetReferenceType::Texture, Maho::EProjectImportStageType::Locate,
				Maho::EProjectImportValidationType::UnreadableFile, /*bRequired=*/true, Texture.TextureId,
				OwnerId, Texture.PngPath, 0,
				"texture '" + Texture.TextureId + "' (material '" + OwnerId + "') references '"
					+ Texture.PngPath + "' which does not exist, is empty or cannot be read");
			continue;
		}
		std::string                          Reason;
		const Maho::EProjectImportValidationType Verdict =
			ValidatePngStructure(std::span<const std::byte>(Bytes.data(), Bytes.size()), Reason);
		if (Verdict != Maho::EProjectImportValidationType::None)
		{
			ReportIssue(Maho::EProjectAssetReferenceType::Texture, Maho::EProjectImportStageType::Decode,
				Verdict, /*bRequired=*/true, Texture.TextureId, OwnerId, Texture.PngPath, 0,
				"texture '" + Texture.TextureId + "' references '" + Texture.PngPath
					+ "', which is not a usable PNG: " + Reason);
		}
	}

	// ── 3) every cooked `.mcmat` that sits beside a declared `.mmat` ─────────────────────────────────
	//
	// A `.mcmat` is OPTIONAL (a dev process may only ship the source `.mmat`), but when it IS present it is
	// authoritative: the material step registers it and never falls back to the source. A blob this build
	// cannot decode -- a wrong container version, a wrong material ABI, a truncated or tampered payload --
	// must therefore be caught HERE, before a world is built around a material that will never render.
	for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
	{
		if (Material.MmatPath.empty())
		{
			continue;
		}
		const std::filesystem::path MasterPath = ResolveProjectPath(Manifest.ProjectDir, Material.MmatPath);
		std::filesystem::path       CookedPath = MasterPath;
		CookedPath.replace_extension(".mcmat");
		std::error_code ErrorCode;
		if (!std::filesystem::exists(CookedPath, ErrorCode) || ErrorCode)
		{
			continue; // no cooked blob beside the source: the dev path decides, this is not a failure
		}
		Diagnostics.CountPassedRequired();
		std::vector<std::byte> Bytes;
		if (!ReadBinaryFile(CookedPath, Bytes))
		{
			ReportIssue(Maho::EProjectAssetReferenceType::MaterialAsset, Maho::EProjectImportStageType::Locate,
				Maho::EProjectImportValidationType::UnreadableFile, /*bRequired=*/true, Material.MaterialId,
				Material.MaterialId, ToUtf8Text(CookedPath), 0,
				"material '" + Material.MaterialId + "' has a cooked '" + ToUtf8Text(CookedPath)
					+ "' that cannot be read");
			continue;
		}
		Maho::FMaterialCooked                Cooked;
		Maho::EMaterialCookedErrorType       CookedError = Maho::EMaterialCookedErrorType::None;
		const bool bDecoded = Maho::DeserializeMaterialCooked(
			std::span<const std::byte>(Bytes.data(), Bytes.size()), Cooked, &CookedError);
		if (bDecoded)
		{
			continue;
		}
		ReportIssue(Maho::EProjectAssetReferenceType::MaterialAsset, Maho::EProjectImportStageType::Decode,
			ClassifyCookedError(CookedError), /*bRequired=*/true, Material.MaterialId, Material.MaterialId,
			ToUtf8Text(CookedPath), 0,
			"material '" + Material.MaterialId + "' has a cooked '" + ToUtf8Text(CookedPath)
				+ "' that this build refuses: " + std::string(Maho::ToString(CookedError)));
	}

	Result.Stats.RequiredAssetChecks   = Diagnostics.RequiredAssetChecks;
	Result.Stats.RequiredAssetFailures = Diagnostics.RequiredAssetFailures;
	const bool bPassed                 = Diagnostics.RequiredAssetFailures == FailuresBefore;
	Checks.push_back(Maho::FProjectCheck{ bPassed,
		"per-reference validation ran BEFORE any upload: " + std::to_string(Diagnostics.RequiredAssetChecks)
			+ " required reference(s) checked, " + std::to_string(Diagnostics.RequiredAssetFailures)
			+ " failure(s) (" + std::to_string(Diagnostics.OptionalAssetFailures) + " optional)" });
	if (!bPassed)
	{
		for (const Maho::FProjectAssetDiagnostic& Diagnostic : Diagnostics.Items)
		{
			if (!Diagnostic.bRequired)
			{
				continue;
			}
			MAHO_LOG_ERROR("ProjectImporter", "reference refused ({}): {}", Diagnostic.ResolvedPath,
				Diagnostic.Reason);
			break; // one line is enough here: the host prints the whole structured list
		}
	}
	return bPassed;
}

[[nodiscard]] bool FProjectImporterModule::LoadTextures()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	auto& Textures = Result.Textures;
	const FImportServices Services = ResolveServices();

	// An explicit empty world has nothing to decode: the check says so and the step succeeds.
	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"empty world: no material map is referenced, so no .png is decoded" });
		return true;
	}

	// ── Gap #1 / 1.2: which texture ids are ALBEDO / EMISSIVE (sRGB) and which are DATA (linear) ────
	//
	// The manifest's own `srgb` field is authoritative when the converter wrote it, but a bundle that omits
	// the field still means "this is a colour map" for the ids a material binds as albedo or emissive. The two
	// sets below are what lets the loader apply the documented default (`true` for colour maps, `false` for
	// data maps) without inventing a per-texture role field in the manifest.
	std::unordered_set<std::string> ColourRole;
	std::unordered_set<std::string> DataRole;
	const auto MarkRoles = [&ColourRole, &DataRole](const std::string& Id, bool bColour)
	{
		if (Id.empty())
		{
			return;
		}
		if (bColour)
		{
			ColourRole.insert(Id);
		}
		else
		{
			DataRole.insert(Id);
		}
	};

	// Every texture a material actually references is decoded: a bundle often packs hundreds of megabytes of
	// source art, and a 1280x720 gameplay view needs none of the 4096 maps.
	//
	// The reference LIST comes from `ForEachMaterialTextureId` (the same helper the pre-filter walks), so a
	// texture slot can never be validated in one place and forgotten in the other. The ROLE sets below are
	// the sRGB policy and stay a separate question from "is this id referenced at all".
	std::unordered_set<std::string> Referenced;
	for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
	{
		MarkRoles(Material.AlbedoTextureId, true);
		MarkRoles(Material.EmissiveTextureId, true);
		MarkRoles(Material.NormalTextureId, false);
		MarkRoles(Material.OrmTextureId, false);
		// Wave 2 / E3: the stylised TOON RAMP LUT is a COLOUR map (its sampled `.rgb` IS the ramp), so it is
		// marked as a colour role here -- otherwise the loader applies its data-map default and every ramp
		// arrives linear, i.e. visibly darker than the look-dev baked it.
		MarkRoles(Material.RampTextureId, true);
		MarkRoles(Material.RoughnessTextureId, false);
		MarkRoles(Material.MetallicTextureId, false);
		MarkRoles(Material.AmbientOcclusionTextureId, false);
		// A missing one of the eight slots is skipped by the helper (it only calls back for authored ids).
		ForEachMaterialTextureId(Material, [&Referenced](std::string_view, const std::string& TextureId)
		{
			Referenced.insert(TextureId);
		});
	}

	// ── The DECODED CPU copies of the split R / M / AO maps ────────────────────────────────────────────
	//
	// The synthesiser below needs the PIXELS of up to three maps per material, and a level may bind the same
	// roughness map from twenty materials: caching the decoded, downsampled buffer keyed by texture id is what
	// keeps the composition O(unique maps) instead of O(material x map).
	struct FDecodedTexture
	{
		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba8;
	};
	std::unordered_map<std::string, FDecodedTexture> DecodedCache;

	// The manifest already owns the descriptor. Decode each record once in its traversal,
	// without a second linear lookup by id or retaining pixel data for simulation.
	const auto DecodeImage = [&](const FProjectTextureDesc& Texture, FDecodedTexture& Entry) -> bool
	{
		const std::string& TextureId = Texture.TextureId;
		const std::filesystem::path Path = ResolveProjectPath(Manifest.ProjectDir, Texture.PngPath);
		std::vector<std::byte>      Bytes;
		if (!ReadBinaryFile(Path, Bytes))
		{
			return false;
		}
		std::uint32_t Width  = 0;
		std::uint32_t Height = 0;
		if (!Services.Codecs->DecodeImageBytes(Bytes, Width, Height, Entry.Rgba8) || Width == 0
			|| Height == 0)
		{
			Entry.Rgba8.clear();
			return false;
		}
		std::uint32_t UploadWidth  = Width;
		std::uint32_t UploadHeight = Height;
		// A6: the budget is the HOST's (`MaxTextureEdge`), and `0` means "keep the source resolution" --
		// there is no importer-side absolute edge any more. Whatever the budget does reduce is COUNTED, so
		// "the map is 1024" can never again be a decision nobody can see.
		Stats.TextureSourceMaxEdge = (std::max)(Stats.TextureSourceMaxEdge, (std::max)(Width, Height));
		if (Config.bSimulationOnly)
		{
			return Entry.Rgba8.size() / 4u >= static_cast<std::size_t>(Width) * Height;
		}
		DownsampleRgba8IfNeeded(Entry.Rgba8, Width, Height, Config.MaxTextureEdge, UploadWidth,
			UploadHeight);
		if (UploadWidth != Width || UploadHeight != Height)
		{
			++Stats.TexturesDownsampled;
			MAHO_LOG_INFO("ProjectImporter",
				"texture '{}': {}x{} source -> {}x{} (host budget {} texels)",
				TextureId, Width, Height, UploadWidth, UploadHeight, Config.MaxTextureEdge);
		}
		Stats.TextureUploadMaxEdge =
			(std::max)(Stats.TextureUploadMaxEdge, (std::max)(UploadWidth, UploadHeight));
		Entry.Width  = UploadWidth;
		Entry.Height = UploadHeight;
		const std::size_t ByteCount = static_cast<std::size_t>(UploadWidth) * UploadHeight * 4u;
		if (Entry.Rgba8.size() < ByteCount)
		{
			Entry.Rgba8.clear();
			return false;
		}
		return true;
	};

	for (const Maho::FProjectTextureDesc& Texture : Manifest.Textures)
	{
		if (!Referenced.empty() && Referenced.find(Texture.TextureId) == Referenced.end())
		{
			continue;
		}
		FDecodedTexture Image;
		if (!DecodeImage(Texture, Image))
		{
			if (Referenced.contains(Texture.TextureId))
			{
				ReportIssue(EProjectAssetReferenceType::Texture, EProjectImportStageType::Decode,
					EProjectImportValidationType::CorruptFile, true, Texture.TextureId, Texture.TextureId,
					Texture.PngPath, 0, "required texture '" + Texture.TextureId + "' failed RGBA8 decode");
				return false;
			}
			continue;
		}
		if (Config.bSimulationOnly)
		{
			++Stats.TextureCount;
			continue;
		}
		const FDecodedTexture* Decoded = &DecodedCache.emplace(Texture.TextureId, std::move(Image)).first->second;
		// ── The sRGB DECISION (Gap #1 / 1.2) ───────────────────────────────────────────────────────────
		//
		//   * a NORMAL map and every ORM-ish data map are FORCED linear (`bSrgb = false`): decoding a normal's
		//     XY destroys the sign of its perturbation, and decoding a roughness / metallic channel turns a
		//     0.5 metal into 0.21;
		//   * a colour map is sRGB. The manifest's own `srgb` field wins when it is `true`; when it is absent
		//     the documented DEFAULT for an albedo / emissive role is `true`.
		const bool bDataRole = Texture.bNormalMap || (DataRole.find(Texture.TextureId) != DataRole.end());
		const bool bSrgb = bDataRole ? false : (Texture.bSrgb
			|| (ColourRole.find(Texture.TextureId) != ColourRole.end()));
		const std::uint32_t UploadWidth  = Decoded->Width;
		const std::uint32_t UploadHeight = Decoded->Height;
		const std::size_t ByteCount = static_cast<std::size_t>(UploadWidth) * UploadHeight * 4u;
		const Maho::FRHITextureHandle Handle = Services.Kit->CreateTextureFromRgba8Ex(Texture.TextureId,
			UploadWidth, UploadHeight, std::span<const std::byte>(Decoded->Rgba8.data(), ByteCount), bSrgb,
			/*bGenerateMips=*/true);
		if (!Handle.IsValid())
		{
			continue;
		}
		Textures.emplace(Texture.TextureId, Handle);
		// Gap5: remember the handle in the MODULE as well. The caller's result map is the resolver
		// `BuildMaterials` reads, while THIS list is what `ReleaseWorld` hands back to `RenderKit` -- it is
		// the only record that survives the caller's result object, and therefore the only way an
		// `ImportWorld` / `ReleaseWorld` cycle can leave the device with zero live textures.
		OwnedWorldTextures.push_back(Handle);
		if (bSrgb)
		{
			++Stats.SrgbTextures;
			// Remembered for `BuildMaterials`: the SURFACE flag must state what was really created, so an upload
			// that silently degraded to UNORM (a device failure) cannot make the shader skip a decode.
			SrgbTextureIds.insert(Texture.TextureId);
		}
		// A 1x1 / 1xN map legitimately carries no chain (the RHI cannot blit a non-uniform scale), so the
		// counter names the maps that really got one rather than the maps that asked.
		if (UploadWidth > 1u && UploadHeight > 1u)
		{
			++Stats.MipmappedTextures;
		}
	}

	if (Config.bSimulationOnly)
	{
		Checks.push_back(FProjectCheck{ true, "CPU texture decode complete ("
			+ std::to_string(Stats.TextureCount) + " maps, no upload)" });
		return true;
	}

	const auto FindDecoded = [&DecodedCache](const std::string& Id) -> const FDecodedTexture*
	{
		const auto It = DecodedCache.find(Id);
		return It == DecodedCache.end() ? nullptr : &It->second;
	};

	// ── Gap #1 / 1.2: SYNTHESISE one engine ORM texture from split R / M / AO maps ─────────────────
	//
	// A UE material may author its three ORM channels as three INDEPENDENT textures. Folding them onto the
	// scalar factors is what made every metal part of a converted level read as flat dielectric paint (the
	// manifest's `metallicFactor` is usually 0, and `Metalness * map.b` with a 0 multiplier is 0 forever).
	//
	// The engine's ORM packing is the UE one -- `R = AO, G = roughness, B = metallic` -- so the composition
	// below IS the format, not a conversion. A channel the bundle did not author takes its NEUTRAL default:
	//   * AO        -> `255` (fully unoccluded, i.e. "the map says nothing"),
	//   * roughness -> `153` (`153 / 255 == 0.6`, the `KDefaultSurfaceRoughness` the material defaults to),
	//   * metallic  -> `0`   (dielectric, the same default the scalar path uses).
	//
	// Size: the composed map is the union of the three sources' extents (a 256x256 roughness map and a
	// 512x512 AO map become one 512x512 ORM), with every source sampled NEAREST at the destination texel's
	// normalised position -- a channel mask is DATA, so interpolating it would invent values.
	//
	// Ownership: the resulting texture goes through the SAME `CreateTextureFromRgba8Ex` door, which means it is
	// tracked by `RenderKit` and pushed onto `OwnedWorldTextures` exactly like the decoded maps -- that is what
	// keeps the factory scene at ZERO leaked GPU handles with the synthesised maps in play.
	for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
	{
		if (Material.MaterialId.empty() || !Material.OrmTextureId.empty())
		{
			continue; // a packed ORM map wins: never compose over an authored one
		}
		if (Material.RoughnessTextureId.empty() && Material.MetallicTextureId.empty()
			&& Material.AmbientOcclusionTextureId.empty())
		{
			continue;
		}
		// ── The "three ids are ONE map" shortcut ────────────────────────────────────────────────────────
		//
		// A converter that already packed the ORM map often writes the SAME texture id into all three fields
		// (for example, pre-packed PBR asset bundles). That map IS `R = AO, G = roughness,
		// B = metallic`, so re-composing it from channel 0 of itself would turn every roughness value into an
		// AO value. Reusing the uploaded handle is both correct and free.
		if (!Material.RoughnessTextureId.empty()
			&& Material.RoughnessTextureId == Material.MetallicTextureId
			&& Material.RoughnessTextureId == Material.AmbientOcclusionTextureId)
		{
			if (const auto Existing = Textures.find(Material.RoughnessTextureId); Existing != Textures.end())
			{
				SynthesizedOrmByMaterial.insert_or_assign(Material.MaterialId, Existing->second);
			}
			continue;
		}
		const FDecodedTexture* Roughness = FindDecoded(Material.RoughnessTextureId);
		const FDecodedTexture* Metallic  = FindDecoded(Material.MetallicTextureId);
		const FDecodedTexture* Occlusion = FindDecoded(Material.AmbientOcclusionTextureId);
		if (Roughness == nullptr && Metallic == nullptr && Occlusion == nullptr)
		{
			continue; // nothing decodable: the scalar path is the honest answer
		}
		std::uint32_t OrmWidth  = 1;
		std::uint32_t OrmHeight = 1;
		for (const FDecodedTexture* Source : { Roughness, Metallic, Occlusion })
		{
			if (Source != nullptr)
			{
				OrmWidth  = (std::max)(OrmWidth, Source->Width);
				OrmHeight = (std::max)(OrmHeight, Source->Height);
			}
		}
		// NEAREST sampling of one channel at a normalised position, or the neutral default when absent.
		const auto SampleChannel = [](const FDecodedTexture* Source, std::uint32_t X, std::uint32_t Y,
			std::uint32_t OutWidth, std::uint32_t OutHeight, std::size_t Channel,
			std::uint8_t Neutral) -> std::uint8_t
		{
			if (Source == nullptr || Source->Width == 0u || Source->Height == 0u)
			{
				return Neutral;
			}
			const std::uint32_t SourceX = (std::min)(Source->Width - 1u,
				static_cast<std::uint32_t>((static_cast<std::uint64_t>(X) * Source->Width) / OutWidth));
			const std::uint32_t SourceY = (std::min)(Source->Height - 1u,
				static_cast<std::uint32_t>((static_cast<std::uint64_t>(Y) * Source->Height) / OutHeight));
			const std::size_t Index = (static_cast<std::size_t>(SourceY) * Source->Width + SourceX) * 4u
				+ Channel;
			if (Index >= Source->Rgba8.size())
			{
				return Neutral;
			}
			return static_cast<std::uint8_t>(Source->Rgba8[Index]);
		};

		std::vector<std::byte> Orm(static_cast<std::size_t>(OrmWidth) * OrmHeight * 4u);
		for (std::uint32_t Y = 0; Y < OrmHeight; ++Y)
		{
			for (std::uint32_t X = 0; X < OrmWidth; ++X)
			{
				const std::size_t Target = (static_cast<std::size_t>(Y) * OrmWidth + X) * 4u;
				Orm[Target + 0u] = static_cast<std::byte>(
					SampleChannel(Occlusion, X, Y, OrmWidth, OrmHeight, 0u, 255u));
				Orm[Target + 1u] = static_cast<std::byte>(
					SampleChannel(Roughness, X, Y, OrmWidth, OrmHeight, 0u, 153u));
				Orm[Target + 2u] = static_cast<std::byte>(
					SampleChannel(Metallic, X, Y, OrmWidth, OrmHeight, 0u, 0u));
				Orm[Target + 3u] = std::byte{ 255 };
			}
		}
		const std::string DebugName = "ORM:" + Material.MaterialId;
		// `bSrgb = false` is MANDATORY here: an ORM map is DATA. Uploading it as SRGB would decode the AO /
		// roughness / metallic channels through a gamma curve and a 0.5 roughness would come back as 0.21.
		const Maho::FRHITextureHandle Handle = Services.Kit->CreateTextureFromRgba8Ex(DebugName, OrmWidth,
			OrmHeight, std::span<const std::byte>(Orm.data(), Orm.size()), /*bSrgb=*/false,
			/*bGenerateMips=*/true);
		if (!Handle.IsValid())
		{
			continue;
		}
		SynthesizedOrmByMaterial.insert_or_assign(Material.MaterialId, Handle);
		OwnedWorldTextures.push_back(Handle);
		++Stats.SynthesizedOrmTextures;
		// The composed map is uploaded too, so it participates in the same budget census (A6). It can only
		// ever be the union of already-budgeted sources, so this never grows past the host's edge.
		Stats.TextureUploadMaxEdge =
			(std::max)(Stats.TextureUploadMaxEdge, (std::max)(OrmWidth, OrmHeight));
	}

	Stats.TextureCount = static_cast<std::uint32_t>(Textures.size());

	// ── The REQUIRED-texture verdict ─────────────────────────────────────────────────────────────────
	//
	// Every id a material binds is a required reference. The pre-filter already proved the file exists and
	// its chunk stream is complete; this is the second half -- the decode and the GPU upload -- so a map
	// that the codec or the device refused is a REFUSED import instead of a silently white surface.
	std::size_t FailedTextures = 0;
	for (const std::string& Required : Referenced)
	{
		if (Textures.find(Required) != Textures.end())
		{
			continue;
		}
		++FailedTextures;
		std::string OwnerId;
		std::string ResolvedPath;
		for (const Maho::FProjectMaterialDesc& Material : Manifest.Materials)
		{
			if (Material.AlbedoTextureId == Required || Material.NormalTextureId == Required
				|| Material.OrmTextureId == Required || Material.EmissiveTextureId == Required
				|| Material.RampTextureId == Required || Material.RoughnessTextureId == Required
				|| Material.MetallicTextureId == Required
				|| Material.AmbientOcclusionTextureId == Required)
			{
				OwnerId = Material.MaterialId;
				break;
			}
		}
		for (const Maho::FProjectTextureDesc& Texture : Manifest.Textures)
		{
			if (Texture.TextureId == Required)
			{
				ResolvedPath = Texture.PngPath;
				break;
			}
		}
		ReportIssue(Maho::EProjectAssetReferenceType::Texture, Maho::EProjectImportStageType::Upload,
			Maho::EProjectImportValidationType::CorruptFile, /*bRequired=*/true, Required, OwnerId,
			ResolvedPath, 0,
			"texture '" + Required + "' is bound by material '" + OwnerId
				+ "' but could not be decoded into an RGBA8 image or uploaded as a GPU texture");
	}
	// The Mipmap / sRGB / ORM observables of Gap #1 / 1.2 (one line per import): a level whose maps were
	// uploaded as UNORM single-level textures reports `0 / 0` here, which is exactly the defect this wave ends.
	MAHO_LOG_INFO("ProjectImporter",
		"texture chain: {} map(s) uploaded ({} hardware-sRGB, {} with a full mip chain, {} synthesised ORM)",
		Stats.TextureCount, Stats.SrgbTextures, Stats.MipmappedTextures, Stats.SynthesizedOrmTextures);
	Checks.push_back(Maho::FProjectCheck{ Stats.TextureCount > 0,
		"textures decoded + uploaded as GPU textures (" + std::to_string(Stats.TextureCount) + ", "
			+ std::to_string(Stats.SrgbTextures) + " hardware-sRGB, "
			+ std::to_string(Stats.MipmappedTextures) + " with a mip chain, "
			+ std::to_string(Stats.SynthesizedOrmTextures) + " synthesised ORM)" });
	// A6: the resolution census. It passes for BOTH legitimate outcomes -- "every map kept its authored
	// extent" (budget `0`, the default) and "the host asked for a smaller edge and every reduction is
	// accounted for" -- because the defect it guards against is a reduction nobody can see, not a
	// reduction as such.
	MAHO_LOG_INFO("ProjectImporter",
		"texture budget: largest source edge {} texels, largest uploaded {} texels, {} map(s) downsampled "
		"(host budget {})",
		Stats.TextureSourceMaxEdge, Stats.TextureUploadMaxEdge, Stats.TexturesDownsampled,
		Config.MaxTextureEdge);
	Checks.push_back(Maho::FProjectCheck{
		Config.MaxTextureEdge != 0u || Stats.TexturesDownsampled == 0u,
		"texture resolution: " + std::to_string(Stats.TexturesDownsampled) + " of "
			+ std::to_string(Stats.TextureCount) + " map(s) downsampled from a largest source edge of "
			+ std::to_string(Stats.TextureSourceMaxEdge) + " to a largest uploaded edge of "
			+ std::to_string(Stats.TextureUploadMaxEdge) + " texels (host budget "
			+ std::to_string(Config.MaxTextureEdge) + ")" });
	return FailedTextures == 0u;
}

[[nodiscard]] bool FProjectImporterModule::LoadMeshes()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	auto& MeshIds   = Result.MeshIds;
	auto& MeshSlots = Result.MeshSlots;
	auto& SubMeshTriangles = Result.SubMeshTriangles;
	const FImportServices Services = ResolveServices();

	// An EXPLICIT empty world has no geometry to decode, and that is a success: the report says so instead
	// of failing a "meshes > 0" row the bundle never promised to satisfy.
	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"empty world: the manifest declares no meshes and no instances, so no .glb is decoded" });
		return true;
	}

	std::size_t FailedMeshes = 0;
	std::unordered_set<std::string> Referenced;
	for (const Maho::FProjectInstanceDesc& Instance : Manifest.Instances)
	{
		Referenced.insert(Instance.MeshId);
	}
	// The skeletal half is NOT spawned (this build has no skeletal runtime), so its meshes are not decoded:
	// the manifest already reported the capability refusal, and uploading geometry nobody draws would only
	// inflate the GPU census of a world that is going to be refused anyway.

	// Every world this importer loads keeps the cluster-LOD geometry path: the whole-mesh door exists on the
	// render kit (`UploadStaticMeshRaw`) and stays available, but a package that wants it states so through
	// the host, never by an implicit size heuristic that would make two identical bundles load differently.
	Result.bWholeMeshWorld = false;

	std::uint64_t Triangles = 0;
	// The generic vertex-slot census: how many auxiliary attribute streams the loaded files really
	// carried, and how many slots had to be dropped because they were not parallel to `POSITION`. Two
	// numbers, because "the DCC declared COLOR_0 and nothing arrived" and "the stream was partial and got
	// dropped" are completely different defects and a picture can show neither.
	std::uint32_t AuxSlotStreams  = 0;
	std::uint32_t DroppedAuxSlots = 0;
	for (const Maho::FProjectMeshDesc& Mesh : Manifest.Meshes)
	{
		if (!Referenced.empty() && Referenced.find(Mesh.MeshId) == Referenced.end())
		{
			continue;
		}
		const std::filesystem::path Path = ResolveProjectPath(Manifest.ProjectDir, Mesh.GlbPath);
		// ONE parse: the material-slot slices become the GPU meshes, and respecting the slots costs no
		// second file decode.
		std::vector<MahoProjectImportGlb::FGlbSubMesh> SubMeshes;
		MahoProjectImportGlb::FGlbLoadStats           GlbStats;
		std::string                                   GlbError;
		// The declared attribute -> generic-slot mapping (an empty list means the DEFAULT mapping, which
		// is what a bundle that predates `vertexSlotBindings` means).
		const std::vector<MahoProjectImportGlb::FGlbAuxSlotBinding> AuxBindings = ToGlbAuxBindings(Mesh);
		if (!MahoProjectImportGlb::LoadGlbFileSubMeshes(Path, SubMeshes, &GlbStats, &GlbError, AuxBindings))
		{
			// A `.glb` that survived the pre-filter but still does not decode is a REQUIRED failure: the
			// entities that name this mesh could never be drawn, and importing them without geometry is the
			// "the level is empty" bug this build refuses.
			ReportIssue(Maho::EProjectAssetReferenceType::Mesh, Maho::EProjectImportStageType::Decode,
				Maho::EProjectImportValidationType::CorruptFile, /*bRequired=*/true, Mesh.MeshId, Mesh.MeshId,
				Mesh.GlbPath, 0,
				"mesh '" + Mesh.MeshId + "' could not be decoded from '" + Mesh.GlbPath + "': "
					+ (GlbError.empty() ? "not a readable Binary glTF 2.0 file" : GlbError));
			++FailedMeshes;
			continue;
		}
		AuxSlotStreams += GlbStats.AuxSlotStreamCount;
		DroppedAuxSlots += GlbStats.DroppedAuxSlotCount;
		const bool bMultiSlot = SubMeshes.size() > 1u;
		std::vector<Maho::FProjectMeshSlot> Slots;
		Slots.reserve(SubMeshes.size());
		for (const MahoProjectImportGlb::FGlbSubMesh& Sub : SubMeshes)
		{
			const std::uint32_t TriangleCount = static_cast<std::uint32_t>(Sub.Geometry.Indices.size() / 3u);
			Triangles += TriangleCount;
			std::uint32_t MeshId = Maho::KInvalidMeshId;
			if (!Config.bSimulationOnly)
			{
				const std::string DebugName = bMultiSlot
					? (Mesh.MeshId + "#slot" + std::to_string(Sub.MaterialSlotIndex))
					: Mesh.MeshId;
				MeshId = Services.Kit->UploadStaticMesh(Sub.Geometry, DebugName);
				if (MeshId == Maho::KInvalidMeshId)
				{
					ReportIssue(EProjectAssetReferenceType::Mesh, EProjectImportStageType::Upload,
						EProjectImportValidationType::CorruptFile, true, Mesh.MeshId, Mesh.MeshId,
						Mesh.GlbPath, 0, "failed to upload mesh slot '" + DebugName + "'");
					return false;
				}
				OwnedMeshIds.push_back(MeshId);
				SubMeshTriangles.emplace(MeshId, TriangleCount);
			}
			Slots.push_back(FProjectMeshSlot{ Sub.MaterialSlotIndex, MeshId, TriangleCount });
		}
		if (Slots.empty())
		{
			ReportIssue(Maho::EProjectAssetReferenceType::Mesh, Maho::EProjectImportStageType::Upload,
				Maho::EProjectImportValidationType::CorruptFile, /*bRequired=*/true, Mesh.MeshId, Mesh.MeshId,
				Mesh.GlbPath, 0,
				"mesh '" + Mesh.MeshId + "' decoded but no material slot could be uploaded to the GPU");
			++FailedMeshes;
			continue;
		}
		if (bMultiSlot)
		{
			++Stats.MultiSlotMeshCount;
			const std::uint32_t Widest = static_cast<std::uint32_t>(Slots.size());
			if (Widest > Stats.MaxMaterialSlots)
			{
				Stats.MaxMaterialSlots = Widest;
			}
		}
		Stats.SubMeshCount += static_cast<std::uint32_t>(Slots.size());
		// The primary entry keeps the historical map usable: `MeshIds[glb]` is the mesh the file's
		// FIRST slot uploads, exactly the single mesh the merged loader used to produce for slot 0.
		if (!Config.bSimulationOnly)
		{
			MeshIds.emplace(Mesh.MeshId, Slots.front().MeshId);
		}
		MeshSlots.emplace(Mesh.MeshId, std::move(Slots));
	}
	Stats.MeshAssetCount = static_cast<std::uint32_t>(MeshSlots.size());
	if (Config.bSimulationOnly)
	{
		Checks.push_back(FProjectCheck{ FailedMeshes == 0, "CPU geometry decoded ("
			+ std::to_string(Stats.MeshAssetCount) + " meshes, " + std::to_string(Stats.SubMeshCount)
			+ " slots, " + std::to_string(Triangles) + " triangles, no upload)" });
		return FailedMeshes == 0u;
	}
	Checks.push_back(Maho::FProjectCheck{ Stats.MeshAssetCount > 0,
		"glb meshes parsed + uploaded (" + std::to_string(Stats.MeshAssetCount) + " files -> "
			+ std::to_string(Stats.SubMeshCount) + " slot meshes, "
			+ std::to_string(Stats.MultiSlotMeshCount) + " multi-material files, widest "
			+ std::to_string(Stats.MaxMaterialSlots) + " slots, "
			+ std::to_string(static_cast<unsigned long long>(Triangles)) + " triangles, "
			+ std::to_string(AuxSlotStreams) + " generic vertex-slot streams"
			+ ((DroppedAuxSlots > 0u)
					? (", " + std::to_string(DroppedAuxSlots)
						+ " slot(s) dropped as not parallel to POSITION")
					: std::string())
			+ ")" });
	// The geometry representation is a first-class, reported fact: an acceptance run must be able to say
	// WHICH path drew the level, because "the far half is missing" is a different bug on each.
	Checks.push_back(Maho::FProjectCheck{ true,
		Result.bWholeMeshWorld
			? std::string("geometry path: WHOLE-MESH (1 sub-mesh = 1 range, 1 object = 1 instance)")
			: std::string("geometry path: cluster LOD (1 object = 1 GPU instance; the GPU expands the "
						  "visible clusters, so there is no CPU cluster expansion at any size)") });
	return FailedMeshes == 0u;
}

void FProjectImporterModule::BuildMaterials()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	auto& Textures  = Result.Textures;
	auto& Materials = Result.Materials;

	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"empty world: no material is declared, so the surface table is empty by design" });
		return;
	}

	for (const Maho::FProjectMaterialDesc& Desc : Manifest.Materials)
	{
		Maho::FProjectSurface Surface;
		Surface.BaseColor = Desc.BaseColor;
		Surface.Roughness = Desc.Roughness;
		Surface.Metallic  = Desc.Metallic;
		if (const auto It = Textures.find(Desc.AlbedoTextureId); It != Textures.end())
		{
			Surface.Albedo = It->second;
		}
		if (const auto It = Textures.find(Desc.NormalTextureId); It != Textures.end())
		{
			Surface.Normal = It->second;
		}
		if (const auto It = Textures.find(Desc.OrmTextureId); It != Textures.end())
		{
			Surface.Orm = It->second;
		}
		// Gap #1 / 1.2: the SYNTHESISED ORM map from split R / M / AO textures. A packed `ormTextureId` above
		// already won; this fills the hole that a three-map material used to fall through, which is exactly the
		// class of surface that lost its metalness and rendered as flat dielectric paint.
		if (!Surface.Orm.IsValid())
		{
			if (const auto It = SynthesizedOrmByMaterial.find(Desc.MaterialId);
				It != SynthesizedOrmByMaterial.end())
			{
				Surface.Orm = It->second;
			}
		}
		// 3A-3 / F3: the emissive map. `Textures` is the uploaded-handle map, so an id the bundle named but
		// whose PNG failed to upload simply leaves the handle invalid -- and an invalid handle is exactly the
		// pre-F3 "factor only" surface.
		if (const auto It = Textures.find(Desc.EmissiveTextureId); It != Textures.end())
		{
			Surface.EmissiveTexture = It->second;
		}
		// ── The ORM double-insurance ─────────────────────────────────────────────────────────
		//
		// The shader combines the scalar channels MULTIPLICATIVELY with the map:
		// `Metalness = Metalness * Orm.b` and `Roughness = Roughness * Orm.g`. That is wrong the moment
		// a real ORM map arrives together with glTF's DEFAULT `metallicFactor = 0.0`: the map's blue
		// channel -- the one that says "this texel is steel, that one is rubber" -- gets multiplied by
		// zero, so every genuinely metallic part of an industrial level renders as flat dielectric
		// paint. The scalar must therefore be `1` (a pure pass-through) whenever the map owns the
		// channel. Two independent nets, because either one alone leaves a hole:
		//   * METALLIC: an ORM-bearing material that never authored metalness is metal-driven by the
		//     map, never zeroed by the default;
		//   * ROUGHNESS: same story for an untouched default roughness -- the map's green channel is
		//     the authored micro-roughness and a 0.6 multiplier would muddy every mirror-polished part.
		// A material that DID author its scalars keeps them: this only ever replaces "the exporter said
		// nothing", which is why it cannot move a value the artist chose.
		if (Surface.Orm.IsValid())
		{
			if (Surface.Metallic <= 0.001f)
			{
				Surface.Metallic = 1.0f;
			}
			if (std::fabs(Surface.Roughness - KDefaultSurfaceRoughness) <= 0.001f)
			{
				Surface.Roughness = 1.0f;
			}
		}
		// The shading model travels with the surface now. The old code collapsed `STYLIZE_UNLIT`
		// (421 of the level's 453 materials) onto `bUnlit`, then FORCED `Metallic = 0`,
		// `Roughness >= 0.9` and `Emissive = BaseColor * 0.10` on all of them -- one flat,
		// self-lit, shadowless surface for the entire level. That is gone: a `StylizedToon` surface
		// keeps its OWN roughness / metalness and gets its dark side painted by its `ShadowTint`,
		// while a genuine `Unlit` material is the only one that emits without being lit.
		Surface.ShadingModelType       = Desc.ShadingModelType;
		Surface.BlendModeType          = Desc.BlendModeType;
		Surface.AlphaCutoff            = Desc.AlphaCutoff;
		Surface.ShadowTint             = Desc.ShadowTint;
		Surface.DirectLightScale       = Desc.DirectLightScale;
		Surface.ShadowDirectLightScale = Desc.ShadowDirectLightScale;
		Surface.ToonRampHardness       = Desc.ToonRampHardness;
		Surface.UvTiling               = Desc.UvTiling;
		if (Desc.Emissive.LengthSq() > 0.0f)
		{
			Surface.Emissive = Maho::FVec4{ Desc.Emissive.X, Desc.Emissive.Y, Desc.Emissive.Z, 1.0f };
		}
		// 3A-3 / F3: the EMISSIVE MAP half. Two cases, and the second one is the whole point of the fix:
		//   * a material with a map and a NON-zero factor -- the factor tints the map;
		//   * a material with a map and `emissiveFactor == [0,0,0]` (42 of this level's 62 emissive
		//     materials, e.g. `m_billboard` / `m_controldeskpainted`) -- ALL of the light lives in the map,
		//     so the factor becomes WHITE and the map alone decides the colour. Before F3 these emitted
		//     nothing, which is why their 1828 instances read as black holes in the frame.
		if (Surface.EmissiveTexture.IsValid())
		{
			if (!(Desc.Emissive.LengthSq() > 0.0f))
			{
				Surface.Emissive = Maho::FVec4{ 1.0f, 1.0f, 1.0f, 1.0f };
			}
			Surface.Emissive.W = ClampFloat(Desc.EmissiveIntensity, 0.0f, 512.0f);
			++Stats.EmissiveMaterials;
		}
		// An `Unlit` material with no authored emission still has to READ as its base colour, and the
		// unlit branch does that from `BaseColor` -- so no fabricated emission is added here.
		// ── Wave 2 / E3: the TOON RAMP LUT + the GENERIC VERTEX-SLOT bindings ───────────────────────────
		//
		// `VertexTintSlot` is the field that ends "every surface is dyed by its own `COLOR_0`": the native
		// manifest defaults it to `0xFF` ("this material reads no tint slot"), so a MahoStudio mesh whose
		// `COLOR_0` really holds `[Curvature, AO, UpMask, Ground]` keeps its authored albedo. All four are
		// pure passthrough of the parsed declaration -- nothing here re-derives a binding.
		if (const auto Ramp = Textures.find(Desc.RampTextureId); Ramp != Textures.end())
		{
			Surface.RampTexture = Ramp->second;
			Surface.bRampSrgb   = SrgbTextureIds.find(Desc.RampTextureId) != SrgbTextureIds.end();
		}
		Surface.VertexTintSlot    = Desc.VertexTintSlot;
		Surface.TangentSlot       = Desc.TangentSlot;
		Surface.OutlineNormalSlot = Desc.OutlineNormalSlot;
		Surface.bBlockoutMaterial = Desc.bBlockoutMaterial;
		// ── W3-R3-R1 (round 4): the DECAL-surface fields inherited from `materials[]` ──────────────────
		// The compiler authors the atlas cell / decal strength / multiplicative blend on the MATERIAL, and
		// the decal path reads them from the resolved surface (`WorldEnvironment.cpp`). Copying them here is
		// what makes the 75 sub-rect materials and the multiply recipe reachable at all -- the previous
		// loader parsed neither, so every decal sampled the whole atlas at strength 1 and every puddle was
		// drawn as an `AlphaBlend` white card.
		Surface.UvSubRect    = Desc.UvSubRect;
		Surface.OpacityLevel = Desc.OpacityLevel;
		Surface.bModulate    = Desc.bModulate;
		// The BLEND-MODE census: the manifest's own ordinal. `1` = Masked (alpha clip), `2` =
		// Translucent (hardware alpha blend). Counted here, at the ONE place a manifest material becomes
		// a resolved surface, so the number can never disagree with what the renderer was handed.
		if (Surface.BlendModeType >= 2u)
		{
			++Stats.TranslucentMaterials;
		}
		else if (Surface.BlendModeType == 1u)
		{
			++Stats.MaskedMaterials;
		}
		// ── Gap #1 / 1.2: the sRGB transfer flags + the two-sided bit ─────────────────────────────────
		//
		// The flags are read back from what `LoadTextures` REALLY uploaded (`SrgbTextureIds`), never from the
		// manifest's intent: a map the kit failed to create as an SRGB image must not claim to be one, or the
		// fragment stage would skip a decode that never happened and the surface would read far too bright.
		Surface.bAlbedoSrgb   = !Desc.AlbedoTextureId.empty() && Surface.Albedo.IsValid()
			&& (SrgbTextureIds.find(Desc.AlbedoTextureId) != SrgbTextureIds.end());
		Surface.bEmissiveSrgb = !Desc.EmissiveTextureId.empty() && Surface.EmissiveTexture.IsValid()
			&& (SrgbTextureIds.find(Desc.EmissiveTextureId) != SrgbTextureIds.end());
		Surface.bTwoSided     = Desc.bTwoSided;
		if (Desc.bTwoSided)
		{
			++Stats.TwoSidedMaterials;
		}
		Materials.emplace(Desc.MaterialId, Surface);
	}
	Stats.MaterialCount = static_cast<std::uint32_t>(Materials.size());
	Checks.push_back(Maho::FProjectCheck{ Stats.MaterialCount > 0,
		"material table resolved to PBR + shading-model surfaces (" + std::to_string(Stats.MaterialCount)
			+ ", " + std::to_string(CountShadingModel(1u)) + " stylized / "
			+ std::to_string(CountShadingModel(0u)) + " physical / "
			+ std::to_string(CountShadingModel(4u)) + " glass / "
			+ std::to_string(CountShadingModel(5u)) + " unlit / "
			+ std::to_string(Stats.TwoSidedMaterials) + " two-sided)" });
	// The blend-mode census. It is reported, never asserted on a level-by-level basis (a stylised
	// level may legitimately ship no glass), but a level whose windows ARE authored translucent and
	// whose counter reads 0 is exactly the "every window is a solid brick" symptom, so the number has
	// to be visible in the self-check rather than inferred from the picture.
	Checks.push_back(Maho::FProjectCheck{ true,
		"blend-mode census: " + std::to_string(Stats.TranslucentMaterials) + " translucent / "
			+ std::to_string(Stats.MaskedMaterials) + " masked materials of "
			+ std::to_string(Stats.MaterialCount) });
	// 3A-3 / F3: the emissive census. Reported, not asserted: a level may legitimately ship no emissive
	// maps, but a level whose manifest DOES carry 62 of them and whose counter reads 0 has lost the chain
	// between the parser and the component -- and that is exactly the "the lamps are black" symptom.
	Checks.push_back(Maho::FProjectCheck{ true,
		"emissive-map census: " + std::to_string(Stats.EmissiveMaterials) + " of "
			+ std::to_string(Stats.MaterialCount) + " materials own a live emissive map" });
}

/// @brief How many resolved materials use `ShadingModel` (`0` .. `6`, the `EShadingModelType` ordinals).
[[nodiscard]] std::size_t FProjectImporterModule::CountShadingModel(std::uint32_t ShadingModel) const noexcept
{
	std::size_t Count = 0;
	for (const auto& Entry : ActiveResult->Materials)
	{
		if (Entry.second.ShadingModelType == ShadingModel)
		{
			++Count;
		}
	}
	return Count;
}

void FProjectImporterModule::LoadMaterialAssets()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;

	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"empty world: no material asset is declared, so no engine material is registered" });
		return;
	}

	// ── The service probe ─────────────────────────────────────────────────────────────────────────────────
	//
	// `GetMaterialService()` is a header-only null check, so a cook / CLI / headless process with no
	// `Material.dll` reports the fact and keeps the resolved slot-based surface for every material. It is
	// deliberately NOT `Initialize`d here: the HOST owns that lifecycle (it decides the ring depth, the DDC
	// directory and whether the four default textures are created), and an importer that initialized a global
	// service would silently override those choices.
	Maho::IMaterialService* const Material = Maho::GetMaterialService();
	if (Material == nullptr)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"IMaterialService is not installed: the converted .mmat / .mmatinst files are skipped and every "
			"surface keeps its resolved slot-based path" });
		return;
	}

	// The masters must exist before any instance names one, and a bundle may share a `.mmat` between several
	// manifest materials (that is the whole point of an instance), so the registration is keyed by PATH.
	std::unordered_map<std::string, Maho::FMaterialHandle> MasterByPath;
	// M3-4: the same key, for the paths whose COOKED blob was read and REJECTED. It has to be remembered
	// separately from `MasterByPath` (a rejected blob registers no handle) because the second manifest
	// material that names the same `.mmat` must be skipped for the same reason -- without re-reading the
	// same broken blob, and without double-counting it into `SkippedMasters`.
	std::unordered_set<std::string> RejectedCookedPaths;
	std::size_t SkippedMasters = 0;
	std::size_t SkippedInstances = 0;
	// A MANIFEST-side count, printed with the failures below: "0 masters registered" is indistinguishable from
	// "the manifest named no `.mmat` at all" in a summary line, and those two are completely different bugs.
	std::size_t DeclaredMasters = 0;
	std::size_t DeclaredInstances = 0;

	for (const Maho::FProjectMaterialDesc& Desc : Manifest.Materials)
	{
		if (!Desc.MmatPath.empty())
		{
			++DeclaredMasters;
			// Counted ONLY when a master is declared too: an instance without a master can never be created (its
			// parent layout is what it resolves against), so folding those into the coverage number would report a
			// permanent, meaningless shortfall on a bundle whose other 230 materials never had a `.mmat`.
			if (!Desc.MmatInstPath.empty())
			{
				++DeclaredInstances;
			}
		}
	}

	for (const Maho::FProjectMaterialDesc& Desc : Manifest.Materials)
	{
		Maho::FMaterialHandle MasterHandle;
		if (!Desc.MmatPath.empty())
		{
			// ── M3-4: the COOKED door, tried BEFORE the source door ─────────────────────────────────
			//
			// A `.mcmat` living next to the declared `.mmat` (same directory, same stem, `.mcmat`
			// extension) IS this material: it carries the frozen analysis, the parameter layout and one
			// `FProgramKey` per pass -- everything the source `.mmat` would otherwise have to be
			// deserialized, ABI pre-flighted, analyzed, GLSL-emitted and compiled into. Registering it
			// costs one file read and the service's own hash check: zero JSON parse, zero emitter run,
			// zero `shaderc` invoke, which is what makes the SPIR-V-only shipping build possible at all.
			//
			// It is AUTHORITATIVE in BOTH directions, and that symmetry is the whole point of the dual
			// path:
			//   - `.mcmat` present and valid    -> that blob IS the master; `.mmat` text is never read;
			//   - `.mcmat` present and REJECTED  -> the material is skipped (counted + reported below),
			//     never silently re-derived from the source it was cooked from. Falling back there would
			//     make a shipped material a function of which artifact happened to break, and in a
			//     SPIR-V-only build there is no source door to fall back to in the first place.
			//
			// This plugin still includes NO material-compiler header and names none of its types: the
			// cooked bytes go to `IMaterialService`, the only door a Runtime host has, so
			// `ProjectImporter.dll` keeps its one-DLL dependency set.
			//
			// The one thing the cooked door does NOT re-apply is the manifest's blend / shading copy
			// (`Asset.BlendMode` / `ShadingModel` / `bTwoSided` in the source arm below): the `.mcmat`
			// carries those as part of the COOK, so a manifest that changed them without re-cooking is a
			// stale artifact, and the fix is to re-cook, not to patch one field after registration.
			//
			// (`Stats.MaterialServiceSurfaceCode` deliberately stays a SOURCE-side census: the cooked
			// blob never exposes the author block, and that counter is reported, never asserted.)
			bool bCookedMasterRejected = RejectedCookedPaths.find(Desc.MmatPath) != RejectedCookedPaths.end();
			if (!bCookedMasterRejected && MasterByPath.find(Desc.MmatPath) == MasterByPath.end())
			{
				// Deduped by PATH for the same reason the source door below is: several manifest
				// materials may name ONE `.mmat` (that is what a material instance is), so the second
				// name must resolve through the map instead of registering a second master.
				const std::filesystem::path MasterPath =
					ResolveProjectPath(Manifest.ProjectDir, Desc.MmatPath);
				const std::filesystem::path CookedPath =
					std::filesystem::path(MasterPath).replace_extension(".mcmat");
				// `ReadBinaryFile` answers `false` for "absent", "empty" and "unreadable" alike, and those
				// three mean the same thing here: there is no cooked blob to trust, so the source door
				// below decides in Dev / Editor and the SPIR-V-only arm reports the missing blob. A blob
				// that IS read is authoritative even when the service rejects it (the `else` below).
				std::vector<std::byte> CookedBytes;
				if (ReadBinaryFile(CookedPath, CookedBytes) && !CookedBytes.empty())
				{
					Maho::FMaterialCompileDiagnostic CookedDiagnostic;
					const Maho::FMaterialHandle Cooked =
						Material->RegisterCookedMaterialBytes(CookedBytes, &CookedDiagnostic);
					if (Cooked.IsValid())
					{
						// Registered from the blob ALONE and inserted into the SAME path map the source
						// door fills, so the chain right below hands it out unchanged -- every instance
						// of this master then resolves against the cooked parameter layout.
						MasterByPath.emplace(Desc.MmatPath, Cooked);
						OwnedMaterialMasters.push_back(Cooked);
						++Stats.MaterialServiceMasters;
					}
					else
					{
						bCookedMasterRejected = true;
						RejectedCookedPaths.insert(Desc.MmatPath);
						++SkippedMasters;
						if (SkippedMasters <= 3u)
						{
							MAHO_LOG_WARN("ProjectImporter",
								"cooked `.mcmat` '{}' was rejected by "
								"IMaterialService::RegisterCookedMaterialBytes (section '{}', line {}): {}",
								Desc.MmatPath, CookedDiagnostic.Section, CookedDiagnostic.Line,
								CookedDiagnostic.Message);
						}
					}
				}
			}

			if (const auto Existing = MasterByPath.find(Desc.MmatPath); Existing != MasterByPath.end())
			{
				MasterHandle = Existing->second;
			}
			else if (bCookedMasterRejected)
			{
				// A `.mcmat` EXISTED and was rejected: counted and reported in the probe above (once per
				// PATH -- `RejectedCookedPaths` is what keeps a shared `.mmat` from being re-probed and
				// double-counted), and the material is SKIPPED. Reading the `.mmat` here is exactly the
				// silent second door M3-4 removes; see the rationale at the top of this iteration.
			}
			else
			{
				// ── THE SOURCE DOOR: `Dev` / `Editor` only, CLOSED when `MAHO_SPIRV_ONLY` ────────────
				//
				// `RegisterMaterial` compiles through the REVERSE fallback registration (`Material`
				// forwards to whichever `IMaterialFallbackCompiler` is installed), which is why this
				// branch needs no compiler header here: it is the same door the pre-M3 importer used,
				// byte for byte. A shipping build carries no analyzer / emitter / `shaderc` at all, so
				// there the arm below reports the missing cooked blob instead.
#if defined(MAHO_SPIRV_ONLY) && MAHO_SPIRV_ONLY
				++SkippedMasters;
				if (SkippedMasters <= 3u)
				{
					// One line per mode, never 453: the coverage warning at the end of this function
					// reports the total, so an operator sees both the reason and the scale.
					MAHO_LOG_ERROR("ProjectImporter",
						"cooked .mcmat '{}' is required in SPIR-V-only shipping builds", Desc.MmatPath);
				}
#else
				const std::filesystem::path Path = ResolveProjectPath(Manifest.ProjectDir, Desc.MmatPath);
				std::vector<std::byte>      Bytes;
				// ── The DESERIALIZE door is the service's own ──────────────────────────────────────────
				//
				// `DeserializeMaterialAsset` runs the SAME reflection codec `ImportWorld`'s own `.mmat` loader
				// would, so the schema (Params / Layers / SurfaceCode / UsageFlags) can never disagree with what
				// the engine's analyzer expects. A bundle whose JSON is older than the plugin's schema fails HERE
				// (counted) instead of producing a half-populated asset.
				Maho::FMaterialAsset Asset;
				const bool bRead = ReadBinaryFile(Path, Bytes) && !Bytes.empty();
				// ── The reader is THIS plugin's own (`MaterialAssetJson.h`), never the archive codec ─────────
				//
				// `IMaterialService::DeserializeMaterialAsset` routes through the process-wide
				// `IReflectRegistry`, which is keyed by TYPE NAME: a host that has already registered a
				// different struct called `FMaterialAsset` (the asset hub does) makes the material plugin's
				// builder get REJECTED, after which the archive "successfully" deserializes into the foreign
				// descriptor and every field silently stays at its default. That is a silent zero-master bridge,
				// which is exactly what this wave must not ship. `MiniJson` + `MaterialAssetJson` has no such
				// coupling and fails LOUDLY.
				std::string ParseError;
				MahoProjectImportJson::FJsonValue Root;
				const bool bDeserialized = bRead
					&& MahoProjectImportJson::Parse(
						std::string_view(reinterpret_cast<const char*>(Bytes.data()), Bytes.size()), Root,
						&ParseError)
					&& Maho::ProjectImportDetail::MaterialAssetJson::ReadMaterialAsset(Root, Asset);
				if (bDeserialized)
				{
					// ── The ABI PRE-FLIGHT (see `MaterialAssetJson.h`) ─────────────────────────────────────
					//
					// A `.mmat` whose author code reaches a member the emitter does not declare is ACCEPTED by
					// registration and then fails at SPIR-V time, once per permutation -- 140 `shaderc` errors for
					// one converted level, none of which a frame can act on. Checking the contract HERE keeps the
					// failure to ONE line, names the member and the author line, and leaves that surface on the
					// resolved slot-based path that already shades it.
					std::string   AbiMember;
					std::uint32_t AbiLine = 0;
					std::string   AbiMessage;
					if (!Maho::ProjectImportDetail::MaterialAssetJson::ValidatePixelParamsAbi(Asset.SurfaceCode,
							AbiMember, AbiLine, AbiMessage)
						|| !Maho::ProjectImportDetail::MaterialAssetJson::ValidatePixelParamsAbi(
							Asset.CustomLightingCode, AbiMember, AbiLine, AbiMessage))
					{
						++SkippedMasters;
						if (SkippedMasters <= 3u)
						{
							MAHO_LOG_WARN("ProjectImporter",
								"`.mmat` '{}' is not registered: {} (author line {})", Desc.MmatPath, AbiMessage,
								AbiLine);
						}
						continue;
					}
					// The manifest is the AUTHORITY for the raster / blend identity (it is what the resolved
					// surface was built from); the `.mmat` is the authority for the shader body. Copying the two
					// enumerators across keeps the engine material and the render record from disagreeing
					// about "is this surface translucent".
					Asset.BlendMode    = static_cast<Maho::EMaterialBlendModeType>(
						(Desc.BlendModeType < static_cast<std::uint32_t>(Maho::EMaterialBlendModeType::PremultipliedAlpha))
							? Desc.BlendModeType
							: 0u);
					Asset.ShadingModel = static_cast<Maho::EShadingModelType>(
						(Desc.ShadingModelType < static_cast<std::uint32_t>(Maho::EShadingModelType::Count))
							? Desc.ShadingModelType
							: 0u);
					Asset.bTwoSided = Desc.bTwoSided;
					if (Asset.Name.empty())
					{
						Asset.Name = Desc.Name.empty() ? Desc.MaterialId : Desc.Name;
					}
					Maho::FMaterialCompileDiagnostic Diagnostic;
					const Maho::FMaterialHandle Registered = Material->RegisterMaterial(Asset, &Diagnostic);
					if (Registered.IsValid())
					{
						MasterHandle = Registered;
						MasterByPath.emplace(Desc.MmatPath, Registered);
						OwnedMaterialMasters.push_back(Registered);
						++Stats.MaterialServiceMasters;
						if (!Asset.SurfaceCode.empty())
						{
							++Stats.MaterialServiceSurfaceCode;
						}
					}
					else
					{
						++SkippedMasters;
						// ONE line per distinct failure MODE (the first three), never 453: the path and the reason
						// are what an operator needs, and a per-material flood would be unreadable. The service's
						// own diagnostic carries the sandbox SECTION and LINE, which is the difference between
						// "the analyzer rejected this" and "the importer passed the wrong asset".
						if (SkippedMasters <= 3u)
						{
							MAHO_LOG_WARN("ProjectImporter",
								"`.mmat` '{}' was rejected by IMaterialService::RegisterMaterial (section '{}', "
								"line {}): {}",
								Desc.MmatPath, Diagnostic.Section, Diagnostic.Line, Diagnostic.Message);
						}
					}
				}
				else
				{
					++SkippedMasters;
					if (SkippedMasters <= 3u)
					{
						MAHO_LOG_WARN("ProjectImporter",
							"`.mmat` '{}' could not be read ({} bytes, {})", Desc.MmatPath, Bytes.size(),
							ParseError.empty() ? "not a material document" : ParseError);
					}
				}
#endif
			}
		}

		// No master means no instance: an instance's parent handle is what resolves its parameter layout, so an
		// instance created against an invalid parent would answer `0xFFFFFFFF` from `GetInstanceIndex` -- i.e. a
		// binding that looks live and addresses nothing.
		if (!MasterHandle.IsValid() || Desc.MmatInstPath.empty())
		{
			continue;
		}
		const std::filesystem::path InstancePath = ResolveProjectPath(Manifest.ProjectDir, Desc.MmatInstPath);
		std::vector<std::byte>      InstanceBytes;
		Maho::FMaterialInstanceAsset InstanceAsset;
		std::string                  InstanceParseError;
		MahoProjectImportJson::FJsonValue InstanceRoot;
		const bool bInstanceRead = ReadBinaryFile(InstancePath, InstanceBytes) && !InstanceBytes.empty()
			&& MahoProjectImportJson::Parse(
				std::string_view(reinterpret_cast<const char*>(InstanceBytes.data()), InstanceBytes.size()),
				InstanceRoot, &InstanceParseError)
			&& Maho::ProjectImportDetail::MaterialAssetJson::ReadInstanceAsset(InstanceRoot, InstanceAsset);
		if (!bInstanceRead)
		{
			++SkippedInstances;
			if (SkippedInstances <= 3u)
			{
				MAHO_LOG_WARN("ProjectImporter",
					"`.mmatinst` '{}' could not be read ({} bytes, {})", Desc.MmatInstPath,
					InstanceBytes.size(),
					InstanceParseError.empty() ? "not a material-instance document" : InstanceParseError);
			}
			continue;
		}
		// The parent is the LIVE handle this loop just registered, never the guid the file carries: the guid
		// would need a second resolution pass and would silently attach to another material after a hot reload.
		InstanceAsset.ParentMaterialHandle = MasterHandle;
		const Maho::FMaterialInstanceHandle InstanceHandle = Material->CreateInstance(InstanceAsset);
		if (!InstanceHandle.IsValid())
		{
			++SkippedInstances;
			continue;
		}
		OwnedMaterialInstances.push_back(InstanceHandle);
		++Stats.MaterialServiceInstances;

		// ── The PBR scalars, pushed as INSTANCE values (0 recompiles) ────────────────────────────────────
		//
		// A converted `.mmatinst` only carries the parameters its source instance overrode, so the manifest's
		// `roughnessFactor` / `metallicFactor` are the values the LEVEL is graded on. `SetInstance*` returns
		// `false` for a name the material does not declare, which is exactly the "this master has no such
		// parameter" case and is therefore ignored rather than logged 453 times.
		(void)Material->SetInstanceScalar(InstanceHandle, "Roughness", Desc.Roughness);
		(void)Material->SetInstanceScalar(InstanceHandle, "Metallic", Desc.Metallic);
		(void)Material->SetInstanceScalar(InstanceHandle, "Opacity", Desc.BaseColor.W);
		(void)Material->SetInstanceVector(InstanceHandle, "BaseColor", Desc.BaseColor);

		// ── The REAL instance identity, published onto the resolved surface ──────────────────────────────
		//
		// `GetInstanceIndex` is the HEADER index inside the unified `MaterialParamSSBO`, i.e. the number a
		// material-generated shader puts in its push-constant block. `0xFFFFFFFF` means "stale handle", which is
		// normalised to `0` ("unbound") because no consumer may ever see that sentinel.
		const std::uint32_t InstanceIndex = Material->GetInstanceIndex(InstanceHandle);
		if (InstanceIndex != 0xFFFFFFFFu)
		{
			if (const auto Surface = Result.Materials.find(Desc.MaterialId); Surface != Result.Materials.end())
			{
				Surface->second.MaterialInstanceId =
					Maho::PackMaterialInstanceId(InstanceIndex, InstanceHandle.Generation);
			}
		}
	}

	// The one line an operator greps for: it names what the engine material system really took ownership of.
	MAHO_LOG_INFO("ProjectImporter",
		"MaterialService bridge: registered {} masters / {} instances ({} with custom SurfaceCode)",
		Stats.MaterialServiceMasters, Stats.MaterialServiceInstances, Stats.MaterialServiceSurfaceCode);
	if (DeclaredMasters != Stats.MaterialServiceMasters || DeclaredInstances != Stats.MaterialServiceInstances)
	{
		MAHO_LOG_WARN("ProjectImporter",
			"MaterialService bridge coverage: the manifest declared {} `.mmat` / {} `.mmatinst` but {} / {} were "
			"registered",
			DeclaredMasters, DeclaredInstances, Stats.MaterialServiceMasters, Stats.MaterialServiceInstances);
	}
	Checks.push_back(Maho::FProjectCheck{ true,
		"MaterialService bridge: " + std::to_string(Stats.MaterialServiceMasters) + " masters / "
			+ std::to_string(Stats.MaterialServiceInstances) + " instances registered ("
			+ std::to_string(Stats.MaterialServiceSurfaceCode) + " with custom SurfaceCode, "
			+ std::to_string(SkippedMasters) + " masters + " + std::to_string(SkippedInstances)
			+ " instances skipped)" });
}

bool FProjectImporterModule::SpawnInstances()
{
	Maho::FProjectImportResult& Result = *ActiveResult;
	Maho::FProjectManifest&     Manifest = Result.Manifest;
	Maho::FProjectImportStats&  Stats    = Result.Stats;
	std::vector<Maho::FProjectCheck>& Checks = Result.Checks;
	auto& MeshSlots = Result.MeshSlots;
	auto& Materials = Result.Materials;
	const FImportServices Services = ResolveServices();
	std::uint32_t Spawned   = 0;
	std::uint32_t Backdrops = 0;
	std::uint32_t Blockouts = 0;
	std::uint32_t BlockoutSlots = 0;
	std::uint32_t SplitInstances = 0;
	std::uint64_t ClusterEstimate = 0;

	// An EXPLICIT empty world spawns nothing and that is a complete, successful import.
	if (Manifest.bEmptyWorld)
	{
		Checks.push_back(Maho::FProjectCheck{ true,
			"empty world: the manifest declares no instances, so no entity is created" });
		Stats.InstanceCount = 0;
		Stats.SkeletalInstanceCount = 0;
		return true;
	}

	// ── T08: the persistent identities of every LOGICAL INSTANCE this import spawns ──────────────
	//
	// One logical instance owns ONE master GUID plus one part GUID per material slot
	// (`ProjectImport/InstanceIdentity.h` documents the rule and why it may not consult an array index,
	// a transform or a runtime handle). The receipt is accumulated here and PUBLISHED sorted by
	// `instanceId`, so two imports of one bundle produce an element-for-element identical list no matter
	// how the arrays were ordered.
	//
	// `IdentityFailure` is the one non-recoverable outcome of this step: a part GUID that is already bound
	// to another LIVE entity means the world holds a different object under this identity, and continuing
	// would silently move an object's edits onto somebody else's. The import is refused instead.
	std::unordered_map<std::string, Maho::FProjectInstanceIdentity> IdentitiesById;
	std::string                                                     IdentityFailure;
	std::uint32_t                                                   IdentifiedInstances = 0;
	std::uint32_t                                                   IdentifiedParts     = 0;

	/// @brief Returns (deriving once) the receipt entry of `Instance.InstanceId` (`nullptr` == no identity).
	const auto ReserveIdentity =
		[&IdentitiesById, &Manifest, &IdentifiedInstances, &IdentifiedParts](
			const Maho::FProjectInstanceDesc&         Instance,
			const std::vector<Maho::FProjectMeshSlot>& Slots) -> Maho::FProjectInstanceIdentity*
	{
		if (Instance.InstanceId.empty())
		{
			return nullptr; // legacy / anonymous instance: it declares no identity, so none is invented
		}
		if (const auto Found = IdentitiesById.find(Instance.InstanceId);
			Found != IdentitiesById.end())
		{
			return &Found->second;
		}

		Maho::FProjectInstanceIdentity Identity;
		Identity.InstanceId = Instance.InstanceId;
		Identity.MasterGuid = Maho::ProjectImport::DeriveInstanceGuid(Manifest.WorldName,
			Instance.InstanceId);
		Identity.SlotGuids.reserve(Slots.size());
		for (const Maho::FProjectMeshSlot& Slot : Slots)
		{
			Identity.SlotGuids.push_back(Maho::ProjectImport::DeriveInstanceSlotGuid(
				Manifest.WorldName, Instance.InstanceId, Slot.MaterialSlotIndex));
		}
		++IdentifiedInstances;
		IdentifiedParts += static_cast<std::uint32_t>(Identity.SlotGuids.size());
		return &IdentitiesById.emplace(Instance.InstanceId, std::move(Identity)).first->second;
	};
	// ── W2B.4c: ONE spawner for BOTH instance arrays ────────────────────────────────────────────
	//
	// `instances[]` and `skeletalInstances[]` say the same thing to this importer: a world transform plus a
	// list of material slots to bind. The converted factory's 33 skeletal objects (the truck cockpit
	// `SK_Truck_Cockpit` with its ten material slots, plus `SK_Dummy`, `SK_IndustrialRobot`, the two
	// scissors lifts, the cargo cart, the drone, the clutch, the robot arm and the fire-equipment box) are
	// therefore imported through THIS one path -- so a skeletal object can never drift from a static one
	// (same backdrop / blockout / budget filters, same per-slot material resolution, same ECS arm).
	//
	// The `UE` bind pose is what the `.glb` carries: `GlbLoader.h` composes every node's local matrix down
	// the parent chain and the export flattens the skeleton into ONE mesh node per file, so the geometry
	// arrives already in the object's bind space and needs no separate skinning state here.
	//
	// @return How many ECS entities this ONE instance produced (`0` = filtered out or unresolvable), which
	//         is what the skeletal log line counts against the manifest's own array length.
	const auto SpawnOneInstance = [&](std::size_t Index) -> std::uint32_t
	{
		const FProjectInstanceDesc& Instance = Manifest.Instances[Index];
		std::uint32_t SpawnedHere = 0;
		// A sky dome / cloud shell is DELIBERATELY not spawned: the 3A pipeline draws a PHYSICAL sky
		// from the environment (sun angle + Rayleigh-ish gradient + haze), and a converted backdrop
		// mesh would occlude it with a flat, unlit, world-sized sphere.
		//
		// The answer comes from the manifest's AUTHORED flag (the mesh / instance
		// `isBackdrop`, resolved per instance by `ManifestParser.cpp`), never from
		// the mesh's NAME: a substring table could not tell a `SM_SkySphere` from a `SM_SkyLight_Rig`.
		if (Instance.bBackdrop)
		{
			++Backdrops;
			return 0u;
		}
		// The leftover EDITOR white box is not shipping art: the white-box DataLayer overlaps the
		// real buildings at the same coordinates, so spawning it paints grey boxes through the
		// walls. `--show-blockout` brings it back for diagnostics; the DEFAULT is to hide it.
		if (Instance.bBlockout)
		{
			++Blockouts;
			return 0u;
		}
		const auto SlotIt = MeshSlots.find(Instance.MeshId);
		if (SlotIt == MeshSlots.end() || SlotIt->second.empty())
		{
			return 0u;
		}
		const std::vector<Maho::FProjectMeshSlot>& Slots = SlotIt->second;

		Maho::FTransformComponent Transform;
		Transform.Position      = Instance.Position;
		Transform.RotationEuler = Instance.RotationEuler;
		Transform.Scale         = Instance.Scale;

		// ── The material slot this entity draws ─────────────────────────────────────────────
		//
		// Slot `n` of the FILE binds `MaterialIds[n]` of the INSTANCE, which is what makes a
		// four-slot machine read as painted shell + chrome + lit indicator + glass instead of one
		// flat painted block. A manifest with fewer materials than the file has slots falls back to
		// the instance's PRIMARY material (`MaterialIds[0]`), the pre-split behaviour -- never to a
		// grey default, because a slot wearing the wrong texture still beats a hole in the machine.
		const auto ResolveSlot = [&Instance, &Materials](std::uint32_t SlotIndex) -> const Maho::FProjectSurface*
		{
			if (SlotIndex < Instance.MaterialIds.size())
			{
				if (const auto It = Materials.find(Instance.MaterialIds[SlotIndex]); It != Materials.end())
				{
					return &It->second;
				}
			}
			if (!Instance.MaterialIds.empty())
			{
				if (const auto It = Materials.find(Instance.MaterialIds.front()); It != Materials.end())
				{
					return &It->second;
				}
			}
			return nullptr;
		};

		if (Slots.size() > 1u)
		{
			++SplitInstances;
		}
		const std::uint32_t SlotsPerInstance = static_cast<std::uint32_t>(Slots.size());
		// The receipt entry is created BEFORE the slot loop, so a logical instance whose every slot is
		// filtered out (a full white-box object, a budget cut) still publishes its identity: the OBJECT
		// exists in the project, only its runtime parts are absent.
		Maho::FProjectInstanceIdentity* const Receipt = ReserveIdentity(Instance, Slots);
		FProjectLogicalInstance Logical;
		Logical.ManifestIndex = Index;
		Logical.InitialTransform = Transform;
		if (Receipt != nullptr)
		{
			Logical.MasterGuid = Receipt->MasterGuid;
		}
		Logical.Parts.reserve(Slots.size());
		for (std::uint32_t SlotOrdinal = 0; SlotOrdinal < SlotsPerInstance; ++SlotOrdinal)
		{
			const Maho::FProjectMeshSlot& SlotForFilter = Slots[SlotOrdinal];
			// ── One white-box SLOT of a REAL object ────────────────────────────────────────────
			//
			// A multi-slot mesh can carry a placeholder editor grid material (`m_worldgridmaterial`)
			// on ONE slot while every other slot is real art (for example a staircase or structural
			// corner with an unused grid slot). Dropping the whole object would lose real geometry;
			// dropping only THE SLOT keeps the mesh intact while refusing to paint grey grid boxes
			// over the level. `--show-blockout` renders the slot too.
			if (IsBlockoutSlotMaterial(Instance, SlotForFilter.MaterialSlotIndex))
			{
				++BlockoutSlots;
				continue;
			}
			// The instance budget is checked PER ENTITY, because one multi-slot machine becomes
			// several: a level can fit the instance cap and still overflow it after the split, and
			// silently truncating there is exactly the "the far end of the factory is missing" bug.
			if (Spawned >= KMaxWorldEntities)
			{
				++Stats.SkippedEntityCount;
				continue;
			}
			const Maho::FProjectMeshSlot& Slot = Slots[SlotOrdinal];

			Maho::FMeshRenderComponent Mesh;
			Mesh.MeshId      = Slot.MeshId;
			Mesh.bVisible    = true;
			Mesh.bCastShadow = Instance.bCastShadow;
			const Maho::FProjectSurface* Surface = ResolveSlot(Slot.MaterialSlotIndex);
			// Proof, not a promise: this counts the entities that really took their OWN slot's
			// material instead of falling back to the instance's primary one.
			if (Slot.MaterialSlotIndex > 0u && Slot.MaterialSlotIndex < Instance.MaterialIds.size()
				&& Materials.find(Instance.MaterialIds[Slot.MaterialSlotIndex]) != Materials.end())
			{
				++Stats.PerSlotMaterialEntities;
			}
			if (Surface != nullptr)
			{
				Mesh.BaseColor     = Surface->BaseColor;
				Mesh.AlbedoTexture = Surface->Albedo;
				Mesh.NormalTexture = Surface->Normal;
				Mesh.OrmTexture    = Surface->Orm;
				// 3A-3 / F3: the emissive map travels to the component beside the other three, and
				// `EmissiveColor.w` is the manifest's `emissiveIntensity` (the importer already resolved it
				// to a safe default of `1.0` for a bundle that predates the field).
				Mesh.EmissiveTexture = Surface->EmissiveTexture;
				Mesh.Roughness     = Surface->Roughness;
				Mesh.Metallic      = Surface->Metallic;
				Mesh.EmissiveColor = Surface->Emissive;
				// 3A-2: the whole shading-model surface, so two buildings that share a texture but not a
				// model (or not a `ShadowTint`) shade differently in the frame.
				Mesh.ShadingModelType       = Surface->ShadingModelType;
				Mesh.BlendModeType          = Surface->BlendModeType;
				Mesh.AlphaCutoff            = Surface->AlphaCutoff;
				Mesh.ShadowTint             = Surface->ShadowTint;
				Mesh.DirectLightScale       = Surface->DirectLightScale;
				Mesh.ShadowDirectLightScale = Surface->ShadowDirectLightScale;
				Mesh.ToonRampHardness       = Surface->ToonRampHardness;
				Mesh.UvTiling               = Surface->UvTiling;
				// Gap #1 / 1.2: the two-side flag and the sRGB transfer flags travel with the surface, so the
				// renderer flips a back-face normal and skips a decode the sampler already did.
				Mesh.bTwoSided     = Surface->bTwoSided;
				Mesh.bAlbedoSrgb   = Surface->bAlbedoSrgb;
				Mesh.bEmissiveSrgb = Surface->bEmissiveSrgb;
				// Gap #1 / 1.3: the REAL `IMaterialService` instance this surface resolved (0 when the plugin is
				// absent or the bundle shipped no `.mmatinst`). `SceneRenderer` publishes it into the render
				// record, which is what makes the MaterialBin / MaterialParamSSBO indexes real.
				Mesh.PrimaryMaterialInstanceId = Surface->MaterialInstanceId;
				// Wave 2 / E3: the TOON RAMP LUT + the three GENERIC VERTEX-SLOT bindings, straight from the
				// resolved surface. `VertexTintSlot == 0xFF` is what makes the GPU record carry
				// `KMaterialFlagIgnoreVertexColor`, i.e. what stops a baked semantic mask from dyeing the
				// albedo -- and `RampTexture` invalid keeps the analytic toon banding untouched.
				Mesh.RampTexture           = Surface->RampTexture;
				Mesh.bRampSrgb             = Surface->bRampSrgb;
				Mesh.VertexTintSlot        = Surface->VertexTintSlot;
				Mesh.TangentSlot           = Surface->TangentSlot;
				Mesh.OutlineNormalSlot     = Surface->OutlineNormalSlot;
				// The ENTITY-side census, and the one that matters: `BaseColor.W` must reach the
				// component UNCHANGED (it is the manifest's `baseColorFactor[3]`), because that value is
				// what `SceneRenderer` reads to route the entity into the transparent bucket. A `1.0f`
				// written here instead would silently make every window opaque again, which is why the
				// count of really-translucent entities is published rather than assumed.
				// Gap #1 / 1.1: the census counts EVERY blended recipe, not only straight alpha. A level whose glow cards
				// are additive (`3`) or premultiplied (`4`) is just as "translucent" for accounting purposes, and the
				// pre-fix parser folded both onto `2` so this distinction could not even be observed.
				if (Mesh.BlendModeType >= 2u)
				{
					++Stats.TranslucentEntities;
				}
				else if (Mesh.BlendModeType == 1u)
				{
					++Stats.MaskedEntities;
				}
				// 3A-3 / F3: the ENTITY-side emissive census (see the material-side counter above).
				if (Mesh.EmissiveTexture.IsValid())
				{
					++Stats.EmissiveEntities;
				}
			}
			else
			{
				Mesh.BaseColor = Maho::FVec4{ 0.62f, 0.62f, 0.64f, 1.0f };
				Mesh.Roughness = 0.75f;
			}
			const Maho::FEntity Entity =
				Services.World->CreateEntity<Maho::FTransformComponent, Maho::FMeshRenderComponent>(
					Transform, Mesh);
			if (!Entity.IsValid())
			{
				IdentityFailure = "world refused an entity for instance " + std::to_string(Index);
				return SpawnedHere;
			}
			OwnedEntities.push_back(Entity);
			++Spawned;
			++SpawnedHere;

			// ── T08: bind this runtime part's PERSISTENT identity ─────────────────────────────────
			//
			// Register the persistent cross-partition GUID <-> FEntity binding.
			FEntityGuid PartGuid{};
			if (Receipt != nullptr)
			{
				PartGuid = Receipt->SlotGuids[SlotOrdinal];
				if (!Services.World->RegisterEntityGuid(Entity, PartGuid))
				{
					if (IdentityFailure.empty())
					{
						IdentityFailure = "instance '" + Instance.InstanceId + "' material slot "
							+ std::to_string(Slot.MaterialSlotIndex) + " (guid " + PartGuid.ToString()
							+ ") is already bound to another live object; the import was refused instead of "
							  "overwriting that binding";
					}
					return SpawnedHere;
				}
			}
			// A cluster holds at most `KClusterTrianglesEstimate` (128) triangles, so `ceil(triangles / 128)`
			// is the honest lower bound on the clusters this entity cooks. The instance and cluster arenas
			// are both `1 << 18`; printing the real numbers is what turns "the far end of the level is
			// missing" into a visible budget statement.
			Logical.Parts.push_back(FProjectInstancePart{ Slot.MaterialSlotIndex, Entity, PartGuid });
			ClusterEstimate += (static_cast<std::uint64_t>(Slot.TriangleCount)
				+ KClusterTrianglesEstimate - 1u) / KClusterTrianglesEstimate;
		}
		if (!Logical.Parts.empty())
		{
			Result.LogicalInstances.push_back(std::move(Logical));
		}
		return SpawnedHere;
	};

	// The STATIC half first: it owns the bench-ordered instance list the frame has always drawn.
	Result.LogicalInstances.reserve(Manifest.Instances.size());
	for (std::size_t Index = 0; Index < Manifest.Instances.size(); ++Index)
	{
		(void)SpawnOneInstance(Index);
		if (!IdentityFailure.empty())
		{
			break; // the import is going to be refused: do not spend more work on it
		}
	}
	const std::uint32_t StaticEntities = Spawned;

	// ── the SKELETAL half: DECLARED, refused, never spawned ──────────────────────────────────────────
	//
	// This build has no skeletal runtime, so the parser refuses a bundle that declares `skeletalInstances[]`
	// with one `UnsupportedCapability` diagnostic per entry and `ImportWorld` never reaches this function.
	// The counts are still published (declared / spawned / sub-mesh entities) so the report states the
	// refusal with the bundle's own numbers instead of leaving "33 declared, 0 drawn" to be inferred.
	Stats.SkeletalInstanceCount    = static_cast<std::uint32_t>(Manifest.SkeletalInstances.size());
	Stats.SkeletalInstancesSpawned = 0;
	Stats.SkeletalSubMeshEntities  = 0;
	Stats.StaticInstanceEntities   = StaticEntities;

	// ── T08: refuse the import when an identity could not be bound ───────────────────────────────
	//
	// The world is left in its "nothing imported" state by `ImportWorld`, so a half-identified level can
	// never be observed: an object whose GUID points at somebody else is a worse outcome than a load that
	// says why it stopped.
	if (!IdentityFailure.empty())
	{
		Fail("persistent instance identities", IdentityFailure);
		return false;
	}

	// The receipt: SORTED by `instanceId`, so a project document (or a diff) sees a deterministic list
	// instead of the manifest's array order.
	Result.InstanceIdentities.clear();
	Result.InstanceIdentities.reserve(IdentitiesById.size());
	for (auto& Pair : IdentitiesById)
	{
		Result.InstanceIdentities.push_back(std::move(Pair.second));
	}
	std::sort(Result.InstanceIdentities.begin(), Result.InstanceIdentities.end(),
		[](const Maho::FProjectInstanceIdentity& Lhs, const Maho::FProjectInstanceIdentity& Rhs)
		{
			return Lhs.InstanceId < Rhs.InstanceId;
		});
	const std::size_t TotalInstanceEntries = Manifest.Instances.size() + Manifest.SkeletalInstances.size();
	// Two DIFFERENT numbers, both published on purpose: how many manifest entries DECLARE an identity (a
	// fact about the bundle) and how many receipts were materialised (a fact about this import). A bundle
	// whose meshes could not be resolved declares ids without producing a single runtime part, and
	// collapsing the two would report that as "the manifest carried no ids".
	const auto CountIdentifiedEntries = [](std::span<const Maho::FProjectInstanceDesc> Instances)
	{
		std::size_t Count = 0;
		for (const Maho::FProjectInstanceDesc& Instance : Instances)
		{
			if (!Instance.InstanceId.empty())
			{
				++Count;
			}
		}
		return Count;
	};
	const std::size_t EntriesWithIdentity = CountIdentifiedEntries(
												 std::span<const Maho::FProjectInstanceDesc>(
													 Manifest.Instances))
		+ CountIdentifiedEntries(std::span<const Maho::FProjectInstanceDesc>(Manifest.SkeletalInstances));
	MAHO_LOG_INFO("ProjectImporter",
		"persistent identities: {} logical instance(s) / {} slot part(s) registered with a deterministic "
		"GUID; {} of {} manifest entries declare an instanceId ({} legacy entr(y/ies) own no identity)",
		IdentifiedInstances, IdentifiedParts, EntriesWithIdentity, TotalInstanceEntries,
		TotalInstanceEntries - EntriesWithIdentity);
	// The one line the acceptance run greps for. It states the MANIFEST's own array length beside what
	// really became entities, and the sub-mesh count beside it, so a partially imported skeleton cannot
	// hide behind a plausible-looking total.
	MAHO_LOG_INFO("ProjectImporter", "skeletal instances refused: {} declared, {} spawned (no skeletal runtime)",
		Manifest.SkeletalInstances.size(), Stats.SkeletalInstancesSpawned);
	Stats.InstanceCount        = Spawned;
	Stats.ClusterEstimate      = static_cast<std::uint32_t>(
		(std::min)(ClusterEstimate, static_cast<std::uint64_t>(0xFFFFFFFFu)));
	Stats.LightCount           = static_cast<std::uint32_t>(Manifest.Lights.size());
	Stats.PlayerStartCount     = static_cast<std::uint32_t>(Manifest.PlayerStarts.size());
	Stats.BenchmarkCameraCount = static_cast<std::uint32_t>(Manifest.BenchmarkCameras.size());
	Checks.push_back(Maho::FProjectCheck{ Spawned > 0,
		"static instances instantiated as ECS entities (" + std::to_string(Spawned) + " total, of which "
			+ std::to_string(StaticEntities) + " static, "
			+ std::to_string(Blockouts) + " editor blockout objects hidden, "
			+ std::to_string(BlockoutSlots)
			+ " white-box material SLOTS skipped inside real objects, "
			+ std::to_string(Backdrops) + " backdrop shells handed to the physical sky, "
			+ std::to_string(SplitInstances) + " multi-slot objects split into per-slot entities, "
			+ std::to_string(Stats.PerSlotMaterialEntities)
			+ " entities bound a NON-primary material slot, "
			+ std::to_string(Stats.EmissiveEntities) + " entities carry an emissive map)" });
	// The SKELETAL census: DECLARED versus spawned. A bundle that declares any skeletal instance is refused
	// by the parser (this build has no skeletal runtime), so the honest row is "N declared, 0 spawned, and
	// the refusal is in `AssetDiagnostics`" -- never a silent zero.
	Checks.push_back(Maho::FProjectCheck{ true,
		"skeletal instances: " + std::to_string(Stats.SkeletalInstanceCount)
			+ " declared by the manifest, " + std::to_string(Stats.SkeletalInstancesSpawned)
			+ " spawned (this build has no skeletal runtime: a bundle that declares any is refused at "
			  "parse with an UnsupportedCapability diagnostic)" });
	// The budget statement: a level that grew past the renderer's instance / cluster arena must SAY so
	// instead of silently dropping its far half.
	//
	// The honest arena is the one this world actually publishes into: a WHOLE-MESH world spends ONE
	// instance per object (so only the object count matters), while a cluster-LOD world spends one per
	// cluster. Asserting the wrong one would either pass a truncated level or fail a healthy one.
	const std::uint32_t InstanceBudget = KMaxWorldEntities;
	const bool bFitsArena = Spawned <= InstanceBudget
		&& (Result.bWholeMeshWorld || Stats.ClusterEstimate <= KMaxWorldClusters);
	Checks.push_back(Maho::FProjectCheck{ bFitsArena,
		"the spawned scene fits the renderer's instance arena (" + std::to_string(Spawned) + " / "
			+ std::to_string(InstanceBudget) + " instances, "
			+ (Result.bWholeMeshWorld
					? std::string("whole-mesh: 1 instance per object, so cluster count is irrelevant")
					: ("~" + std::to_string(Stats.ClusterEstimate) + " / "
						+ std::to_string(KMaxWorldClusters) + " clusters"))
			+ "; " + std::to_string(Stats.SubMeshCount) + " slot meshes from "
			+ std::to_string(Stats.MeshAssetCount) + " files, widest "
			+ std::to_string(Stats.MaxMaterialSlots) + " slots)" });
	Checks.push_back(Maho::FProjectCheck{ Stats.BenchmarkCameraCount > 0,
		"benchmark cameras read from the manifest (" + std::to_string(Stats.BenchmarkCameraCount) + ")" });
	// The TRANSLUCENT / MASKED routing statement. Both halves are published because they answer two
	// different questions and a silent mismatch between them is the bug this single line makes visible:
	//   * the material half says the manifest (and therefore the bridge) really carried the blend mode;
	//   * the entity half says those materials survived the backdrop / blockout / budget filters AND that
	//     their `BaseColor.W` reached the component, which is what `SceneRenderer` routes the bucket on.
	// Deliberately `true`: a level with no glass is legal, and a hard `> 0` would fail every such level.
	// The rendered evidence is the alpha in the captured frames, not this count.
	Checks.push_back(Maho::FProjectCheck{ true,
		"translucent / masked routing: " + std::to_string(Stats.TranslucentEntities)
			+ " translucent entities (" + std::to_string(Stats.TranslucentMaterials) + " materials) and "
			+ std::to_string(Stats.MaskedEntities) + " masked entities ("
			+ std::to_string(Stats.MaskedMaterials) + " materials) reached the transparent bucket / "
			"alpha-clip path" });
	// T08: the identity row. It is deliberately `true` for a legacy bundle (an empty `instanceId` is a
	// legal, backward-compatible state), and it publishes BOTH numbers so "the manifest had no ids" can
	// never be mistaken for "the ids were dropped on the way to the world".
	Checks.push_back(Maho::FProjectCheck{ true,
		"persistent instance identities: " + std::to_string(EntriesWithIdentity) + " of "
			+ std::to_string(TotalInstanceEntries)
			+ " manifest entr(y/ies) declare an instanceId, "
			+ std::to_string(IdentifiedInstances) + " logical instance(s) / "
			+ std::to_string(IdentifiedParts)
			+ " slot part(s) registered with a deterministic GUID ("
			+ std::to_string(TotalInstanceEntries - EntriesWithIdentity)
			+ " legacy entr(y/ies) carry no identity)" });
	return true;
}

/// @brief `true` when material slot `SlotIndex` of `Instance` is a leftover EDITOR white-box surface.
///
/// This is the SLOT-level filter that replaces the object-level one: a mesh can carry a leftover
/// editor grid on ONE slot while every other slot is real art, and hiding the whole object because of
/// that one slot would make valid geometry disappear from the level.
[[nodiscard]] bool FProjectImporterModule::IsBlockoutSlotMaterial(const Maho::FProjectInstanceDesc& Instance,
	std::uint32_t SlotIndex) const noexcept
{
	if (SlotIndex >= Instance.MaterialIds.size())
	{
		return false;
	}
	const auto& Materials = ActiveResult->Materials;
	const auto  It = Materials.find(Instance.MaterialIds[SlotIndex]);
	return (It != Materials.end()) && It->second.bBlockoutMaterial;
}

} // namespace ProjectImportDetail
} // namespace Maho