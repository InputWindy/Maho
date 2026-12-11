/// @file
/// @brief The GPUDriven side of the **SurfaceCache + L2 sky SH indirect-light channel** (`W0.2` /
///        milestone M10-G1): the value ABI of the published GI block, the byte-exact mirrors of the two
///        `SurfaceCache` SSBO records the main view samples, and the CPU TWIN of the GLSL lookup.
///
/// # Why this header exists
///
/// `GPUDriven` must never link (or even include) `SurfaceCache`'s implementation, and `SurfaceCache` must
/// stay unaware of the draw pass. The channel is therefore a pure VALUE contract:
///   - `FGPUDrivenSkySh9` is byte-identical to `SurfaceCache::FSkySh9` (nine RGB L2 radiance coefficients,
///     the standard Ramamoorthi ordering), so a producer MEMCPYs it and a consumer reads it as bytes;
///   - `FGPUDrivenSurfaceCacheCardGpu` (112 B) and `FGPUDrivenSurfaceCacheMeshCardsGpu` (80 B) are
///     byte-identical mirrors of `SurfaceCache::FSurfaceCacheCardGpu` / `FSurfaceCacheMeshCardsGpu`, which
///     are the two SSBOs the main view binds at `binding = 17` (cards) and `binding = 18` (per-object
///     `CardLookup[6]`). Both `static_assert`s below pin the size, so a producer that forgets a field is a
///     compile error in THIS header rather than a silent mis-read on the device;
///   - the CPU twins (`GPUDrivenEvaluateSkyShIrradiance`, `GPUDrivenSampleSurfaceCacheIndirect`) are the
///     executable reference of the GLSL in `GPUDrivenShaders.h`, which is what makes "the interior / back
///     face receives non-zero indirect light" a testable statement with no device.
///
/// # The Set 0 slots (never taken from another pass)
///
/// | binding | group            | owner                                        |
/// |---------|------------------|----------------------------------------------|
/// | 12      | storage buffer 0 | instance table                               |
/// | 13      | storage buffer 1 | mesh ranges                                  |
/// | 14      | storage buffer 2 | material table                               |
/// | 15      | storage buffer 3 | clustered light table (W0.1)                 |
/// | 16      | storage buffer 4 | froxel light grid (W0.1)                     |
/// | 17      | storage buffer 5 | **SurfaceCache cards (W0.2)**                |
/// | 18      | storage buffer 6 | **SurfaceCache per-object mesh cards (W0.2)**|
/// | 0..3    | uniform buffer   | **the GI block: 9 SH coefficients + tuning** |
/// | 4..7    | sampler          | **radiance atlas / depth atlas (slot depends on CSM)** |
///
/// The two storage slots are the ones W0.1's `KMaxStorageBufferBindings == 8`扩容 opened, so the channel
/// adds ZERO contention with instance / range / material / light / froxel bindings.
#pragma once

#include <Math/IMath.h>
#include <RHI/IRHI.h>

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

