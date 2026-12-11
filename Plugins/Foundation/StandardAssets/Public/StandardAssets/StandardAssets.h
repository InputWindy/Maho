/// @file
/// @brief The STANDARD, project-side asset types -- a 2D texture, a static mesh, a PBR material and a
///        prefab hierarchy -- their out-of-the-box `TAssetCodec` specializations, the procedural
///        generators that make them usable without a file on disk, and the `IStandardAssetCodecService`
///        that owns the byte-level decoders (`stb_image` / `stb_image_write` / the Wavefront `.obj`
///        parser).
///
/// Why this lives OUTSIDE `Asset.dll`: `Asset.dll` is pure mechanism (bytes in, a caller-supplied
/// codec, a type-erased payload out) and must stay installable in a project with no image format, no
/// mesh format and no `Math`. Every concrete type below therefore belongs to the project-side
/// `StandardAssets.dll`; a project that wants different asset types simply installs a different codec
/// plugin. `Asset.dll` remains the async import / export / catalog / `.masset` layer underneath both.
///
/// This header is the reference example of the `TAssetCodec<TAsset>` extension point: it depends on
/// `<Asset/IAsset.h>` + `<Asset/AssetContainer.h>` and `<Math/IMath.h>` only (no RHI, no Render, no
/// third-party type), so a program can import a PNG, a `.masset` or an `.obj`, upload it as a GPU
/// mirror and draw it without ever knowing how the bytes were produced.
///
/// Every codec has TWO encoders on purpose:
///   - `Encode`        -- the LEGACY external format (PNG / Wavefront `.obj`), kept so an artist can
///                        still export / inspect a file (`ExportAsync<T>`);
///   - `EncodePayload` -- the NATIVE `.masset` payload (raw texels / the versioned SoA stream block),
///                        which is what `ExportMassetAsync<T>` writes and what makes a container load
///                        a `memcpy` instead of an inflate or a text parse.
/// `Decode` accepts BOTH: it unwraps a `.masset` container first, then falls back to the external
/// format when the bytes are a plain image / `.obj`.
///
/// @note `FStaticMeshAsset` is STRUCTURE-OF-ARRAYS (`Positions` / `Normals` / `Tangents` / `UV0` /
///       `Indices`): the renderer uploads one GPU stream per array, so the SoA shape is what removes
///       the de-interleave copy from the import -> GPU path -- and it is what keeps the Assimp-baked
///       TANGENT (xyz + handedness `w`) alive all the way to `location = 3`.
///
/// What a codec must NOT do: store a device object. These are CPU values; the GPU mirror belongs to
/// the project-side render kit (`IRenderKitService::ResolveTextureAsset` / `ResolveMeshAsset`), which
/// asks for the payload, uploads it and then calls `IAssetService::ReleasePayload` so a 4K texture
/// costs GPU memory only.
#pragma once

