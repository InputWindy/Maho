/// @file
/// @brief `TAssetCodec<FMeshSdfAsset>`: the NATIVE `.masset` payload of a baked signed-distance block
///        and the matching decoder, so a VoxelSDF bake survives a save / load cycle, a content-root
///        scan and a guid-addressed streaming load.
///
/// Why this lives in its OWN header (and not in `<VoxelSDF/IVoxelSDF.h>`):
///   - `IVoxelSDF.h` is the PURE MECHANISM contract (`Math` + `RHI.Interfaces` only). A caller that only
///     wants to bake a block or trace a ray must not be forced to see `<Asset/AssetContainer.h>`.
///   - This header is the PERSISTENCE adapter: it is the only place in the plugin that names a `.masset`
///     container, and it uses nothing but the two value headers, so it stays inside the red lines: zero
///     RHI, zero Render, zero platform, zero third-party.
///   - `VoxelSDF.dll` therefore does NOT declare `"Asset"` as a module dependency. `VoxelSDFModule.cpp`
///     probes `GetAssetService()` at run time and registers / withdraws this codec when -- and only when
///     -- the Hub happens to be installed, so the whole CPU + GPU surface works in a process with no
///     asset layer at all.
///
/// Payload layout (little endian, written field by field in exactly this order, version 1):
/// @code
/// u32 Magic = 0x4644534D ("MSDF")
/// u32 Version = 1
/// f32 BoundsMin.X, .Y, .Z
/// f32 BoundsMax.X, .Y, .Z
/// f32 MaxDistance
/// u32 ResolutionX, ResolutionY, ResolutionZ
/// u64 VoxelBytes                       (== ResolutionX * ResolutionY * ResolutionZ)
/// u8  Voxels[VoxelBytes]                (raw bulk, zero-parse memcpy: R8_UNorm distances)
/// @endcode
///
/// Why `VoxelBytes` is a 64-BIT field and is validated BEFORE the resize: a corrupt 4 GiB count in a
/// 200-byte file must be a clean `false`, never a 4 GiB allocation. The declared byte count is compared
/// against the bytes that are ACTUALLY present, and against its own `ResolutionX * Y * Z` product, which
/// is what makes the header self-consistent rather than merely plausible.
#pragma once