namespace Maho
{

/// @brief `binding` of the SurfaceCache CARD table (`FGPUDrivenSurfaceCacheCardGpu`, 112 B records).
///
/// It is `KStorageBufferExtensionBindingBase + 1`, i.e. the SECOND slot of W0.1's storage-buffer
/// extension: slot 4 (binding 16) belongs to the froxel light grid, and slots 5..7 are free.
inline constexpr std::uint32_t KGPUDrivenSurfaceCacheCardBinding = KStorageBufferExtensionBindingBase + 1;

/// @brief `binding` of the per-object `CardLookup[6]` table (`FGPUDrivenSurfaceCacheMeshCardsGpu`).
inline constexpr std::uint32_t KGPUDrivenSurfaceCacheMeshCardsBinding =
	KStorageBufferExtensionBindingBase + 2;

/// @brief The HISTORICAL (shadowed + environment) `binding` of the GI uniform block.
///
/// Kept for ABI / test stability only -- it is NOT the live slot any more. The block's slot is derived per
/// draw variant by `GPUDrivenGiUniformSlot(bShadowed, bEnvironment)` (private, in `GPUDrivenInternal.h`):
/// `0` for a bare view, `1` for the unshadowed environment view and `2` for the shadowed one. Hard-coding
/// `2` was the `GI + VSM` collision: the unshadowed highest-quality stack puts the environment at `0` and
/// the virtual shadow map at `2`, so a fixed `2` made `uGi` and `uVsm` claim the same slot.
inline constexpr std::uint32_t KGPUDrivenSurfaceCacheGiBlockBinding = 2;

// The two record byte counts (`KGPUDrivenSurfaceCacheCardBytes` / `...MeshCardsBytes`) are declared BELOW,
// beside the mirror structs they measure: they are `sizeof`, and the struct has to be complete first.

/// @brief Nine L2 spherical-harmonic coefficients, RGB -- BYTE-IDENTICAL to `SurfaceCache::FSkySh9`.
///
/// The ordering is the standard Ramamoorthi one (`[1] ~ y`, `[2] ~ z`, `[3] ~ x`, `[4] ~ xy`, `[5] ~ yz`,
/// `[6] ~ 3z^2-1`, `[7] ~ xz`, `[8] ~ x^2-y^2`). A producer memcpys this type from `FSkySh9`; the
/// `static_assert` at the bottom of the header pins the layout so that can never drift.
struct FGPUDrivenSkySh9
{
	float Coefficient[9][3] = {};

	/// @brief `true` when every coefficient is finite (the DC term may be zero: an unlit / night sky).
	[[nodiscard]] bool IsSane() const noexcept
	{
		bool bFinite = true;
		for (int Index = 0; Index < 9; ++Index)
		{
			for (int Channel = 0; Channel < 3; ++Channel)
			{
				const float Value = Coefficient[Index][Channel];
				bFinite = bFinite && (Value == Value) && (Value > -1.0e9f) && (Value < 1.0e9f);
			}
		}
		return bFinite;
	}

