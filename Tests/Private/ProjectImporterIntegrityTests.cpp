/// @file
/// @brief `Importer.ProjectIntegrity` -- the ME-01 §5 importer matrix, end to end: every way a native scene
///        package can be BROKEN must be named, refused, and leave the engine at its pre-import baseline.
///
/// WHY THIS CASE EXISTS (R0). `ProjectImporter` is the only door a native scene package enters the engine
/// through, and every one of its failure modes has a shape that a PICTURE cannot show:
///
///   - a record that silently disappears (`instances[7]` had no `meshId`) reads as "the level is smaller
///     than I thought", not as an error;
///   - an `instances` field that is a JSON OBJECT instead of an array used to import as a legal EMPTY world,
///     i.e. a broken bundle produced a successful, silent, empty level;
///   - a `.glb` cut in half or a `.png` with a corrupt signature decodes "successfully" into a hole, a
///     black surface or a wrong-sized texture;
///   - a `.mcmat` baked against a different material ABI parses perfectly and then never draws;
///   - a `skeletalInstances[]` entry used to spawn a bind-pose static mesh and REPORT SUCCESS, which is a
///     wrong picture that looks like a right one.
///
/// So this case grades the REFUSAL, not the happy path: the exact `EProjectImportValidationType` a bundle
/// was constructed to trigger, the raw `RecordIndex` that survives any later filtering, and -- the half a
/// report cannot prove -- that `ReleaseWorld()` really returns every GPU handle and every ECS entity to the
/// baseline that was measured BEFORE the attempt (R14: 0 GPU handle leaks).
///
/// HOW THE TWO HALVES ARE REACHED, AND WHY BOTH EXIST:
///   * the STRUCTURE half runs through `IProjectImporter::LoadWorldManifest`, the manifest-only door that
///     runs the SAME parser and the SAME structural validation `ImportWorld` runs, with no device, no
///     `.glb` and no `.png` opened. It grades the document vocabulary: missing / empty ids, wrong JSON
///     array types, duplicate ids and every dangling reference.
///   * the PAYLOAD half runs through `ImportWorld` with a real Vulkan device (headless: `Platform` is
///     installed but no window is created), because the `.glb` / `.png` / `.mcmat` container checks only
///     happen on the import path -- and because the rollback assertion needs real GPU handles to return.
///
/// The fixtures are BUILT AT RUN TIME under the OS temp root and deleted on scope exit: the repository
/// carries no binary fixture and this file names no machine path (R11). The one-triangle `.glb` and the
/// 4x4 `.png` are emitted byte by byte by the helpers below, so the case never depends on an external file.
///
/// Everything is reached through `Maho::GetProjectImporter()` / `GetGameWorld()` / `GetRHI()` -- anonymous
/// runtime lookups -- so this binary links no plugin `.lib` (R3).
#include "TestFramework.h"

#include <Asset/IAsset.h>
#include <GameWorld/IGameWorld.h>
#include <ProjectImporter/IProjectImporter.h>
#include <ProjectImporter/InstanceIdentity.h>
#include <RHI/IRHI.h>
#include <Render/IRender.h>
#include <RenderKit/IRenderKit.h>
#include <Runtime/EngineRuntime.h>

#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace
{

using namespace ::Maho;

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 1) The scratch directory and its bundles
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief A unique scratch directory under the OS temp root, removed on scope exit.
///
/// The name carries a monotonic clock tick so two concurrent runs of this case (a parallel CTest run, a
/// developer running the binary by hand) can never collide, and the removal is best-effort: a leftover
/// directory under the temp root must never fail the case.
class FScopedScratchDirectory
{
public:
	FScopedScratchDirectory()
	{
		std::error_code ErrorCode;
		const std::filesystem::path Root = std::filesystem::temp_directory_path(ErrorCode);
		if (ErrorCode)
		{
			return;
		}
		const auto Tick = static_cast<unsigned long long>(
			std::chrono::steady_clock::now().time_since_epoch().count());
		Path = Root / ("maho_me01_importer_" + std::to_string(Tick));
		std::filesystem::remove_all(Path, ErrorCode);
		std::filesystem::create_directories(Path, ErrorCode);
		if (ErrorCode)
		{
			Path.clear();
		}
	}

	FScopedScratchDirectory(const FScopedScratchDirectory&)            = delete;
	FScopedScratchDirectory& operator=(const FScopedScratchDirectory&) = delete;

	~FScopedScratchDirectory()
	{
		if (Path.empty())
		{
			return;
		}
		std::error_code ErrorCode;
		std::filesystem::remove_all(Path, ErrorCode);
	}

	[[nodiscard]] const std::filesystem::path& Get() const noexcept { return Path; }

private:
	std::filesystem::path Path;
};

/// @brief Writes one bundle directory: `world_scene_manifest.json` plus whatever payloads it names.
///
/// Every write reports its own success, so a case can `MAHO_TEST_REQUIRE` the fixture it is about to grade
/// instead of grading an import that failed because the temp disk was full.
class FBundle
{
public:
	explicit FBundle(const FScopedScratchDirectory& Scratch, std::string_view Name)
	{
		if (Scratch.Get().empty())
		{
			return;
		}
		std::error_code ErrorCode;
		Directory = Scratch.Get() / std::filesystem::path(std::string(Name));
		std::filesystem::create_directories(Directory, ErrorCode);
		if (ErrorCode)
		{
			Directory.clear();
		}
	}

	[[nodiscard]] bool IsUsable() const noexcept { return !Directory.empty(); }
	[[nodiscard]] const std::filesystem::path& Get() const noexcept { return Directory; }

	[[nodiscard]] bool WriteManifest(std::string_view Text) const
	{
		return WriteText("world_scene_manifest.json", Text);
	}

	[[nodiscard]] bool WriteText(std::string_view Relative, std::string_view Text) const
	{
		return WriteBytes(Relative, std::as_bytes(std::span<const char>(Text.data(), Text.size())));
	}

	[[nodiscard]] bool WriteBytes(std::string_view Relative,
		std::span<const std::byte> Bytes) const
	{
		const std::filesystem::path Target = Resolve(Relative);
		if (Target.empty())
		{
			return false;
		}
		std::error_code ErrorCode;
		std::filesystem::create_directories(Target.parent_path(), ErrorCode);
		if (ErrorCode)
		{
			return false;
		}
		std::ofstream Stream(Target, std::ios::binary | std::ios::trunc);
		if (!Stream)
		{
			return false;
		}
		Stream.write(reinterpret_cast<const char*>(Bytes.data()),
			static_cast<std::streamsize>(Bytes.size()));
		return static_cast<bool>(Stream);
	}

	/// @brief The bundle-relative path of `Relative` (used in diagnostics, never hard-coded).
	[[nodiscard]] std::filesystem::path Resolve(std::string_view Relative) const
	{
		if (Directory.empty())
		{
			return {};
		}
		return Directory / std::filesystem::path(std::string(Relative));
	}

private:
	std::filesystem::path Directory;
};

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 2) The binary fixtures, emitted byte by byte (no external file, no third-party encoder)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

void AppendU16(std::vector<std::byte>& Out, std::uint16_t Value)
{
	Out.push_back(static_cast<std::byte>(Value & 0xFFu));
	Out.push_back(static_cast<std::byte>((Value >> 8u) & 0xFFu));
}

void AppendU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	for (int Shift = 0; Shift < 32; Shift += 8)
	{
		Out.push_back(static_cast<std::byte>((Value >> static_cast<unsigned>(Shift)) & 0xFFu));
	}
}

void AppendBigEndianU32(std::vector<std::byte>& Out, std::uint32_t Value)
{
	for (int Shift = 24; Shift >= 0; Shift -= 8)
	{
		Out.push_back(static_cast<std::byte>((Value >> static_cast<unsigned>(Shift)) & 0xFFu));
	}
}

void AppendF32(std::vector<std::byte>& Out, float Value)
{
	AppendU32(Out, std::bit_cast<std::uint32_t>(Value));
}

/// @brief CRC-32 (IEEE 802.3), computed bitwise: the PNG's four chunks do not justify a 256-entry table.
[[nodiscard]] std::uint32_t Crc32(std::span<const std::byte> Bytes) noexcept
{
	std::uint32_t Crc = 0xFFFFFFFFu;
	for (const std::byte Byte : Bytes)
	{
		Crc ^= std::to_integer<std::uint32_t>(Byte);
		for (int Bit = 0; Bit < 8; ++Bit)
		{
			const std::uint32_t Mask = (Crc & 1u) != 0u ? 0xEDB88320u : 0u;
			Crc = (Crc >> 1u) ^ Mask;
		}
	}
	return Crc ^ 0xFFFFFFFFu;
}

/// @brief Adler-32, the zlib stream's own trailer.
[[nodiscard]] std::uint32_t Adler32(std::span<const std::byte> Bytes) noexcept
{
	std::uint32_t A = 1u;
	std::uint32_t B = 0u;
	for (const std::byte Byte : Bytes)
	{
		A = (A + std::to_integer<std::uint32_t>(Byte)) % 65521u;
		B = (B + A) % 65521u;
	}
	return (B << 16u) | A;
}