#include <Asset/AssetContainer.h>
#include <Asset/IAsset.h>
#include <Math/IMath.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace Maho
{

/// @brief The anonymous, project-side byte-codec service implemented by `StandardAssets.dll`.
///
/// `IAssetService` is deliberately format-free, so the concrete decoders live here instead: the same
/// PNG / JPG / TGA / BMP / `.obj` knowledge that a codec needs, published under four virtuals and
/// resolved through the plugin registry (`GetStandardAssetCodecs()`). A process that installed only
/// `Asset.dll` therefore answers `nullptr`, and that is the honest state of "no standard formats".
class IStandardAssetCodecService
{
public:
	virtual ~IStandardAssetCodecService() = default;

	/// @brief Decodes PNG / JPG / TGA / BMP / GIF / PSD / HDR bytes into tightly packed RGBA8.
	/// @return `false` (with the outputs cleared) when the bytes are not a decodable image.
	virtual bool DecodeImageBytes(std::span<const std::byte> Bytes, std::uint32_t& OutWidth,
		std::uint32_t& OutHeight, std::vector<std::byte>& OutRgba8) const = 0;

	/// @brief Encodes tightly packed RGBA8 into a PNG byte stream (`stb_image_write`, in memory).
	virtual bool EncodePngBytes(std::uint32_t Width, std::uint32_t Height,
		std::span<const std::byte> Rgba8, std::vector<std::byte>& OutPng) const = 0;

	/// @brief Decodes Wavefront `.obj` bytes into interleaved `Pos(3) + Norm(3) + UV(2)` floats.
	virtual bool DecodeObjBytes(std::span<const std::byte> Bytes,
		std::vector<float>& OutInterleavedPosNormUv, std::vector<std::uint32_t>& OutIndices) const = 0;

	/// @brief Encodes interleaved `Pos(3) + Norm(3) + UV(2)` vertices + 32-bit indices as `.obj`.
	virtual bool EncodeObjBytes(std::span<const float> InterleavedPosNormUv,
		std::span<const std::uint32_t> Indices, std::vector<std::byte>& OutObj) const = 0;
};

/// @brief Anonymous cross-DLL lookup of the standard codec service (`nullptr` when not installed).
[[nodiscard]] inline IStandardAssetCodecService* GetStandardAssetCodecs() noexcept
{
	return GetService<IStandardAssetCodecService>();
}

/// @brief A decoded 2D image: tightly packed RGBA8, top row first (4 bytes per pixel).
///
/// This is exactly `ERHIFormat::R8G8B8A8_UNorm`'s memory layout, which is what lets the renderer upload
/// it with a single `IRHI::UploadTexture` and no conversion, while the asset layer itself never sees an
/// RHI type.
struct FTexture2DAsset
{
	std::uint32_t          Width  = 0;
	std::uint32_t          Height = 0;
	std::vector<std::byte> Rgba8;

	[[nodiscard]] bool IsValid() const noexcept
	{
		return Width > 0 && Height > 0
			&& Rgba8.size() == static_cast<std::size_t>(Width) * Height * 4u;
	}
};

/// @brief How many generic auxiliary vertex slots one static mesh may carry (`AuxSlot0..3`).
///
/// The SAME number the renderer's `KMaxAuxVertexSlots` (`<Render/VertexFactory.h>`) declares, and it is
/// spelled out here ON PURPOSE: `StandardAssets` is an asset-layer plugin whose only dependencies are
/// `Asset.Interfaces` + `Math` (see `CMakeLists.txt`), so it must NOT include the RHI / Render headers just
/// to share one integer. The layer edge is the invariant; the count is a contract both sides document.
inline constexpr std::uint32_t KStaticMeshMaxAuxSlots = 4u;

/// @brief How one auxiliary slot is carried through a geometric simplification (a QEM edge collapse).
///
/// Mirrors `ENanoInterpolationType` (`<NanoMesh/INanoMesh.h>`) and `EAuxSlotInterpolationType`
/// (`<Render/VertexFactory.h>`) value for value, so every hop of the asset -> cook -> GPU chain is a
/// value-preserving `static_cast` instead of a translation table that silently drifts.
enum class EStaticMeshAuxSlotInterpolationType : std::uint8_t
{
	/// @brief Component-wise lerp (UVs, masks, arbitrary scalars).
	Linear              = 0,
	/// @brief Lerp the vector part then re-normalize (normals, baked outline normals).
	NormalizedDirection = 1,
	/// @brief Lerp `xyz` then re-normalize; keep the dominant endpoint's `w` (tangent handedness).
	TangentVec4         = 2,
	/// @brief Copy from the dominant endpoint without blending (ids, enums, packed indices).
	Discrete            = 3,
};

/// @brief How one auxiliary slot follows the instance's object -> world transform.
enum class EStaticMeshAuxSlotTransformType : std::uint8_t
{
	/// @brief Pass the value through untouched (masks, UVs, ids, packed data).
	None      = 0,
	/// @brief Transform `xyz` by the inverse-transpose (normal) matrix: a direction.
	Direction = 1,
	/// @brief Transform `xyz` by the basis matrix and multiply `w` by the mirror sign: a tangent frame.
	Tangent4  = 2,
};

/// @brief One populated generic auxiliary vertex slot of a static mesh (SoA, one `FVec4` per vertex).
///
/// Why a `std::vector<FVec4>` instead of a named `Colors` / `UV1` array: the asset layer must transport
/// whatever the DCC operator pipeline emits (`COLOR_0`, `TEXCOORD_1`, baked `[Curvature, AO, UpMask,
/// Ground]` masks, baked smooth outline normals) without inventing a field per artist convention, and the
/// MEANING of a slot is declared by the material, never by the asset. What the asset does carry is the
/// physical metadata a consumer needs to handle the data correctly: how to interpolate it under a
/// simplification and how it follows the object transform.
///
/// `Values.size()` is either `0` (slot unused, zero bytes stored) or exactly `Positions.size()` -- never a
/// truncated run. `IsValid()` of the mesh enforces that, and the codec refuses a payload that breaks it.
struct FStaticMeshAuxSlot
{
	/// @brief One `FVec4` per vertex (`ComponentCount` of the four components are meaningful).
	std::vector<FVec4> Values;

	/// @brief The interpolation a simplification must apply to this slot.
	EStaticMeshAuxSlotInterpolationType InterpolationType = EStaticMeshAuxSlotInterpolationType::Linear;

	/// @brief How the slot follows the object transform.
	EStaticMeshAuxSlotTransformType TransformType = EStaticMeshAuxSlotTransformType::None;

	/// @brief How many of the four floats are meaningful (`1..4`); the rest are padding.
	std::uint8_t ComponentCount = 4;

	/// @brief `true` when this slot carries data (an unpopulated slot costs zero storage).
	[[nodiscard]] bool IsPopulated() const noexcept { return !Values.empty(); }
};

/// @brief A decoded static mesh in STRUCTURE-OF-ARRAYS form: four parallel vertex streams + indices.
///
/// Why SoA instead of an interleaved `struct { Position; Normal; UV; }` vertex (the pre-Step-4.1
/// shape): the renderer uploads one GPU buffer PER STREAM, so an interleaved CPU array would have to be
/// de-interleaved on the way to the device -- a full copy of every mesh, every import. SoA lets the
/// renderer wrap `std::as_bytes(Positions)` straight into a `FVertexStreamUploadDesc` and copy pointer
/// to pointer. It also carries what an interleaved layout silently dropped: the Assimp TANGENT (xyz +
/// handedness `w`), which is now a first-class stream all the way to `location = 3`.
///
/// Stream rules (a `.masset` payload and the codec enforce them):
///   - `Positions`  REQUIRED, one `FVec3` per vertex (12 B);
///   - `Normals`    optional, but when present `Normals.size() == Positions.size()` (12 B);
///   - `Tangents`   optional, but when present `Tangents.size() == Positions.size()` (16 B: xyz +
///                  handedness `w` == +/-1);
///   - `UV0`        optional, but when present `UV0.size() == Positions.size()` (8 B);
///   - `AuxSlots[i]` optional, but when populated `AuxSlots[i].Values.size() == Positions.size()`
///                  (16 B per vertex: one `FVec4`), `i` in `[0, KStaticMeshMaxAuxSlots)`;
///   - `Indices`    REQUIRED, 32-bit, three per triangle.
/// An absent optional stream is legal here and is filled by the RENDERER at upload time (an orthogonal
/// default tangent, derived normals, zero UVs), so `Asset.dll` stays a pure format layer.
///
/// The four historical streams above stay EXACTLY as they were (full backward compatibility for every
/// existing `.masset`, every importer and every unit test); `AuxSlots` is the generic extension layer that
/// carries what has no fixed name -- a tangent from a DCC that declares its slot binding, a `COLOR_0`
/// vertex tint, `TEXCOORD_1`, baked semantic masks, baked smooth outline normals.
struct FStaticMeshAsset
{
	std::vector<FVec3>         Positions;
	std::vector<FVec3>         Normals;
	std::vector<FVec4>         Tangents;
	std::vector<FVec2>         UV0;
	std::vector<std::uint32_t> Indices;

	/// @brief The generic `AuxSlot0..3` layer (`location = 3..6`); every entry is empty by default.
	///
	/// `AuxSlots` (not a named member per channel) is what keeps the asset layer from growing a field per
	/// DCC convention, and it is what the renderer forwards into the Cluster-LOD builder's
	/// `ExtraAttributes` so a QEM edge collapse preserves every slot with its declared interpolation.
	std::array<FStaticMeshAuxSlot, KStaticMeshMaxAuxSlots> AuxSlots{};

	/// @brief Local-space bounds (the AABB the importer computed; `{0,0,0}` when never filled).
	///
	/// The renderer does not need it to draw, but a content browser / a prefab placement / a
	/// frustum-cull pass does, and recomputing it from the vertex array on every load would defeat
	/// the point of a zero-parse container. A `.masset` payload therefore carries it.
	FVec3 BoundsMin = { 0.0f, 0.0f, 0.0f };
	FVec3 BoundsMax = { 0.0f, 0.0f, 0.0f };

	/// @brief The material this mesh uses when the prefab node does not override it (`{}` == none).
	FAssetGuid DefaultMaterialGuid{};

	/// @brief Number of vertices (the length the optional streams must match).
	[[nodiscard]] std::size_t GetVertexCount() const noexcept { return Positions.size(); }

	/// @brief Whether the required streams exist and every optional stream is either absent or matching.
	///
	/// The `AuxSlots` rule is the same "absent or exactly parallel, never truncated" rule the named streams
	/// follow, plus the one invariant a slot's declared metadata must satisfy to be interpretable at all:
	/// a slot that claims `NormalizedDirection` needs at least three components, and one that claims
	/// `TangentVec4` needs exactly four (a tangent's `w` is its handedness -- there is no three-component
	/// tangent frame). A malformed slot is a hard `false`, never silently re-interpreted, so every consumer
	/// downstream may trust the metadata.
	[[nodiscard]] bool IsValid() const noexcept
	{
		if (Positions.empty() || Indices.empty())
		{
			return false;
		}
		if (!Normals.empty() && Normals.size() != Positions.size())
		{
			return false;
		}
		if (!Tangents.empty() && Tangents.size() != Positions.size())
		{
			return false;
		}
		if (!UV0.empty() && UV0.size() != Positions.size())
		{
			return false;
		}
		for (const FStaticMeshAuxSlot& Slot : AuxSlots)
		{
			// An EMPTY slot contributes nothing and its metadata is irrelevant (a producer may leave the
			// defaults); only a POPULATED one is held to the parallel-stream + interpretable-metadata rule.
			if (!Slot.IsPopulated())
			{
				continue;
			}
			if (Slot.Values.size() != Positions.size())
			{
				return false;
			}
			if (Slot.ComponentCount < 1u || Slot.ComponentCount > 4u)
			{
				return false;
			}
			if (Slot.InterpolationType == EStaticMeshAuxSlotInterpolationType::NormalizedDirection
				&& Slot.ComponentCount < 3u)
			{
				return false;
			}
			if (Slot.InterpolationType == EStaticMeshAuxSlotInterpolationType::TangentVec4
				&& Slot.ComponentCount != 4u)
			{
				return false;
			}
		}
		return true;
	}
};

/// @brief Recomputes `BoundsMin` / `BoundsMax` from the position stream (zero when it is empty).
inline void UpdateMeshBounds(FStaticMeshAsset& Mesh) noexcept
{
	if (Mesh.Positions.empty())
	{
		Mesh.BoundsMin = FVec3{ 0.0f, 0.0f, 0.0f };
		Mesh.BoundsMax = FVec3{ 0.0f, 0.0f, 0.0f };
		return;
	}

	FVec3 Minimum = Mesh.Positions.front();
	FVec3 Maximum = Minimum;
	for (const FVec3& Position : Mesh.Positions)
	{
		Minimum.X = (std::min)(Minimum.X, Position.X);
		Minimum.Y = (std::min)(Minimum.Y, Position.Y);
		Minimum.Z = (std::min)(Minimum.Z, Position.Z);
		Maximum.X = (std::max)(Maximum.X, Position.X);
		Maximum.Y = (std::max)(Maximum.Y, Position.Y);
		Maximum.Z = (std::max)(Maximum.Z, Position.Z);
	}
	Mesh.BoundsMin = Minimum;
	Mesh.BoundsMax = Maximum;
}

/// @brief `TAssetCodec` for `FTexture2DAsset`: `.masset` zero-parse load, PNG / JPG / ... decode,
///        and both a native (raw texels) and a PNG encoder.
///
/// The codec is a thin adapter on purpose: the image format knowledge (stb_image, PNG) stays inside
/// `Asset.dll`, and this struct only names the two byte-level helpers it needs.
template <>
struct TAssetCodec<FTexture2DAsset>
{
	static constexpr std::string_view KTypeName = "FTexture2DAsset";

	/// @brief The only native texel layout a `.masset` texture payload may carry.
	static constexpr std::uint32_t KFormatRgba8 = 0;

	static bool Decode(std::span<const std::byte> Bytes, FTexture2DAsset& Out)
	{
		Out = FTexture2DAsset{};

		// ── Native container: Width(u32) + Height(u32) + FormatFlags(u32) + Rgba8 -- ZERO decode ──
		if (IsMassetBytes(Bytes))
		{
			std::span<const std::byte> Payload;
			if (!UnwrapMassetPayload(Bytes, Payload))
			{
				return false;
			}

			AssetContainerDetail::FByteReader Reader(Payload);
			std::uint32_t                     Width  = 0;
			std::uint32_t                     Height = 0;
			std::uint32_t                     Flags  = 0;
			if (!Reader.ReadU32(Width) || !Reader.ReadU32(Height) || !Reader.ReadU32(Flags))
			{
				return false;
			}
			if (Width == 0 || Height == 0 || Flags != KFormatRgba8)
			{
				return false;
			}

			const std::size_t Expected = static_cast<std::size_t>(Width) * Height * 4u;
			const std::span<const std::byte> Texels = Reader.Rest();
			if (Texels.size() < Expected)
			{
				return false;
			}

			Out.Width  = Width;
			Out.Height = Height;
			Out.Rgba8.assign(Texels.begin(), Texels.begin() + static_cast<std::ptrdiff_t>(Expected));
			return Out.IsValid();
		}

		// ── Legacy: a plain image file (PNG / JPG / TGA / BMP / GIF / PSD / HDR) ────────────────
		IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
		if (Codecs == nullptr)
		{
			return false;
		}

		std::uint32_t          Width  = 0;
		std::uint32_t          Height = 0;
		std::vector<std::byte> Rgba8;
		if (!Codecs->DecodeImageBytes(Bytes, Width, Height, Rgba8))
		{
			return false;
		}

		Out.Width  = Width;
		Out.Height = Height;
		Out.Rgba8  = std::move(Rgba8);
		return Out.IsValid();
	}

	/// @brief The legacy PNG encoding (`ExportAsync<FTexture2DAsset>` writes a real `.png`).
	static bool Encode(const FTexture2DAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();

		IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
		if (Codecs == nullptr || !Asset.IsValid())
		{
			return false;
		}
		return Codecs->EncodePngBytes(Asset.Width, Asset.Height, Asset.Rgba8, Out);
	}

	/// @brief The NATIVE `.masset` payload: `Width(u32) + Height(u32) + KFormatRgba8 + raw texels`.
	static bool EncodePayload(const FTexture2DAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Asset.IsValid())
		{
			return false;
		}

		AssetContainerDetail::AppendU32(Out, Asset.Width);
		AssetContainerDetail::AppendU32(Out, Asset.Height);
		AssetContainerDetail::AppendU32(Out, KFormatRgba8);
		Out.insert(Out.end(), Asset.Rgba8.begin(), Asset.Rgba8.end());
		return true;
	}
};