	/// @brief `sum(|coefficient|)` -- the "the sky really carries energy" observable.
	[[nodiscard]] float GetEnergy() const noexcept
	{
		float Energy = 0.0f;
		for (int Index = 0; Index < 9; ++Index)
		{
			Energy += std::fabs(Coefficient[Index][0]) + std::fabs(Coefficient[Index][1])
				+ std::fabs(Coefficient[Index][2]);
		}
		return Energy;
	}
};

/// @brief ONE card, byte-identical to `SurfaceCache::FSurfaceCacheCardGpu` (112 B, std430).
///
/// Every row is a `vec4`/`uvec4` on purpose (a `vec3` in std430 pads to 16 anyway), which is what makes
/// `offsetof` assertions -- and the mirror's `static_assert` in `Samples/Sandbox` -- possible.
struct alignas(16) FGPUDrivenSurfaceCacheCardGpu
{
	/// xyz = card centre in OBJECT-LOCAL space, w = Z half extent (the card's thickness)
	float         CenterExtentZ[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
	/// xyz = card +u axis in WORLD space (unit), w = X half extent (object-local)
	float         WorldAxisXExtentX[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
	/// xyz = card +v axis in WORLD space (unit), w = Y half extent (object-local)
	float         WorldAxisYExtentY[4] = { 0.0f, 1.0f, 0.0f, 1.0f };
	/// xyz = card outward normal in WORLD space (unit), w unused (`0`)
	float         WorldAxisZ[4] = { 0.0f, 0.0f, 1.0f, 0.0f };
	/// xyz = card centre in WORLD space, w unused (`0`)
	float         WorldOrigin[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// xy = atlas texel origin, z = tile edge along X (texels), w = tile edge along Y (`0` = square)
	float         AtlasRect[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// x = resolution, y = direction, z = object id, w = `ESurfaceCacheCardFlags`
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };
};

/// @brief ONE object's `CardLookup[6]` record, byte-identical to `SurfaceCache::FSurfaceCacheMeshCardsGpu`.
///
/// `Meta.z` is the object's FIRST card slot in the card table, and `CardLookup` entries pack
/// `(first | count << 16)`, so the shader walks an object's six directions in `O(6)` record reads instead
/// of scanning the whole card table.
struct alignas(16) FGPUDrivenSurfaceCacheMeshCardsGpu
{
	/// xyz = object world AABB centre, w = the AABB's bounding-sphere radius
	float         WorldBoundsCenter[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// xyz = object world AABB half extent, w unused (`0`)
	float         WorldBoundsExtent[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	/// x = object id, y = card count, z = first card slot, w = flags (bit 0 = valid)
	std::uint32_t Meta[4] = { 0u, 0u, 0u, 0u };
	/// directions `0..3` (+X, -X, +Y, -Y), each `(first | count << 16)`
	std::uint32_t CardLookup0[4] = { 0u, 0u, 0u, 0u };
	/// directions `4..5` (+Z, -Z) in `x/y`; `z/w` reserved (`0`)
	std::uint32_t CardLookup1[4] = { 0u, 0u, 0u, 0u };
};

static_assert(sizeof(FGPUDrivenSkySh9) == 9u * 3u * sizeof(float),
	"the sky SH crosses the DLL boundary as bytes: it must have no padding");

/// @brief Bytes of ONE card record -- `sizeof` of the mirror above, which IS the ABI it shares with
///        `SurfaceCache::FSurfaceCacheCardGpu` (the two are byte-identical by contract, and each side pins
///        the frozen 112 B: this header cannot include SurfaceCache's, the dependency runs the other way).
inline constexpr std::uint32_t KGPUDrivenSurfaceCacheCardBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenSurfaceCacheCardGpu));

/// @brief Bytes of ONE per-object mesh-cards record -- `sizeof` of the mirror above (same ABI argument).
inline constexpr std::uint32_t KGPUDrivenSurfaceCacheMeshCardsBytes =
	static_cast<std::uint32_t>(sizeof(FGPUDrivenSurfaceCacheMeshCardsGpu));

static_assert(KGPUDrivenSurfaceCacheCardBytes == 112u,
	"a card record is seven 16-byte rows -- the std430 stride the GLSL struct declares");
static_assert(alignof(FGPUDrivenSurfaceCacheCardGpu) == 16,
	"a card record must be 16-byte aligned or a std430 array stride would disagree with sizeof");
static_assert(offsetof(FGPUDrivenSurfaceCacheCardGpu, WorldOrigin) == 64,
	"the WorldOrigin row must sit at byte 64 or the shader reads the wrong field");
static_assert(offsetof(FGPUDrivenSurfaceCacheCardGpu, AtlasRect) == 80,
	"the AtlasRect row must sit at byte 80 or the shader reads the wrong field");
static_assert(offsetof(FGPUDrivenSurfaceCacheCardGpu, Meta) == 96,
	"the Meta row must sit at byte 96 or the shader reads the wrong field");
static_assert(KGPUDrivenSurfaceCacheMeshCardsBytes == 80u,
	"a mesh-cards record is five 16-byte rows");
static_assert(offsetof(FGPUDrivenSurfaceCacheMeshCardsGpu, CardLookup0) == 48,
	"the first CardLookup row must sit at byte 48");
static_assert(offsetof(FGPUDrivenSurfaceCacheMeshCardsGpu, CardLookup1) == 64,
	"the second CardLookup row must sit at byte 64");
static_assert(std::is_trivially_copyable_v<FGPUDrivenSkySh9>
		&& std::is_trivially_copyable_v<FGPUDrivenSurfaceCacheCardGpu>
		&& std::is_trivially_copyable_v<FGPUDrivenSurfaceCacheMeshCardsGpu>,
	"every GI value that crosses the DLL boundary must stay trivially copyable");

/// @brief What `IGPUDrivenService::SetSurfaceCacheGi` publishes (the whole channel in ONE plain value).
///
/// `bEnabled` is the producer's own switch; the service ALSO owns a global A/B switch
/// (`SetSurfaceCacheGiEnabled`), and the shader variant is armed only when BOTH say yes AND every handle
/// below is valid. `CardCount` / `ObjectCount` bound the two loops (a `0` count disables sampling without
/// touching the switch, which is the "no cards registered yet" state).
struct FGPUDrivenSurfaceCacheGiDesc
{
	/// @brief The baked L2 sky SH (nine RGB radiance coefficients; byte-identical to `FSkySh9`).
	FGPUDrivenSkySh9 SkySh{};

	/// @brief The card table SSBO (`FGPUDrivenSurfaceCacheCardGpu` records), `binding = 17`.
	FRHIBufferHandle CardBuffer{};

	/// @brief The per-object mesh-cards SSBO (`FGPUDrivenSurfaceCacheMeshCardsGpu`), `binding = 18`.
	FRHIBufferHandle MeshCardsBuffer{};

	/// @brief The HDR card radiance atlas (`R16G16B16A16_SFloat`), sampled at `binding 5/6`.
	FRHITextureHandle RadianceAtlas{};

	/// @brief The card depth atlas (`R8_UNorm` legacy / `R16_SFloat` `SqrtAlbedo`), the anti-leak gate.
	FRHITextureHandle DepthAtlas{};

	/// @brief The atlas edge in texels (the UV denominator; `SurfaceCache::FSurfaceCacheConfig::AtlasSize`).
	float AtlasSize = 0.0f;

	/// @brief The anti-leak gate width in card-local depth units (`Config.DepthTolerance`).
	float DepthTolerance = 0.02f;

	/// @brief Gain on the card radiance term (`1` = physical).
	float CardRadianceScale = 1.0f;

	/// @brief How much of the L2 sky irradiance the indirect term keeps beside the cards (`0.35` default).
	float SkyShScale = 0.35f;

	/// @brief `cos` of the SH occlusion cone (`0` = a full hemisphere, `1` = fully occluded).
	float SkyShCosThetaAO = 0.0f;

	/// @brief Live card records (`0` = nothing registered yet).
	std::uint32_t CardCount = 0;

	/// @brief Live per-object records (`0` = nothing registered yet).
	std::uint32_t ObjectCount = 0;

	/// @brief The producer's switch (the service still needs its own A/B switch on top).
	bool bEnabled = false;

	// ── Gap #2 / 2.2: the SPG + HYBRID-REFLECTION radiance sources (APPENDED) ─────────────────────
	//
	// The card atlas answers "what colour is that object"; these two answer "what is IN THAT DIRECTION
	// from here", which is what a metal or a glazed surface actually reflects. They are optional and
	// independent of the card handles: a producer that publishes only the cards keeps the analytic
	// three-band gradient, which is why `IsUsable` above does not mention them.
	//
	//   - `ScreenProbeRadiance` is `SurfaceCache`'s published Lumen SPG atlas: an
	//     `RGBA32F` image of `ProbesX * OctahedronResolution` x `ProbesY * OctahedronResolution` texels,
	//     i.e. ONE octahedral radiance map per 16x16-pixel probe tile. The fragment stage octahedron-
	//     encodes its reflection direction and samples the probe that covers its own pixel.
	//   - `ReflectionColor` is the roughness-adaptive hybrid reflection pass's `RGBA32F` output at the
	//     viewport extent: an SSR / probe / sky result per pixel, ALREADY traced along the pixel's own
	//     normal, so the fragment stage only has to weight it (Fresnel x smoothness).
	//
	// Both are sampled with one frame of LATENCY (the producer records them after the opaque draw, in the
	// same submission). That is the same contract the card radiance atlas has always had, and it is what
	// keeps the frame graph acyclic.
	FRHITextureHandle ScreenProbeRadiance{};

	/// @brief The hybrid-reflection colour texture (see above).
	FRHITextureHandle ReflectionColor{};

	/// @brief The probes' octahedral map edge in texels (`8` = UE's default; the GLSL divides by it).
	std::uint32_t ScreenProbeOctahedronResolution = 8u;

	/// @brief The pixels one probe covers on each axis (`16` = UE's default `DownsampleFactor`).
	std::uint32_t ScreenProbeDownsampleFactor = 16u;

	/// @brief `true` when the two radiance sources above should REPLACE the analytic sky/ground gradient.
	bool bScreenProbeLighting = false;

	/// @brief `true` when every handle / count / tuning this channel needs is present and sane.
	[[nodiscard]] bool IsUsable() const noexcept
	{
		return bEnabled && CardBuffer.IsValid() && MeshCardsBuffer.IsValid() && RadianceAtlas.IsValid()
			&& DepthAtlas.IsValid() && CardCount > 0u && ObjectCount > 0u && AtlasSize >= 1.0f
			&& DepthTolerance > 0.0f && SkySh.IsSane();
	}

	/// @brief `true` when the SPG + reflection radiance sources are published AND sane.
	[[nodiscard]] bool IsIndirectLightingUsable() const noexcept
	{
		return bScreenProbeLighting && ScreenProbeRadiance.IsValid() && ReflectionColor.IsValid()
			&& ScreenProbeOctahedronResolution >= 2u && ScreenProbeDownsampleFactor >= 4u;
	}
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenSurfaceCacheGiDesc>,
	"the GI descriptor crosses the DLL boundary by value: it must stay a POD");

/// @brief The GI channel's observable state (`IGPUDrivenService::GetSurfaceCacheGiStats`).
///
/// `bActive` is the answer to "did the SHADER VARIANT really record this frame": it is true only when the
/// producer's descriptor is usable, the global switch is on and the draw pass selected the
/// `GD_SURFACE_CACHE_GI` pipeline. `bSwitch` stays the caller's raw value, so "off" and "asked for but not
/// active" are different, debuggable states.
struct FGPUDrivenSurfaceCacheGiStats
{
	bool          bSwitch          = false; ///< `SetSurfaceCacheGiEnabled`'s value.
	bool          bActive          = false; ///< The `GD_SURFACE_CACHE_GI` variant recorded this frame.
	std::uint32_t CardCount        = 0;     ///< Cards the descriptor published.
	std::uint32_t ObjectCount      = 0;     ///< Per-object records the descriptor published.
	std::uint32_t VariantCompiles  = 0;     ///< How many DISTINCT GI PSOs were compiled on this device.
	float         SkyShEnergy      = 0.0f;  ///< `FGPUDrivenSkySh9::GetEnergy()` of the published SH.
	/// @brief The CPU twin's indirect diffuse at the OPEN probe point (`{0,0,0}`, normal `+Y`).
	FVec3         ProbeOpenIndirect{};
	/// @brief The CPU twin's indirect diffuse at the INTERIOR probe point (a card-enclosed point).
	FVec3         ProbeInteriorIndirect{};
};

static_assert(std::is_trivially_copyable_v<FGPUDrivenSurfaceCacheGiStats>,
	"the GI stats cross the DLL boundary by value: they must stay a POD");

// ══════════════════════════════════════════════════════════════════════════════════════════════════
// The CPU twins of the GLSL (the executable reference the device shader is graded against)
// ══════════════════════════════════════════════════════════════════════════════════════════════════

/// @brief The nine real L2 basis values at a unit direction -- the GLSL `GDSh9Basis`'s twin.
inline void GPUDrivenEvaluateSh9Basis(const FVec3& Direction, float (&OutBasis)[9]) noexcept
{
	const FVec3 Unit = Direction.Normalized();
	const float X    = Unit.X;
	const float Y    = Unit.Y;
	const float Z    = Unit.Z;
	OutBasis[0] = 0.282095f;
	OutBasis[1] = 0.488603f * Y;
	OutBasis[2] = 0.488603f * Z;
	OutBasis[3] = 0.488603f * X;
	OutBasis[4] = 1.092548f * X * Y;
	OutBasis[5] = 1.092548f * Y * Z;
	OutBasis[6] = 0.315392f * (3.0f * Z * Z - 1.0f);
	OutBasis[7] = 1.092548f * X * Z;
	OutBasis[8] = 0.546274f * (X * X - Y * Y);
}

/// @brief The diffuse sky IRRADIANCE / pi at a normal, with UE's `CosThetaAO` cone -- the GLSL twin.
///
/// `CosThetaAO == 0` is the full hemisphere and reproduces the plain L2 irradiance; the cone weights are
/// `SurfaceCache`'s normalized `c0 / c1 / c2`, so a consumer that bakes with `FSkySh9` and evaluates here
/// gets the same ambient the relight kernel computes.
[[nodiscard]] inline FVec3 GPUDrivenEvaluateSkyShIrradiance(const FGPUDrivenSkySh9& Sh,
	const FVec3& Normal, float CosThetaAO = 0.0f) noexcept
{
	static constexpr float KBandScale[9] = { 1.0f, 2.0f / 3.0f, 2.0f / 3.0f, 2.0f / 3.0f, 0.25f,
		0.25f, 0.25f, 0.25f, 0.25f };

	const float T  = (std::isfinite(CosThetaAO) ? (std::max)(-1.0f, (std::min)(CosThetaAO, 1.0f)) : 0.0f);
	const float T2 = T * T;
	const float T3 = T2 * T;
	const float T4 = T2 * T2;
	const float KCone[3] = { (std::max)(0.0f, 1.0f - T2), (std::max)(0.0f, 1.0f - T3),
		(std::max)(0.0f, 3.0f * (1.0f - T4) - 2.0f * (1.0f - T2)) };

	float Basis[9];
	GPUDrivenEvaluateSh9Basis(Normal, Basis);
	FVec3 Result{};
	for (int Index = 0; Index < 9; ++Index)
	{
		const float Cone  = (Index == 0) ? KCone[0] : ((Index < 4) ? KCone[1] : KCone[2]);
		const float Scale = KBandScale[Index] * Cone * Basis[Index];
		Result.X += Sh.Coefficient[Index][0] * Scale;
		Result.Y += Sh.Coefficient[Index][1] * Scale;
		Result.Z += Sh.Coefficient[Index][2] * Scale;
	}
	return Result;
}

/// @brief The continuous atlas UV of a card's card-local (u, v) in `[-1, 1]` -- the GLSL twin.
///
/// The 127/128 virtual-page rule (UE's `Lumen.h:38-47`) keeps a bilinear tap inside the card's own tile
/// even when the tile fills a whole physical page.
[[nodiscard]] inline FVec2 GPUDrivenSurfaceCacheAtlasUv(const FGPUDrivenSurfaceCacheCardGpu& Card,
	float U, float V, float AtlasSize) noexcept
{
	const float EdgeX = (std::max)(Card.AtlasRect[2], 1.0f);
	const float EdgeY = (Card.AtlasRect[3] > 0.5f) ? Card.AtlasRect[3] : EdgeX;
	const float VirtualX = (EdgeX >= 127.5f) ? 127.0f : EdgeX;
	const float VirtualY = (EdgeY >= 127.5f) ? 127.0f : EdgeY;

	const float LocalU = (std::max)(0.0f, (std::min)(U * 0.5f + 0.5f, 1.0f));
	const float LocalV = (std::max)(0.0f, (std::min)(V * 0.5f + 0.5f, 1.0f));
	const float TexelX = Card.AtlasRect[0] + 0.5f + LocalU * (VirtualX - 1.0f);
	const float TexelY = Card.AtlasRect[1] + 0.5f + LocalV * (VirtualY - 1.0f);
	const float InvSize = 1.0f / (std::max)(AtlasSize, 1.0f);
	return FVec2{ TexelX * InvSize, TexelY * InvSize };
}

/// @brief One evaluated GI sample: the card radiance, the sky irradiance and their combination.
struct FGPUDrivenSurfaceCacheGiSample
{
	FVec3         CardRadiance{};   ///< The normal^4 blended, depth-gated card radiance (0 = no hit).
	FVec3         SkyIrradiance{};  ///< The L2 SH irradiance / pi at the normal.
	FVec3         Indirect{};       ///< `CardRadiance * CardScale + SkyIrradiance * SkyShScale`.
	float         CardWeight = 0.0f; ///< Sum of the surviving normal^4 weights.
	std::uint32_t Cards      = 0;   ///< How many cards contributed.
	bool          bCardHit   = false;
};

/// @brief The CPU twin of the GLSL world-space card lookup: ONE object record, six directions.
///
/// `RadianceAt` is the caller's atlas read (`(UvX, UvY) -> linear radiance`), and `DepthAt` the depth
/// read (`(UvX, UvY) -> [0,1]`, `1` = "no surface here"). Keeping them as callables is what lets the
/// Sandbox grade the whole lookup with a synthetic atlas and the device run it against the real one.
///
/// The world half-extent of a card is NOT stored in its 112 B record (the record keeps the OBJECT-LOCAL
/// extents, which is what the card projection divides by), so the world size is bounded by the object's
/// world AABB support along the card's own axes -- exact for an axis-aligned card of a box-shaped object
/// and a conservative upper bound otherwise. That is the same rule `SurfaceCache`'s `CardLookup` sampler
/// implies, and it is why the per-object record must be bound beside the card table.
template <typename TRadianceAt, typename TDepthAt>
[[nodiscard]] FGPUDrivenSurfaceCacheGiSample GPUDrivenSampleSurfaceCacheIndirect(
	const FGPUDrivenSkySh9& Sh, std::span<const FGPUDrivenSurfaceCacheMeshCardsGpu> MeshCards,
	std::span<const FGPUDrivenSurfaceCacheCardGpu> Cards, const FVec3& WorldPos,
	const FVec3& WorldNormal, const FGPUDrivenSurfaceCacheGiDesc& Desc, TRadianceAt&& RadianceAt,
	TDepthAt&& DepthAt) noexcept
{
	FGPUDrivenSurfaceCacheGiSample Sample;
	Sample.SkyIrradiance = GPUDrivenEvaluateSkyShIrradiance(Sh, WorldNormal, Desc.SkyShCosThetaAO);

	const FVec3 Normal  = WorldNormal.Normalized();
	const float MaxDist = (std::max)(Desc.AtlasSize, 1.0f); // only a cheap early-out bound
	FVec3       Accum{};
	float       WeightSum = 0.0f;
	std::uint32_t Hits    = 0u;

	for (const FGPUDrivenSurfaceCacheMeshCardsGpu& Mesh : MeshCards)
	{
		if ((Mesh.Meta[3] & 1u) == 0u || Mesh.Meta[1] == 0u)
		{
			continue; // not a live object
		}
		const FVec3 Center{ Mesh.WorldBoundsCenter[0], Mesh.WorldBoundsCenter[1],
			Mesh.WorldBoundsCenter[2] };
		const FVec3 Extent{ Mesh.WorldBoundsExtent[0], Mesh.WorldBoundsExtent[1],
			Mesh.WorldBoundsExtent[2] };
		const float Radius = (std::max)(Mesh.WorldBoundsCenter[3], Extent.Length());
		if ((WorldPos - Center).Length() > Radius * 4.0f + MaxDist)
		{
			continue; // far outside this object: the same conservative reject the GLSL performs
		}

		const std::uint32_t FirstSlot = Mesh.Meta[2];
		for (std::uint32_t Direction = 0u; Direction < 6u; ++Direction)
		{
			const std::uint32_t Lookup = (Direction < 4u) ? Mesh.CardLookup0[Direction]
														  : Mesh.CardLookup1[Direction - 4u];
			const std::uint32_t First  = Lookup & 0xFFFFu;
			const std::uint32_t Count  = (Lookup >> 16u) & 0xFFu;
			for (std::uint32_t Entry = 0u; Entry < Count; ++Entry)
			{
				const std::uint64_t Slot = static_cast<std::uint64_t>(FirstSlot) + First + Entry;
				if (Slot >= Desc.CardCount || Slot >= Cards.size())
				{
					break;
				}
				const FGPUDrivenSurfaceCacheCardGpu& Card = Cards[static_cast<std::size_t>(Slot)];
				// bit 0 = valid, bit 1 = uploaded (the two `ESurfaceCacheCardFlags` bits we require).
				if ((Card.Meta[3] & 3u) != 3u)
				{
					continue;
				}
				const FVec3  AxisX{ Card.WorldAxisXExtentX[0], Card.WorldAxisXExtentX[1],
					 Card.WorldAxisXExtentX[2] };
				const FVec3  AxisY{ Card.WorldAxisYExtentY[0], Card.WorldAxisYExtentY[1],
					 Card.WorldAxisYExtentY[2] };
				const FVec3  AxisZ = FVec3{ Card.WorldAxisZ[0], Card.WorldAxisZ[1], Card.WorldAxisZ[2] }
										.Normalized();
				const float Weight1 = (std::max)(0.0f, Normal.Dot(AxisZ));
				const float Weight  = Weight1 * Weight1 * Weight1 * Weight1; // pow(., 4)
				if (!(Weight > 0.0f))
				{
					continue;
				}
				// The world half extents: the AABB support along the card's own world axes.
				const float HalfU = std::fabs(AxisX.X) * Extent.X + std::fabs(AxisX.Y) * Extent.Y
					+ std::fabs(AxisX.Z) * Extent.Z;
				const float HalfV = std::fabs(AxisY.X) * Extent.X + std::fabs(AxisY.Y) * Extent.Y
					+ std::fabs(AxisY.Z) * Extent.Z;
				if (!(HalfU > 1.0e-5f) || !(HalfV > 1.0e-5f))
				{
					continue;
				}
				const FVec3 Origin{ Card.WorldOrigin[0], Card.WorldOrigin[1], Card.WorldOrigin[2] };
				const FVec3 Delta  = WorldPos - Origin;
				const float U      = Delta.Dot(AxisX) / HalfU;
				const float V      = Delta.Dot(AxisY) / HalfV;
				if (std::fabs(U) > 1.0f || std::fabs(V) > 1.0f)
				{
					continue; // outside this card's world rectangle
				}
				const float Thickness = (std::max)(0.25f * (std::min)(HalfU, HalfV), 1.0e-3f);
				const float Along     = Delta.Dot(AxisZ) / Thickness;
				const float LocalDepth = (std::max)(0.0f, (std::min)(Along * 0.5f + 0.5f, 1.0f));

				const FVec2 Uv = GPUDrivenSurfaceCacheAtlasUv(Card, U, V, Desc.AtlasSize);
				const float Stored = DepthAt(Uv.X, Uv.Y);
				if (Stored >= 0.999f || std::fabs(LocalDepth - Stored) >= Desc.DepthTolerance)
				{
					continue; // the anti-leak gate
				}
				Accum += RadianceAt(Uv.X, Uv.Y) * Weight;
				WeightSum += Weight;
				++Hits;
			}
		}
	}

	Sample.Cards    = Hits;
	Sample.bCardHit = WeightSum > 0.0f;
	Sample.CardWeight = WeightSum;
	Sample.CardRadiance = Sample.bCardHit ? (Accum / WeightSum) : FVec3{};
	Sample.Indirect = Sample.CardRadiance * Desc.CardRadianceScale
		+ Sample.SkyIrradiance * Desc.SkyShScale;
	return Sample;
}

} // namespace Maho