void AppendPngChunk(std::vector<std::byte>& Out, std::string_view Type,
	std::span<const std::byte> Data)
{
	AppendBigEndianU32(Out, static_cast<std::uint32_t>(Data.size()));
	const std::size_t TypeStart = Out.size();
	for (const char Character : Type)
	{
		Out.push_back(static_cast<std::byte>(static_cast<unsigned char>(Character)));
	}
	Out.insert(Out.end(), Data.begin(), Data.end());

	// The CRC covers the chunk TYPE and its data, not the length field.
	const std::span<const std::byte> Covered(Out.data() + TypeStart, Type.size() + Data.size());
	AppendBigEndianU32(Out, Crc32(Covered));
}

/// @brief A complete, DECODABLE `Width x Height` RGBA8 PNG whose pixels are a deterministic checker.
///
/// The image data is a zlib stream with STORED (uncompressed) deflate blocks, so the file is byte-exact
/// and needs no compressor: this is a real PNG that `stb_image` decodes, not a header that merely parses.
[[nodiscard]] std::vector<std::byte> MakeCheckerPng(std::uint32_t Width, std::uint32_t Height)
{
	std::vector<std::byte> Png;
	constexpr std::array<std::uint8_t, 8> KSignature = { 0x89u, 0x50u, 0x4Eu, 0x47u,
		0x0Du, 0x0Au, 0x1Au, 0x0Au };
	for (const std::uint8_t Byte : KSignature)
	{
		Png.push_back(static_cast<std::byte>(Byte));
	}

	// IHDR: width, height, 8 bits per channel, colour type 6 (RGBA), no interlace.
	std::vector<std::byte> Ihdr;
	AppendBigEndianU32(Ihdr, Width);
	AppendBigEndianU32(Ihdr, Height);
	Ihdr.push_back(std::byte{ 8 });
	Ihdr.push_back(std::byte{ 6 });
	Ihdr.push_back(std::byte{ 0 });
	Ihdr.push_back(std::byte{ 0 });
	Ihdr.push_back(std::byte{ 0 });
	AppendPngChunk(Png, "IHDR", std::span<const std::byte>(Ihdr));

	// Scanlines: one filter byte (0 = None) then `Width * 4` RGBA texels.
	std::vector<std::byte> Raw;
	Raw.reserve(static_cast<std::size_t>(Height) * (1u + static_cast<std::size_t>(Width) * 4u));
	for (std::uint32_t Y = 0; Y < Height; ++Y)
	{
		Raw.push_back(std::byte{ 0 });
		for (std::uint32_t X = 0; X < Width; ++X)
		{
			const bool bLight = ((X + Y) % 2u) == 0u;
			Raw.push_back(static_cast<std::byte>(bLight ? 0xE0u : 0x20u));
			Raw.push_back(static_cast<std::byte>(bLight ? 0xA0u : 0x40u));
			Raw.push_back(static_cast<std::byte>(bLight ? 0x60u : 0x90u));
			Raw.push_back(std::byte{ 0xFF });
		}
	}

	std::vector<std::byte> Zlib;
	Zlib.push_back(std::byte{ 0x78 }); // CMF: deflate, 32K window
	Zlib.push_back(std::byte{ 0x01 }); // FLG: no dictionary, fastest
	Zlib.push_back(std::byte{ 0x01 }); // BFINAL = 1, BTYPE = 00 (stored)
	const auto RawSize = static_cast<std::uint16_t>(Raw.size());
	Zlib.push_back(static_cast<std::byte>(RawSize & 0xFFu));
	Zlib.push_back(static_cast<std::byte>((RawSize >> 8u) & 0xFFu));
	const auto Complement = static_cast<std::uint16_t>(~RawSize);
	Zlib.push_back(static_cast<std::byte>(Complement & 0xFFu));
	Zlib.push_back(static_cast<std::byte>((Complement >> 8u) & 0xFFu));
	Zlib.insert(Zlib.end(), Raw.begin(), Raw.end());
	AppendBigEndianU32(Zlib, Adler32(std::span<const std::byte>(Raw)));

	AppendPngChunk(Png, "IDAT", std::span<const std::byte>(Zlib));
	AppendPngChunk(Png, "IEND", std::span<const std::byte>());
	return Png;
}

/// @brief Pads `Image` with zero bytes until its size is a multiple of four (the PNG rule is the same).
void PadToFourBytes(std::vector<std::byte>& Image, std::byte Fill = std::byte{ 0 })
{
	while ((Image.size() % 4u) != 0u)
	{
		Image.push_back(Fill);
	}
}

/// @brief A complete Binary glTF 2.0 `.glb`: ONE triangle, POSITION + NORMAL + TEXCOORD_0 + uint16 indices.
///
/// This is the smallest document that exercises the whole importer mesh path (accessor decoding, the
/// four-stream vertex contract, the material-slot split and the triangle count), and it is emitted here
/// rather than committed as a fixture because a committed binary would be one more artefact whose bytes
/// nobody reviews.
[[nodiscard]] std::vector<std::byte> MakeTriangleGlb(bool bSplit = false)
{
	// ── the BIN chunk: 3 positions, 3 normals, 3 UVs, 3 uint16 indices ────────────────────────────
	std::vector<std::byte> Bin;
	for (const float Value : { -1.0f, -1.0f, 0.0f, 1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 0.0f })
	{
		AppendF32(Bin, Value);
	}
	for (int Index = 0; Index < 3; ++Index)
	{
		AppendF32(Bin, 0.0f);
		AppendF32(Bin, 0.0f);
		AppendF32(Bin, 1.0f);
	}
	for (const float Value : { 0.0f, 1.0f, 1.0f, 1.0f, 0.5f, 0.0f })
	{
		AppendF32(Bin, Value);
	}
	AppendU16(Bin, 0u);
	AppendU16(Bin, 1u);
	AppendU16(Bin, 2u);
	const std::size_t RawBinBytes = Bin.size();
	PadToFourBytes(Bin);

	// ── the JSON chunk: one node / one mesh / one primitive, and the accessor table over the BIN ────
	const std::string ExtraPrimitive = bSplit
		? R"JSON(,{"attributes":{"POSITION":0,"NORMAL":1,"TEXCOORD_0":2},"indices":3,"material":1,"mode":4})JSON"
		: "";
	const std::string ExtraMaterial = bSplit ? R"JSON(,{"name":"M_Second"})JSON" : "";
	const std::string Json = R"JSON({"asset":{"version":"2.0","generator":"MahoContractTests"},)JSON"
		R"JSON("scene":0,"scenes":[{"nodes":[0]}],"nodes":[{"mesh":0,"name":"Tri"}],)JSON"
		R"JSON("meshes":[{"name":"SM_Tri","primitives":[{"attributes":{"POSITION":0,"NORMAL":1,)JSON"
		R"JSON("TEXCOORD_0":2},"indices":3,"material":0,"mode":4})JSON" + ExtraPrimitive + "]}],"
		R"JSON("materials":[{"name":"M_Tri","pbrMetallicRoughness":{"baseColorFactor":[1,1,1,1],)JSON"
		R"JSON("metallicFactor":0,"roughnessFactor":0.6}})JSON" + ExtraMaterial + "],"
		R"JSON("accessors":[)JSON"
		R"JSON({"bufferView":0,"componentType":5126,"count":3,"type":"VEC3",)JSON"
		R"JSON("min":[-1,-1,0],"max":[1,1,0]},)JSON"
		R"JSON({"bufferView":1,"componentType":5126,"count":3,"type":"VEC3"},)JSON"
		R"JSON({"bufferView":2,"componentType":5126,"count":3,"type":"VEC2"},)JSON"
		R"JSON({"bufferView":3,"componentType":5123,"count":3,"type":"SCALAR"}],)JSON"
		R"JSON("bufferViews":[)JSON"
		R"JSON({"buffer":0,"byteOffset":0,"byteLength":36},)JSON"
		R"JSON({"buffer":0,"byteOffset":36,"byteLength":36},)JSON"
		R"JSON({"buffer":0,"byteOffset":72,"byteLength":24},)JSON"
		R"JSON({"buffer":0,"byteOffset":96,"byteLength":6}],)JSON"
		R"JSON("buffers":[{"byteLength":)JSON" + std::to_string(RawBinBytes) + R"JSON(}]})JSON";

	std::vector<std::byte> JsonChunk;
	for (const char Character : Json)
	{
		JsonChunk.push_back(static_cast<std::byte>(static_cast<unsigned char>(Character)));
	}
	PadToFourBytes(JsonChunk, std::byte{ 0x20 }); // JSON chunks are padded with SPACES, BIN with zeros

	std::vector<std::byte> Glb;
	AppendU32(Glb, 0x46546C67u); // 'glTF'
	AppendU32(Glb, 2u);
	const std::size_t TotalOffset = Glb.size();
	AppendU32(Glb, 0u); // patched below: the container states its own total length
	AppendU32(Glb, static_cast<std::uint32_t>(JsonChunk.size()));
	AppendU32(Glb, 0x4E4F534Au); // 'JSON'
	Glb.insert(Glb.end(), JsonChunk.begin(), JsonChunk.end());
	AppendU32(Glb, static_cast<std::uint32_t>(Bin.size()));
	AppendU32(Glb, 0x004E4942u); // 'BIN'
	Glb.insert(Glb.end(), Bin.begin(), Bin.end());

	const auto TotalBytes = static_cast<std::uint32_t>(Glb.size());
	for (std::size_t Index = 0; Index < 4u; ++Index)
	{
		Glb[TotalOffset + Index] = static_cast<std::byte>((TotalBytes >> (8u * Index)) & 0xFFu);
	}
	return Glb;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 3) The manifest documents (the CONTRACT under test, so they are written as readable JSON)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The bundle every payload case starts from: one mesh, one texture, one material, one instance.