/// @brief `TAssetCodec` for `FStaticMeshAsset`: `.masset` zero-parse load, Wavefront `.obj`
///        decode / encode, and the native SoA stream payload.
template <>
struct TAssetCodec<FStaticMeshAsset>
{
	static constexpr std::string_view KTypeName = "FStaticMeshAsset";

	/// @brief Floats per vertex in the interleaved `Pos(3) + Norm(3) + UV(2)` OBJ stream.
	///
	/// The OBJ format itself has no tangent channel, so the legacy text codec carries the pos/norm/uv
	/// trio only; the native `.masset` payload (below) is the one that preserves `Tangents`.
	static constexpr std::size_t KFloatsPerVertex = 8;

	/// @brief The LEGACY mesh payload version: the SoA stream block with NO auxiliary-slot tail.
	///
	/// Layout: `[version][counts x5][AABB][material guid][positions][normals][tangents][uv0][indices]`,
	/// each array a contiguous run of its own element type. Every `.masset` written before the generic
	/// `AuxSlot` layer existed is exactly this, so the decoder still accepts it and an asset with no
	/// populated slot is still WRITTEN as this -- an untouched mesh therefore round-trips byte for byte,
	/// and no existing content is invalidated by the new layer. (Version 1 was the pre-SoA interleaved
	/// 32-byte vertex array; it stays rejected because no shipped content carries it.)
	static constexpr std::uint32_t KMeshPayloadVersionLegacy = 2;

