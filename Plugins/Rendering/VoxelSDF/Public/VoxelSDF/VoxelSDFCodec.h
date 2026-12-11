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
/// # Payload versions
///
/// ## Version 2 (what this build writes) -- Wave 2 / VX-09
///
/// @code
/// u32 Magic = 0x4644534D ("MSDF")
/// u32 Version = 2
/// f32 BoundsMin.X, .Y, .Z
/// f32 BoundsMax.X, .Y, .Z
/// f32 MaxDistance                     (level 0's decode range)
/// u32 ResolutionX, ResolutionY, ResolutionZ          (level 0)
/// u64 VoxelBytes                      (== ResolutionX * ResolutionY * ResolutionZ)
/// u32 MipCount                        (>= 1; level 0 is `Voxels`)
/// u32 EncoderType                     (0 = FullRange, 1 = NarrowBand)
/// u32 SignMethod                      (0 = WindingNumber, 1 = Hemisphere98)
/// u32 BandSizeInVoxels                (0 when EncoderType == FullRange)
/// u8  Voxels[VoxelBytes]              (level 0, raw bulk, zero-parse memcpy: R8_UNorm distances)
/// -- then, MipCount - 1 times, the levels 1 .. MipCount-1, coarsest LAST --
/// u32 ResolutionX, ResolutionY, ResolutionZ          (== ceil(parent / 2) each)
/// f32 MaxDistance                     (== level 0's; the box-min chain shares one range)
/// u64 VoxelBytes                      (== the level's own dimension product)
/// u8  Voxels[VoxelBytes]
/// @endcode
///
/// ## Version 1 (read, never written) -- the pre-Wave-2 payload
///
/// The version 1 layout is the first 56 header bytes above WITHOUT the four `MipCount` / `EncoderType` /
/// `SignMethod` / `BandSizeInVoxels` words and with no mip levels. A version 1 payload decodes into
/// `EncoderType = FullRange`, `BandSizeInVoxels = 0`, `SignMethod = WindingNumber`, `MipCount = 1`, which
/// is exactly the state the pre-Wave-2 baker produced -- so an old `.masset` file keeps loading and a
/// round-trip of it is still byte-stable (it is re-written as v2 on the next export, by design: the
/// format is versioned, and "read one version, write the newest" is the only migration rule this
/// codebase allows).
///
/// ## Why every count is validated BEFORE the one allocation
///
/// A corrupt 4 GiB byte count in a 200-byte file must be a clean `false`, never a 4 GiB allocation, and a
/// mip chain must not be able to multiply that by eight. So the decoder does the whole gate FIRST --
/// magic, version, finite bounds, dimensions, per-level `ceil(parent/2)` arithmetic, every declared byte
/// count against its own dimension product, every count against the bytes actually present, and the SUM
/// of all levels against a hard budget -- and only then issues the reserves / memcpys. The one `resize`
/// per level is therefore always `<=` a number that has been proven both self-consistent and present.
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

/// @brief The payload version this build WRITES (`2`: narrow band + sign provenance + the mip chain).
inline constexpr std::uint32_t KMeshSdfPayloadVersion = 2u;

/// @brief The ONLY older payload version this build still READS (`1`: pre-Wave-2, level 0 only).
inline constexpr std::uint32_t KMeshSdfPayloadVersionLegacy = 1u;

/// @brief Hard bound on a baked resolution per axis (a hostile header cannot request a 64 k grid).
inline constexpr std::uint32_t KMeshSdfMaxResolution = 512u;

/// @brief Hard bound on the TOTAL voxels of a payload (level 0 plus every mip level).
///
/// `512^3` bytes (128 MiB) is the largest single level the format allows; a chain adds ~1/7 of that, so
/// 192 MiB covers a legitimate maximum-resolution bake with room to spare while still refusing a hostile
/// `MipCount x declared-bytes` product long before it reaches an allocator.
inline constexpr std::uint64_t KMeshSdfMaxTotalVoxelBytes = 192ull * 1024ull * 1024ull;

/// @brief Bytes of the fixed version 1 payload header (`2 u32` + `7 f32` + `3 u32` + `1 u64` == 56).
inline constexpr std::uint64_t KPayloadHeaderBytesV1 =
	sizeof(std::uint32_t) * 2u + sizeof(float) * 7u + sizeof(std::uint32_t) * 3u + sizeof(std::uint64_t);