constexpr std::string_view KValidManifest = R"JSON({
	"worldName": "ContractWorld",
	"sourceEngine": "MahoStudio",
	"meshes": [
		{ "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb", "meshName": "Tri" }
	],
	"textures": [
		{ "textureId": "T_Base", "pngPath": "textures/T_Base.png", "srgb": true }
	],
	"materials": [
		{ "materialId": "M_Tri", "materialName": "Tri", "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
			"roughnessFactor": 0.6, "metallicFactor": 0.0, "albedoTextureId": "T_Base" }
	],
	"instances": [
		{ "instanceId": "tri_0001", "meshId": "SM_Tri", "materialIds": ["M_Tri"],
			"position": [0.0, 0.0, 0.0] }
	],
	"lights": [
		{ "lightId": "sun_l0", "lightType": "Directional", "intensity": 15.0,
			"direction": [0.2, -0.9, 0.1] }
	]
})JSON";

/// @brief The same bundle, plus the cooked-material sibling a `.mcmat` case grades.
constexpr std::string_view KValidManifestWithMmat = R"JSON({
	"worldName": "ContractWorld",
	"meshes": [
		{ "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" }
	],
	"textures": [
		{ "textureId": "T_Base", "pngPath": "textures/T_Base.png" }
	],
	"materials": [
		{ "materialId": "M_Tri", "mmatPath": "materials/M_Tri.mmat",
			"baseColorFactor": [1.0, 1.0, 1.0, 1.0], "albedoTextureId": "T_Base" }
	],
	"instances": [
		{ "instanceId": "tri_0001", "meshId": "SM_Tri", "materialIds": ["M_Tri"] }
	]
})JSON";

/// @brief A LEGAL empty world: both content arrays are PRESENT and EMPTY (the author said "nothing here").
constexpr std::string_view KEmptyWorldManifest = R"JSON({
	"worldName": "EmptyContractWorld",
	"meshes": [],
	"instances": []
})JSON";

/// @brief An `instances` element with NO `meshId` at all -- a writer that never had the concept.
constexpr std::string_view KMissingMeshIdManifest = R"JSON({
	"worldName": "MissingMeshIdWorld",
	"instances": [
		{ "instanceId": "anon_0001", "position": [0.0, 0.0, 0.0] }
	]
})JSON";

/// @brief An `instances` element whose `meshId` is present but EMPTY -- a writer that lost it.
constexpr std::string_view KEmptyMeshIdManifest = R"JSON({
	"worldName": "EmptyMeshIdWorld",
	"meshes": [ { "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" } ],
	"instances": [ { "instanceId": "lost_0001", "meshId": "" } ]
})JSON";

/// @brief A bundle that declares a SKELETAL instance: a legal-but-unsupported capability in this build.
constexpr std::string_view KSkeletalManifest = R"JSON({
	"worldName": "SkeletalWorld",
	"meshes": [ { "meshId": "SK_Char", "glbPath": "meshes/SK_Char.glb" } ],
	"instances": [],
	"skeletalInstances": [
		{ "instanceId": "char_0001", "meshId": "SK_Char" },
		{ "instanceId": "char_0002", "meshId": "SK_Char" }
	]
})JSON";

/// @brief `instances` is present but is a JSON OBJECT: the shape a broken bundle used to read as "empty".
constexpr std::string_view KWrongArrayTypeManifest = R"JSON({
	"worldName": "WrongArrayTypeWorld",
	"meshes": [ { "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" } ],
	"instances": { "instanceId": "tri_0001", "meshId": "SM_Tri" }
})JSON";

/// @brief Good and bad records INTERLEAVED: the good ones must survive, the bad ones must be named by index.
constexpr std::string_view KMixedRecordsManifest = R"JSON({
	"worldName": "MixedRecordsWorld",
	"meshes": [
		{ "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" },
		{ "glbPath": "meshes/SM_NoId.glb" }
	],
	"instances": [
		{ "instanceId": "tri_good", "meshId": "SM_Tri" },
		{ "instanceId": "tri_dangling", "meshId": "SM_DoesNotExist" }
	]
})JSON";

/// @brief One `instanceId` claimed twice: the identity namespace cannot hold two objects under one id.
constexpr std::string_view KDuplicateIdentityManifest = R"JSON({
	"worldName": "DuplicateIdentityWorld",
	"meshes": [ { "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" } ],
	"instances": [
		{ "instanceId": "same_id", "meshId": "SM_Tri" },
		{ "instanceId": "same_id", "meshId": "SM_Tri" }
	]
})JSON";

/// @brief An instance that binds a `materialId` no `materials[]` record declares.
constexpr std::string_view KDanglingMaterialManifest = R"JSON({
	"worldName": "DanglingMaterialWorld",
	"meshes": [ { "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" } ],
	"materials": [ { "materialId": "M_Tri" } ],
	"instances": [ { "instanceId": "tri_0001", "meshId": "SM_Tri", "materialIds": ["M_Ghost"] } ]
})JSON";

/// @brief A material that binds an `albedoTextureId` no `textures[]` record declares.
constexpr std::string_view KDanglingTextureManifest = R"JSON({
	"worldName": "DanglingTextureWorld",
	"meshes": [ { "meshId": "SM_Tri", "glbPath": "meshes/SM_Tri.glb" } ],
	"materials": [ { "materialId": "M_Tri", "albedoTextureId": "T_Ghost" } ],
	"instances": [ { "instanceId": "tri_0001", "meshId": "SM_Tri", "materialIds": ["M_Tri"] } ]
})JSON";

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 4) Diagnostic queries -- "the bundle produced EXACTLY this refusal"
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief How many diagnostics of `Type` the report carries.
[[nodiscard]] std::size_t CountDiagnostics(const FProjectAssetDiagnostics& Diagnostics,
	EProjectImportValidationType Type) noexcept
{
	std::size_t Count = 0;
	for (const FProjectAssetDiagnostic& Item : Diagnostics.Items)
	{
		if (Item.ValidationType == Type)
		{
			++Count;
		}
	}
	return Count;
}

/// @brief The first diagnostic of `Type`, or `nullptr`.
[[nodiscard]] const FProjectAssetDiagnostic* FindDiagnostic(const FProjectAssetDiagnostics& Diagnostics,
	EProjectImportValidationType Type) noexcept
{
	for (const FProjectAssetDiagnostic& Item : Diagnostics.Items)
	{
		if (Item.ValidationType == Type)
		{
			return &Item;
		}
	}
	return nullptr;
}

/// @brief The reported diagnostics as one line, for a failure detail.
[[nodiscard]] std::string DescribeDiagnostics(const FProjectAssetDiagnostics& Diagnostics)
{
	if (Diagnostics.Items.empty())
	{
		return "(the report carries no diagnostic at all)";
	}
	std::string Text = "first of " + std::to_string(Diagnostics.Items.size()) + ": ";
	const FProjectAssetDiagnostic& First = Diagnostics.Items.front();
	Text += "validation=" + std::to_string(static_cast<unsigned>(First.ValidationType));
	Text += " reference=" + std::to_string(static_cast<unsigned>(First.ReferenceType));
	Text += " stage=" + std::to_string(static_cast<unsigned>(First.StageType));
	Text += " index=" + std::to_string(First.RecordIndex);
	Text += " reason='" + First.Reason + "'";
	return Text;
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 5) The engine baseline -- the number `ReleaseWorld` must return to (R14 / "no half-loaded world")
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The two numbers that define "the engine is back where it started".
struct FEngineBaseline
{
	std::size_t   EntityCount       = 0;
	std::uint64_t LiveGpuResourceCount = 0;
	std::uint64_t ValidationErrorCount = 0;
	std::uint64_t ValidationWarningCount = 0;
};

[[nodiscard]] FEngineBaseline CaptureBaseline(IGameWorld& World, IRHI& Rhi)
{
	FEngineBaseline Baseline;
	Baseline.EntityCount           = World.GetEntityCount();
	Baseline.LiveGpuResourceCount  = Rhi.GetLiveResourceCount();
	Baseline.ValidationErrorCount  = Rhi.GetValidationErrorCount();
	Baseline.ValidationWarningCount = Rhi.GetValidationWarningCount();
	return Baseline;
}