	/// @brief The payload version written WHEN at least one `AuxSlots[i]` is populated.
	///
	/// Everything of version 2 is unchanged and comes first; the aux-slot block is APPENDED after the index
	/// array, so a version-2 reader that only understands the fixed prefix could still parse the head of the
	/// file, and a version-3 reader parses the tail only when it is there. Block layout:
	/// `[populatedCount u32]` then per populated slot, in ASCENDING slot index:
	/// `[slotIndex u32][vertexCount u32][interpolationType u32][transformType u32][componentCount u32]`
	/// followed by `vertexCount * sizeof(FVec4)` bytes of raw values.
	static constexpr std::uint32_t KMeshPayloadVersion = 3;

	static bool Decode(std::span<const std::byte> Bytes, FStaticMeshAsset& Out)
	{
		Out = FStaticMeshAsset{};

		// ── Native container: version + stream counts + AABB + material + raw SoA arrays ─────────
		if (IsMassetBytes(Bytes))
		{
			std::span<const std::byte> Payload;
			if (!UnwrapMassetPayload(Bytes, Payload))
			{
				return false;
			}

			AssetContainerDetail::FByteReader Reader(Payload);
			std::uint32_t                     Version       = 0;
			std::uint32_t                     PositionCount = 0;
			std::uint32_t                     NormalCount   = 0;
			std::uint32_t                     TangentCount  = 0;
			std::uint32_t                     Uv0Count      = 0;
			std::uint32_t                     IndexCount    = 0;
			if (!Reader.ReadU32(Version)
				|| (Version != KMeshPayloadVersion && Version != KMeshPayloadVersionLegacy)
				|| !Reader.ReadU32(PositionCount) || !Reader.ReadU32(NormalCount)
				|| !Reader.ReadU32(TangentCount) || !Reader.ReadU32(Uv0Count)
				|| !Reader.ReadU32(IndexCount))
			{
				return false;
			}
			if (PositionCount == 0 || IndexCount == 0)
			{
				return false;
			}
			// Each optional stream is either EMPTY or exactly one element per vertex -- never a
			// truncated / over-long run that would shift every following array.
			if ((NormalCount != 0 && NormalCount != PositionCount)
				|| (TangentCount != 0 && TangentCount != PositionCount)
				|| (Uv0Count != 0 && Uv0Count != PositionCount))
			{
				return false;
			}
			if (!Reader.ReadF32(Out.BoundsMin.X) || !Reader.ReadF32(Out.BoundsMin.Y)
				|| !Reader.ReadF32(Out.BoundsMin.Z) || !Reader.ReadF32(Out.BoundsMax.X)
				|| !Reader.ReadF32(Out.BoundsMax.Y) || !Reader.ReadF32(Out.BoundsMax.Z)
				|| !Reader.ReadGuid(Out.DefaultMaterialGuid))
			{
				return false;
			}

			const std::size_t PositionBytes = static_cast<std::size_t>(PositionCount) * sizeof(FVec3);
			const std::size_t NormalBytes   = static_cast<std::size_t>(NormalCount) * sizeof(FVec3);
			const std::size_t TangentBytes  = static_cast<std::size_t>(TangentCount) * sizeof(FVec4);
			const std::size_t Uv0Bytes      = static_cast<std::size_t>(Uv0Count) * sizeof(FVec2);
			const std::size_t IndexBytes    = static_cast<std::size_t>(IndexCount) * sizeof(std::uint32_t);
			const std::size_t TotalBytes =
				PositionBytes + NormalBytes + TangentBytes + Uv0Bytes + IndexBytes;
			if (!Reader.Has(TotalBytes))
			{
				return false;
			}

			const std::byte* Cursor = Payload.data() + Reader.GetCursor();
			Out.Positions.resize(PositionCount);
			std::memcpy(Out.Positions.data(), Cursor, PositionBytes);
			Cursor += PositionBytes;

			Out.Normals.resize(NormalCount);
			if (NormalBytes > 0)
			{
				std::memcpy(Out.Normals.data(), Cursor, NormalBytes);
			}
			Cursor += NormalBytes;

			Out.Tangents.resize(TangentCount);
			if (TangentBytes > 0)
			{
				std::memcpy(Out.Tangents.data(), Cursor, TangentBytes);
			}
			Cursor += TangentBytes;

			Out.UV0.resize(Uv0Count);
			if (Uv0Bytes > 0)
			{
				std::memcpy(Out.UV0.data(), Cursor, Uv0Bytes);
			}
			Cursor += Uv0Bytes;

			Out.Indices.resize(IndexCount);
			std::memcpy(Out.Indices.data(), Cursor, IndexBytes);

			// ── The APPENDED aux-slot tail block (version 3 only) ─────────────────────────────────
			//
			// Absent tail bytes mean "no auxiliary slot", which is BOTH the version-2 payload and the
			// state every mesh written before this layer existed is in -- so the absence is the documented
			// empty state, never a truncation. A block that starts but does not finish is a hard `false`:
			// a half-read slot would silently shift every following entry.
			if (Version == KMeshPayloadVersion)
			{
				const std::span<const std::byte> Tail =
					Payload.subspan(Reader.GetCursor() + TotalBytes);
				AssetContainerDetail::FByteReader TailReader(Tail);
				std::uint32_t                     PopulatedCount = 0;
				if (TailReader.ReadU32(PopulatedCount))
				{
					if (PopulatedCount > KStaticMeshMaxAuxSlots)
					{
						return false;
					}
					std::uint32_t PreviousSlotIndex = 0;
					for (std::uint32_t Entry = 0; Entry < PopulatedCount; ++Entry)
					{
						std::uint32_t SlotIndex     = 0;
						std::uint32_t ValueCount    = 0;
						std::uint32_t Interpolation = 0;
						std::uint32_t Transform     = 0;
						std::uint32_t Components    = 0;
						if (!TailReader.ReadU32(SlotIndex) || !TailReader.ReadU32(ValueCount)
							|| !TailReader.ReadU32(Interpolation) || !TailReader.ReadU32(Transform)
							|| !TailReader.ReadU32(Components))
						{
							return false;
						}
						// Ascending, unique, in range, exactly one value per vertex, and metadata the
						// `IsValid()` rule below can trust.
						const std::uint32_t MaxInterpolation = static_cast<std::uint32_t>(
							EStaticMeshAuxSlotInterpolationType::Discrete);
						const std::uint32_t MaxTransform =
							static_cast<std::uint32_t>(EStaticMeshAuxSlotTransformType::Tangent4);
						if (SlotIndex >= KStaticMeshMaxAuxSlots
							|| (Entry > 0u && SlotIndex <= PreviousSlotIndex)
							|| ValueCount != PositionCount || Interpolation > MaxInterpolation
							|| Transform > MaxTransform || Components < 1u || Components > 4u)
						{
							return false;
						}

						const std::size_t ValueBytes =
							static_cast<std::size_t>(ValueCount) * sizeof(FVec4);
						if (!TailReader.Has(ValueBytes))
						{
							return false;
						}
						FStaticMeshAuxSlot& Slot = Out.AuxSlots[SlotIndex];
						Slot.InterpolationType =
							static_cast<EStaticMeshAuxSlotInterpolationType>(Interpolation);
						Slot.TransformType  = static_cast<EStaticMeshAuxSlotTransformType>(Transform);
						Slot.ComponentCount = static_cast<std::uint8_t>(Components);
						Slot.Values.resize(ValueCount);
						if (ValueBytes > 0)
						{
							std::memcpy(Slot.Values.data(),
								Tail.data() + TailReader.GetCursor(), ValueBytes);
						}
						if (!TailReader.Skip(ValueBytes))
						{
							return false;
						}
						PreviousSlotIndex = SlotIndex;
					}
				}
			}
			return Out.IsValid();
		}

		// ── Legacy: Wavefront `.obj` text ──────────────────────────────────────────────────────
		IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
		if (Codecs == nullptr)
		{
			return false;
		}

		std::vector<float>         Interleaved;
		std::vector<std::uint32_t> Indices;
		if (!Codecs->DecodeObjBytes(Bytes, Interleaved, Indices))
		{
			return false;
		}
		if (Interleaved.empty() || Indices.empty()
			|| (Interleaved.size() % KFloatsPerVertex) != 0u)
		{
			return false;
		}

		const std::size_t Count = Interleaved.size() / KFloatsPerVertex;
		Out.Positions.resize(Count);
		Out.Normals.resize(Count);
		Out.UV0.resize(Count);
		for (std::size_t Index = 0; Index < Count; ++Index)
		{
			const float* Values = Interleaved.data() + Index * KFloatsPerVertex;
			Out.Positions[Index] = FVec3{ Values[0], Values[1], Values[2] };
			Out.Normals[Index]   = FVec3{ Values[3], Values[4], Values[5] };
			Out.UV0[Index]       = FVec2{ Values[6], Values[7] };
		}
		Out.Indices = std::move(Indices);
		UpdateMeshBounds(Out);
		return Out.IsValid();
	}