/// @brief Bytes of the fixed version 2 payload header (version 1's 56 + four `u32` provenance words).
inline constexpr std::uint64_t KPayloadHeaderBytesV2 = KPayloadHeaderBytesV1 + sizeof(std::uint32_t) * 4u;

/// @brief Every `f32` the payload carries must lie strictly INSIDE `(-Bound, +Bound)`.
///
/// `3.0e38f` is below `FLT_MAX` (`~3.4028e38f`) on purpose: a payload that stores a value at the very
/// edge of the float range is a corrupt / hostile file, not a bake of any real mesh, and the sphere-trace
/// distances derived from it are meaningless.
inline constexpr float KFiniteValueBound = 3.0e38f;

/// @brief THE one finiteness / range gate the encoder and the decoder BOTH call (Wave 0 / VX-13).
///
/// @param Value The value to accept or reject.
/// @param MinV  Exclusive lower bound.
/// @param MaxV  Exclusive upper bound.
/// @return `true` only for a value that is strictly inside `(MinV, MaxV)`.
///
/// Why ONE predicate instead of two copies of the comparison chain:
///   - `Validate` (the encoder's gate) and `Decode` (the loader's gate) previously disagreed: `Decode`
///     trusted `FMeshSdfAsset::IsValid()`, and `+Inf > BoundsMin` is TRUE, so a payload with `Inf` bounds
///     decoded "successfully" and every later `SampleLocalDistance` divided by `Inf - Min` -> NaN. A NaN
///     distance makes `d < HitEps` true on the FIRST step, i.e. the whole field silently collapses.
///   - Splitting the predicate into two call sites is exactly how the checks drift apart again, so both
///     sides now call this function and neither is allowed its own comparison chain.
/// @note NaN is rejected for free: every ordered comparison against NaN is `false`, so the conjunction
///       (rather than a chain of negations) is what makes `NaN` fail instead of pass.
[[nodiscard]] inline bool IsFiniteInRange(float Value, float MinV, float MaxV) noexcept
{
	return (Value > MinV) && (Value < MaxV);
}

/// @brief `true` when every `f32` of the block's frame (bounds + range) is finite and in range.
///
/// Factored out so the seven-value header gate is ONE expression in `Validate` and the SAME expression in
/// `Decode` (and so the per-mip range can reuse it instead of growing a sixth copy).
[[nodiscard]] inline bool IsFiniteAssetFrame(const FMeshSdfAsset& Asset) noexcept
{
	const float Components[7] = { Asset.BoundsMin.X, Asset.BoundsMin.Y, Asset.BoundsMin.Z,
		Asset.BoundsMax.X, Asset.BoundsMax.Y, Asset.BoundsMax.Z, Asset.MaxDistance };
	for (const float Value : Components)
	{
		if (!IsFiniteInRange(Value, -KFiniteValueBound, KFiniteValueBound))
		{
			return false;
		}
	}
	return true;
}

/// @brief `true` when the two provenance bytes are values this build understands.
[[nodiscard]] inline bool IsKnownEncoderType(EVoxelSdfEncoderType EncoderType) noexcept
{
	return EncoderType == EVoxelSdfEncoderType::FullRange || EncoderType == EVoxelSdfEncoderType::NarrowBand;
}

/// @brief `true` when the two provenance bytes are values this build understands.
[[nodiscard]] inline bool IsKnownSignMethod(EVoxelSdfSignMethodType SignMethod) noexcept
{
	return SignMethod == EVoxelSdfSignMethodType::WindingNumber
		|| SignMethod == EVoxelSdfSignMethodType::Hemisphere98;
}