/// @brief Asserts the engine is back at `Baseline`, with the importer reporting "no world imported".
void CheckBaselineRestored(::Maho::Test::FCaseContext& Context, IGameWorld& World, IRHI& Rhi,
	const FEngineBaseline& Baseline, IProjectImporter& Importer, std::string_view What)
{
	const std::string Label(What);

	MAHO_TEST_CHECK_MSG(Context, !Importer.IsWorldImported(),
		Label + ": the importer must report NO world after ReleaseWorld()");
	MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() == Baseline.EntityCount,
		Label + ": the ECS entity count must return to its baseline (" + std::to_string(Baseline.EntityCount)
			+ "), got " + std::to_string(World.GetEntityCount()));
	MAHO_TEST_CHECK_MSG(Context, Rhi.GetLiveResourceCount() == Baseline.LiveGpuResourceCount,
		Label + ": every GPU handle must be returned (baseline " + std::to_string(Baseline.LiveGpuResourceCount)
			+ ", live " + std::to_string(Rhi.GetLiveResourceCount()) + ") -- R14 is '0 leaks', not 'mostly free'");
	MAHO_TEST_CHECK_MSG(Context, Rhi.GetValidationErrorCount() == Baseline.ValidationErrorCount,
		Label + ": the import must not raise a validation error (baseline "
			+ std::to_string(Baseline.ValidationErrorCount) + ", now "
			+ std::to_string(Rhi.GetValidationErrorCount()) + ")");
	MAHO_TEST_CHECK_MSG(Context, Rhi.GetValidationWarningCount() == Baseline.ValidationWarningCount,
		Label + ": the import must not raise a validation warning (baseline "
			+ std::to_string(Baseline.ValidationWarningCount) + ", now "
			+ std::to_string(Rhi.GetValidationWarningCount()) + ")");
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 6) The structure half: the manifest-only door, no device, no payload
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Runs `LoadWorldManifest` over `Bundle` and asserts the documented refusal.
void CheckDocumentRefusal(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FBundle& Bundle, EProjectImportValidationType Expected, EProjectAssetReferenceType ExpectedReference,
	std::string_view What)
{
	FProjectManifest Manifest;
	std::string       Error;
	const bool        bAccepted = Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error);

	const std::string Label(What);
	MAHO_TEST_CHECK_MSG(Context, !bAccepted,
		Label + ": the document must be REFUSED, not read as a smaller world");
	MAHO_TEST_CHECK_MSG(Context, !Manifest.bValid,
		Label + ": a refused load must leave `bValid == false` (a half-valid manifest is a lie)");
	MAHO_TEST_CHECK_MSG(Context, !Error.empty(), Label + ": a refusal must report WHY");
	MAHO_TEST_CHECK_MSG(Context, Manifest.AssetDiagnostics.RequiredAssetFailures > 0u,
		Label + ": the refusal must be counted as a REQUIRED failure, " + DescribeDiagnostics(Manifest.AssetDiagnostics));
	MAHO_TEST_CHECK_MSG(Context, CountDiagnostics(Manifest.AssetDiagnostics, Expected) > 0u,
		Label + ": expected a validation type " + std::to_string(static_cast<unsigned>(Expected))
			+ " diagnostic, " + DescribeDiagnostics(Manifest.AssetDiagnostics));

	const FProjectAssetDiagnostic* Diagnostic = FindDiagnostic(Manifest.AssetDiagnostics, Expected);
	if (Diagnostic != nullptr)
	{
		MAHO_TEST_CHECK_MSG(Context, Diagnostic->ReferenceType == ExpectedReference,
			Label + ": the diagnostic must name the reference it is about (expected "
				+ std::to_string(static_cast<unsigned>(ExpectedReference)) + ", got "
				+ std::to_string(static_cast<unsigned>(Diagnostic->ReferenceType)) + ")");
		MAHO_TEST_CHECK_MSG(Context, Diagnostic->bRequired,
			Label + ": this reference is import-blocking, so bRequired must be true");
		MAHO_TEST_CHECK_MSG(Context, !Diagnostic->Reason.empty(),
			Label + ": the diagnostic must carry a human-readable sentence");
	}
}

/// @brief Runs `LoadWorldManifest` over `Bundle` and asserts it is ACCEPTED, returning the manifest by ref.
void CheckDocumentAccepted(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FBundle& Bundle, FProjectManifest& OutManifest, std::string_view What)
{
	std::string Error;
	MAHO_TEST_REQUIRE_MSG(Context, Importer.LoadWorldManifest(Bundle.Get(), OutManifest, &Error),
		std::string(What) + ": the document must be accepted, got '" + Error + "'");
	MAHO_TEST_CHECK_MSG(Context, OutManifest.bValid, std::string(What) + ": an accepted load must set bValid");
	MAHO_TEST_CHECK_MSG(Context, OutManifest.AssetDiagnostics.RequiredAssetFailures == 0u,
		std::string(What) + ": an accepted load must report no required failure, "
			+ DescribeDiagnostics(OutManifest.AssetDiagnostics));
}