	/// @brief The legacy Wavefront `.obj` encoding (`ExportAsync<FStaticMeshAsset>`).
	///
	/// The SoA streams are re-interleaved into the OBJ codec's `Pos(3) + Norm(3) + UV(2)` stream here
	/// (an absent normal / uv stream is written as `(0,1,0)` / `(0,0)`), and `Tangents` is deliberately
	/// NOT part of the text format -- only the native `.masset` payload preserves it, together with the
	/// generic `AuxSlots`. A text format is a human-inspectable export, not a lossless archive.
	static bool Encode(const FStaticMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();

		IStandardAssetCodecService* Codecs = GetStandardAssetCodecs();
		if (Codecs == nullptr || !Asset.IsValid())
		{
			return false;
		}

		const std::size_t VertexCount = Asset.Positions.size();
		std::vector<float> Interleaved(VertexCount * KFloatsPerVertex);
		for (std::size_t Index = 0; Index < VertexCount; ++Index)
		{
			const FVec3 Normal = (Index < Asset.Normals.size()) ? Asset.Normals[Index]
															   : FVec3{ 0.0f, 1.0f, 0.0f };
			const FVec2 Uv = (Index < Asset.UV0.size()) ? Asset.UV0[Index] : FVec2{ 0.0f, 0.0f };
			float*      Values = Interleaved.data() + Index * KFloatsPerVertex;
			Values[0] = Asset.Positions[Index].X;
			Values[1] = Asset.Positions[Index].Y;
			Values[2] = Asset.Positions[Index].Z;
			Values[3] = Normal.X;
			Values[4] = Normal.Y;
			Values[5] = Normal.Z;
			Values[6] = Uv.X;
			Values[7] = Uv.Y;
		}
		return Codecs->EncodeObjBytes(Interleaved, Asset.Indices, Out);
	}

	/// @brief The NATIVE `.masset` payload: versioned SoA stream block (see `KMeshPayloadVersion`).
	///
	/// A mesh whose generic slot layer is EMPTY is written as the legacy version-2 payload, byte for byte,
	/// so the layer costs nothing on the content that does not use it; only a mesh that really carries an
	/// `AuxSlot` is promoted to version 3 and grows the appended block.
	static bool EncodePayload(const FStaticMeshAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Asset.IsValid())
		{
			return false;
		}

		const bool bHasAuxSlots = std::any_of(Asset.AuxSlots.begin(), Asset.AuxSlots.end(),
			[](const FStaticMeshAuxSlot& Slot) { return Slot.IsPopulated(); });