/// @brief Upper bound on `BandSizeInVoxels` a payload may declare (the baker clamps itself to `64`).
inline constexpr std::uint32_t KMeshSdfMaxBandSizeInVoxels = 64u;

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

	/// @brief The payload version this build writes (`2`).
	static constexpr std::uint32_t KPayloadVersion = VoxelSdfCodecDetail::KMeshSdfPayloadVersion;

	/// @brief The oldest payload version this build still reads (`1`).
	static constexpr std::uint32_t KPayloadVersionLegacy =
		VoxelSdfCodecDetail::KMeshSdfPayloadVersionLegacy;

	/// @brief `true` when `Asset` can be serialized without losing or inventing a single field.
	[[nodiscard]] static bool Validate(const FMeshSdfAsset& Asset) noexcept
	{
		// `IsValid` already pins the dims / byte counts / `ceil(parent / 2)` chain / shared per-mip range.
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
		// poisons a sphere trace. Refuse it here instead of at the first fetch -- through the SAME
		// predicate the decoder uses, so the two gates can never drift apart again (VX-13).
		if (!VoxelSdfCodecDetail::IsFiniteAssetFrame(Asset))
		{
			return false;
		}
		if (!VoxelSdfCodecDetail::IsKnownEncoderType(Asset.EncoderType)
			|| !VoxelSdfCodecDetail::IsKnownSignMethod(Asset.SignMethod))
		{
			return false;
		}
		if (Asset.MipCount == 0u || Asset.MipCount > KVoxelSdfMaxMipCount)
		{
			return false;
		}
		if (Asset.BandSizeInVoxels > VoxelSdfCodecDetail::KMeshSdfMaxBandSizeInVoxels)
		{
			return false;
		}
		// The OOM ceiling, applied to the WHOLE chain rather than to one level: a chain of eight levels is
		// still a bounded file, and a caller can never be surprised by a 1 GiB decode.
		std::uint64_t TotalBytes = Asset.Voxels.size();
		for (const FMeshSdfMipLevel& Level : Asset.MipLevels)
		{
			TotalBytes += Level.Voxels.size();
			if (TotalBytes > VoxelSdfCodecDetail::KMeshSdfMaxTotalVoxelBytes)
			{
				return false;
			}
		}
		return true;
	}

	/// @brief The NATIVE `.masset` payload (what `ExportMassetAsync<FMeshSdfAsset>` writes): version 2.
	/// @return `false` (with `Out` cleared) when `Validate` refuses the asset.
	static bool EncodePayload(const FMeshSdfAsset& Asset, std::vector<std::byte>& Out)
	{
		Out.clear();
		if (!Validate(Asset))
		{
			return false;
		}

		const std::uint64_t VoxelBytes = Asset.Voxels.size();
		std::uint64_t       TotalBytes = VoxelSdfCodecDetail::KPayloadHeaderBytesV2 + VoxelBytes;
		for (const FMeshSdfMipLevel& Level : Asset.MipLevels)
		{
			TotalBytes += VoxelSdfCodecDetail::KPayloadHeaderBytesV1 + Level.Voxels.size();
		}
		Out.reserve(static_cast<std::size_t>(TotalBytes));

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
		AssetContainerDetail::AppendU32(Out, Asset.MipCount);
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.EncoderType));
		AssetContainerDetail::AppendU32(Out, static_cast<std::uint32_t>(Asset.SignMethod));
		AssetContainerDetail::AppendU32(Out, Asset.BandSizeInVoxels);
		VoxelSdfCodecDetail::AppendRaw(Out, Asset.Voxels.data(), Asset.Voxels.size());

		// Levels are written in DECREASING resolution order (level 1 first, the coarsest last), i.e. the
		// order they are stored in `MipLevels`, so the decoder never has to seek.
		for (const FMeshSdfMipLevel& Level : Asset.MipLevels)
		{
			AssetContainerDetail::AppendU32(Out, Level.ResolutionX);
			AssetContainerDetail::AppendU32(Out, Level.ResolutionY);
			AssetContainerDetail::AppendU32(Out, Level.ResolutionZ);
			AssetContainerDetail::AppendF32(Out, Level.MaxDistance);
			AssetContainerDetail::AppendU64(Out, Level.Voxels.size());
			VoxelSdfCodecDetail::AppendRaw(Out, Level.Voxels.data(), Level.Voxels.size());
		}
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
	/// Validation order is the security property: magic / version / finite frame / dimensions / mip
	/// arithmetic / every declared byte count / the total budget are checked FIRST, and only then is a
	/// single allocation issued per level.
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

		// ── 1) Magic + version. The version decides the TAIL layout, so it is read before anything else.
		std::uint32_t Magic   = 0;
		std::uint32_t Version = 0;
		if (!Reader.ReadU32(Magic) || Magic != VoxelSdfCodecDetail::KMeshSdfPayloadMagic
			|| !Reader.ReadU32(Version)
			|| (Version != KPayloadVersion && Version != KPayloadVersionLegacy))
		{
			return Reject();
		}
		const bool bVersion2 = (Version == KPayloadVersion);

		// ── 2) The version-independent frame (bounds + range), gated by the SHARED predicate ────────
		FMeshSdfAsset Decoded;
		if (!Reader.ReadF32(Decoded.BoundsMin.X) || !Reader.ReadF32(Decoded.BoundsMin.Y)
			|| !Reader.ReadF32(Decoded.BoundsMin.Z) || !Reader.ReadF32(Decoded.BoundsMax.X)
			|| !Reader.ReadF32(Decoded.BoundsMax.Y) || !Reader.ReadF32(Decoded.BoundsMax.Z)
			|| !Reader.ReadF32(Decoded.MaxDistance))
		{
			return Reject();
		}
		//
		// `Decode` used to rely on `FMeshSdfAsset::IsValid()`, which only asks `BoundsMax > BoundsMin`:
		// `+Inf` passes that test, so a payload with Infinity (or NaN) bounds produced a "valid" asset
		// whose `SampleLocalDistance` divided by `Inf - Min` and returned NaN. A NaN field makes
		// `d < HitEps` true on the very first trace step -- a silent "the whole model is black". The
		// check therefore runs BEFORE the dimensions / byte-count gate, so a poisoned header is refused
		// before it can influence a single size computation.
		if (!VoxelSdfCodecDetail::IsFiniteAssetFrame(Decoded))
		{
			return Reject();
		}

		// ── 3) Dimensions + level-0 byte count (identical in both versions) ─────────────────────────
		if (!Reader.ReadU32(Decoded.ResolutionX) || !Reader.ReadU32(Decoded.ResolutionY)
			|| !Reader.ReadU32(Decoded.ResolutionZ))
		{
			return Reject();
		}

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
		if (DeclaredBytes > VoxelSdfCodecDetail::KMeshSdfMaxTotalVoxelBytes)
		{
			return Reject();
		}

		// ── 4) The version 2 provenance tail ───────────────────────────────────────────────────────
		std::uint32_t MipCount       = 1u;
		std::uint32_t EncoderType    = static_cast<std::uint32_t>(EVoxelSdfEncoderType::FullRange);
		std::uint32_t SignMethod     = static_cast<std::uint32_t>(EVoxelSdfSignMethodType::WindingNumber);
		std::uint32_t BandSizeInVoxels = 0u;
		if (bVersion2)
		{
			if (!Reader.ReadU32(MipCount) || !Reader.ReadU32(EncoderType) || !Reader.ReadU32(SignMethod)
				|| !Reader.ReadU32(BandSizeInVoxels))
			{
				return Reject();
			}
			if (MipCount == 0u || MipCount > KVoxelSdfMaxMipCount
				|| EncoderType > static_cast<std::uint32_t>(EVoxelSdfEncoderType::NarrowBand)
				|| SignMethod > static_cast<std::uint32_t>(EVoxelSdfSignMethodType::Hemisphere98)
				|| BandSizeInVoxels > VoxelSdfCodecDetail::KMeshSdfMaxBandSizeInVoxels
				|| (EncoderType == static_cast<std::uint32_t>(EVoxelSdfEncoderType::NarrowBand)
					&& BandSizeInVoxels == 0u))
			{
				return Reject();
			}
		}
		Decoded.MipCount          = MipCount;
		Decoded.EncoderType       = static_cast<EVoxelSdfEncoderType>(EncoderType);
		Decoded.SignMethod        = static_cast<EVoxelSdfSignMethodType>(SignMethod);
		Decoded.BandSizeInVoxels  = BandSizeInVoxels;

		// ── 5) The bulk payloads. Every count below is proven BEFORE the one allocation it gates. ──
		std::uint64_t TotalBytes = 0u;
		if (!Reader.Has(static_cast<std::size_t>(DeclaredBytes)))
		{
			return Reject();
		}
		TotalBytes += DeclaredBytes;
		Decoded.Voxels.resize(static_cast<std::size_t>(DeclaredBytes));
		std::memcpy(Decoded.Voxels.data(), Reader.Rest().data(), static_cast<std::size_t>(DeclaredBytes));
		if (!Reader.Skip(static_cast<std::size_t>(DeclaredBytes)))
		{
			return Reject();
		}

		std::uint32_t PreviousX = Decoded.ResolutionX;
		std::uint32_t PreviousY = Decoded.ResolutionY;
		std::uint32_t PreviousZ = Decoded.ResolutionZ;
		Decoded.MipLevels.resize(static_cast<std::size_t>(MipCount - 1u));
		for (std::uint32_t Level = 1u; Level < MipCount; ++Level)
		{
			FMeshSdfMipLevel& Mip = Decoded.MipLevels[Level - 1u];
			if (!Reader.ReadU32(Mip.ResolutionX) || !Reader.ReadU32(Mip.ResolutionY)
				|| !Reader.ReadU32(Mip.ResolutionZ) || !Reader.ReadF32(Mip.MaxDistance))
			{
				return Reject();
			}
			std::uint64_t LevelBytes = 0u;
			if (!Reader.ReadU64(LevelBytes))
			{
				return Reject();
			}
			// The chain arithmetic is a FORMAT invariant, not a suggestion: a level must be exactly the
			// halving of its parent, must stay inside the resolution bound, and must share the range (the
			// box-min conservativeness argument depends on it).
			if (Mip.ResolutionX == 0u || Mip.ResolutionY == 0u || Mip.ResolutionZ == 0u
				|| Mip.ResolutionX > VoxelSdfCodecDetail::KMeshSdfMaxResolution
				|| Mip.ResolutionY > VoxelSdfCodecDetail::KMeshSdfMaxResolution
				|| Mip.ResolutionZ > VoxelSdfCodecDetail::KMeshSdfMaxResolution
				|| Mip.ResolutionX != (PreviousX + 1u) / 2u || Mip.ResolutionY != (PreviousY + 1u) / 2u
				|| Mip.ResolutionZ != (PreviousZ + 1u) / 2u || Mip.MaxDistance != Decoded.MaxDistance
				|| !VoxelSdfCodecDetail::IsFiniteInRange(Mip.MaxDistance,
					-VoxelSdfCodecDetail::KFiniteValueBound, VoxelSdfCodecDetail::KFiniteValueBound)
				|| Mip.MaxDistance <= 0.0f)
			{
				return Reject();
			}
			const std::uint64_t LevelExpected = static_cast<std::uint64_t>(Mip.ResolutionX)
				* Mip.ResolutionY * Mip.ResolutionZ;
			if (LevelBytes != LevelExpected)
			{
				return Reject();
			}
			TotalBytes += LevelExpected;
			if (TotalBytes > VoxelSdfCodecDetail::KMeshSdfMaxTotalVoxelBytes)
			{
				return Reject(); // the OOM budget applies to the CHAIN, not to one level
			}
			if (!Reader.Has(static_cast<std::size_t>(LevelExpected)))
			{
				return Reject();
			}
			Mip.Voxels.resize(static_cast<std::size_t>(LevelExpected));
			std::memcpy(Mip.Voxels.data(), Reader.Rest().data(), static_cast<std::size_t>(LevelExpected));
			if (!Reader.Skip(static_cast<std::size_t>(LevelExpected)))
			{
				return Reject();
			}
			PreviousX = Mip.ResolutionX;
			PreviousY = Mip.ResolutionY;
			PreviousZ = Mip.ResolutionZ;
		}

		if (!Decoded.IsValid())
		{
			return Reject();
		}
		Out = std::move(Decoded);
		return true;
	}
};

static_assert(TAssetCodec<FMeshSdfAsset>::KPayloadVersion == 2u,
	"The mesh-SDF payload version is the second field a decoder reads; a change needs a new number");
static_assert(TAssetCodec<FMeshSdfAsset>::KPayloadVersionLegacy == 1u,
	"The legacy branch exists only for the pre-Wave-2 payload; it is not a second writer");
static_assert(VoxelSdfCodecDetail::KPayloadHeaderBytesV1 == 4u * 2u + 4u * 7u + 4u * 3u + 8u,
	"the version 1 payload header is 2 u32 + 7 f32 + 3 u32 + 1 u64");
static_assert(VoxelSdfCodecDetail::KPayloadHeaderBytesV2 == VoxelSdfCodecDetail::KPayloadHeaderBytesV1 + 16u,
	"the version 2 payload header appends exactly four u32 provenance words");

} // namespace Maho