void CheckStructureMatrix(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	const FScopedScratchDirectory& Scratch)
{
	// ── 1) a fully valid document ────────────────────────────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "valid_document");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));

		FProjectManifest Manifest;
		CheckDocumentAccepted(Context, Importer, Bundle, Manifest, "valid document");
		MAHO_TEST_CHECK_MSG(Context, Manifest.WorldName == "ContractWorld",
			"worldName: " + Manifest.WorldName);
		MAHO_TEST_CHECK(Context, Manifest.Meshes.size() == 1u);
		MAHO_TEST_CHECK(Context, Manifest.Textures.size() == 1u);
		MAHO_TEST_CHECK(Context, Manifest.Materials.size() == 1u);
		MAHO_TEST_CHECK(Context, Manifest.Instances.size() == 1u);
		MAHO_TEST_CHECK(Context, Manifest.Lights.size() == 1u);
		MAHO_TEST_CHECK_MSG(Context, !Manifest.bEmptyWorld,
			"a bundle with content must never claim to be an empty world");
		MAHO_TEST_CHECK_MSG(Context, Manifest.AssetDiagnostics.RequiredAssetChecks > 0u,
			"an accepted document must still report how many required references it CHECKED: "
			"'0 failures' is meaningless next to '0 checks'");
		MAHO_TEST_CHECK(Context, !Manifest.ProjectDir.empty());
		MAHO_TEST_CHECK(Context, Manifest.Instances[0].InstanceId == "tri_0001");
		MAHO_TEST_CHECK(Context, Manifest.Instances[0].MaterialIds.size() == 1u);
		MAHO_TEST_CHECK(Context, Manifest.Materials[0].AlbedoTextureId == "T_Base");
		MAHO_TEST_CHECK(Context, Manifest.Meshes[0].GlbPath == "meshes/SM_Tri.glb");
	}

	// ── 2) the LEGAL empty world (present-and-empty arrays) ───────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "empty_world");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KEmptyWorldManifest));

		FProjectManifest Manifest;
		CheckDocumentAccepted(Context, Importer, Bundle, Manifest, "legal empty world");
		MAHO_TEST_CHECK_MSG(Context, Manifest.bEmptyWorld,
			"both arrays PRESENT and EMPTY is the author's explicit 'nothing here' statement");
		MAHO_TEST_CHECK(Context, Manifest.Meshes.empty());
		MAHO_TEST_CHECK(Context, Manifest.Instances.empty());
	}

	// ── 3) an instance with NO meshId ─────────────────────────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "missing_mesh_id");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KMissingMeshIdManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::MissingField,
			EProjectAssetReferenceType::Instance, "instance with no meshId");

		// The raw array index is the one number that survives any later filter.
		FProjectManifest Manifest;
		std::string       Error;
		(void)Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error);
		const FProjectAssetDiagnostic* Diagnostic =
			FindDiagnostic(Manifest.AssetDiagnostics, EProjectImportValidationType::MissingField);
		if (Diagnostic != nullptr)
		{
			MAHO_TEST_CHECK_MSG(Context, Diagnostic->RecordIndex == 0u,
				"the diagnostic must carry the RAW array index (0 here), got "
					+ std::to_string(Diagnostic->RecordIndex));
		}
	}

	// ── 4) an instance with an EMPTY meshId (a different diagnostic on purpose) ────────────────────
	{
		const FBundle Bundle(Scratch, "empty_mesh_id");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KEmptyMeshIdManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::EmptyField,
			EProjectAssetReferenceType::Instance, "instance with an empty meshId");
	}

	// ── 5) a SKELETAL instance: a legal-but-unsupported capability this build refuses honestly ─────
	{
		const FBundle Bundle(Scratch, "skeletal_instances");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KSkeletalManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::UnsupportedCapability,
			EProjectAssetReferenceType::SkeletalInstance, "skeletalInstances[] refusal");

		FProjectManifest Manifest;
		std::string       Error;
		(void)Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error);
		MAHO_TEST_CHECK_MSG(Context,
			CountDiagnostics(Manifest.AssetDiagnostics, EProjectImportValidationType::UnsupportedCapability) == 2u,
			"ONE diagnostic per declared skeletal entry (2 here), so the report can never read as "
			"'the manifest declared none': " + DescribeDiagnostics(Manifest.AssetDiagnostics));
		MAHO_TEST_CHECK_MSG(Context, Manifest.SkeletalInstances.size() == 2u,
			"the array is PARSED (so the report can state what the bundle declared) and then refused");
		MAHO_TEST_CHECK_MSG(Context, Manifest.Instances.empty(),
			"a refused skeletal entry must never be spawned as a static bind-pose mesh instead");
	}

	// ── 6) `instances` present but not an ARRAY: the shape that used to import as an empty world ────
	{
		const FBundle Bundle(Scratch, "wrong_array_type");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KWrongArrayTypeManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::WrongFieldType,
			EProjectAssetReferenceType::Instance, "instances as a JSON object");

		FProjectManifest Manifest;
		std::string       Error;
		(void)Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error);
		MAHO_TEST_CHECK_MSG(Context, !Manifest.bEmptyWorld,
			"a document whose content array has the WRONG JSON TYPE is not an empty world: that "
			"confusion is exactly how a broken bundle produced a successful, silent, empty level");
	}

	// ── 7) good and bad records INTERLEAVED: the good ones survive, the bad ones are named ──────────
	{
		const FBundle Bundle(Scratch, "mixed_records");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KMixedRecordsManifest));

		FProjectManifest Manifest;
		std::string       Error;
		MAHO_TEST_CHECK_MSG(Context, !Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error),
			"a bundle carrying a record with no id is refused as a whole");

		MAHO_TEST_CHECK_MSG(Context, Manifest.Meshes.size() == 1u,
			"the GOOD mesh must still be parsed (so the report can describe what was usable), got "
				+ std::to_string(Manifest.Meshes.size()));
		MAHO_TEST_CHECK_MSG(Context, Manifest.Meshes[0].MeshId == "SM_Tri",
			"and it must be the good one");

		const FProjectAssetDiagnostic* MeshDiagnostic =
			FindDiagnostic(Manifest.AssetDiagnostics, EProjectImportValidationType::MissingField);
		MAHO_TEST_REQUIRE(Context, MeshDiagnostic != nullptr);
		MAHO_TEST_CHECK_MSG(Context, MeshDiagnostic->RecordIndex == 1u,
			"the missing meshId is meshes[1], not meshes[0]: the index is recorded BEFORE any filtering");
		MAHO_TEST_CHECK(Context, MeshDiagnostic->ReferenceType == EProjectAssetReferenceType::Mesh);

		const FProjectAssetDiagnostic* InstanceDiagnostic =
			FindDiagnostic(Manifest.AssetDiagnostics, EProjectImportValidationType::DanglingReference);
		MAHO_TEST_REQUIRE(Context, InstanceDiagnostic != nullptr);
		MAHO_TEST_CHECK_MSG(Context, InstanceDiagnostic->RecordIndex == 1u,
			"the dangling record is instances[1], got index "
				+ std::to_string(InstanceDiagnostic->RecordIndex));
		MAHO_TEST_CHECK_MSG(Context, InstanceDiagnostic->AssetId == "SM_DoesNotExist",
			"the diagnostic must name the id the bundle used: " + InstanceDiagnostic->AssetId);
		MAHO_TEST_CHECK(Context, InstanceDiagnostic->ReferenceType == EProjectAssetReferenceType::Instance);
	}

	// ── 8) one `instanceId` claimed twice ─────────────────────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "duplicate_ids");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KDuplicateIdentityManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::DuplicateId,
			EProjectAssetReferenceType::Instance, "duplicate instanceId");

		FProjectManifest Manifest;
		std::string       Error;
		(void)Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error);
		const FProjectAssetDiagnostic* Diagnostic =
			FindDiagnostic(Manifest.AssetDiagnostics, EProjectImportValidationType::DuplicateId);
		if (Diagnostic != nullptr)
		{
			MAHO_TEST_CHECK_MSG(Context, Diagnostic->AssetId == "same_id",
				"the diagnostic must name the duplicated identity: " + Diagnostic->AssetId);
			MAHO_TEST_CHECK_MSG(Context, Diagnostic->OwnerId == "instances",
				"and the array to fix: " + Diagnostic->OwnerId);
		}
	}

	// ── 9) a dangling MATERIAL reference from an instance ─────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "dangling_material");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KDanglingMaterialManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::DanglingReference,
			EProjectAssetReferenceType::Instance, "instance naming an undeclared materialId");
	}

	// ── 10) a dangling TEXTURE reference from a material ──────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "dangling_texture");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KDanglingTextureManifest));
		CheckDocumentRefusal(Context, Importer, Bundle, EProjectImportValidationType::DanglingReference,
			EProjectAssetReferenceType::Texture, "material naming an undeclared textureId");
	}

	// ── 11) a directory that holds no manifest at all ─────────────────────────────────────────────
	{
		const FBundle Bundle(Scratch, "no_manifest");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());

		FProjectManifest Manifest;
		Manifest.WorldName = "stale";
		std::string Error;
		MAHO_TEST_CHECK(Context, !Importer.LoadWorldManifest(Bundle.Get(), Manifest, &Error));
		MAHO_TEST_CHECK_MSG(Context, !Error.empty(), "a failed load must report WHY");
		MAHO_TEST_CHECK_MSG(Context, Manifest.WorldName.empty(),
			"a failed load must leave a ZEROED manifest, never a half-parsed one");
		MAHO_TEST_CHECK(Context,
			CountDiagnostics(Manifest.AssetDiagnostics, EProjectImportValidationType::UnreadableFile) > 0u);
	}
}

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// 7) The payload half: `ImportWorld` on a real (headless) device, with the rollback assertion
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief Writes the valid payload set (`.glb` + `.png`) into `Bundle`.
[[nodiscard]] bool WriteValidPayloads(const FBundle& Bundle)
{
	return Bundle.WriteBytes("meshes/SM_Tri.glb", MakeTriangleGlb())
		&& Bundle.WriteBytes("textures/T_Base.png", MakeCheckerPng(4u, 4u));
}

/// @brief Runs one `ImportWorld` attempt and asserts it was REFUSED with `Expected` somewhere in its report.
void CheckImportRefusal(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	IGameWorld& World, IRHI& Rhi, const FEngineBaseline& Baseline, const FBundle& Bundle,
	EProjectImportValidationType Expected, std::string_view What, const FProjectImportConfig& Config)
{
	FProjectImportResult Result;
	std::string           Error;
	const bool            bImported = Importer.ImportWorld(Config, Result, &Error);

	const std::string Label(What);
	MAHO_TEST_CHECK_MSG(Context, !bImported,
		Label + ": the import must be REFUSED, got success='" + std::to_string(Result.Stats.MeshAssetCount)
			+ " meshes'");
	MAHO_TEST_CHECK_MSG(Context, !Error.empty(), Label + ": a refusal must report WHY");
	MAHO_TEST_CHECK_MSG(Context, Result.Manifest.AssetDiagnostics.HasRequiredFailure(),
		Label + ": the refusal must be a REQUIRED diagnostic, " + DescribeDiagnostics(Result.Manifest.AssetDiagnostics));
	MAHO_TEST_CHECK_MSG(Context, CountDiagnostics(Result.Manifest.AssetDiagnostics, Expected) > 0u,
		Label + ": expected validation type " + std::to_string(static_cast<unsigned>(Expected)) + ", "
			+ DescribeDiagnostics(Result.Manifest.AssetDiagnostics));
	MAHO_TEST_CHECK_MSG(Context, Result.Manifest.ProjectDir == ProjectImport::ToUtf8Text(Bundle.Get()),
		Label + ": the result must describe the bundle that was attempted");

	// Every refusal path in `ImportWorld` calls `ReleaseWorld` itself; asserting the baseline here is what
	// proves "no half-loaded world" is a property of the code and not of the caller's good manners.
	CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, Label);
}