		AssetContainerDetail::AppendU32(Out,
			bHasAuxSlots ? KMeshPayloadVersion : KMeshPayloadVersionLegacy);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Positions.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Normals.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Tangents.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.UV0.size()));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Indices.size()));
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Z);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Z);
		AssetContainerDetail::AppendGuid(Out, Asset.DefaultMaterialGuid);

		// Each stream is one contiguous run of ITS OWN element type: a load is a `memcpy` per array and
		// nothing else -- no stride interpretation, no per-vertex loop, no conversion.
		const auto AppendArray = [&Out](const auto& Array)
		{
			if (!Array.empty())
			{
				const std::byte* Bytes = reinterpret_cast<const std::byte*>(Array.data());
				Out.insert(Out.end(), Bytes, Bytes + Array.size() * sizeof(Array.front()));
			}
		};
		AppendArray(Asset.Positions);
		AppendArray(Asset.Normals);
		AppendArray(Asset.Tangents);
		AppendArray(Asset.UV0);
		AppendArray(Asset.Indices);

		// The APPENDED generic slot block: one header word, then one self-describing record per populated
		// slot in ascending index, each followed by its own `FVec4` run. A reader that only knows version 2
		// never reaches it; a reader that knows version 3 walks it without a lookup table, and an
		// unpresent slot costs no bytes at all.
		if (bHasAuxSlots)
		{
			std::uint32_t PopulatedCount = 0;
			for (const FStaticMeshAuxSlot& Slot : Asset.AuxSlots)
			{
				PopulatedCount += Slot.IsPopulated() ? 1u : 0u;
			}
			AssetContainerDetail::AppendU32(Out, PopulatedCount);
			for (std::uint32_t SlotIndex = 0; SlotIndex < KStaticMeshMaxAuxSlots; ++SlotIndex)
			{
				const FStaticMeshAuxSlot& Slot = Asset.AuxSlots[SlotIndex];
				if (!Slot.IsPopulated())
				{
					continue;
				}
				AssetContainerDetail::AppendU32(Out, SlotIndex);
				AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Slot.Values.size()));
				AssetContainerDetail::AppendU32(Out,
					static_cast<std::uint32_t>(Slot.InterpolationType));
				AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Slot.TransformType));
				AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Slot.ComponentCount));
				AppendArray(Slot.Values);
			}
		}
		return true;
	}
};

/// @brief The two greys a procedural checkerboard alternates between (a fixed, reproducible pattern).
inline constexpr std::uint8_t KAssetCheckerDark  = 0x38;
inline constexpr std::uint8_t KAssetCheckerLight = 0xE4;

/// @brief Generates an opaque RGBA8 checkerboard, ready for `RegisterAsset` (pure CPU, no IO).
///
/// The pattern is the renderer's canonical "the sampled-texture path is really taken" image: two greys,
/// fully opaque, so it is a drop-in albedo for an opaque 3D pass.
/// @param Width    Texture width in texels (`0` is clamped to 1).
/// @param Height   Texture height in texels (`0` is clamped to 1).
/// @param TileSize Edge length of one checker cell (`0` is clamped to 1).
/// @return A `Ready`-to-register `FTexture2DAsset`:
///         `Asset->RegisterAsset("procedural://Checker", MakeCheckerTextureAsset(256, 256, 32))`.
[[nodiscard]] inline FTexture2DAsset MakeCheckerTextureAsset(std::uint32_t Width, std::uint32_t Height,
	std::uint32_t TileSize = 16)
{
	const std::uint32_t SafeWidth  = (std::max)(1u, Width);
	const std::uint32_t SafeHeight = (std::max)(1u, Height);
	const std::uint32_t SafeTile   = (std::max)(1u, TileSize);

	FTexture2DAsset Texture;
	Texture.Width  = SafeWidth;
	Texture.Height = SafeHeight;
	Texture.Rgba8.resize(static_cast<std::size_t>(SafeWidth) * SafeHeight * 4u);

	for (std::uint32_t Y = 0; Y < SafeHeight; ++Y)
	{
		for (std::uint32_t X = 0; X < SafeWidth; ++X)
		{
			const bool          bLight = (((X / SafeTile) + (Y / SafeTile)) % 2u) == 0u;
			const std::uint8_t  Grey   = bLight ? KAssetCheckerLight : KAssetCheckerDark;
			const std::size_t   Offset = (static_cast<std::size_t>(Y) * SafeWidth + X) * 4u;
			Texture.Rgba8[Offset + 0] = static_cast<std::byte>(Grey);
			Texture.Rgba8[Offset + 1] = static_cast<std::byte>(Grey);
			Texture.Rgba8[Offset + 2] = static_cast<std::byte>(Grey);
			Texture.Rgba8[Offset + 3] = std::byte{ 0xFF };
		}
	}
	return Texture;
}

/// @brief Generates a warm RGBA8 gradient with a dark cross through its middle.
///
/// The checkerboard is a two-grey image, so it cannot prove a pixel-accurate round trip; this one has a
/// distinct value in almost every texel (and in every channel), which is what the export -> PNG ->
/// import round-trip assertions compare byte for byte. Deterministic: the same size always yields the
/// same bytes.
[[nodiscard]] inline FTexture2DAsset MakeGradientTextureAsset(std::uint32_t Width, std::uint32_t Height)
{
	const std::uint32_t SafeWidth  = (std::max)(1u, Width);
	const std::uint32_t SafeHeight = (std::max)(1u, Height);

	FTexture2DAsset Texture;
	Texture.Width  = SafeWidth;
	Texture.Height = SafeHeight;
	Texture.Rgba8.resize(static_cast<std::size_t>(SafeWidth) * SafeHeight * 4u);

	const std::int32_t CentreX = static_cast<std::int32_t>(SafeWidth / 2u);
	const std::int32_t CentreY = static_cast<std::int32_t>(SafeHeight / 2u);
	const std::int32_t Span    = static_cast<std::int32_t>(SafeWidth + SafeHeight);

	for (std::uint32_t Y = 0; Y < SafeHeight; ++Y)
	{
		for (std::uint32_t X = 0; X < SafeWidth; ++X)
		{
			const std::int32_t SignedX = static_cast<std::int32_t>(X);
			const std::int32_t SignedY = static_cast<std::int32_t>(Y);

			const std::uint32_t Red   = 48u + (200u * X) / SafeWidth;
			const std::uint32_t Green = 32u + (120u * Y) / SafeHeight;
			const std::uint32_t Blue  = 160u
				- (120u * static_cast<std::uint32_t>(SignedX + SignedY)) / static_cast<std::uint32_t>(Span);

			const bool bCross = (SignedX > CentreX - 2 && SignedX < CentreX + 2)
				|| (SignedY > CentreY - 2 && SignedY < CentreY + 2);
			const std::uint32_t Shade = bCross ? 24u : 255u;

			const std::size_t Offset = (static_cast<std::size_t>(Y) * SafeWidth + X) * 4u;
			Texture.Rgba8[Offset + 0] = static_cast<std::byte>((Red * Shade) / 255u);
			Texture.Rgba8[Offset + 1] = static_cast<std::byte>((Green * Shade) / 255u);
			Texture.Rgba8[Offset + 2] = static_cast<std::byte>((Blue * Shade) / 255u);
			Texture.Rgba8[Offset + 3] = std::byte{ 0xFF };
		}
	}
	return Texture;
}