#include <Asset/AssetContainer.h>
#include <VoxelSDF/IVoxelSDF.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Maho
{

namespace VoxelSdfCodecDetail
{

/// @brief The 4-byte payload magic `"MSDF"`, read as a little-endian `u32`.
inline constexpr std::uint32_t KMeshSdfPayloadMagic = 0x4644534Du;

/// @brief Hard bound on a baked resolution per axis (a hostile header cannot request a 64 k grid).
inline constexpr std::uint32_t KMeshSdfMaxResolution = 512u;

/// @brief Bytes of the fixed payload header before the voxel bulk array (`4 u32` + `7 f32` + `1 u64`).
inline constexpr std::uint64_t KPayloadHeaderBytes =
	sizeof(std::uint32_t) * 2u + sizeof(float) * 7u + sizeof(std::uint32_t) * 3u + sizeof(std::uint64_t);

/// @brief Appends `Bytes` raw bytes (`Bytes == 0` is a no-op, even for a null pointer).
inline void AppendRaw(std::vector<std::byte>& Out, const void* Data, std::size_t Bytes)
{
	if (Bytes == 0u)
	{
		return;
	}
	const std::byte* First = static_cast<const std::byte*>(Data);
	Out.insert(Out.end(), First, First + Bytes);
}

} // namespace VoxelSdfCodecDetail

/// @brief `TAssetCodec<FMeshSdfAsset>`: the native `.masset` payload of a baked SDF block.
template <>
struct TAssetCodec<FMeshSdfAsset>
{
	/// @brief The type key a `.masset` header carries (and the key the Hub registers the codec under).
	static constexpr std::string_view KTypeName = "FMeshSdfAsset";

	/// @brief The payload version this build writes -- and the only one it reads.
	static constexpr std::uint32_t KPayloadVersion = 1u;

	/// @brief `true` when `Asset` can be serialized without losing or inventing a single field.
	[[nodiscard]] static bool Validate(const FMeshSdfAsset& Asset) noexcept
	{
		if (!Asset.IsValid())
		{
			return false;
		}
		if (Asset.ResolutionX > VoxelSdfCodecDetail::KMeshSdfMaxResolution
			|| Asset.ResolutionY > VoxelSdfCodecDetail::KMeshSdfMaxResolution
			|| Asset.ResolutionZ > VoxelSdfCodecDetail::KMeshSdfMaxResolution)
		{
			return false;
		}
		// A non-finite bound / range would make every sample a NaN, i.e. an asset that decodes but
		// poisons a sphere trace. Refuse it here instead of at the first fetch.
		const float Components[7] = { Asset.BoundsMin.X, Asset.BoundsMin.Y, Asset.BoundsMin.Z,
			Asset.BoundsMax.X, Asset.BoundsMax.Y, Asset.BoundsMax.Z, Asset.MaxDistance };
		for (const float Value : Components)
		{
			if (!(Value == Value) || !(Value > -3.0e38f) || !(Value < 3.0e38f))
			{
				return false;
			}
		}
		return true;
	}

	/// @brief The NATIVE `.masset` payload (what `ExportMassetAsync<FMeshSdfAsset>` writes).
	/// @return `false` (with `Out` cleared) when `Validate` refuses the asset.
	static bool EncodePayload(const FMeshSdfAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Validate(Asset))
		{
			return false;
		}

		const std::uint64_t VoxelBytes = Asset.Voxels.size();
		Out.reserve(static_cast<std::size_t>(VoxelSdfCodecDetail::KPayloadHeaderBytes + VoxelBytes));

		AssetContainerDetail::AppendU32(Out, VoxelSdfCodecDetail::KMeshSdfPayloadMagic);
		AssetContainerDetail::AppendU32(Out, KPayloadVersion);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMin.Z);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.X);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Y);
		AssetContainerDetail::AppendF32(Out, Asset.BoundsMax.Z);
		AssetContainerDetail::AppendF32(Out, Asset.MaxDistance);
		AssetContainerDetail::AppendU32(Out, Asset.ResolutionX);
		AssetContainerDetail::AppendU32(Out, Asset.ResolutionY);
		AssetContainerDetail::AppendU32(Out, Asset.ResolutionZ);
		AssetContainerDetail::AppendU64(Out, VoxelBytes);
		VoxelSdfCodecDetail::AppendRaw(Out, Asset.Voxels.data(), Asset.Voxels.size());
		return true;
	}

	/// @brief Wraps `EncodePayload` into a complete `.masset` image (`ExportAsync<FMeshSdfAsset>`).
	///
	/// The container's identity fields are left neutral on purpose: the GUID and the dependency edges
	/// belong to the CALLER and are supplied by `IAssetService::ExportMassetAsync<TAsset>`.
	static bool Encode(const FMeshSdfAsset& Asset, std::vector<std::byte>& Out)
	{
		std::vector<std::byte> Payload;
		if (!EncodePayload(Asset, Payload))
		{
			Out.clear();
			return false;
		}
		FMassetHeader Header;
		Header.TypeName = std::string(KTypeName);
		return PackMasset(Header, Payload, Out);
	}

	/// @brief Decodes a `.masset` image OR a bare payload; leaves `Out` EMPTY on every failure.
	///
	/// Validation order is the security property: magic / version / dimensions / byte count are checked
	/// FIRST, then the declared bulk size is compared against the bytes that are actually there -- and
	/// only then is the one `resize` issued.
	static bool Decode(std::span<const std::byte> Bytes, FMeshSdfAsset& Out)
	{
		Out = FMeshSdfAsset{};

		std::span<const std::byte> Payload;
		if (!UnwrapMassetPayload(Bytes, Payload))
		{
			return false;
		}

		/// Clears the output and reports the failure: a partially decoded asset is never handed back.
		const auto Reject = [&Out]() -> bool
		{
			Out = FMeshSdfAsset{};
			return false;
		};

		AssetContainerDetail::FByteReader Reader(Payload);

		std::uint32_t Magic   = 0;
		std::uint32_t Version = 0;
		if (!Reader.ReadU32(Magic) || Magic != VoxelSdfCodecDetail::KMeshSdfPayloadMagic
			|| !Reader.ReadU32(Version) || Version != KPayloadVersion)
		{
			return Reject();
		}

		FMeshSdfAsset Decoded;
		if (!Reader.ReadF32(Decoded.BoundsMin.X) || !Reader.ReadF32(Decoded.BoundsMin.Y)
			|| !Reader.ReadF32(Decoded.BoundsMin.Z) || !Reader.ReadF32(Decoded.BoundsMax.X)
			|| !Reader.ReadF32(Decoded.BoundsMax.Y) || !Reader.ReadF32(Decoded.BoundsMax.Z)
			|| !Reader.ReadF32(Decoded.MaxDistance) || !Reader.ReadU32(Decoded.ResolutionX)
			|| !Reader.ReadU32(Decoded.ResolutionY) || !Reader.ReadU32(Decoded.ResolutionZ))
		{
			return Reject();
		}

		// ── THE OOM / OVERREAD GATE ────────────────────────────────────────────────────────────
		std::uint64_t DeclaredBytes = 0;
		if (!Reader.ReadU64(DeclaredBytes))
		{
			return Reject();
		}
		if (Decoded.ResolutionX == 0u || Decoded.ResolutionY == 0u || Decoded.ResolutionZ == 0u
			|| Decoded.ResolutionX > VoxelSdfCodecDetail::KMeshSdfMaxResolution
			|| Decoded.ResolutionY > VoxelSdfCodecDetail::KMeshSdfMaxResolution
			|| Decoded.ResolutionZ > VoxelSdfCodecDetail::KMeshSdfMaxResolution
			|| !(Decoded.MaxDistance > 0.0f))
		{
			return Reject();
		}
		const std::uint64_t ExpectedBytes = static_cast<std::uint64_t>(Decoded.ResolutionX)
			* Decoded.ResolutionY * Decoded.ResolutionZ;
		if (DeclaredBytes != ExpectedBytes)
		{
			return Reject(); // the header disagrees with itself: refuse before allocating anything
		}
		if (!Reader.Has(static_cast<std::size_t>(DeclaredBytes)))
		{
			return Reject();
		}

		// Only NOW is the one and only allocation issued.
		Decoded.Voxels.resize(static_cast<std::size_t>(DeclaredBytes));
		std::memcpy(Decoded.Voxels.data(), Reader.Rest().data(), static_cast<std::size_t>(DeclaredBytes));
		if (!Reader.Skip(static_cast<std::size_t>(DeclaredBytes)))
		{
			return Reject();
		}
		if (!Decoded.IsValid())
		{
			return Reject();
		}
		Out = std::move(Decoded);
		return true;
	}
};

static_assert(TAssetCodec<FMeshSdfAsset>::KPayloadVersion == 1u,
	"The mesh-SDF payload version is the first field a decoder reads; a change needs a new number");
static_assert(VoxelSdfCodecDetail::KPayloadHeaderBytes == 4u * 2u + 4u * 7u + 4u * 3u + 8u,
	"the payload header is 2 u32 + 7 f32 + 3 u32 + 1 u64");

} // namespace Maho