void CheckPayloadMatrix(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	IGameWorld& World, IRHI& Rhi, const FScopedScratchDirectory& Scratch)
{
	FProjectImportConfig Config;
	Config.bMountStreaming = false; // the streaming layer is optional and needs its own `.mworld` package
	Config.bAllowEmptyWorld = false;

	// ── 0) a WARM-UP import, so the baseline below is the engine's STEADY state ──────────────────
	//
	// The first import of a process can legitimately make the render kit create a one-time resource it
	// keeps for the process (its lazy mirrors / built-in mesh table). Those handles belong to the KIT, not
	// to the import, so counting them as a leak would be a false positive; counting what a REPEATED
	// ImportWorld/ReleaseWorld cycle leaves behind is the R14 property a long-lived host actually has.
	// The warm-up is therefore run and released BEFORE the baseline is captured -- and the very next
	// import is the one that is asserted, so nothing is hidden: the same code path is measured twice.
	{
		const FBundle WarmUp(Scratch, "warmup_import");
		MAHO_TEST_REQUIRE(Context, WarmUp.IsUsable());
		MAHO_TEST_REQUIRE(Context, WarmUp.WriteManifest(KValidManifest));
		MAHO_TEST_REQUIRE(Context, WriteValidPayloads(WarmUp));

		FProjectImportConfig WarmConfig = Config;
		WarmConfig.ProjectDir            = WarmUp.Get();

		FProjectImportResult WarmResult;
		std::string          WarmError;
		MAHO_TEST_REQUIRE_MSG(Context, Importer.ImportWorld(WarmConfig, WarmResult, &WarmError),
			"the warm-up import must succeed (the whole matrix depends on this bundle being importable): "
				+ WarmError);
		Importer.ReleaseWorld();
	}

	const FEngineBaseline Baseline = CaptureBaseline(World, Rhi);
	MAHO_TEST_CHECK_MSG(Context, Baseline.EntityCount == 0u,
		"the world must be empty before the graded imports, or 'baseline' means nothing");

	// ── 1) the VALID package: it must import, and the rollback must return every handle ────────────
	{
		const FBundle Bundle(Scratch, "valid_import");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));
		MAHO_TEST_REQUIRE(Context, WriteValidPayloads(Bundle));

		FProjectImportConfig ValidConfig = Config;
		ValidConfig.ProjectDir            = Bundle.Get();

		FProjectImportResult Result;
		std::string           Error;
		MAHO_TEST_REQUIRE_MSG(Context, Importer.ImportWorld(ValidConfig, Result, &Error),
			"the valid package must import: " + Error);
		MAHO_TEST_CHECK(Context, Importer.IsWorldImported());
		MAHO_TEST_CHECK(Context, Result.Manifest.bValid);
		MAHO_TEST_CHECK_MSG(Context, Result.Stats.RequiredAssetFailures == 0u,
			"a complete import reports 0 required failures (and "
				+ std::to_string(Result.Stats.RequiredAssetChecks) + " checks)");
		MAHO_TEST_CHECK_MSG(Context, Result.Stats.MeshAssetCount > 0u,
			"the .glb must have become a GPU mesh");
		MAHO_TEST_CHECK_MSG(Context, Result.Stats.TextureCount > 0u,
			"the .png must have become a GPU texture");
		MAHO_TEST_CHECK_MSG(Context, Result.Stats.InstanceCount > 0u,
			"the instance must have become an entity");
		MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() > Baseline.EntityCount,
			"the imported world must really exist in the ECS");
		MAHO_TEST_CHECK_MSG(Context, Rhi.GetLiveResourceCount() > Baseline.LiveGpuResourceCount,
			"and its GPU handles must really exist (otherwise the rollback assertion below proves nothing)");

		// The importer's own report rows: a step that failed says so in its label (`"[FAILED: ...]"`, the
		// one spelling `ImportWorld` builds every refusal row with), so "no row carries it" is the honest
		// form of "every step of a complete import passed" -- an INFORMATIONAL row (e.g. the host disabled
		// streaming) is a different fact and is not a failure.
		for (const FProjectCheck& Check : Result.Checks)
		{
			MAHO_TEST_CHECK_MSG(Context, Check.Label.find("[FAILED:") == std::string::npos,
				"no import step may report a failure on a valid package: '" + Check.Label + "'");
		}

		Importer.ReleaseWorld();
		CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, "valid package");
	}

	// ── 2) the legal empty world, REFUSED because the host did not permit one ─────────────────────
	{
		const FBundle Bundle(Scratch, "empty_world_refused");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KEmptyWorldManifest));

		FProjectImportConfig EmptyConfig = Config;
		EmptyConfig.ProjectDir            = Bundle.Get();
		CheckImportRefusal(Context, Importer, World, Rhi, Baseline, Bundle,
			EProjectImportValidationType::EmptyWorldNotAllowed,
			"explicit empty world without permission", EmptyConfig);
	}

	// ── 3) the legal empty world, ACCEPTED: an honest, complete, zero-entity import ────────────────
	{
		const FBundle Bundle(Scratch, "empty_world_allowed");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KEmptyWorldManifest));

		FProjectImportConfig EmptyConfig = Config;
		EmptyConfig.ProjectDir            = Bundle.Get();
		EmptyConfig.bAllowEmptyWorld      = true;

		FProjectImportResult Result;
		std::string           Error;
		MAHO_TEST_REQUIRE_MSG(Context, Importer.ImportWorld(EmptyConfig, Result, &Error),
			"an explicit empty world the host ALLOWS is a legal, complete import: " + Error);
		MAHO_TEST_CHECK(Context, Importer.IsWorldImported());
		MAHO_TEST_CHECK_MSG(Context, Result.Manifest.bEmptyWorld,
			"the manifest must report the empty-world statement it read");
		MAHO_TEST_CHECK_MSG(Context, Result.Stats.InstanceCount == 0u,
			"an empty world spawns nothing");
		MAHO_TEST_CHECK_MSG(Context, World.GetEntityCount() == Baseline.EntityCount,
			"and it must not touch the ECS");
		MAHO_TEST_CHECK_MSG(Context, Rhi.GetLiveResourceCount() == Baseline.LiveGpuResourceCount,
			"an empty world uploads nothing, so no GPU handle may appear");

		Importer.ReleaseWorld();
		CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, "accepted empty world");
	}

	// ── 4) a TRUNCATED `.glb`: a file cut in half must be caught from its own header ───────────────
	{
		const FBundle Bundle(Scratch, "truncated_glb");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));
		std::vector<std::byte> Glb = MakeTriangleGlb();
		MAHO_TEST_REQUIRE(Context, Glb.size() > 16u);
		Glb.resize(Glb.size() - 8u); // the header's declared length now overruns the file
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("meshes/SM_Tri.glb", Glb));
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("textures/T_Base.png", MakeCheckerPng(4u, 4u)));

		FProjectImportConfig BundleConfig = Config;
		BundleConfig.ProjectDir            = Bundle.Get();
		CheckImportRefusal(Context, Importer, World, Rhi, Baseline, Bundle,
			EProjectImportValidationType::TruncatedFile, "truncated .glb", BundleConfig);
	}

	// ── 5) a CORRUPT `.png` (a good signature is the one thing a truncated file cannot have) ──────
	{
		const FBundle Bundle(Scratch, "corrupt_png");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("meshes/SM_Tri.glb", MakeTriangleGlb()));

		std::vector<std::byte> Png = MakeCheckerPng(4u, 4u);
		MAHO_TEST_REQUIRE(Context, Png.size() > 8u);
		Png[1] = std::byte{ 0x00 }; // break the 'PNG' signature
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("textures/T_Base.png", Png));

		FProjectImportConfig BundleConfig = Config;
		BundleConfig.ProjectDir            = Bundle.Get();
		CheckImportRefusal(Context, Importer, World, Rhi, Baseline, Bundle,
			EProjectImportValidationType::CorruptFile, "corrupt .png", BundleConfig);
	}

	// ── 6) a `.mcmat` baked against a different material ABI: it parses and then never draws ───────
	{
		const FBundle Bundle(Scratch, "wrong_revision_mcmat");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifestWithMmat));
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("meshes/SM_Tri.glb", MakeTriangleGlb()));
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("textures/T_Base.png", MakeCheckerPng(4u, 4u)));
		MAHO_TEST_REQUIRE(Context, Bundle.WriteText("materials/M_Tri.mmat", "{ \"name\": \"M_Tri\" }\n"));

		// The `MHMC` header: magic, then the container version. Version 2 is a file THIS build does not
		// read, which is the honest answer to "the cook moved on and the run time did not".
		std::vector<std::byte> Cooked;
		AppendU32(Cooked, 0x434D484Du); // 'M','H','M','C'
		AppendU16(Cooked, 2u);          // KMaterialCookedVersion is 1: this is a FUTURE container
		Cooked.resize(64u, std::byte{ 0 });
		MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("materials/M_Tri.mcmat", Cooked));

		FProjectImportConfig BundleConfig = Config;
		BundleConfig.ProjectDir            = Bundle.Get();
		CheckImportRefusal(Context, Importer, World, Rhi, Baseline, Bundle,
			EProjectImportValidationType::UnsupportedRevision, "wrong-revision .mcmat", BundleConfig);
	}

	// ── 7) the STRUCTURAL refusal through the IMPORT path (not only through the manifest door) ─────
	{
		const FBundle Bundle(Scratch, "import_mixed_records");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KMixedRecordsManifest));
		MAHO_TEST_REQUIRE(Context, WriteValidPayloads(Bundle));

		FProjectImportConfig BundleConfig = Config;
		BundleConfig.ProjectDir            = Bundle.Get();
		CheckImportRefusal(Context, Importer, World, Rhi, Baseline, Bundle,
			EProjectImportValidationType::MissingField, "mixed good/bad records, via ImportWorld", BundleConfig);
	}

	// ── 8) the SAME PROCESS imports again after a refusal: a refused import leaves no residue ──────
	//    (this is the "a failed import can be followed by another import without leaking a handle"
	//    guarantee, and it is the one thing a per-process test could otherwise never observe)
	{
		const FBundle Bundle(Scratch, "reimport_after_refusal");
		MAHO_TEST_REQUIRE(Context, Bundle.IsUsable());
		MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));
		MAHO_TEST_REQUIRE(Context, WriteValidPayloads(Bundle));

		FProjectImportConfig BundleConfig = Config;
		BundleConfig.ProjectDir            = Bundle.Get();

		const FProjectImportConfig RefusedConfig = [&Bundle, &Config]()
		{
			FProjectImportConfig Refused = Config;
			Refused.ProjectDir            = Bundle.Get() / std::filesystem::path("does_not_exist");
			return Refused;
		}();

		FProjectImportResult RefusedResult;
		std::string          RefusedError;
		MAHO_TEST_CHECK_MSG(Context, !Importer.ImportWorld(RefusedConfig, RefusedResult, &RefusedError),
			"a bundle directory that does not exist must be refused");
		CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, "missing bundle directory");

		FProjectImportResult Result;
		std::string           Error;
		MAHO_TEST_CHECK_MSG(Context, Importer.ImportWorld(BundleConfig, Result, &Error),
			"the next import in the same process must succeed after a refusal: " + Error);
		MAHO_TEST_CHECK(Context, World.GetEntityCount() > Baseline.EntityCount);
		Importer.ReleaseWorld();
		CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, "import after a refusal");
	}

	// ── 9) `ReleaseWorld` is IDEMPOTENT: the contract says so, and a host's own teardown relies on it ──
	Importer.ReleaseWorld();
	CheckBaselineRestored(Context, World, Rhi, Baseline, Importer, "second ReleaseWorld");
}