/// @brief Generates a square-based pyramid: 5 vertices, 6 triangles (the base is two triangles).
///
/// The list is ordered so that the BASE triangles come first and the vertex indices first appear in
/// ascending order. That is not cosmetic: the `.obj` decoder emits vertices in first-appearance order,
/// so a mesh in this shape survives `ExportAsync<FStaticMeshAsset>` -> `ImportAsync<FStaticMeshAsset>`
/// with its position / normal / uv streams byte-for-byte identical (which is what the round-trip
/// assertions compare).
///
/// It also fills every SoA stream, `Tangents` included: the tangent is the first axis of the vertex's
/// own orthonormal frame (`T = normalize(cross(HelperAxis, N))`, handedness `+1`), so a generated mesh
/// is a complete 4-stream geometry rather than one the renderer has to repair. The value is
/// deterministic and exactly representable, which is what lets a `.masset` round trip compare it with
/// `==` on every component.
[[nodiscard]] inline FStaticMeshAsset MakePyramidMeshAsset()
{
	// Base corners (y = -0.6) in counter-clockwise order seen from BELOW, then the apex: that ordering
	// gives the base the outward (-Y) winding and keeps the apex as the last first-appearance.
	const FVec3 Corners[4] = {
		FVec3{ -1.0f, -0.6f, -1.0f },
		FVec3{ 1.0f, -0.6f, -1.0f },
		FVec3{ 1.0f, -0.6f, 1.0f },
		FVec3{ -1.0f, -0.6f, 1.0f },
	};
	const FVec2 CornerUvs[4] = {
		FVec2{ 0.0f, 0.0f },
		FVec2{ 1.0f, 0.0f },
		FVec2{ 1.0f, 1.0f },
		FVec2{ 0.0f, 1.0f },
	};
	const FVec3 Apex{ 0.0f, 1.0f, 0.0f };

	FStaticMeshAsset Mesh;
	Mesh.Positions.resize(5);
	Mesh.Normals.resize(5);
	Mesh.Tangents.resize(5);
	Mesh.UV0.resize(5);

	for (std::size_t Corner = 0; Corner < 4; ++Corner)
	{
		// A corner normal points outward and slightly up: `(x, 0.45, z)` normalized. It is a value the
		// OBJ writer prints with enough digits to round-trip exactly.
		const FVec3 Unnormalized{ Corners[Corner].X, 0.45f, Corners[Corner].Z };
		const float Length      = Unnormalized.Length();
		Mesh.Positions[Corner]  = Corners[Corner];
		Mesh.Normals[Corner]    = (Length > 1e-6f) ? Unnormalized * (1.0f / Length)
												  : FVec3{ 0.0f, 1.0f, 0.0f };
		Mesh.UV0[Corner]        = CornerUvs[Corner];
	}

	Mesh.Positions[4] = Apex;
	Mesh.Normals[4]   = FVec3{ 0.0f, 1.0f, 0.0f };
	Mesh.UV0[4]       = FVec2{ 0.5f, 1.0f };

	// Tangent frame per vertex: pick the axis that is provably not parallel to the normal, so
	// `cross(axis, N)` is a unit vector perpendicular to `N` (never a degenerate / NaN tangent).
	for (std::size_t Index = 0; Index < Mesh.Normals.size(); ++Index)
	{
		const FVec3& Normal = Mesh.Normals[Index];
		const FVec3  Axis   = (std::abs(Normal.Y) > 0.9f) ? FVec3{ 1.0f, 0.0f, 0.0f }
														 : FVec3{ 0.0f, 1.0f, 0.0f };
		const FVec3  Tangent = Axis.Cross(Normal).Normalized();
		Mesh.Tangents[Index] = FVec4{ Tangent, 1.0f };
	}

	// Base (two triangles, outward -Y) then the four sides. First appearances: 0, 1, 2, 3, 4.
	Mesh.Indices = {
		0, 1, 2, // base
		0, 2, 3, // base
		0, 1, 4, // side -Z
		1, 2, 4, // side +X
		2, 3, 4, // side +Z
		3, 0, 4, // side -X
	};
	UpdateMeshBounds(Mesh);
	return Mesh;
}


// ── FLegacyMaterialAsset: the engine-native PBR material ─────────────────────────────────────────

/// @brief A pure-CPU metallic/roughness material and the texture guids it samples.
///
/// @note Renamed from `FMaterialAsset` in Stage 2: the name now belongs to
///       `Plugins/Rendering/Material/Public/Material/MaterialIR.h`'s `.mmat` Master Material. The on-disk
///       `KTypeName` is deliberately UNCHANGED (`"FMaterialAsset"`), so every existing `.masset` still
///       loads byte-for-byte; only the C++ identifier moved.
///
/// Textures are referenced by GUID, never by path: a material therefore survives a content-root move
/// (the registry re-resolves the guid to its new physical path), which is the property the
/// "move the `.masset` and load it by guid" test pins down.
struct FLegacyMaterialAsset
{
	std::string Name;
	FVec4       BaseColor     = { 1.0f, 1.0f, 1.0f, 1.0f };
	FVec3       EmissiveColor = { 0.0f, 0.0f, 0.0f };
	float       Metallic      = 0.0f;
	float       Roughness     = 0.5f;
	bool        bDoubleSided  = false;
	bool        bAlphaBlend   = false;
	FAssetGuid  AlbedoTextureGuid{}; ///< base color map (empty == untextured)
	FAssetGuid  NormalTextureGuid{}; ///< tangent-space normal map (empty == flat)
	FAssetGuid  OrmTextureGuid{};    ///< occlusion / roughness / metallic packed map (empty == scalars)
};

// ── FPrefabAsset: the engine-native node hierarchy ───────────────────────────────────────────────

/// @brief One node of a prefab hierarchy (a mesh instance or a pure transform node).
struct FPrefabNode
{
	std::string  Name;
	std::int32_t ParentIndex      = -1; ///< index into `FPrefabAsset::Nodes`, `-1` == a root node
	FVec3        LocalPosition    = { 0.0f, 0.0f, 0.0f };
	FVec3        LocalRotationEuler = { 0.0f, 0.0f, 0.0f }; ///< radians, XYZ (the engine's convention)
	FVec3        LocalScale       = { 1.0f, 1.0f, 1.0f };
	FAssetGuid   MeshGuid{};     ///< empty == a pure transform node
	FAssetGuid   MaterialGuid{}; ///< overrides the mesh's `DefaultMaterialGuid` when set
};

/// @brief A flat, parent-indexed prefab: the import result of any DCC file's node hierarchy.
struct FPrefabAsset
{
	std::string              Name;
	std::vector<FPrefabNode> Nodes;
};