/// One material-split logical object is the same authoring object in either host.
void CheckSplitImport(::Maho::Test::FCaseContext& Context, IProjectImporter& Importer,
	IGameWorld& World, const FBundle& Bundle, bool bSimulationOnly)
{
	const std::size_t Before = World.GetEntityCount();
	FProjectImportConfig Config;
	Config.ProjectDir         = Bundle.Get();
	Config.bSimulationOnly    = bSimulationOnly;
	Config.bMountStreaming    = false;
	Config.bRequireInstanceIds = true;
	FProjectImportResult Result;
	std::string Error;
	MAHO_TEST_REQUIRE_MSG(Context, Importer.ImportWorld(Config, Result, &Error), Error);
	MAHO_TEST_CHECK(Context, Result.Stats.RequiredAssetFailures == 0u);
	MAHO_TEST_CHECK(Context, Result.Stats.MeshAssetCount == 1u && Result.Stats.TextureCount == 1u);
	MAHO_TEST_CHECK(Context, Result.Stats.SubMeshCount == 2u && Result.Stats.MultiSlotMeshCount == 1u);
	MAHO_TEST_CHECK(Context, Result.Stats.InstanceCount == 2u && World.GetEntityCount() == Before + 2u);
	MAHO_TEST_REQUIRE(Context, Result.Stats.BenchmarkCameraCount == 1u);
	MAHO_TEST_CHECK(Context, Result.Manifest.BenchmarkCameras.front().CameraId == "CamA");
	MAHO_TEST_CHECK(Context, Result.Manifest.BenchmarkCameras.front().Position.Z == 8.0f);
	MAHO_TEST_REQUIRE(Context, Result.LogicalInstances.size() == 1u);
	MAHO_TEST_REQUIRE(Context, Result.InstanceIdentities.size() == 1u);
	const FProjectLogicalInstance& Logical = Result.LogicalInstances.front();
	MAHO_TEST_CHECK(Context, Logical.ManifestIndex == 0u);
	MAHO_TEST_CHECK(Context, Logical.MasterGuid == ProjectImport::DeriveInstanceGuid("Split", "shared"));
	MAHO_TEST_CHECK(Context, Logical.MasterGuid == Result.InstanceIdentities.front().MasterGuid);
	MAHO_TEST_CHECK(Context, Logical.InitialTransform.Position.X == 3.0f);
	MAHO_TEST_CHECK(Context, Logical.InitialTransform.Scale.Y == 2.0f);
	MAHO_TEST_REQUIRE(Context, Logical.Parts.size() == 2u);
	MAHO_TEST_CHECK(Context, Logical.Parts[0].Entity != Logical.Parts[1].Entity);
	MAHO_TEST_CHECK(Context, Logical.Parts[0].Guid != Logical.Parts[1].Guid);
	for (const auto& Part : Logical.Parts)
	{
		MAHO_TEST_CHECK(Context, Part.Guid == ProjectImport::DeriveInstanceSlotGuid(
			"Split", "shared", Part.MaterialSlotIndex));
		FEntity Resolved;
		MAHO_TEST_CHECK(Context, World.FindEntityByGuid(Part.Guid, Resolved) && Resolved == Part.Entity);
		const auto* Transform = World.GetComponent<FTransformComponent>(Part.Entity);
		MAHO_TEST_REQUIRE(Context, Transform != nullptr);
		MAHO_TEST_CHECK(Context, Transform->Position.X == 3.0f && Transform->Scale.Y == 2.0f);
		MAHO_TEST_CHECK(Context, (Result.FindSubMesh("SM_Tri", Part.MaterialSlotIndex) == KInvalidMeshId)
			== bSimulationOnly);
	}
	if (bSimulationOnly)
	{
		MAHO_TEST_CHECK(Context, Result.MeshIds.empty() && Result.SubMeshTriangles.empty());
		MAHO_TEST_CHECK(Context, Result.Textures.empty() && Result.Stats.TextureUploadMaxEdge == 0u);
		MAHO_TEST_CHECK(Context, Result.Stats.TextureSourceMaxEdge > 0u);
	}
	Importer.ReleaseWorld();
	Importer.ReleaseWorld();
	MAHO_TEST_CHECK(Context, World.GetEntityCount() == Before);
	for (const auto& Part : Logical.Parts)
	{
		MAHO_TEST_CHECK(Context, !World.IsAlive(Part.Entity));
	}
}

[[nodiscard]] bool WriteSplitBundle(const FBundle& Bundle)
{
	return Bundle.WriteManifest(R"JSON({
		"worldName":"Split",
		"meshes":[{"meshId":"SM_Tri","glbPath":"meshes/SM_Tri.glb"}],
		"textures":[{"textureId":"T","pngPath":"textures/T_Base.png"}],
		"materials":[{"materialId":"first","albedoTextureId":"T"},{"materialId":"second"}],
		"instances":[{"instanceId":"shared","meshId":"SM_Tri","materialIds":["first","second"],
			"position":[3,4,5],"scale":[1,2,1]}],
		"benchmarkCameras":[{"cameraId":"CamA","position":[1,1,8],"target":[3,4,5]}]
	})JSON")
		&& Bundle.WriteBytes("meshes/SM_Tri.glb", MakeTriangleGlb(true))
		&& Bundle.WriteBytes("textures/T_Base.png", MakeCheckerPng(2u, 2u));
}

void RunSimulationImport(::Maho::Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;
	FEngineConfig Boot;
	Boot.NumWorkers = 1;
	Boot.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
		"GameWorld", "ProjectImporter" };
	MAHO_TEST_REQUIRE(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Boot));
	MAHO_TEST_REQUIRE(Context, Runtime.GetModules().InstalledCount() == Boot.StartupModules.size());
	MAHO_TEST_REQUIRE(Context, GetRHI() == nullptr && GetRenderKit() == nullptr && GetRenderService() == nullptr);
	auto* Importer = GetProjectImporter();
	auto* World = GetGameWorld();
	MAHO_TEST_REQUIRE(Context, Importer != nullptr && World != nullptr);
	FScopedScratchDirectory Scratch;
	const FBundle Bundle(Scratch, "cpu");
	MAHO_TEST_REQUIRE(Context, Bundle.IsUsable() && WriteSplitBundle(Bundle));
	FProjectImportConfig Config;
	Config.ProjectDir = Bundle.Get();
	Config.bMountStreaming = false;
	FProjectImportResult Result;
	std::string Error;
	// Missing presentation services must never silently select a different profile.
	MAHO_TEST_CHECK(Context, !Importer->ImportWorld(Config, Result, &Error));
	CheckSplitImport(Context, *Importer, *World, Bundle, true);
	if (Context.IsAborted())
	{
		return;
	}

	// Fail after binding the first part. The conflicting owner must survive, the new parts must not.
	Config.bSimulationOnly = true;
	const FEntity Existing = World->CreateEntity(FTransformComponent{});
	const auto Conflict = ProjectImport::DeriveInstanceSlotGuid("Split", "shared", 1u);
	MAHO_TEST_REQUIRE(Context, World->RegisterEntityGuid(Existing, Conflict));
	MAHO_TEST_REQUIRE(Context, !Importer->ImportWorld(Config, Result, &Error));
	MAHO_TEST_CHECK(Context, Error.find("already bound") != std::string::npos);
	MAHO_TEST_CHECK(Context, Result.Stats.RequiredAssetFailures == 1u);
	MAHO_TEST_CHECK(Context, Result.LogicalInstances.empty() && Result.MeshSlots.empty());
	MAHO_TEST_CHECK(Context, !Importer->IsWorldImported() && World->GetEntityCount() == 1u);
	FEntity Resolved;
	MAHO_TEST_CHECK(Context, World->FindEntityByGuid(Conflict, Resolved) && Resolved == Existing);
	MAHO_TEST_CHECK(Context, World->DestroyEntity(Existing));

	std::string Legacy(KValidManifest);
	const std::string Field = R"("instanceId": "tri_0001", )";
	Legacy.erase(Legacy.find(Field), Field.size());
	MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(Legacy) && WriteValidPayloads(Bundle));
	MAHO_TEST_REQUIRE_MSG(Context, Importer->ImportWorld(Config, Result, &Error), Error);
	MAHO_TEST_REQUIRE(Context, Result.LogicalInstances.size() == 1u && Result.InstanceIdentities.empty());
	MAHO_TEST_CHECK(Context, !Result.LogicalInstances.front().MasterGuid.IsValid());
	MAHO_TEST_REQUIRE(Context, Result.LogicalInstances.front().Parts.size() == 1u);
	MAHO_TEST_CHECK(Context, !Result.LogicalInstances.front().Parts.front().Guid.IsValid());
	Importer->ReleaseWorld();
	Config.bRequireInstanceIds = true;
	MAHO_TEST_CHECK(Context, !Importer->ImportWorld(Config, Result, &Error));
	MAHO_TEST_CHECK(Context, Error.find("instanceId") != std::string::npos);

	// A valid container with a corrupted compressed stream must fail in the CPU codec.
	MAHO_TEST_REQUIRE(Context, Bundle.WriteManifest(KValidManifest));
	auto Png = MakeCheckerPng(2u, 2u);
	MAHO_TEST_REQUIRE(Context, Png.size() > 42u);
	Png[41] = std::byte{0}; // zlib method byte of the first IDAT chunk
	MAHO_TEST_REQUIRE(Context, Bundle.WriteBytes("textures/T_Base.png", Png));
	MAHO_TEST_CHECK(Context, !Importer->ImportWorld(Config, Result, &Error));
	MAHO_TEST_REQUIRE(Context, Result.Stats.RequiredAssetFailures > 0u);
	MAHO_TEST_CHECK(Context, Error.find("RGBA8 decode") != std::string::npos);
	MAHO_TEST_CHECK(Context, World->GetEntityCount() == 0u);
	Runtime.Shutdown();
}

void RunProjectImporterIntegrity(::Maho::Test::FCaseContext& Context)
{
	FEngineRuntime Runtime;

	FEngineConfig Config;
	Config.NumWorkers = 1;
	// The DECLARED dependency closure of `ProjectImporter` (through `GameWorld`, `SceneMirror` and the
	// render kit) plus the render stack itself: `ImportWorld` refuses honestly when `IGameWorld`,
	// `ISceneMirror`, `IRenderKitService` or the codec service is missing, so the acceptance path installs
	// all of them -- and `Platform` deliberately creates NO window, which is what makes the device headless.
	Config.StartupModules = { "Paths", "Config", "Log", "Name", "ECS", "Asset", "StandardAssets",
		"WorldPartition", "GameWorld", "SceneMirror", "Platform", "ShaderProgram", "RHI", "Render",
		"Material", "RenderKit", "ProjectImporter" };

	MAHO_TEST_REQUIRE_MSG(Context, Runtime.Initialize(Context.GetArgc(), Context.GetArgv(), Config),
		"the runtime failed to install the importer stack (see the log for the module that refused)");

	IProjectImporter* Importer = ::Maho::GetProjectImporter();
	MAHO_TEST_REQUIRE_MSG(Context, Importer != nullptr, "ProjectImporter.dll did not publish IProjectImporter");
	IGameWorld* World = ::Maho::GetGameWorld();
	MAHO_TEST_REQUIRE_MSG(Context, World != nullptr, "GameWorld.dll did not publish IGameWorld");
	IRHI* Rhi = ::Maho::GetRHI();
	MAHO_TEST_REQUIRE_MSG(Context, Rhi != nullptr, "RHI.dll did not publish IRHI");

	// ── a real device, HEADLESS (no window), because the payload half must really upload ───────────
	const std::size_t FramesInFlight = 2u;
	const std::size_t WorkerSlots    = 1u;
	MAHO_TEST_REQUIRE_MSG(Context, Rhi->InitializeForPlatform(FramesInFlight, WorkerSlots),
		"the Vulkan device failed to initialize; the GPU-handle rollback assertion needs a real device");
	MAHO_TEST_CHECK(Context, Rhi->IsInitialized());
	MAHO_TEST_CHECK_MSG(Context, Rhi->IsHeadless(),
		"this case installs no window, so the device must come up headless");

	// ── the render stack, in the host's own order: device -> render service -> asset hub ───────────
	//
	// `ImportWorld` uploads through `IRenderKitService`, which lands meshes in the render service's mesh
	// pool and textures in the kit's registry; the RDG ring those uploads marshal through is sized by
	// `IRenderService::Initialize`. Skipping it would leave a mesh upload with no pool to land in, which
	// would look like "the importer refuses a valid bundle" instead of what it is.
	IRenderService* Render = ::Maho::GetRenderService();
	MAHO_TEST_REQUIRE_MSG(Context, Render != nullptr, "Render.dll did not publish IRenderService");
	MAHO_TEST_REQUIRE_MSG(Context, Runtime.GetWorkerPool() != nullptr,
		"the runtime started no worker pool, so the render service cannot be initialized");
	MAHO_TEST_REQUIRE_MSG(Context, Render->Initialize(*Runtime.GetWorkerPool(), Rhi->GetFramesInFlight()),
		"IRenderService::Initialize refused the device's ring depth");

	IAssetService* Asset = ::Maho::GetAssetService();
	MAHO_TEST_REQUIRE_MSG(Context, Asset != nullptr, "Asset.dll did not publish IAssetService");
	MAHO_TEST_REQUIRE_MSG(Context, Asset->Initialize(), "IAssetService::Initialize failed");

	// The kit owns the built-in mesh table and the vertex-factory policy every upload goes through, and it
	// must be initialized AFTER the render service (its own precondition). Doing it here -- before the
	// baseline is captured -- is what makes "the import returned every handle" a measurement of the IMPORT
	// rather than of the kit's one-time table.
	IRenderKitService* Kit = ::Maho::GetRenderKit();
	MAHO_TEST_REQUIRE_MSG(Context, Kit != nullptr, "RenderKit.dll did not publish IRenderKitService");
	// This case imports and rolls back; it never draws a frame, and it deliberately does not install the
	// `PostProcess` chain. Turning the HDR pipeline off BEFORE initialization is the kit's own supported
	// switch (`--legacy-ldr` uses it) and it keeps the matrix independent of a loaded `ShaderLibrary.bin`:
	// what is graded here is the importer's reference closure, not the resolve pass.
	Kit->SetHdrPipelineEnabled(false);
	MAHO_TEST_REQUIRE_MSG(Context, Kit->Initialize(),
		"IRenderKitService::Initialize refused (it must run after IRenderService::Initialize)");

	FScopedScratchDirectory Scratch;
	MAHO_TEST_REQUIRE_MSG(Context, !Scratch.Get().empty(),
		"the OS temp directory is not usable, so the fixture bundles cannot be written");

	CheckStructureMatrix(Context, *Importer, Scratch);
	if (Context.IsAborted())
	{
		// Even an aborted case must not leave a half-imported world behind: the device teardown below
		// would otherwise report it as a leaked handle, hiding the real failure.
		Importer->ReleaseWorld();
		return;
	}

	CheckPayloadMatrix(Context, *Importer, *World, *Rhi, Scratch);
	if (Context.IsAborted())
	{
		Importer->ReleaseWorld();
		return;
	}

	const FBundle Split(Scratch, "split");
	MAHO_TEST_REQUIRE(Context, Split.IsUsable() && WriteSplitBundle(Split));
	CheckSplitImport(Context, *Importer, *World, Split, false);
	CheckSplitImport(Context, *Importer, *World, Split, true);

	// ── the device teardown: 0 validation errors, 0 leaked handles (R13 / R14) ─────────────────────
	const FEngineBaseline Final = CaptureBaseline(*World, *Rhi);
	Importer->ReleaseWorld();
	MAHO_TEST_CHECK_MSG(Context, Rhi->GetLiveResourceCount() == Final.LiveGpuResourceCount,
		"the last ReleaseWorld must leave the device at its baseline before shutdown");

	// The graphics stack goes down BEFORE the device, in the reverse order of construction: the kit owns
	// the HDR resolve targets and the built-in mesh table, the render service owns the mesh pool and the
	// RDG ring. A `ShutdownDevice` that had to reclaim any of them would report a leak that is really a
	// teardown-order mistake -- which is why `MahoGamePlayer` tears down in this same order.
	Kit->Shutdown();
	Asset->Shutdown();
	Render->Shutdown();

	Rhi->ShutdownDevice();
	MAHO_TEST_CHECK_MSG(Context, Rhi->GetLiveResourceCount() == 0u,
		"after ShutdownDevice the device owns no handle at all, got "
			+ std::to_string(Rhi->GetLiveResourceCount()));
	MAHO_TEST_CHECK_MSG(Context, Rhi->GetLastReclaimedLeakCount() == 0u,
		"ShutdownDevice must not have had to reclaim a handle on the caller's behalf ("
			+ std::to_string(Rhi->GetLastReclaimedLeakCount()) + " reclaimed) -- that is a GPU leak");
	MAHO_TEST_CHECK_MSG(Context, Rhi->GetValidationErrorCount() == 0u,
		"the whole case must run with 0 Vulkan validation errors, got "
			+ std::to_string(Rhi->GetValidationErrorCount()));
	MAHO_TEST_CHECK_MSG(Context, Rhi->GetValidationWarningCount() == 0u,
		"and 0 validation warnings, got " + std::to_string(Rhi->GetValidationWarningCount()));

	Runtime.Shutdown();
	MAHO_TEST_CHECK_MSG(Context, ::Maho::GetProjectImporter() == nullptr,
		"an unloaded ProjectImporter must not leave a dangling service pointer behind");
}

} // namespace

MAHO_TEST_CASE("Importer.ProjectIntegrity", RunProjectImporterIntegrity)

MAHO_TEST_CASE("Importer.SimulationOnly", RunSimulationImport)