/// @brief `TAssetCodec<FLegacyMaterialAsset>`: the native binary PBR material payload of a `.masset`.
///
/// Payload layout: `Name(u32+bytes)`, `BaseColor(4f)`, `EmissiveColor(3f)`, `Metallic(f)`,
/// `Roughness(f)`, `Flags(u32: bit0 double-sided, bit1 alpha-blend)`, `Albedo/Normal/Orm guid`.
/// `Decode` accepts a bare payload AND a whole `.masset` image (it unwraps the container first).
template <>
struct TAssetCodec<FLegacyMaterialAsset>
{
	static constexpr std::string_view KTypeName = "FMaterialAsset";

	static bool Decode(std::span<const std::byte> Bytes, FLegacyMaterialAsset& Out)
	{
		Out = FLegacyMaterialAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(Payload);
		if (!Reader.ReadString(Out.Name) || !Reader.ReadF32(Out.BaseColor.X)
			|| !Reader.ReadF32(Out.BaseColor.Y) || !Reader.ReadF32(Out.BaseColor.Z)
			|| !Reader.ReadF32(Out.BaseColor.W) || !Reader.ReadF32(Out.EmissiveColor.X)
			|| !Reader.ReadF32(Out.EmissiveColor.Y) || !Reader.ReadF32(Out.EmissiveColor.Z)
			|| !Reader.ReadF32(Out.Metallic) || !Reader.ReadF32(Out.Roughness))
		{
			return false;
		}

		std::uint32_t Flags = 0;
		if (!Reader.ReadU32(Flags) || !Reader.ReadGuid(Out.AlbedoTextureGuid)
			|| !Reader.ReadGuid(Out.NormalTextureGuid) || !Reader.ReadGuid(Out.OrmTextureGuid))
		{
			return false;
		}
		Out.bDoubleSided = (Flags & 0x1u) != 0u;
		Out.bAlphaBlend  = (Flags & 0x2u) != 0u;
		return true;
	}

	static bool Encode(const FLegacyMaterialAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	/// @brief The NATIVE `.masset` payload (what `ExportMassetAsync<FLegacyMaterialAsset>` writes).
	static bool EncodePayload(const FLegacyMaterialAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		AssetContainerDetail::AppendString(Out, Asset.Name);
		AssetContainerDetail::AppendF32(Out, Asset.BaseColor.X);
		AssetContainerDetail::AppendF32(Out, Asset.BaseColor.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BaseColor.Z);
		AssetContainerDetail::AppendF32(Out, Asset.BaseColor.W);
		AssetContainerDetail::AppendF32(Out, Asset.EmissiveColor.X);
		AssetContainerDetail::AppendF32(Out, Asset.EmissiveColor.Y);
		AssetContainerDetail::AppendF32(Out, Asset.EmissiveColor.Z);
		AssetContainerDetail::AppendF32(Out, Asset.Metallic);
		AssetContainerDetail::AppendF32(Out, Asset.Roughness);
		AssetContainerDetail::AppendU32(Out,
			(Asset.bDoubleSided ? 0x1u : 0x0u) | (Asset.bAlphaBlend ? 0x2u : 0x0u));
		AssetContainerDetail::AppendGuid(Out, Asset.AlbedoTextureGuid);
		AssetContainerDetail::AppendGuid(Out, Asset.NormalTextureGuid);
		AssetContainerDetail::AppendGuid(Out, Asset.OrmTextureGuid);
		return true;
	}
};

/// @brief `TAssetCodec<FPrefabAsset>`: the native binary node hierarchy payload of a `.masset`.
///
/// Payload layout: `Name(u32+bytes)`, `NodeCount(u32)`, then per node: `Name(u32+bytes)`,
/// `ParentIndex(i32)`, `LocalPosition(3f)`, `LocalRotationEuler(3f)`, `LocalScale(3f)`,
/// `MeshGuid`, `MaterialGuid`.
template <>
struct TAssetCodec<FPrefabAsset>
{
	static constexpr std::string_view KTypeName = "FPrefabAsset";

	static bool Decode(std::span<const std::byte> Bytes, FPrefabAsset& Out)
	{
		Out = FPrefabAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		AssetContainerDetail::FByteReader Reader(Payload);
		std::uint32_t                     NodeCount = 0;
		if (!Reader.ReadString(Out.Name) || !Reader.ReadU32(NodeCount) || NodeCount > 0x10000u)
		{
			return false;
		}

		Out.Nodes.resize(NodeCount);
		for (FPrefabNode& Node : Out.Nodes)
		{
			std::uint32_t ParentIndex = 0;
			if (!Reader.ReadString(Node.Name) || !Reader.ReadU32(ParentIndex))
			{
				return false;
			}
			Node.ParentIndex = static_cast<std::int32_t>(ParentIndex);

			FVec3* const Vectors[3] = { &Node.LocalPosition, &Node.LocalRotationEuler,
				&Node.LocalScale };
			for (FVec3* Vector : Vectors)
			{
				if (!Reader.ReadF32(Vector->X) || !Reader.ReadF32(Vector->Y)
					|| !Reader.ReadF32(Vector->Z))
				{
					return false;
				}
			}
			if (!Reader.ReadGuid(Node.MeshGuid) || !Reader.ReadGuid(Node.MaterialGuid))
			{
				return false;
			}
		}
		return true;
	}

	static bool Encode(const FPrefabAsset& Asset, std::vector<std::byte>& Out)
	{
		return EncodePayload(Asset, Out);
	}

	/// @brief The NATIVE `.masset` payload (what `ExportMassetAsync<FPrefabAsset>` writes).
	static bool EncodePayload(const FPrefabAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (Asset.Nodes.size() > 0x10000u)
		{
			return false;
		}

		AssetContainerDetail::AppendString(Out, Asset.Name);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.Nodes.size()));
		for (const FPrefabNode& Node : Asset.Nodes)
		{
			AssetContainerDetail::AppendString(Out, Node.Name);
			AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Node.ParentIndex));
			AssetContainerDetail::AppendF32(Out, Node.LocalPosition.X);
			AssetContainerDetail::AppendF32(Out, Node.LocalPosition.Y);
			AssetContainerDetail::AppendF32(Out, Node.LocalPosition.Z);
			AssetContainerDetail::AppendF32(Out, Node.LocalRotationEuler.X);
			AssetContainerDetail::AppendF32(Out, Node.LocalRotationEuler.Y);
			AssetContainerDetail::AppendF32(Out, Node.LocalRotationEuler.Z);
			AssetContainerDetail::AppendF32(Out, Node.LocalScale.X);
			AssetContainerDetail::AppendF32(Out, Node.LocalScale.Y);
			AssetContainerDetail::AppendF32(Out, Node.LocalScale.Z);
			AssetContainerDetail::AppendGuid(Out, Node.MeshGuid);
			AssetContainerDetail::AppendGuid(Out, Node.MaterialGuid);
		}
		return true;
	}
};
} // namespace Maho